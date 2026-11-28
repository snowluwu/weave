#include "pch.h"
#include "src/core/runtime.hpp"
#include "src/hook/tcp.hpp"
#include "src/hook/async.hpp"
#include "src/hook/udp.hpp"
#include "src/hook/hooks.hpp"
#include "src/core/config.hpp"
#include "src/core/logger.hpp"
#include "src/core/utils.hpp"
#include "src/net/socks5.hpp"

namespace weave {

    static std::atomic<uint64_t> g_nextTcpConnection{1};

    int ConnectToProxy(SOCKET s, uint64_t deadline, const char*& stage) {
        stage = "proxy_address";
        sockaddr_in proxy;
        if (!GetProxyAddress(proxy, deadline))
            return SOCKET_ERROR;

        if (RemainingTimeout(deadline) == 0) {
            WSASetLastError(WSAETIMEDOUT);
            return SOCKET_ERROR;
        }

        stage = "proxy_connect";
        int rc = Hooks::Real_connect(s, reinterpret_cast<const sockaddr*>(&proxy), sizeof(proxy));
        if (rc == 0)
            return 0;

        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS)
            return SOCKET_ERROR;

        if (!WaitForConnect(s, RemainingTimeout(deadline))) {
            return SOCKET_ERROR;
        }

        int soErr = 0;
        int soLen = sizeof(soErr);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) != 0)
            return SOCKET_ERROR;
        if (soErr != 0) {
            WSASetLastError(soErr);
            return SOCKET_ERROR;
        }

        return 0;
    }

    int ConnectViaProxy(SOCKET s, const sockaddr_in& target, uint64_t deadline, ProxyFailure& failure) {
        if (ConnectToProxy(s, deadline, failure.stage) != 0)
            return SOCKET_ERROR;

        failure.stage = "socks_greeting_auth";
        if (Socks5::Handshake(s, g_cfg.user.c_str(), g_cfg.password.c_str(), deadline)) {
            failure.stage = "socks_connect";
            if (Socks5::RequestConnect(s, target, deadline, failure.reply))
                return 0;
        }

        const int error = WSAGetLastError();
        shutdown(s, SD_BOTH);
        WSASetLastError(error);
        return SOCKET_ERROR;
    }

    static int ConnectSocket(SOCKET s, const sockaddr* name, int namelen, decltype(&connect) directConnect) {
        CallScope call;
        if (!call || IsResolvingProxy())
            return directConnect(s, name, namelen);
        if (IsUdpSocket(s))
            return ConnectUdpSocket(s, name, namelen, directConnect);
        if (!name || namelen < static_cast<int>(sizeof(sockaddr_in)))
            return directConnect(s, name, namelen);

        const sockaddr_in* addr = reinterpret_cast<const sockaddr_in*>(name);
        if (addr->sin_family != AF_INET) {
            LOG_DEBUG("event=tcp.route socket=%llu route=direct reason=address_family family=%d", (ULONG_PTR)s,
                      addr->sin_family);
            return directConnect(s, name, namelen);
        }

        if (addr->sin_addr.s_addr == 0) {
            return directConnect(s, name, namelen);
        }

        if (IsLocalAddr(*addr) || IsProxyAddress(*addr)) {
            LOG_DEBUG("event=tcp.route socket=%llu route=direct reason=local_or_proxy destination=%s", (ULONG_PTR)s,
                      FormatAddress(*addr).c_str());
            return directConnect(s, name, namelen);
        }

        const uint64_t startedAt = GetTickCount64();
        const uint64_t deadline = startedAt + g_cfg.connectTimeout;
        bool wasNonBlocking;
        uint64_t connection;
        {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            wasNonBlocking = g_nonBlockingSockets.count(s) != 0;
            auto& state = g_tcpConnections[s];
            if (state.connected) {
                WSASetLastError(WSAEISCONN);
                return SOCKET_ERROR;
            }
            if (!state.id)
                state = {g_nextTcpConnection.fetch_add(1, std::memory_order_relaxed), startedAt, *addr};
            if (!wasNonBlocking)
                state.peer = *addr;
            connection = state.id;
        }

        LOG_DEBUG("event=tcp.connect.start connection=%llu socket=%llu destination=%s proxy=%s mode=%s timeout_ms=%u",
                 connection, (ULONG_PTR)s, FormatAddress(*addr).c_str(), FormatAddress(g_proxyAddr).c_str(),
                 wasNonBlocking ? "nonblocking" : "blocking", g_cfg.connectTimeout);

        if (wasNonBlocking) {
            const int result = BeginTcpConnect(s, *addr, deadline, connection);
            const int error = WSAGetLastError();
            if (result == SOCKET_ERROR && error != WSAEWOULDBLOCK && error != WSAEALREADY && error != WSAEISCONN)
                LOG_WARN("event=tcp.connect.failed connection=%llu socket=%llu stage=start_async wsa_error=%d",
                         connection, (ULONG_PTR)s, error);
            return result;
        }

        // use nonblocking I/O internally so the connection respects its deadline
        u_long mode = 1;
        if (Hooks::Real_ioctlsocket(s, FIONBIO, &mode) != 0) {
            LOG_WARN("event=tcp.connect.failed connection=%llu socket=%llu stage=socket_mode wsa_error=%d",
                     connection, (ULONG_PTR)s, WSAGetLastError());
            return SOCKET_ERROR;
        }

        ProxyFailure failure;
        int result = ConnectViaProxy(s, *addr, deadline, failure);
        int resultError = result == 0 ? 0 : WSAGetLastError();

        mode = 0;
        if (Hooks::Real_ioctlsocket(s, FIONBIO, &mode) != 0 && result == 0) {
            result = SOCKET_ERROR;
            resultError = WSAGetLastError();
            failure.stage = "restore_socket_mode";
        }

        if (result != 0) {
            WSASetLastError(resultError);
            LOG_WARN("event=tcp.connect.failed connection=%llu socket=%llu stage=%s wsa_error=%d socks_rep=0x%02X elapsed_ms=%llu",
                     connection, (ULONG_PTR)s, failure.stage, resultError, failure.reply, GetTickCount64() - startedAt);
            WSASetLastError(resultError);
            return SOCKET_ERROR;
        }

        {
            std::lock_guard<std::shared_mutex> lock(g_stateMutex);
            auto it = g_tcpConnections.find(s);
            if (it != g_tcpConnections.end() && it->second.id == connection)
                it->second.connected = true;
        }

        const uint64_t elapsed = GetTickCount64() - startedAt;

        LOG_DEBUG("event=tcp.connect.ready connection=%llu socket=%llu destination=%s mode=blocking elapsed_ms=%llu "
                 "application_result=success",
                 connection, (ULONG_PTR)s, FormatAddress(*addr).c_str(), elapsed);

        return 0;
    }

    int WSAAPI Mine_connect(SOCKET s, const sockaddr* name, int namelen) {
        return ConnectSocket(s, name, namelen, Hooks::Real_connect);
    }

    static int WSAAPI DirectWSAConnect(SOCKET s, const sockaddr* name, int namelen) {
        return Hooks::Real_WSAConnect(s, name, namelen, nullptr, nullptr, nullptr, nullptr);
    }

    int WSAAPI Mine_WSAConnect(SOCKET s, const sockaddr* name, int namelen, LPWSABUF callerData,
                               LPWSABUF calleeData, LPQOS socketQos, LPQOS groupQos) {
        if (callerData || calleeData || socketQos || groupQos)
            return Hooks::Real_WSAConnect(s, name, namelen, callerData, calleeData, socketQos, groupQos);
        return ConnectSocket(s, name, namelen, DirectWSAConnect);
    }
}
