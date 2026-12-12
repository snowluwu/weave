#include "pch.h"
#include "src/hook/udp_association.hpp"
#include "src/core/config.hpp"
#include "src/core/logger.hpp"
#include "src/core/runtime.hpp"
#include "src/core/utils.hpp"
#include "src/hook/async.hpp"
#include "src/hook/tcp.hpp"
#include "src/hook/udp.hpp"
#include "src/net/socks5.hpp"
#include <mswsock.h>

namespace weave {

    static std::atomic<uint64_t> g_nextUdpFlow{1};

    // Caller holds the state lock and owns the returned socket.
    static SOCKET DetachUdpControl(UdpAssociation& association) {
        const SOCKET control = association.ctrlSocket;
        association.ctrlSocket = INVALID_SOCKET;
        association.status = UdpAssociation::Status::PendingAssociate;
        return control;
    }

    static const char* UdpStatusName(UdpAssociation::Status status) {
        switch (status) {
        case UdpAssociation::Status::Idle:
            return "idle";
        case UdpAssociation::Status::Associating:
            return "associating";
        case UdpAssociation::Status::PendingAssociate:
            return "pending";
        case UdpAssociation::Status::Associated:
            return "associated";
        }
        return "unknown";
    }

    static void LogUdpAssociationStart(SOCKET s, const UdpAssociation& a, const char* trigger) {
        Logger::ErrorScope preserveError;
        LOG_DEBUG("event=udp.associate.start flow=%llu socket=%llu attempt=%llu trigger=%s proxy=%s", a.flowId,
                  (ULONG_PTR)s, a.attempts, trigger, FormatAddress(g_proxyAddr).c_str());
    }

    static void LogUdpAssociationResult(SOCKET s, const UdpAssociation& a, bool ok, int error, const char* stage, uint8_t socksReply) {
        Logger::ErrorScope preserveError;
        const uint64_t elapsed = GetTickCount64() - a.attemptStartedAt;
        if (ok) {
            LOG_DEBUG("event=udp.associate.ready flow=%llu generation=%llu attempt=%llu elapsed_ms=%llu",
                     a.flowId, a.generation, a.attempts, elapsed);
            LOG_DEBUG("event=udp.associate.relay flow=%llu socket=%llu control=%llu relay=%s",
                      a.flowId, (ULONG_PTR)s, (ULONG_PTR)a.ctrlSocket, FormatAddress(a.relayAddr).c_str());
        } else {
            const Severity level =
                a.attempts == 1 || error != a.lastAssociationError || socksReply != a.socksReply ||
                    strcmp(stage, a.associationStage) != 0
                    ? Severity::Warn
                    : Severity::Debug;
            WEAVE_LOG(level,
                       "event=udp.associate.failed flow=%llu socket=%llu attempt=%llu stage=%s wsa_error=%d "
                       "socks_rep=0x%02X elapsed_ms=%llu next_retry_ms=%u",
                       a.flowId, (ULONG_PTR)s, a.attempts, stage, error, socksReply, elapsed, g_cfg.reconnectInterval);
        }
    }

    void LogUdpSummary(SOCKET s, UdpAssociation& a, const char* event) {
        Logger::ErrorScope preserveError;
        const uint64_t now = GetTickCount64();
        LOG_DEBUG("event=%s flow=%llu socket=%llu state=%s generation=%llu attempts=%llu control=%llu relay=%s "
                 "destination=%s lifetime_ms=%llu interval_ms=%llu tx_packets=%llu rx_packets=%llu tx_bytes=%llu "
                 "rx_bytes=%llu interval_tx=%llu interval_rx=%llu tx_age_ms=%lld rx_age_ms=%lld pending_io=%llu "
                 "io_errors=%llu would_block=%llu blocked_sends=%llu last_io_error=%d last_associate_error=%d "
                 "associate_stage=%s send_queue_max_wait_ms=%llu",
                 event, a.flowId, (ULONG_PTR)s, UdpStatusName(a.status), a.generation, a.attempts,
                 (ULONG_PTR)a.ctrlSocket, FormatAddress(a.relayAddr).c_str(), FormatAddress(a.destination).c_str(),
                 now - a.createdAt, now - a.lastSummaryAt, a.txPackets, a.rxPackets, a.txBytes, a.rxBytes,
                 a.txPackets - a.reportedTx, a.rxPackets - a.reportedRx,
                 a.lastTxAt ? static_cast<int64_t>(now - a.lastTxAt) : -1LL,
                 a.lastRxAt ? static_cast<int64_t>(now - a.lastRxAt) : -1LL, a.pendingIo, a.ioErrors, a.wouldBlock,
                 a.blockedSends, a.lastIoError, a.lastAssociationError, a.associationStage, a.maxSendQueueWaitMs);
        a.reportedTx = a.txPackets;
        a.reportedRx = a.rxPackets;
        a.lastSummaryAt = now;
        a.maxSendQueueWaitMs = 0;
    }

    bool BindUdpSocket(SOCKET s) {
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        sockaddr_in local = {};
        int size = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &size) == 0)
            return true;
        if (WSAGetLastError() != WSAEINVAL)
            return false;

        local = {};
        local.sin_family = AF_INET;
        return Hooks::Real_bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == 0;
    }

    static uint64_t FindSocketIdLocked(SOCKET s) {
        static const auto compare = reinterpret_cast<decltype(&CompareObjectHandles)>(
            GetProcAddress(GetModuleHandleW(L"KernelBase.dll"), "CompareObjectHandles"));
        if (!compare)
            return 0;
        for (const auto& [other, association] : g_udpMap) {
            if (compare(reinterpret_cast<HANDLE>(s), reinterpret_cast<HANDLE>(other)))
                return association.socketId;
        }
        return 0;
    }

    bool TrackUdpSocket(SOCKET s, bool duplicatesOnly) {
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        if (g_udpMap.find(s) != g_udpMap.end())
            return true;

        Logger::ErrorScope preserveError;
        UdpAssociation association;
        association.socketId = FindSocketIdLocked(s);
        if (duplicatesOnly && !association.socketId)
            return false;
        association.flowId = g_nextUdpFlow.fetch_add(1, std::memory_order_relaxed);
        if (!association.socketId)
            association.socketId = association.flowId;
        else
            LOG_DEBUG("event=udp.duplicate flow=%llu socket_id=%llu", association.flowId, association.socketId);
        association.createdAt = association.lastSummaryAt = GetTickCount64();
        g_udpMap.emplace(s, association);
        sockaddr_in local = {};
        int size = sizeof(local);
        const bool hasLocal = getsockname(s, reinterpret_cast<sockaddr*>(&local), &size) == 0;
        LOG_DEBUG("event=udp.track flow=%llu socket=%llu local=%s mode=%s", association.flowId, (ULONG_PTR)s,
                 hasLocal ? FormatAddress(local).c_str() : "unknown",
                 g_nonBlockingSockets.count(s) ? "nonblocking" : "blocking");
        return true;
    }

    void MarkUdpAssociationPending(SOCKET s, const UdpRelay& relay, const char* reason, int error) {
        Logger::ErrorScope preserveError;
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(s);
        if (it == g_udpMap.end() || it->second.flowId != relay.flowId || it->second.generation != relay.generation ||
            it->second.status != UdpAssociation::Status::Associated)
            return;

        LOG_WARN("event=udp.associate.pending flow=%llu socket=%llu generation=%llu from=%s reason=%s error=%d "
                 "control=%llu relay=%s",
                 it->second.flowId, (ULONG_PTR)s, it->second.generation, UdpStatusName(it->second.status), reason,
                 error, (ULONG_PTR)it->second.ctrlSocket, FormatAddress(it->second.relayAddr).c_str());
        const SOCKET control = DetachUdpControl(it->second);
        if (control != INVALID_SOCKET)
            Hooks::Real_closesocket(control);
        g_udpAssociationChanged.notify_all();
    }

    static bool TryUdpAssociate(UdpAssociation& out, uint64_t deadline) {
        out = {};

        out.associationStage = "socket_create";
        SOCKET ctrl = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ctrl == INVALID_SOCKET) {
            return false;
        }

        struct ControlSocket {
            SOCKET value;

            ~ControlSocket() {
                Logger::ErrorScope preserveError;
                if (value != INVALID_SOCKET)
                    Hooks::Real_closesocket(value);
            }
        } control{ctrl};

        u_long mode = 1;
        out.associationStage = "socket_mode";
        if (Hooks::Real_ioctlsocket(ctrl, FIONBIO, &mode) != 0)
            return false;

        if (deadline == 0)
            deadline = MakeDeadline(g_cfg.connectTimeout);
        if (ConnectToProxy(ctrl, deadline, out.associationStage) != 0)
            return false;

        LOG_DEBUG("event=udp.control.connected control=%llu proxy=%s", (ULONG_PTR)ctrl,
                  FormatAddress(g_proxyAddr).c_str());
        out.associationStage = "socks_greeting_auth";
        if (!Socks5::Handshake(ctrl, g_cfg.user.c_str(), g_cfg.password.c_str(), deadline)) {
            return false;
        }

        sockaddr_in relay;
        out.associationStage = "socks_udp_associate";
        if (!Socks5::RequestUdpAssociate(ctrl, relay, deadline, out.socksReply)) {
            return false;
        }

        out.ctrlSocket = ctrl;
        control.value = INVALID_SOCKET;
        out.relayAddr = relay;
        out.status = UdpAssociation::Status::Associated;
        out.associationStage = "ready";
        return true;
    }

    static bool ActivateUdpRelay(SOCKET s, std::unique_lock<std::shared_mutex>& lock,
                          std::map<SOCKET, UdpAssociation>::iterator& it, uint64_t deadline, const char* trigger) {
        if (it->second.status == UdpAssociation::Status::Associating)
            return false;
        if (GetTickCount64() < it->second.retryAt) {
            WSASetLastError(it->second.lastAssociationError);
            return false;
        }

        ++it->second.attempts;
        it->second.attemptStartedAt = GetTickCount64();
        LogUdpAssociationStart(s, it->second, trigger);
        const uint64_t flowId = it->second.flowId;
        it->second.status = UdpAssociation::Status::Associating;
        lock.unlock();
        UdpAssociation temp;
        bool ok = TryUdpAssociate(temp, deadline);
        int associationError = ok ? 0 : WSAGetLastError();
        lock.lock();
        it = g_udpMap.find(s);
        if (it == g_udpMap.end() || it->second.flowId != flowId ||
            it->second.status != UdpAssociation::Status::Associating) {
            if (temp.ctrlSocket != INVALID_SOCKET) {
                Hooks::Real_closesocket(temp.ctrlSocket);
            }
            WSASetLastError(WSAENOTSOCK);
            return false;
        }
        if (ok && it->second.connected &&
            Hooks::Real_connect(s, reinterpret_cast<const sockaddr*>(&temp.relayAddr), sizeof(temp.relayAddr)) != 0) {
            ok = false;
            associationError = WSAGetLastError();
            temp.associationStage = "udp_connect";
            Hooks::Real_closesocket(temp.ctrlSocket);
            temp.ctrlSocket = INVALID_SOCKET;
        }
        if (ok) {
            if (it->second.ctrlSocket != INVALID_SOCKET)
                Hooks::Real_closesocket(it->second.ctrlSocket);
            it->second.ctrlSocket = temp.ctrlSocket;
            it->second.relayAddr = temp.relayAddr;
            it->second.status = UdpAssociation::Status::Associated;
            ++it->second.generation;
            it->second.retryAt = 0;
            if (it->second.writePending) {
                it->second.writePending = false;
                NotifyUdpWriteReady(s);
            }
        } else {
            it->second.status = UdpAssociation::Status::PendingAssociate;
            it->second.retryAt = GetTickCount64() + g_cfg.reconnectInterval;
            WSASetLastError(associationError);
        }
        LogUdpAssociationResult(s, it->second, ok, associationError, temp.associationStage, temp.socksReply);
        it->second.socksReply = temp.socksReply;
        it->second.lastAssociationError = associationError;
        it->second.associationStage = temp.associationStage;
        g_udpAssociationChanged.notify_all();
        return ok;
    }

    static void CALLBACK AssociateWorker(PTP_CALLBACK_INSTANCE instance, void* context) {
        CallbackMayRunLong(instance);
        std::unique_ptr<UdpFlow> key(static_cast<UdpFlow*>(context));
        std::unique_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(key->socket);
        if (it == g_udpMap.end() || it->second.flowId != key->flowId)
            return;
        it->second.associationQueued = false;
        if (it->second.status != UdpAssociation::Status::PendingAssociate)
            return;
        try {
            ActivateUdpRelay(key->socket, lock, it, MakeDeadline(g_cfg.connectTimeout), "worker");
        } catch (...) {
            if (!lock.owns_lock())
                lock.lock();
            it = g_udpMap.find(key->socket);
            if (it != g_udpMap.end() && it->second.flowId == key->flowId) {
                it->second.status = UdpAssociation::Status::PendingAssociate;
                it->second.lastAssociationError = WSAENOBUFS;
                g_udpAssociationChanged.notify_all();
            }
            LOG_ERROR("event=udp.associate.worker_failed socket=%llu", (ULONG_PTR)key->socket);
        }
    }

    static void QueueUdpAssociation(SOCKET socket) {
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(socket);
        if (it == g_udpMap.end() || it->second.status != UdpAssociation::Status::PendingAssociate ||
            it->second.associationQueued || GetTickCount64() < it->second.retryAt)
            return;
        auto context = std::make_unique<UdpFlow>(UdpFlow{socket, it->second.flowId});
        if (SubmitWork(AssociateWorker, context.get(), nullptr)) {
            it->second.associationQueued = true;
            context.release();
        } else {
            LOG_ERROR("event=udp.associate.queue_failed socket=%llu error=%lu", (ULONG_PTR)socket, GetLastError());
        }
    }

    int WSAAPI Mine_bind(SOCKET s, const sockaddr* addr, int namelen) {
        CallScope call;
        if (!call || IsResolvingProxy())
            return Hooks::Real_bind(s, addr, namelen);
        bool isUdp = IsUdpSocket(s);

        int rc = Hooks::Real_bind(s, addr, namelen);
        if (isUdp && rc != 0) {
            LOG_WARN("event=udp.bind.failed socket=%llu wsa_error=%d", (ULONG_PTR)s, WSAGetLastError());
        }
        if (rc == 0 && isUdp)
            TrackUdpSocket(s);

        return rc;
    }

    bool IsDirectUdpDestination(const sockaddr_in& destination) {
        return IsLocalAddr(destination) || IsProxyAddress(destination) || IsMulticast(destination);
    }

    bool IsUdpWritePending(SOCKET socket) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(socket);
        return it != g_udpMap.end() && it->second.writePending;
    }

    bool GetUdpRelayForSend(SOCKET s, UdpRelay& relay,
                                   const sockaddr_in& destination, const char* api, UdpSendMode mode,
                                   uint64_t expectedFlow, uint64_t deadline) {
        std::unique_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(s);
        if (it == g_udpMap.end() || (expectedFlow && it->second.flowId != expectedFlow)) {
            WSASetLastError(WSAENOTSOCK);
            return false;
        }

        if (!IsSameAddr(destination, it->second.destination)) {
            it->second.destination = destination;
            LOG_DEBUG("event=udp.destination flow=%llu socket=%llu destination=%s api=%s", it->second.flowId,
                     (ULONG_PTR)s, FormatAddress(destination).c_str(), api);
        }

        const uint64_t flowId = it->second.flowId;
        if (!deadline)
            deadline = MakeDeadline(g_cfg.connectTimeout);
        auto fail = [&](int error) {
            auto current = g_udpMap.find(s);
            if (current != g_udpMap.end() && current->second.flowId == flowId) {
                auto& a = current->second;
                ++a.blockedSends;
                if (a.blockedSends == 1)
                    LOG_TRACE("event=udp.send.blocked flow=%llu socket=%llu state=%s api=%s application_error=%d "
                          "blocked_sends=%llu",
                          a.flowId, (ULONG_PTR)s, UdpStatusName(a.status), api, error, a.blockedSends);
            }
            WSASetLastError(error);
            return false;
        };

        // Ignore relay ICMP errors so pending receives stay active.
        // Detect relay disconnects through the SOCKS5 control socket.
        if (!it->second.suppressUdpConnReset) {
            BOOL reportReset = FALSE;
            DWORD returned = 0;
            if (WSAIoctl(s, SIO_UDP_CONNRESET, &reportReset, sizeof(reportReset), nullptr, 0, &returned, nullptr,
                         nullptr) == SOCKET_ERROR) {
                const int error = WSAGetLastError();
                LOG_WARN("event=udp.connreset.suppress.failed flow=%llu socket=%llu wsa_error=%d", it->second.flowId,
                         (ULONG_PTR)s, error);
                return fail(error);
            }
            it->second.suppressUdpConnReset = true;
        }

        for (;;) {
            if (mode != UdpSendMode::Blocking && it->second.status != UdpAssociation::Status::Associated) {
                if (it->second.status == UdpAssociation::Status::Idle)
                    it->second.status = UdpAssociation::Status::PendingAssociate;
                if (mode == UdpSendMode::Nonblocking)
                    it->second.writePending = true;
                fail(WSAEWOULDBLOCK);
                lock.unlock();
                QueueUdpAssociation(s);
                WSASetLastError(WSAEWOULDBLOCK);
                return false;
            }
            // queued sends handle their own completion notification
            if (it->second.status == UdpAssociation::Status::Associating) {
                const int remaining = RemainingTimeout(deadline);
                if (remaining == 0 ||
                    !g_udpAssociationChanged.wait_for(lock, std::chrono::milliseconds(remaining), [&] {
                        auto current = g_udpMap.find(s);
                        return current == g_udpMap.end() || current->second.flowId != flowId ||
                               current->second.status != UdpAssociation::Status::Associating;
                    })) {
                    return fail(WSAETIMEDOUT);
                }
                it = g_udpMap.find(s);
                if (it == g_udpMap.end() || it->second.flowId != flowId) {
                    WSASetLastError(WSAENOTSOCK);
                    return false;
                }
                continue;
            }

            if (it->second.status != UdpAssociation::Status::Associated) {
                if (RemainingTimeout(deadline) == 0) {
                    return fail(WSAETIMEDOUT);
                }
                if (!ActivateUdpRelay(s, lock, it, deadline, "send")) {
                    const int error = WSAGetLastError();
                    return fail(error);
                }
            }

            const SOCKET controlSocket = it->second.ctrlSocket;
            int error = 0;
            const char* reason = "connected";
            if (!IsSocketDisconnected(controlSocket, &error, &reason)) {
                relay = {it->second.relayAddr, flowId, it->second.generation};
                return true;
            }

            LOG_WARN("event=udp.associate.pending flow=%llu socket=%llu generation=%llu trigger=send reason=%s "
                     "wsa_error=%d control=%llu relay=%s",
                     it->second.flowId, (ULONG_PTR)s, it->second.generation, reason, error, (ULONG_PTR)controlSocket,
                     FormatAddress(it->second.relayAddr).c_str());
            Hooks::Real_closesocket(DetachUdpControl(it->second));
        }
    }

    bool GetUdpPeer(SOCKET socket, sockaddr_in& peer) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(socket);
        if (it == g_udpMap.end() || !it->second.connected)
            return false;
        peer = it->second.peer;
        return true;
    }

    int ConnectUdpSocket(SOCKET socket, const sockaddr* address, int length, decltype(&connect) directConnect) {
        if (!address || length < static_cast<int>(sizeof(sockaddr_in)) || address->sa_family != AF_INET ||
            reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr == INADDR_ANY ||
            IsDirectUdpDestination(*reinterpret_cast<const sockaddr_in*>(address))) {
            int result = directConnect(socket, address, length);
            if (result == 0) {
                std::lock_guard<std::shared_mutex> lock(g_stateMutex);
                auto it = g_udpMap.find(socket);
                if (it != g_udpMap.end())
                    it->second.connected = false;
            }
            return result;
        }

        if (!BindUdpSocket(socket))
            return SOCKET_ERROR;
        TrackUdpSocket(socket);
        const auto peer = *reinterpret_cast<const sockaddr_in*>(address);
        {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            auto it = g_udpMap.find(socket);
            if (it == g_udpMap.end()) {
                WSASetLastError(WSAENOTSOCK);
                return SOCKET_ERROR;
            }
            auto& association = it->second;
            if (association.status == UdpAssociation::Status::Associated &&
                Hooks::Real_connect(socket, reinterpret_cast<const sockaddr*>(&association.relayAddr),
                                    sizeof(association.relayAddr)) != 0)
                return SOCKET_ERROR;
            association.peer = peer;
            association.connected = true;
            if (association.status == UdpAssociation::Status::Idle)
                association.status = UdpAssociation::Status::PendingAssociate;
        }
        // udp connect sets the peer without waiting for the network
        QueueUdpAssociation(socket);
        return 0;
    }

    void MaintainUdpAssociations() {
        std::vector<UdpFlow> sockets;
        {
            std::shared_lock<std::shared_mutex> lock(g_stateMutex);
            for (const auto& entry : g_udpMap)
                sockets.push_back({entry.first, entry.second.flowId});
        }
        for (const auto& flow : sockets) {
            SOCKET closedControl = INVALID_SOCKET;
            UdpAssociation summary;
            bool writeSummary = false;
            bool pending = false;
            int error = 0;
            const char* reason = "connected";
            {
                std::lock_guard<std::shared_mutex> lock(g_stateMutex);
                auto it = g_udpMap.find(flow.socket);
                if (it == g_udpMap.end() || it->second.flowId != flow.flowId)
                    continue;
                auto& association = it->second;
                if (association.status == UdpAssociation::Status::Associated &&
                    IsSocketDisconnected(association.ctrlSocket, &error, &reason)) {
                    closedControl = DetachUdpControl(association);
                }
                pending = association.status == UdpAssociation::Status::PendingAssociate;
                const uint64_t now = GetTickCount64();
                if (Logger::Enabled(Severity::Debug) && association.status != UdpAssociation::Status::Idle &&
                    now - association.lastSummaryAt >= 10000) {
                    summary = association;
                    association.reportedTx = association.txPackets;
                    association.reportedRx = association.rxPackets;
                    association.lastSummaryAt = now;
                    association.maxSendQueueWaitMs = 0;
                    writeSummary = true;
                }
            }
            if (closedControl != INVALID_SOCKET) {
                Hooks::Real_closesocket(closedControl);
                LOG_WARN("event=udp.associate.pending flow=%llu socket=%llu trigger=worker reason=%s error=%d",
                         flow.flowId, (ULONG_PTR)flow.socket, reason, error);
            }
            if (writeSummary)
                LogUdpSummary(flow.socket, summary, "udp.summary");
            if (pending)
                QueueUdpAssociation(flow.socket);
        }
    }
}
