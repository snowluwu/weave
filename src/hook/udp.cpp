#include "pch.h"
#include "src/core/runtime.hpp"
#include "src/hook/udp.hpp"
#include "src/hook/async.hpp"
#include "src/hook/tcp.hpp"
#include "src/hook/hooks.hpp"
#include "src/core/config.hpp"
#include "src/core/logger.hpp"
#include "src/core/utils.hpp"
#include "src/net/socks5.hpp"
#include <mswsock.h>

namespace weave {

    decltype(&CancelIoEx) Real_CancelIoEx = CancelIoEx;

    enum class UdpIoKind {
        Send,
        Receive
    };

    enum class UdpSendMode {
        Blocking,
        Nonblocking
    };

    static std::atomic<uint64_t> g_nextUdpFlow{1};

    static ULONG_PTR CompletionStatus(int error) {
        // Encode the Winsock error as a failure NTSTATUS with FACILITY_NTWIN32.
        return error ? 0xC0070000UL | static_cast<ULONG>(error) : 0;
    }

    static bool IsUdpConnectionError(int error) {
        return error == WSAECONNRESET || error == WSAENETRESET || error == WSAECONNABORTED || error == WSAENETDOWN ||
               error == WSAENETUNREACH || error == WSAEHOSTUNREACH || error == ERROR_NETNAME_DELETED ||
               error == ERROR_CONNECTION_ABORTED || error == ERROR_NETWORK_UNREACHABLE ||
               error == ERROR_HOST_UNREACHABLE;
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
            LOG_INFO("event=udp.associate.ready flow=%llu generation=%llu attempt=%llu elapsed_ms=%llu",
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

    struct UdpIoObservation {
        uint64_t flowId = 0, generation = 0, startedAt = 0;
        uint64_t sendQueueWaitMs = 0;
        const char* api = "unknown";
        const char* completionApi = "inline";
        const char* stage = "transport";
        bool pending = false;
        bool proxied = false;
    };

    struct UdpRelay {
        sockaddr_in address = {};
        uint64_t flowId = 0;
        uint64_t generation = 0;
    };

    static void MarkUdpAssociationPending(SOCKET socket, const UdpRelay& relay, const char* reason, int error);

    static bool CaptureUdpObservation(SOCKET s, UdpIoObservation& observation, const char* api,
                                      const sockaddr_in* destination = nullptr) {
        Logger::ErrorScope preserveError;
        observation.api = api;
        observation.startedAt = GetTickCount64();
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(s);
        if (it == g_udpMap.end())
            return false;
        auto& a = it->second;
        observation.flowId = a.flowId;
        observation.generation = a.generation;
        if (destination && !IsSameAddr(*destination, a.destination)) {
            a.destination = *destination;
            LOG_DEBUG("event=udp.destination flow=%llu socket=%llu destination=%s api=%s", a.flowId, (ULONG_PTR)s,
                     FormatAddress(*destination).c_str(), api);
        }
        return a.connected;
    }

    static void RecordUdpIo(SOCKET s, const UdpIoObservation& observation, UdpIoKind kind, DWORD bytes, int error,
                            const sockaddr_in* source = nullptr) {
        Logger::ErrorScope preserveError;
        const uint64_t now = GetTickCount64();
        const char* direction = kind == UdpIoKind::Send ? "send" : "receive";
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(s);
        if (it == g_udpMap.end() || it->second.flowId != observation.flowId) {
            LOG_DEBUG("event=udp.io.late_completion flow=%llu socket=%llu generation=%llu direction=%s api=%s "
                      "bytes=%lu error=%d",
                      observation.flowId, (ULONG_PTR)s, observation.generation, direction, observation.api, bytes,
                      error);
            return;
        }
        auto& a = it->second;
        a.maxSendQueueWaitMs = std::max(a.maxSendQueueWaitMs, observation.sendQueueWaitMs);
        if (observation.pending && a.pendingIo)
            --a.pendingIo;
        if (error == WSA_OPERATION_ABORTED) {
            LOG_DEBUG("event=udp.io.cancelled flow=%llu api=%s", a.flowId, observation.api);
        } else if (error == WSAEWOULDBLOCK) {
            ++a.wouldBlock;
        } else if (error) {
            ++a.ioErrors;
            if (!a.lastIoErrorLogAt || now - a.lastIoErrorLogAt >= 10000) {
                LOG_WARN("event=udp.io.failed flow=%llu socket=%llu generation=%llu direction=%s api=%s stage=%s "
                         "error=%d io_errors=%llu elapsed_ms=%llu",
                         a.flowId, (ULONG_PTR)s, observation.generation, direction, observation.api, observation.stage,
                         error, a.ioErrors, now - observation.startedAt);
                a.lastIoErrorLogAt = now;
            }
            a.lastIoError = error;
        } else if (observation.proxied) {
            uint64_t& packets = kind == UdpIoKind::Send ? a.txPackets : a.rxPackets;
            uint64_t& totalBytes = kind == UdpIoKind::Send ? a.txBytes : a.rxBytes;
            uint64_t& lastAt = kind == UdpIoKind::Send ? a.lastTxAt : a.lastRxAt;
            uint64_t& firstGeneration = kind == UdpIoKind::Send ? a.firstTxGeneration : a.firstRxGeneration;
            ++packets;
            totalBytes += bytes;
            lastAt = now;
            if (observation.generation == a.generation && firstGeneration != a.generation) {
                firstGeneration = a.generation;
                LOG_DEBUG(
                    "event=udp.io.first flow=%llu socket=%llu generation=%llu direction=%s api=%s bytes=%lu source=%s",
                    a.flowId, (ULONG_PTR)s, a.generation, direction, observation.api, bytes,
                    source ? FormatAddress(*source).c_str() : "none");
            }
        }
        const char* route = "direct";
        if (observation.proxied)
            route = "proxy";
        else if (error)
            route = "unknown";
        LOG_TRACE("event=udp.io.complete flow=%llu socket=%llu generation=%llu direction=%s api=%s completion_api=%s "
                  "route=%s bytes=%lu error=%d elapsed_ms=%llu",
                  a.flowId, (ULONG_PTR)s, observation.generation, direction, observation.api, observation.completionApi,
                  route, bytes, error, now - observation.startedAt);
    }

    struct UdpIoOperation {
        UdpIoKind kind = UdpIoKind::Send;
        SOCKET socket = INVALID_SOCKET;
        UdpRelay sendRelay;
        LPWSAOVERLAPPED overlapped = nullptr;
        LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine = nullptr;

        std::vector<uint8_t> buffer;
        std::vector<WSABUF> applicationBuffers;
        DWORD applicationBufferSize = 0;
        DWORD proxyHeaderSize = 0;

        sockaddr* applicationFrom = nullptr;
        LPINT applicationFromLength = nullptr;
        int applicationFromCapacity = 0;
        sockaddr_storage receivedFrom = {};
        int receivedFromLength = sizeof(receivedFrom);

        DWORD receiveFlags = 0;
        DWORD receiveInputFlags = 0;
        WSAOVERLAPPED nativeOverlapped = {};
        HANDLE nativeEvent = nullptr;
        std::mutex nativeMutex;
        bool nativePending = false;
        bool orderedReceive = false;
        bool sendSubmitted = false;
        bool sendCancelled = false;

        sockaddr_in relayAtStart = {};
        bool hasRelayAtStart = false;

        std::mutex completionMutex;
        bool processed = false;
        bool socketClosed = false;
        DWORD completedBytes = 0;
        int completionError = 0;
        UdpIoObservation observation;
        sockaddr_in completedSource = {};
        std::atomic<bool> notified{false};
        HANDLE completedEvent = nullptr;
        HANDLE callerThread = nullptr;
        ULONG_PTR applicationEvent = 0;
        HANDLE completionPort = nullptr;
        bool completionPacketExpected = false;
        ULONG_PTR completionKey = 0;
        DWORD sendFlags = 0;
        uint64_t deadline = 0;
        sockaddr_in destination = {};

        ~UdpIoOperation() {
            if (nativeEvent)
                CloseHandle(nativeEvent);
            if (completedEvent)
                CloseHandle(completedEvent);
            if (callerThread)
                CloseHandle(callerThread);
        }
    };

    struct UdpCompletion {
        DWORD bytes = 0;
        int error = 0;
    };

    static std::mutex g_udpIoMutex;
    static std::map<LPWSAOVERLAPPED, std::shared_ptr<UdpIoOperation>> g_udpIoOperations;
    static std::shared_ptr<UdpIoOperation> TakeUdpIo(LPWSAOVERLAPPED overlapped, const UdpIoOperation* expected = nullptr,
                                                      HANDLE port = nullptr, ULONG_PTR key = 0);

    static bool QueuedResult(SOCKET socket, LPWSAOVERLAPPED overlapped, DWORD timeout, BOOL alertable, LPDWORD bytes, BOOL& result,
                             LPDWORD flags = nullptr) {
        std::shared_ptr<UdpIoOperation> operation;
        {
            std::lock_guard<std::mutex> lock(g_udpIoMutex);
            auto it = g_udpIoOperations.find(overlapped);
            if (it == g_udpIoOperations.end() || it->second->socket != socket)
                return false;
            operation = it->second;
        }
        DWORD wait = WaitForSingleObjectEx(operation->completedEvent, timeout, alertable);
        if (wait != WAIT_OBJECT_0) {
            if (wait != WAIT_FAILED)
                SetLastError(wait == WAIT_TIMEOUT && timeout == 0 ? ERROR_IO_INCOMPLETE : wait);
            result = FALSE;
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(operation->completionMutex);
            if (bytes)
                *bytes = operation->completedBytes;
            if (flags)
                *flags = operation->receiveFlags;
            result = operation->completionError == 0;
        }

        if (!result)
            SetLastError(operation->completionError);
        return true;
    }

    static bool GetApplicationBufferSize(LPWSABUF buffers, DWORD count, DWORD& size) {
        if (!buffers || count == 0) {
            WSASetLastError(WSAEFAULT);
            return false;
        }

        uint64_t total = 0;
        for (DWORD i = 0; i < count; ++i) {
            if (buffers[i].len != 0 && !buffers[i].buf) {
                WSASetLastError(WSAEFAULT);
                return false;
            }
            total += buffers[i].len;
            if (total > MAXDWORD) {
                WSASetLastError(WSAEMSGSIZE);
                return false;
            }
        }

        size = static_cast<DWORD>(total);
        return true;
    }

    static bool GatherApplicationBuffers(LPWSABUF buffers, DWORD count, std::vector<uint8_t>& output, DWORD& size) {
        if (!GetApplicationBufferSize(buffers, count, size))
            return false;

        size_t offset = output.size();
        if (size > 65507 - offset) {
            WSASetLastError(WSAEMSGSIZE);
            return false;
        }
        output.resize(offset + size);
        for (DWORD i = 0; i < count; ++i) {
            if (buffers[i].len == 0)
                continue;
            memcpy(output.data() + offset, buffers[i].buf, buffers[i].len);
            offset += buffers[i].len;
        }
        return true;
    }

    static void ScatterApplicationBuffers(const void* data, DWORD length, const std::vector<WSABUF>& buffers) {
        const uint8_t* source = static_cast<const uint8_t*>(data);
        DWORD copied = 0;
        for (const WSABUF& buffer : buffers) {
            if (copied >= length)
                break;
            const DWORD chunk = std::min(buffer.len, length - copied);
            if (chunk != 0)
                memcpy(buffer.buf, source + copied, chunk);
            copied += chunk;
        }
    }

    bool IsTrackedUdpSocket(SOCKET s) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        return g_udpMap.find(s) != g_udpMap.end();
    }

    static bool TryGetUdpRelay(SOCKET s, sockaddr_in& relay) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(s);
        if (it == g_udpMap.end() || !it->second.relayAddr.sin_port)
            return false;
        relay = it->second.relayAddr;
        return true;
    }

    static bool IsUdpRelaySource(const UdpIoOperation& operation, const sockaddr_in& source) {
        if (operation.hasRelayAtStart && IsSameAddr(source, operation.relayAtStart))
            return true;

        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(operation.socket);
        if (it == g_udpMap.end() || it->second.flowId != operation.observation.flowId)
            return false;
        return IsSameAddr(source, it->second.relayAddr);
    }

    static bool IsUnexpectedUdpPeer(const UdpIoOperation& operation, int error, DWORD bytes) {
        if (error == WSAEMSGSIZE || error == ERROR_MORE_DATA)
            bytes = static_cast<DWORD>(operation.buffer.size());
        else if (error != 0)
            return false;
        sockaddr_in peer{};
        if (!GetUdpPeer(operation.socket, peer))
            return false;
        if (operation.receivedFrom.ss_family != AF_INET)
            return true;

        auto source = *reinterpret_cast<const sockaddr_in*>(&operation.receivedFrom);
        if (IsUdpRelaySource(operation, source)) {
            const void* payload = nullptr;
            int length = 0;
            if (!Socks5::DecodeUdpPacket(operation.buffer.data(), static_cast<int>(bytes), source, payload, length))
                return false; // The receive path reports malformed SOCKS frames.
        }
        return !IsSameAddr(source, peer);
    }

    static UdpCompletion CompleteUdpIo(UdpIoOperation& operation, int operationError, DWORD transferred,
                                       const char* completionApi = "inline") {
        std::lock_guard<std::mutex> completionLock(operation.completionMutex);
        if (operation.processed)
            return {operation.completedBytes, operation.completionError};

        operation.processed = true;
        operation.observation.completionApi = completionApi;
        operation.completionError = operationError;

        struct CompletionObservation {
            UdpIoOperation& operation;

            ~CompletionObservation() {
                RecordUdpIo(operation.socket, operation.observation, operation.kind, operation.completedBytes,
                            operation.completionError,
                            operation.kind == UdpIoKind::Receive ? &operation.completedSource : nullptr);
            }
        } observation{operation};

        const bool truncated = operation.kind == UdpIoKind::Receive &&
                               (operationError == WSAEMSGSIZE || operationError == ERROR_MORE_DATA);
        if (operationError != 0 && !truncated) {
            if (operation.kind == UdpIoKind::Send && operation.sendRelay.generation &&
                IsUdpConnectionError(operationError))
                MarkUdpAssociationPending(operation.socket, operation.sendRelay, "send.failed", operationError);
            return {0, operationError};
        }

        if (operation.kind == UdpIoKind::Send) {
            if (transferred >= operation.proxyHeaderSize) {
                operation.completedBytes =
                    std::min(operation.applicationBufferSize, transferred - operation.proxyHeaderSize);
            }
            return {operation.completedBytes, 0};
        }

        if (truncated) {
            operation.completionError = WSAEMSGSIZE;
            transferred = static_cast<DWORD>(operation.buffer.size());
        }

        if (transferred > operation.buffer.size()) {
            operation.observation.stage = "receive_buffer_size";
            operation.completionError = WSAEMSGSIZE;
            return {0, operation.completionError};
        }

        const void* payload = operation.buffer.data();
        int payloadLength = static_cast<int>(transferred);
        sockaddr_in source = {};
        const sockaddr* sourceAddress = reinterpret_cast<const sockaddr*>(&operation.receivedFrom);
        int sourceLength = operation.receivedFromLength;

        if (operation.receivedFrom.ss_family == AF_INET) {
            source = *reinterpret_cast<const sockaddr_in*>(&operation.receivedFrom);
            if (IsUdpRelaySource(operation, source)) {
                operation.observation.proxied = true;
                if (!Socks5::DecodeUdpPacket(operation.buffer.data(), static_cast<int>(transferred), source, payload,
                                             payloadLength)) {
                    LOG_DEBUG("event=udp.unwrap.failed flow=%llu socket=%llu generation=%llu relay=%s wire_bytes=%lu",
                              operation.observation.flowId, (ULONG_PTR)operation.socket,
                              operation.observation.generation, FormatAddress(source).c_str(), transferred);
                    LOG_DEBUG("event=udp.unwrap.header flow=%llu reserved_hi=%u reserved_lo=%u fragment=%u atyp=%u "
                              "header_present=%s",
                              operation.observation.flowId, transferred > 0 ? operation.buffer[0] : 0,
                              transferred > 1 ? operation.buffer[1] : 0, transferred > 2 ? operation.buffer[2] : 0,
                              transferred > 3 ? operation.buffer[3] : 0, transferred >= 4 ? "yes" : "no");
                    operation.completionError = WSAECONNRESET;
                    operation.observation.stage = "unwrap";
                    return {0, operation.completionError};
                }
                sourceAddress = reinterpret_cast<const sockaddr*>(&source);
                sourceLength = sizeof(source);
            }
        }

        const DWORD available = operation.applicationBufferSize;
        operation.completedSource = source;
        const DWORD copied = std::min(available, static_cast<DWORD>(payloadLength));
        ScatterApplicationBuffers(payload, copied, operation.applicationBuffers);
        operation.completedBytes = copied;

        if (operation.applicationFrom && operation.applicationFromLength) {
            *operation.applicationFromLength = sourceLength;
            if (operation.applicationFromCapacity < sourceLength) {
                operation.completionError = WSAEFAULT;
                operation.observation.stage = "source_address_size";
                return {operation.completedBytes, operation.completionError};
            }
            memcpy(operation.applicationFrom, sourceAddress, sourceLength);
        }

        if (static_cast<DWORD>(payloadLength) > available) {
            operation.completionError = WSAEMSGSIZE;
            operation.observation.stage = "application_buffer_size";
        }

        return {operation.completedBytes, operation.completionError};
    }

    static bool RegisterUdpIo(const std::shared_ptr<UdpIoOperation>& operation) {
        GetSocketCompletionPort(operation->socket, operation->completionPort, operation->completionKey);
        operation->applicationEvent = reinterpret_cast<ULONG_PTR>(operation->overlapped->hEvent);
        operation->completionPacketExpected = operation->completionPort && !operation->completionRoutine &&
                                              !(operation->applicationEvent & 1);
        std::lock_guard<std::mutex> lock(g_udpIoMutex);
        auto existing = g_udpIoOperations.find(operation->overlapped);
        if (existing != g_udpIoOperations.end()) {
            auto previous = existing->second;
            std::lock_guard<std::mutex> completionLock(previous->completionMutex);
            if (!previous->processed) {
                LOG_WARN("event=udp.io.overlapped_reused flow=%llu socket=%llu overlapped=%p previous_flow=%llu "
                         "previous_socket=%llu",
                         operation->observation.flowId, (ULONG_PTR)operation->socket, operation->overlapped,
                         previous->observation.flowId, (ULONG_PTR)previous->socket);
                WSASetLastError(WSAEINVAL);
                return false;
            }
            g_udpIoOperations.erase(existing);
        }
        g_udpIoOperations.emplace(operation->overlapped, operation);
        {
            std::lock_guard<std::shared_mutex> stateLock(g_stateMutex);
            auto it = g_udpMap.find(operation->socket);
            if (it != g_udpMap.end() && it->second.flowId == operation->observation.flowId) {
                ++it->second.pendingIo;
                operation->observation.pending = true;
            }
        }
        LOG_TRACE("event=udp.io.register flow=%llu socket=%llu generation=%llu api=%s overlapped=%p notification=%s",
                  operation->observation.flowId, (ULONG_PTR)operation->socket, operation->observation.generation,
                  operation->observation.api, operation->overlapped,
                  operation->completionRoutine ? "callback" : "event_or_iocp");
        return true;
    }

    static std::shared_ptr<UdpIoOperation> TakeUdpIo(LPWSAOVERLAPPED overlapped, const UdpIoOperation* expected,
                                                      HANDLE port, ULONG_PTR key) {
        if (!overlapped)
            return nullptr;

        std::lock_guard<std::mutex> lock(g_udpIoMutex);
        auto it = g_udpIoOperations.find(overlapped);
        if (it == g_udpIoOperations.end() || (expected && it->second.get() != expected))
            return nullptr;

        auto operation = it->second;
        if (port && (!operation->completionPacketExpected || operation->completionPort != port ||
                     operation->completionKey != key))
            return nullptr;

        g_udpIoOperations.erase(it);
        return operation;
    }

    static bool BindUdpSocket(SOCKET s) {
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

    static void TrackUdpSocket(SOCKET s) {
        std::lock_guard<std::shared_mutex> lock(g_stateMutex);
        if (g_udpMap.find(s) != g_udpMap.end())
            return;

        Logger::ErrorScope preserveError;
        UdpAssociation association;
        association.flowId = g_nextUdpFlow.fetch_add(1, std::memory_order_relaxed);
        association.createdAt = association.lastSummaryAt = GetTickCount64();
        g_udpMap.emplace(s, association);
        sockaddr_in local = {};
        int size = sizeof(local);
        const bool hasLocal = getsockname(s, reinterpret_cast<sockaddr*>(&local), &size) == 0;
        LOG_DEBUG("event=udp.track flow=%llu socket=%llu local=%s mode=%s", association.flowId, (ULONG_PTR)s,
                 hasLocal ? FormatAddress(local).c_str() : "unknown",
                 g_nonBlockingSockets.count(s) ? "nonblocking" : "blocking");
    }

    static void MarkUdpAssociationPending(SOCKET s, const UdpRelay& relay, const char* reason, int error) {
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
        if (it->second.ctrlSocket != INVALID_SOCKET) {
            Hooks::Real_closesocket(it->second.ctrlSocket);
            it->second.ctrlSocket = INVALID_SOCKET;
        }
        it->second.status = UdpAssociation::Status::PendingAssociate;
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

    void QueueUdpAssociation(SOCKET socket) {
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
        if (!call)
            return Hooks::Real_bind(s, addr, namelen);

        if (IsResolvingProxy())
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

    static bool IsDirectUdpDestination(const sockaddr_in& destination) {
        return IsLocalAddr(destination) || IsProxyAddress(destination) || IsMulticast(destination);
    }

    bool IsUdpWritePending(SOCKET socket) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(socket);
        return it != g_udpMap.end() && it->second.writePending;
    }

    static bool GetUdpRelayForSend(SOCKET s, UdpRelay& relay,
                                   const sockaddr_in& destination, const char* api, UdpSendMode mode,
                                   uint64_t expectedFlow = 0, uint64_t deadline = 0) {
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
            Hooks::Real_closesocket(controlSocket);
            it->second.ctrlSocket = INVALID_SOCKET;
            it->second.status = UdpAssociation::Status::PendingAssociate;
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

    static void CALLBACK QueuedSendCallback(ULONG_PTR context) {
        WorkScope work;
        std::unique_ptr<std::shared_ptr<UdpIoOperation>> owner(
            reinterpret_cast<std::shared_ptr<UdpIoOperation>*>(context));
        auto operation = *owner;
        TakeUdpIo(operation->overlapped, operation.get());
        operation->completionRoutine(operation->completionError, operation->completedBytes, operation->overlapped,
                                     operation->receiveFlags);
    }

    static void FinishQueuedIo(const std::shared_ptr<UdpIoOperation>& operation, int error, DWORD bytes) {
        if (operation->notified.exchange(true))
            return;
        const ULONG_PTR event = operation->applicationEvent;
        UdpCompletion completion = CompleteUdpIo(*operation, error, bytes, "async");
        {
            std::lock_guard<std::mutex> lock(operation->nativeMutex);
            std::vector<uint8_t>().swap(operation->buffer);
            std::vector<WSABUF>().swap(operation->applicationBuffers);
        }
        operation->overlapped->InternalHigh = completion.bytes;
        MemoryBarrier();
        operation->overlapped->Internal = CompletionStatus(completion.error);
        SetEvent(operation->completedEvent);
        bool forgetResult = false;
        {
            std::lock_guard<std::mutex> lock(operation->completionMutex);
            forgetResult = operation->socketClosed && !operation->completionRoutine &&
                           !operation->completionPacketExpected;
        }
        if (forgetResult)
            TakeUdpIo(operation->overlapped, operation.get());
        if (operation->completionRoutine) {
            auto context = std::make_unique<std::shared_ptr<UdpIoOperation>>(operation);
            if (QueueUserAPC(QueuedSendCallback, operation->callerThread, reinterpret_cast<ULONG_PTR>(context.get())))
                context.release();
            else {
                LOG_WARN("event=udp.callback.failed flow=%llu api=%s error=%lu",
                         operation->observation.flowId, operation->observation.api, GetLastError());
                TakeUdpIo(operation->overlapped, operation.get());
            }
            return;
        }
        if (event & ~ULONG_PTR(1))
            SetEvent(reinterpret_cast<HANDLE>(event & ~ULONG_PTR(1)));
        if (operation->completionPort && !(event & 1)) {
            if (!PostQueuedCompletionStatus(operation->completionPort, completion.bytes, operation->completionKey,
                                            operation->overlapped)) {
                LOG_WARN("event=udp.completion_post.failed flow=%llu api=%s error=%lu",
                         operation->observation.flowId, operation->observation.api, GetLastError());
                TakeUdpIo(operation->overlapped, operation.get());
            }
        }
    }

    static int ReadNativeUdpResult(UdpIoOperation& operation, DWORD& bytes) {
        const auto& io = operation.nativeOverlapped;
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        auto it = g_udpMap.find(operation.socket);
        if (it != g_udpMap.end() && it->second.flowId == operation.observation.flowId) {
            return Hooks::Real_WSAGetOverlappedResult(operation.socket, &operation.nativeOverlapped, &bytes,
                                                      FALSE, &operation.receiveFlags) ? 0 : WSAGetLastError();
        }

        // The private event has fired, but the application socket may already have been reused.
        bytes = static_cast<DWORD>(io.InternalHigh);
        if (!io.Internal)
            return 0;
        using ConvertStatus = ULONG (WINAPI*)(LONG);
        static auto convert = reinterpret_cast<ConvertStatus>(
            GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
        return convert ? static_cast<int>(convert(static_cast<LONG>(io.Internal))) : WSA_OPERATION_ABORTED;
    }

    static int SubmitUdpReceive(UdpIoOperation& operation) {
        operation.receivedFrom = {};
        operation.receivedFromLength = sizeof(operation.receivedFrom);
        operation.receiveFlags = operation.receiveInputFlags;
        operation.nativeOverlapped.Internal = 0;
        operation.nativeOverlapped.InternalHigh = 0;
        ResetEvent(operation.nativeEvent);
        WSABUF buffer{static_cast<ULONG>(operation.buffer.size()), reinterpret_cast<char*>(operation.buffer.data())};
        DWORD bytes = 0;
        const int result = Hooks::Real_WSARecvFrom(
            operation.socket, &buffer, 1, &bytes, &operation.receiveFlags,
            reinterpret_cast<sockaddr*>(&operation.receivedFrom), &operation.receivedFromLength,
            &operation.nativeOverlapped, nullptr);
        return result == 0 ? WSA_IO_PENDING : WSAGetLastError();
    }

    // Only the first pending receive on a connected socket owns a native receive.
    static std::mutex g_receiveQueueMutex;
    struct UdpReceiveQueue {
        std::deque<std::shared_ptr<UdpIoOperation>> operations;
        bool closed = false;
    };
    static std::map<UdpFlow, UdpReceiveQueue> g_receiveQueues;

    static UdpFlow ReceiveFlow(const UdpIoOperation& operation) {
        return {operation.socket, operation.observation.flowId};
    }

    static void MarkApplicationIoPending(const UdpIoOperation& operation) {
        operation.overlapped->InternalHigh = 0;
        operation.overlapped->Internal = 0x103;
        const ULONG_PTR event = operation.applicationEvent & ~ULONG_PTR(1);
        if (event && !operation.completionRoutine)
            ResetEvent(reinterpret_cast<HANDLE>(event));
    }

    static void CALLBACK ReceiveCompleted(PTP_CALLBACK_INSTANCE, void*, PTP_WAIT, TP_WAIT_RESULT);

    // The operation's native mutex must be held until its wait has been armed.
    static int StartUdpReceive(const std::shared_ptr<UdpIoOperation>& operation, bool deferred) {
        auto context = std::unique_ptr<std::shared_ptr<UdpIoOperation>>(
            new (std::nothrow) std::shared_ptr<UdpIoOperation>(operation));
        if (!context)
            return WSAENOBUFS;

        PTP_WAIT wait = CreateThreadpoolWait(ReceiveCompleted, context.get(), nullptr);
        if (!wait)
            return WSAENOBUFS;

        int error = WSA_OPERATION_ABORTED;
        if (!deferred) {
            error = SubmitUdpReceive(*operation);
        } else {
            std::shared_lock<std::shared_mutex> lock(g_stateMutex);
            auto flow = g_udpMap.find(operation->socket);
            if (flow != g_udpMap.end() && flow->second.flowId == operation->observation.flowId)
                error = SubmitUdpReceive(*operation);
        }
        if (error != WSA_IO_PENDING) {
            CloseThreadpoolWait(wait);
            return error;
        }

        if (!deferred)
            MarkApplicationIoPending(*operation);
        operation->nativePending = true;
        context.release();
        SetThreadpoolWait(wait, operation->nativeEvent, nullptr);
        return WSA_IO_PENDING;
    }

    static void AdvanceUdpReceiveQueue(const std::shared_ptr<UdpIoOperation>& completed) {
        const auto flow = ReceiveFlow(*completed);
        auto previous = completed;
        for (;;) {
            std::shared_ptr<UdpIoOperation> next;
            int error;
            {
                std::lock_guard<std::mutex> lock(g_receiveQueueMutex);
                auto it = g_receiveQueues.find(flow);
                if (it == g_receiveQueues.end() || it->second.operations.front() != previous)
                    return;

                auto& queue = it->second.operations;
                queue.pop_front();
                if (queue.empty()) {
                    if (it->second.closed)
                        g_receiveQueues.erase(it);
                    return;
                }
                next = queue.front();
                std::lock_guard<std::mutex> nativeLock(next->nativeMutex);
                error = StartUdpReceive(next, true);
                if (error == WSA_IO_PENDING)
                    return;
            }
            FinishQueuedIo(next, error, 0);
            previous = next;
        }
    }

    static void CALLBACK ReceiveCompleted(PTP_CALLBACK_INSTANCE, void* context, PTP_WAIT wait, TP_WAIT_RESULT) {
        WorkScope work;
        std::unique_ptr<std::shared_ptr<UdpIoOperation>> owner(
            static_cast<std::shared_ptr<UdpIoOperation>*>(context));
        auto operation = *owner;
        DWORD bytes = 0;
        int error;
        {
            std::lock_guard<std::mutex> lock(operation->nativeMutex);
            error = ReadNativeUdpResult(*operation, bytes);
            if (IsUnexpectedUdpPeer(*operation, error, bytes)) {
                if (operation->receiveInputFlags & MSG_PEEK) {
                    error = WSAEWOULDBLOCK;
                } else {
                    std::shared_lock<std::shared_mutex> stateLock(g_stateMutex);
                    auto flow = g_udpMap.find(operation->socket);
                    if (flow == g_udpMap.end() || flow->second.flowId != operation->observation.flowId) {
                        error = WSA_OPERATION_ABORTED;
                    } else {
                        error = SubmitUdpReceive(*operation);
                        if (error == WSA_IO_PENDING) {
                            owner.release();
                            SetThreadpoolWait(wait, operation->nativeEvent, nullptr);
                            return;
                        }
                    }
                }
                bytes = 0;
            }
            operation->nativePending = false;
        }
        CloseThreadpoolWait(wait);
        FinishQueuedIo(operation, error, bytes);
        if (operation->orderedReceive)
            AdvanceUdpReceiveQueue(operation);
    }

    static int BeginUdpReceive(const std::shared_ptr<UdpIoOperation>& operation) {
        operation->nativeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        operation->completedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!operation->nativeEvent || !operation->completedEvent ||
            (operation->completionRoutine &&
             !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &operation->callerThread,
                              THREAD_SET_CONTEXT, FALSE, 0))) {
            WSASetLastError(WSAENOBUFS);
            return SOCKET_ERROR;
        }
        // Only the decoded packet may signal the application's event or completion port.
        operation->nativeOverlapped.hEvent =
            reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(operation->nativeEvent) | 1);
        std::unique_lock<std::mutex> queueLock(g_receiveQueueMutex, std::defer_lock);
        if (operation->orderedReceive)
            queueLock.lock();
        std::unique_lock<std::mutex> lock(operation->nativeMutex);
        if (!RegisterUdpIo(operation))
            return SOCKET_ERROR;

        if (operation->orderedReceive) {
            const auto flow = ReceiveFlow(*operation);
            try {
                auto& queue = g_receiveQueues[flow].operations;
                queue.push_back(operation);
                if (queue.size() > 1) {
                    MarkApplicationIoPending(*operation);
                    WSASetLastError(WSA_IO_PENDING);
                    return SOCKET_ERROR;
                }
            } catch (...) {
                auto it = g_receiveQueues.find(flow);
                if (it != g_receiveQueues.end() && it->second.operations.empty())
                    g_receiveQueues.erase(it);
                lock.unlock();
                TakeUdpIo(operation->overlapped, operation.get());
                CompleteUdpIo(*operation, WSAENOBUFS, 0);
                WSASetLastError(WSAENOBUFS);
                return SOCKET_ERROR;
            }
        }

        const int error = StartUdpReceive(operation, false);
        if (error == WSA_IO_PENDING) {
            WSASetLastError(error);
            return SOCKET_ERROR;
        }
        if (operation->orderedReceive)
            g_receiveQueues.erase(ReceiveFlow(*operation));
        lock.unlock();
        TakeUdpIo(operation->overlapped, operation.get());
        CompleteUdpIo(*operation, error, 0);
        WSASetLastError(error);
        return SOCKET_ERROR;
    }

    struct SendQueue {
        std::deque<std::shared_ptr<UdpIoOperation>> packets;
        size_t bytes = 0;
        uint64_t lastFullLogAt = 0;
        bool running = false;
    };

    static std::mutex g_sendQueueMutex;
    static std::map<UdpFlow, SendQueue> g_sendQueues;

    static void FailQueuedSends(const UdpFlow& key, int error) {
        std::deque<std::shared_ptr<UdpIoOperation>> pending;
        {
            std::lock_guard<std::mutex> lock(g_sendQueueMutex);
            auto it = g_sendQueues.find(key);
            if (it == g_sendQueues.end())
                return;
            pending.swap(it->second.packets);
            it->second.bytes = 0;
        }
        for (const auto& operation : pending)
            FinishQueuedIo(operation, error, 0);
    }

    static void CALLBACK SendQueueWorker(PTP_CALLBACK_INSTANCE instance, void* context) {
        CallbackMayRunLong(instance);
        std::unique_ptr<UdpFlow> key(static_cast<UdpFlow*>(context));
        for (;;) {
            std::shared_ptr<UdpIoOperation> operation;
            {
                std::lock_guard<std::mutex> lock(g_sendQueueMutex);
                auto& queue = g_sendQueues[*key];
                if (queue.packets.empty()) {
                    g_sendQueues.erase(*key);
                    return;
                }
                operation = queue.packets.front();
                queue.packets.pop_front();
                queue.bytes -= operation->applicationBufferSize + operation->proxyHeaderSize;
            }
            if (operation->notified.load())
                continue;
            const uint64_t dequeuedAt = GetTickCount64();
            if (dequeuedAt >= operation->deadline) {
                FinishQueuedIo(operation, WSAETIMEDOUT, 0);
                continue;
            }
            try {
                UdpRelay relay;
                if (!GetUdpRelayForSend(operation->socket, relay, operation->destination, "send_queue",
                                        UdpSendMode::Blocking, key->flowId, operation->deadline)) {
                    const int error = WSAGetLastError();
                    FinishQueuedIo(operation, error, 0);
                    if (error != WSAETIMEDOUT)
                        FailQueuedSends(*key, error);
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(operation->completionMutex);
                    if (operation->notified.load())
                        continue;
                    operation->sendRelay = relay;
                    operation->observation.sendQueueWaitMs = dequeuedAt - operation->observation.startedAt;
                    operation->observation.generation = relay.generation;
                }
                if (!RemainingTimeout(operation->deadline)) {
                    FinishQueuedIo(operation, WSAETIMEDOUT, 0);
                    continue;
                }
                HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!event) {
                    FinishQueuedIo(operation, WSAENOBUFS, 0);
                    continue;
                }
                // the worker consumes this completion; the application gets its own below
                operation->nativeOverlapped.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<ULONG_PTR>(event) | 1);
                DWORD sent = 0;
                int result = SOCKET_ERROR;
                int error = WSA_OPERATION_ABORTED;
                {
                    std::lock_guard<std::mutex> nativeLock(operation->nativeMutex);
                    std::shared_lock<std::shared_mutex> lock(g_stateMutex);
                    auto it = g_udpMap.find(operation->socket);
                    if (it != g_udpMap.end() && it->second.flowId == key->flowId &&
                        !operation->sendCancelled && !operation->notified.load()) {
                        error = WSAENETUNREACH;
                        if (it->second.generation == relay.generation &&
                            it->second.status == UdpAssociation::Status::Associated) {
                            WSABUF buffer{static_cast<ULONG>(operation->buffer.size()),
                                          reinterpret_cast<char*>(operation->buffer.data())};
                            result = Hooks::Real_WSASendTo(
                                operation->socket, &buffer, 1, &sent, operation->sendFlags,
                                reinterpret_cast<const sockaddr*>(&relay.address), sizeof(relay.address), &operation->nativeOverlapped,
                                nullptr);
                            error = result == 0 ? 0 : WSAGetLastError();
                            operation->nativePending = error == WSA_IO_PENDING;
                            operation->sendSubmitted = true;
                        }
                    }
                }
                if (error == WSA_IO_PENDING) {
                    DWORD wait = WaitForSingleObject(event, RemainingTimeout(operation->deadline));
                    if (wait != WAIT_OBJECT_0) {
                        {
                            std::lock_guard<std::mutex> nativeLock(operation->nativeMutex);
                            std::shared_lock<std::shared_mutex> lock(g_stateMutex);
                            auto it = g_udpMap.find(operation->socket);
                            if (it != g_udpMap.end() && it->second.flowId == key->flowId)
                                Real_CancelIoEx(reinterpret_cast<HANDLE>(operation->socket), &operation->nativeOverlapped);
                        }
                        WaitForSingleObject(event, INFINITE);
                    }
                    {
                        std::lock_guard<std::mutex> lock(operation->nativeMutex);
                        error = ReadNativeUdpResult(*operation, sent);
                        operation->nativePending = false;
                    }
                    if (wait == WAIT_TIMEOUT && error == WSA_OPERATION_ABORTED)
                        error = WSAETIMEDOUT;
                }
                CloseHandle(event);
                FinishQueuedIo(operation, error, sent);
            } catch (...) {
                FinishQueuedIo(operation, WSAENOBUFS, 0);
            }
        }
    }

    static bool QueueUdpSend(const std::shared_ptr<UdpIoOperation>& operation) {
        operation->deadline = operation->observation.startedAt + g_cfg.connectTimeout;
        operation->completedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!operation->completedEvent ||
            (operation->completionRoutine &&
             !DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &operation->callerThread,
                              THREAD_SET_CONTEXT, FALSE, 0))) {
            WSASetLastError(WSAENOBUFS);
            return false;
        }
        std::lock_guard<std::mutex> lock(g_sendQueueMutex);
        const UdpFlow key{operation->socket, operation->observation.flowId};
        try {
            auto& queue = g_sendQueues[key];
            constexpr size_t maxBytes = 1024 * 1024;
            constexpr size_t maxPackets = 256;
            if (queue.bytes + operation->buffer.size() > maxBytes || queue.packets.size() >= maxPackets) {
                const uint64_t now = GetTickCount64();
                if (!queue.lastFullLogAt || now - queue.lastFullLogAt >= 10000) {
                    LOG_WARN("event=udp.send.queue_full flow=%llu packets=%zu max_packets=%zu bytes=%zu max_bytes=%zu",
                             key.flowId, queue.packets.size(), maxPackets, queue.bytes, maxBytes);
                    queue.lastFullLogAt = now;
                }
                WSASetLastError(WSAENOBUFS);
                return false;
            }
            if (!queue.running) {
                auto context = std::make_unique<UdpFlow>(key);
                if (!SubmitWork(SendQueueWorker, context.get(), nullptr)) {
                    g_sendQueues.erase(key);
                    WSASetLastError(WSAENOBUFS);
                    return false;
                }
                context.release();
                queue.running = true;
            }
            queue.packets.push_back(operation);
            std::lock_guard<std::mutex> nativeLock(operation->nativeMutex);
            try {
                if (!RegisterUdpIo(operation)) {
                    queue.packets.pop_back();
                    return false;
                }
            } catch (...) {
                queue.packets.pop_back();
                TakeUdpIo(operation->overlapped, operation.get());
                WSASetLastError(WSAENOBUFS);
                return false;
            }
            operation->overlapped->Internal = 0x103;
            operation->overlapped->InternalHigh = 0;
            ULONG_PTR event = reinterpret_cast<ULONG_PTR>(operation->overlapped->hEvent) & ~ULONG_PTR(1);
            if (event && !operation->completionRoutine)
                ResetEvent(reinterpret_cast<HANDLE>(event));
            queue.bytes += operation->applicationBufferSize + operation->proxyHeaderSize;
            return true;
        } catch (const std::bad_alloc&) {
            auto it = g_sendQueues.find(key);
            if (it != g_sendQueues.end() && !it->second.running)
                g_sendQueues.erase(it);
            WSASetLastError(WSAENOBUFS);
            return false;
        }
    }

    static bool IsNonBlockingSocket(SOCKET socket) {
        std::shared_lock<std::shared_mutex> lock(g_stateMutex);
        return g_nonBlockingSockets.count(socket) != 0;
    }

    static bool CancelQueuedSends(SOCKET socket, LPWSAOVERLAPPED overlapped = nullptr, uint64_t closedFlow = 0) {
        std::vector<std::shared_ptr<UdpIoOperation>> pending;
        {
            std::lock_guard<std::mutex> lock(g_udpIoMutex);
            for (const auto& entry : g_udpIoOperations)
                if (entry.second->kind == UdpIoKind::Send &&
                    !entry.second->notified.load() && entry.second->socket == socket &&
                    (!overlapped || entry.first == overlapped) &&
                    (!closedFlow || entry.second->observation.flowId == closedFlow))
                    pending.push_back(entry.second);
        }
        bool cancelled = false;
        for (const auto& operation : pending) {
            {
                std::lock_guard<std::mutex> lock(operation->nativeMutex);
                if (operation->sendSubmitted) {
                    if (!closedFlow && operation->nativePending &&
                        Real_CancelIoEx(reinterpret_cast<HANDLE>(socket), &operation->nativeOverlapped))
                        cancelled = true;
                    continue;
                }
                if (operation->notified.load() || operation->sendCancelled)
                    continue;
                operation->sendCancelled = true;
            }
            FinishQueuedIo(operation, WSA_OPERATION_ABORTED, 0);
            cancelled = true;
        }
        return cancelled;
    }

    static bool CancelWaitingUdpReceive(const std::shared_ptr<UdpIoOperation>& operation) {
        if (!operation->orderedReceive)
            return false;

        std::lock_guard<std::mutex> lock(g_receiveQueueMutex);
        auto it = g_receiveQueues.find(ReceiveFlow(*operation));
        if (it == g_receiveQueues.end())
            return false;
        auto& queue = it->second.operations;
        if (queue.empty())
            return false;
        // The head is already submitted and must complete through Winsock.
        auto waiting = std::find(std::next(queue.begin()), queue.end(), operation);
        if (waiting == queue.end())
            return false;
        queue.erase(waiting);
        return true;
    }

    BOOL WINAPI Mine_CancelIoEx(HANDLE file, LPOVERLAPPED overlapped) {
        CallScope call;
        if (!call)
            return Real_CancelIoEx(file, overlapped);

        bool cancelled = CancelQueuedSends(reinterpret_cast<SOCKET>(file), overlapped);
        std::vector<std::shared_ptr<UdpIoOperation>> receives;
        {
            std::lock_guard<std::mutex> lock(g_udpIoMutex);
            for (const auto& entry : g_udpIoOperations)
                if (entry.second->kind == UdpIoKind::Receive && entry.second->socket == reinterpret_cast<SOCKET>(file) &&
                    (!overlapped || entry.first == overlapped))
                    receives.push_back(entry.second);
        }
        for (const auto& operation : receives) {
            if (CancelWaitingUdpReceive(operation)) {
                FinishQueuedIo(operation, WSA_OPERATION_ABORTED, 0);
                cancelled = true;
                continue;
            }
            std::lock_guard<std::mutex> lock(operation->nativeMutex);
            if (operation->nativePending && Real_CancelIoEx(file, &operation->nativeOverlapped))
                cancelled = true;
        }
        BOOL result = Real_CancelIoEx(file, overlapped);
        return result || cancelled;
    }

    int WSAAPI Mine_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen) {
        CallScope call;
        if (!call)
            return Hooks::Real_sendto(s, buf, len, flags, to, tolen);

        if (IsResolvingProxy())
            return Hooks::Real_sendto(s, buf, len, flags, to, tolen);
        sockaddr_in peer = {};
        if (!to && GetUdpPeer(s, peer)) {
            to = reinterpret_cast<const sockaddr*>(&peer);
            tolen = sizeof(peer);
        }
        if (!to || tolen < static_cast<int>(sizeof(sockaddr_in)) || len < 0 || (len > 0 && !buf)) {
            return Hooks::Real_sendto(s, buf, len, flags, to, tolen);
        }
        const sockaddr_in* dst = reinterpret_cast<const sockaddr_in*>(to);
        if (dst->sin_family != AF_INET || IsDirectUdpDestination(*dst)) {
            return Hooks::Real_sendto(s, buf, len, flags, to, tolen);
        }

        if (!IsUdpSocket(s))
            return Hooks::Real_sendto(s, buf, len, flags, to, tolen);
        if (len > 65507 - Socks5::UdpHeaderSize) {
            WSASetLastError(WSAEMSGSIZE);
            return SOCKET_ERROR;
        }
        if (!BindUdpSocket(s))
            return SOCKET_ERROR;
        TrackUdpSocket(s);

        UdpRelay relay;
        const auto mode = IsNonBlockingSocket(s) ? UdpSendMode::Nonblocking : UdpSendMode::Blocking;
        if (!GetUdpRelayForSend(s, relay, *dst, "sendto", mode))
            return SOCKET_ERROR;

        UdpIoObservation observation;
        CaptureUdpObservation(s, observation, "sendto");
        observation.flowId = relay.flowId;
        observation.generation = relay.generation;
        observation.proxied = true;

        auto packet = Socks5::EncodeUdpPacket(*dst, buf, len);
        int result =
            Hooks::Real_sendto(s, reinterpret_cast<const char*>(packet.data()), static_cast<int>(packet.size()), flags,
                                     reinterpret_cast<const sockaddr*>(&relay.address), sizeof(relay.address));
        RecordUdpIo(s, observation, UdpIoKind::Send,
                    result == static_cast<int>(packet.size()) ? static_cast<DWORD>(len) : 0,
                    result == SOCKET_ERROR ? WSAGetLastError() : 0);
        if (result == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (IsUdpConnectionError(error))
                MarkUdpAssociationPending(s, relay, "sendto.failed", error);
            WSASetLastError(error);
        }
        return result == static_cast<int>(packet.size()) ? len : result;
    }

    int WSAAPI Mine_WSASendTo(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD lpNumberOfBytesSent,
                              DWORD dwFlags, const sockaddr* lpTo, int iTolen, LPWSAOVERLAPPED lpOverlapped,
                              LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {
        CallScope call;
        if (!call)
            return Hooks::Real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen, lpOverlapped, lpCompletionRoutine);

        if (IsResolvingProxy())
            return Hooks::Real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen,
                                         lpOverlapped, lpCompletionRoutine);
        sockaddr_in peer = {};
        if (!lpTo && GetUdpPeer(s, peer)) {
            lpTo = reinterpret_cast<const sockaddr*>(&peer);
            iTolen = sizeof(peer);
        }
        if (!lpTo || iTolen < static_cast<int>(sizeof(sockaddr_in)) || dwBufferCount == 0 || !lpBuffers) {
            return Hooks::Real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen,
                                         lpOverlapped, lpCompletionRoutine);
        }
        const sockaddr_in* dst = reinterpret_cast<const sockaddr_in*>(lpTo);
        if (dst->sin_family != AF_INET || IsDirectUdpDestination(*dst)) {
            return Hooks::Real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen,
                                         lpOverlapped, lpCompletionRoutine);
        }

        if (!IsUdpSocket(s)) {
            return Hooks::Real_WSASendTo(s, lpBuffers, dwBufferCount, lpNumberOfBytesSent, dwFlags, lpTo, iTolen,
                                         lpOverlapped, lpCompletionRoutine);
        }
        auto operation = std::make_shared<UdpIoOperation>();
        operation->socket = s;
        operation->destination = *dst;
        operation->sendFlags = dwFlags;
        operation->overlapped = lpOverlapped;
        operation->completionRoutine = lpCompletionRoutine;
        operation->buffer = Socks5::EncodeUdpPacket(*dst, nullptr, 0);
        operation->proxyHeaderSize = Socks5::UdpHeaderSize;
        if (!GatherApplicationBuffers(lpBuffers, dwBufferCount, operation->buffer, operation->applicationBufferSize))
            return SOCKET_ERROR;
        if (!BindUdpSocket(s))
            return SOCKET_ERROR;
        TrackUdpSocket(s);

        CaptureUdpObservation(s, operation->observation, "WSASendTo", dst);
        operation->observation.proxied = true;
        if (lpOverlapped) {
            if (!QueueUdpSend(operation))
                return SOCKET_ERROR;
            WSASetLastError(WSA_IO_PENDING);
            return SOCKET_ERROR;
        }

        const auto mode = IsNonBlockingSocket(s) ? UdpSendMode::Nonblocking : UdpSendMode::Blocking;
        UdpRelay relay;
        if (!GetUdpRelayForSend(s, relay, *dst, "WSASendTo", mode))
            return SOCKET_ERROR;

        operation->sendRelay = relay;
        operation->observation.flowId = relay.flowId;
        operation->observation.generation = relay.generation;

        DWORD localBytesSent = 0;
        LPDWORD bytesSent = lpNumberOfBytesSent ? lpNumberOfBytesSent : &localBytesSent;
        WSABUF proxyBuffer = {static_cast<ULONG>(operation->buffer.size()),
                              reinterpret_cast<char*>(operation->buffer.data())};
        int result = Hooks::Real_WSASendTo(
            s, &proxyBuffer, 1, bytesSent, dwFlags, reinterpret_cast<const sockaddr*>(&relay.address), sizeof(relay.address),
            nullptr, lpCompletionRoutine);
        int error = result == 0 ? 0 : WSAGetLastError();

        if (result == 0) {
            UdpCompletion completion = CompleteUdpIo(
                *operation, 0, *bytesSent != 0 ? *bytesSent : static_cast<DWORD>(operation->buffer.size()));
            if (lpNumberOfBytesSent)
                *lpNumberOfBytesSent = completion.bytes;
        }

        if (result == SOCKET_ERROR) {
            CompleteUdpIo(*operation, error, 0);
            WSASetLastError(error);
        }
        return result;
    }

    static uint64_t UdpReceiveDeadline(SOCKET socket) {
        sockaddr_in peer{};
        DWORD timeout = 0;
        int size = sizeof(timeout);
        if (GetUdpPeer(socket, peer) &&
            getsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<char*>(&timeout), &size) == 0 && timeout)
            return MakeDeadline(timeout);
        return 0;
    }

    static bool ContinueUdpReceive(SOCKET socket, DWORD flags, uint64_t deadline) {
        if (flags & MSG_PEEK) {
            WSASetLastError(WSAEWOULDBLOCK);
            return false;
        }
        if (!deadline || IsNonBlockingSocket(socket))
            return true;
        const int remaining = RemainingTimeout(deadline);
        if (remaining && WaitForRead(socket, remaining))
            return true;
        if (!remaining)
            WSASetLastError(WSAETIMEDOUT);
        return false;
    }

    int WSAAPI Mine_recvfrom(SOCKET s, char* buf, int len, int flags, sockaddr* from, int* fromlen) {
        CallScope call;
        if (!call)
            return Hooks::Real_recvfrom(s, buf, len, flags, from, fromlen);

        if (IsResolvingProxy())
            return Hooks::Real_recvfrom(s, buf, len, flags, from, fromlen);
        if (!buf || len < 0 || !IsTrackedUdpSocket(s))
            return Hooks::Real_recvfrom(s, buf, len, flags, from, fromlen);
        if (from && !fromlen) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }
        if (len > INT_MAX - Socks5::UdpMaxHeaderSize) {
            WSASetLastError(WSAEMSGSIZE);
            return SOCKET_ERROR;
        }

        UdpIoOperation operation;
        operation.kind = UdpIoKind::Receive;
        operation.socket = s;
        operation.applicationBufferSize = static_cast<DWORD>(len);
        operation.applicationBuffers.push_back({static_cast<ULONG>(len), buf});
        operation.applicationFrom = from;
        operation.applicationFromLength = fromlen;
        operation.applicationFromCapacity = from && fromlen ? *fromlen : 0;
        operation.buffer.resize(std::min(len, 65535) + Socks5::UdpMaxHeaderSize);
        operation.hasRelayAtStart = TryGetUdpRelay(s, operation.relayAtStart);
        CaptureUdpObservation(s, operation.observation, "recvfrom");

        const uint64_t deadline = UdpReceiveDeadline(s);
        int received;
        for (;;) {
            operation.receivedFromLength = sizeof(operation.receivedFrom);
            received = Hooks::Real_recvfrom(
                s, reinterpret_cast<char*>(operation.buffer.data()), static_cast<int>(operation.buffer.size()), flags,
                reinterpret_cast<sockaddr*>(&operation.receivedFrom), &operation.receivedFromLength);
            const int readError = received == SOCKET_ERROR ? WSAGetLastError() : 0;
            if (!IsUnexpectedUdpPeer(operation, readError, readError ? 0 : static_cast<DWORD>(received))) {
                if (readError)
                    WSASetLastError(readError);
                break;
            }
            if (!ContinueUdpReceive(s, flags, deadline))
                return SOCKET_ERROR;
        }
        const int error = received == SOCKET_ERROR ? WSAGetLastError() : 0;
        UdpCompletion completion = CompleteUdpIo(operation, error, error ? 0 : static_cast<DWORD>(received));
        if (completion.error != 0) {
            WSASetLastError(completion.error);
            return SOCKET_ERROR;
        }
        return static_cast<int>(completion.bytes);
    }

    int WSAAPI Mine_WSARecvFrom(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD lpNumberOfBytesRecvd,
                                LPDWORD lpFlags, sockaddr* lpFrom, LPINT lpFromlen, LPWSAOVERLAPPED lpOverlapped,
                                LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine) {
        CallScope call;
        if (!call)
            return Hooks::Real_WSARecvFrom(s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags, lpFrom, lpFromlen, lpOverlapped, lpCompletionRoutine);

        if (IsResolvingProxy())
            return Hooks::Real_WSARecvFrom(s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags, lpFrom,
                                           lpFromlen, lpOverlapped, lpCompletionRoutine);
        if (!IsTrackedUdpSocket(s)) {
            return Hooks::Real_WSARecvFrom(s, lpBuffers, dwBufferCount, lpNumberOfBytesRecvd, lpFlags, lpFrom,
                                           lpFromlen, lpOverlapped, lpCompletionRoutine);
        }

        if (lpFrom && !lpFromlen) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        DWORD applicationBufferSize = 0;
        if (!GetApplicationBufferSize(lpBuffers, dwBufferCount, applicationBufferSize))
            return SOCKET_ERROR;
        if (applicationBufferSize > INT_MAX - Socks5::UdpMaxHeaderSize) {
            WSASetLastError(WSAEMSGSIZE);
            return SOCKET_ERROR;
        }

        auto operation = std::make_shared<UdpIoOperation>();
        operation->kind = UdpIoKind::Receive;
        operation->socket = s;
        operation->overlapped = lpOverlapped;
        operation->completionRoutine = lpCompletionRoutine;
        operation->applicationBuffers.assign(lpBuffers, lpBuffers + dwBufferCount);
        operation->applicationBufferSize = applicationBufferSize;
        operation->applicationFrom = lpFrom;
        operation->applicationFromLength = lpFromlen;
        operation->applicationFromCapacity = lpFrom && lpFromlen ? *lpFromlen : 0;
        operation->receiveInputFlags = lpFlags ? *lpFlags : 0;
        operation->receiveFlags = operation->receiveInputFlags;
        operation->buffer.resize(std::min<DWORD>(applicationBufferSize, 65535) + Socks5::UdpMaxHeaderSize);
        operation->hasRelayAtStart = TryGetUdpRelay(s, operation->relayAtStart);
        operation->orderedReceive = CaptureUdpObservation(s, operation->observation, "WSARecvFrom");

        if (lpOverlapped)
            return BeginUdpReceive(operation);

        WSABUF proxyBuffer = {static_cast<ULONG>(operation->buffer.size()),
                              reinterpret_cast<char*>(operation->buffer.data())};
        DWORD bytesReceived = 0;
        const uint64_t deadline = UdpReceiveDeadline(s);
        int status;
        for (;;) {
            operation->receivedFromLength = sizeof(operation->receivedFrom);
            operation->receiveFlags = operation->receiveInputFlags;
            status = Hooks::Real_WSARecvFrom(
                s, &proxyBuffer, 1, &bytesReceived, &operation->receiveFlags,
                reinterpret_cast<sockaddr*>(&operation->receivedFrom), &operation->receivedFromLength, nullptr,
                lpCompletionRoutine);
            const int readError = status == 0 ? 0 : WSAGetLastError();
            if (!IsUnexpectedUdpPeer(*operation, readError, readError ? 0 : bytesReceived)) {
                if (readError)
                    WSASetLastError(readError);
                break;
            }
            if (!ContinueUdpReceive(s, operation->receiveInputFlags, deadline))
                return SOCKET_ERROR;
        }
        int error = status == 0 ? 0 : WSAGetLastError();

        if (status == 0) {
            UdpCompletion completion = CompleteUdpIo(*operation, 0, bytesReceived);
            if (lpFlags)
                *lpFlags = operation->receiveFlags;
            if (lpNumberOfBytesRecvd)
                *lpNumberOfBytesRecvd = completion.bytes;
            if (completion.error != 0) {
                WSASetLastError(completion.error);
                return SOCKET_ERROR;
            }
        } else if (error != WSA_IO_PENDING) {
            UdpCompletion completion = CompleteUdpIo(*operation, error, 0);
            if (lpFlags && error == WSAEMSGSIZE)
                *lpFlags = operation->receiveFlags;
            if (lpNumberOfBytesRecvd)
                *lpNumberOfBytesRecvd = completion.bytes;
            WSASetLastError(error);
        }

        return status;
    }

    BOOL WSAAPI Mine_WSAGetOverlappedResult(SOCKET s, LPWSAOVERLAPPED lpOverlapped, LPDWORD lpcbTransfer, BOOL fWait,
                                            LPDWORD lpdwFlags) {
        CallScope call;
        if (!call)
            return Hooks::Real_WSAGetOverlappedResult(s, lpOverlapped, lpcbTransfer, fWait, lpdwFlags);

        BOOL queuedResult;
        if (QueuedResult(s, lpOverlapped, fWait ? INFINITE : 0, FALSE, lpcbTransfer, queuedResult, lpdwFlags)) {
            return queuedResult;
        }
        return Hooks::Real_WSAGetOverlappedResult(s, lpOverlapped, lpcbTransfer, fWait, lpdwFlags);
    }

    BOOL WINAPI Mine_GetQueuedCompletionStatus(HANDLE completionPort, LPDWORD bytesTransferred,
                                               PULONG_PTR completionKey, LPOVERLAPPED* overlapped, DWORD milliseconds) {
        CallScope call;
        if (!call)
            return Hooks::Real_GetQueuedCompletionStatus(completionPort, bytesTransferred, completionKey, overlapped, milliseconds);

        const BOOL result = Hooks::Real_GetQueuedCompletionStatus(completionPort, bytesTransferred, completionKey,
                                                                  overlapped, milliseconds);
        // PostQueuedCompletionStatus posts a successful packet even when the managed operation failed.
        if (!result || !overlapped || !completionKey)
            return result;

        auto operation = TakeUdpIo(*overlapped, nullptr, completionPort, *completionKey);
        if (!operation || !operation->completionError)
            return TRUE;

        SetLastError(operation->completionError);
        return FALSE;
    }

    BOOL WINAPI Mine_GetQueuedCompletionStatusEx(HANDLE completionPort, LPOVERLAPPED_ENTRY entries, ULONG count,
                                                 PULONG removed, DWORD milliseconds, BOOL alertable) {
        CallScope call;
        if (!call)
            return Hooks::Real_GetQueuedCompletionStatusEx(completionPort, entries, count, removed, milliseconds, alertable);

        BOOL result =
            Hooks::Real_GetQueuedCompletionStatusEx(completionPort, entries, count, removed, milliseconds, alertable);
        if (!result || !entries || !removed)
            return result;

        for (ULONG i = 0; i < *removed; ++i) {
            auto operation = TakeUdpIo(entries[i].lpOverlapped, nullptr, completionPort, entries[i].lpCompletionKey);
            if (!operation)
                continue;

            entries[i].dwNumberOfBytesTransferred = operation->completedBytes;
            entries[i].Internal = CompletionStatus(operation->completionError);
        }
        return TRUE;
    }

    BOOL WINAPI Mine_GetOverlappedResult(HANDLE file, LPOVERLAPPED overlapped, LPDWORD bytesTransferred, BOOL wait) {
        CallScope call;
        if (!call)
            return Hooks::Real_GetOverlappedResult(file, overlapped, bytesTransferred, wait);

        BOOL queuedResult;
        if (QueuedResult(reinterpret_cast<SOCKET>(file), overlapped, wait ? INFINITE : 0, FALSE, bytesTransferred, queuedResult))
            return queuedResult;
        return Hooks::Real_GetOverlappedResult(file, overlapped, bytesTransferred, wait);
    }

    BOOL WINAPI Mine_GetOverlappedResultEx(HANDLE file, LPOVERLAPPED overlapped, LPDWORD bytesTransferred,
                                           DWORD milliseconds, BOOL alertable) {
        CallScope call;
        if (!call)
            return Hooks::Real_GetOverlappedResultEx(file, overlapped, bytesTransferred, milliseconds, alertable);

        BOOL queuedResult;
        if (QueuedResult(reinterpret_cast<SOCKET>(file), overlapped, milliseconds, alertable, bytesTransferred, queuedResult))
            return queuedResult;
        return Hooks::Real_GetOverlappedResultEx(file, overlapped, bytesTransferred, milliseconds, alertable);
    }

    int WSAAPI Mine_closesocket(SOCKET s) {
        CallScope call;
        uint64_t flow = 0;
        uint64_t createdAt = 0;
        TcpConnection tcp;
        {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            if (Hooks::Real_closesocket(s) == SOCKET_ERROR)
                return SOCKET_ERROR;

            auto it = g_udpMap.find(s);
            if (it != g_udpMap.end()) {
                flow = it->second.flowId;
                createdAt = it->second.createdAt;
                if (it->second.ctrlSocket != INVALID_SOCKET) {
                    Hooks::Real_closesocket(it->second.ctrlSocket);
                }
                LogUdpSummary(s, it->second, "udp.close");
                g_udpMap.erase(it);
                g_udpAssociationChanged.notify_all();
                LOG_DEBUG("udp socket %llu cleaned", (ULONG_PTR)s);
            }
            g_nonBlockingSockets.erase(s);
            auto connection = g_tcpConnections.find(s);
            if (connection != g_tcpConnections.end()) {
                tcp = connection->second;
                g_tcpConnections.erase(connection);
            }
        }
        if (flow) {
            {
                std::lock_guard<std::mutex> lock(g_receiveQueueMutex);
                auto receiveQueue = g_receiveQueues.find({s, flow});
                if (receiveQueue != g_receiveQueues.end()) {
                    if (receiveQueue->second.operations.empty())
                        g_receiveQueues.erase(receiveQueue);
                    else
                        receiveQueue->second.closed = true;
                }
            }
            CancelQueuedSends(s, nullptr, flow);
        }
        {
            std::lock_guard<std::mutex> lock(g_udpIoMutex);
            for (auto it = g_udpIoOperations.begin(); it != g_udpIoOperations.end();) {
                auto operation = it->second;
                std::lock_guard<std::mutex> completionLock(operation->completionMutex);
                if (flow && operation->socket == s && operation->observation.flowId == flow) {
                    operation->socketClosed = true;
                    if (operation->processed && !operation->completionRoutine && !operation->completionPacketExpected) {
                        it = g_udpIoOperations.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }
        ForgetAsyncSocket(s);
        if (flow || tcp.id) {
            LOG_DEBUG("event=socket.close flow=%llu connection=%llu socket=%llu result=0 wsa_error=0 lifetime_ms=%llu",
                      flow, tcp.id, (ULONG_PTR)s, GetTickCount64() - (tcp.id ? tcp.startedAt : createdAt));
        }
        return 0;
    }

    int WSAAPI Mine_WSAEventSelect(SOCKET s, WSAEVENT hEventObject, long lNetworkEvents) {
        CallScope call;
        Logger::ErrorScope resultError;
        const int result = Hooks::Real_WSAEventSelect(s, hEventObject, lNetworkEvents);
        resultError.error = GetLastError();
        if (result == 0) {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            // cancelling notifications leaves the socket nonblocking
            g_nonBlockingSockets.insert(s);
        }
        LOG_DEBUG("event=socket.notification socket=%llu api=WSAEventSelect event=%p mask=0x%lX result=%d wsa_error=%d",
                  (ULONG_PTR)s, hEventObject, lNetworkEvents, result,
                  result == SOCKET_ERROR ? static_cast<int>(resultError.error) : 0);
        return result;
    }

    int WSAAPI Mine_WSAAsyncSelect(SOCKET s, HWND hWnd, unsigned int wMsg, long lEvent) {
        CallScope call;
        Logger::ErrorScope resultError;
        const int result = Hooks::Real_WSAAsyncSelect(s, hWnd, wMsg, lEvent);
        resultError.error = GetLastError();
        if (result == 0) {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            g_nonBlockingSockets.insert(s);
        }
        LOG_DEBUG("event=socket.notification socket=%llu api=WSAAsyncSelect window=%p message=%u mask=0x%lX result=%d "
                  "wsa_error=%d",
                  (ULONG_PTR)s, hWnd, wMsg, lEvent, result,
                  result == SOCKET_ERROR ? static_cast<int>(resultError.error) : 0);
        return result;
    }

    int WSAAPI Mine_ioctlsocket(SOCKET s, long cmd, u_long* argp) {
        CallScope call;
        if (cmd != FIONBIO)
            return Hooks::Real_ioctlsocket(s, cmd, argp);

        Logger::ErrorScope resultError;
        int result;
        if (!argp || !SetConnectingSocketMode(s, *argp != 0, result))
            result = Hooks::Real_ioctlsocket(s, cmd, argp);
        resultError.error = GetLastError();
        const char* mode = "unknown";
        // Read the argument only after Winsock accepts it.
        if (result == 0) {
            const bool nonblocking = *argp != 0;
            mode = nonblocking ? "yes" : "no";
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            if (nonblocking) {
                g_nonBlockingSockets.insert(s);
            } else {
                g_nonBlockingSockets.erase(s);
            }
        }
        LOG_DEBUG("event=socket.mode socket=%llu api=ioctlsocket requested_nonblocking=%s result=%d wsa_error=%d",
                  (ULONG_PTR)s, mode, result, result == SOCKET_ERROR ? static_cast<int>(resultError.error) : 0);
        return result;
    }

    bool HasUdpIo() {
        std::lock_guard<std::mutex> lock(g_udpIoMutex);
        return !g_udpIoOperations.empty();
    }

}
