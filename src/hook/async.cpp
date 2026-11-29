#include "pch.h"
#include "src/core/runtime.hpp"
#include "src/hook/async.hpp"
#include "src/hook/tcp.hpp"
#include "src/hook/udp.hpp"
#include "src/core/config.hpp"
#include "src/core/logger.hpp"
#include "src/core/utils.hpp"

namespace weave {

    struct AsyncConnection {
        SOCKET socket = INVALID_SOCKET;
        SOCKET transport = INVALID_SOCKET;
        sockaddr_in destination = {};
        uint64_t deadline = 0;
        uint64_t id = 0;
        bool started = false;
        bool pending = true;
        bool cancelled = false;
        bool restoreBlocking = false;
        int error = 0;
        bool errorReported = false;
        long events = 0;
        WSAEVENT event = nullptr;
        HWND window = nullptr;
        UINT message = 0;
        long completedEvents = 0;

        ~AsyncConnection() {
            if (transport != INVALID_SOCKET)
                Hooks::Real_closesocket(transport);
        }
    };

    struct CompletionPort {
        HANDLE handle;
        ULONG_PTR key;
    };

    static std::mutex g_asyncMutex;
    static std::condition_variable g_connectionChanged;
    static std::map<SOCKET, std::shared_ptr<AsyncConnection>> g_connections;
    static std::map<SOCKET, CompletionPort> g_completionPorts;
    static decltype(&CreateIoCompletionPort) Real_CreateIoCompletionPort = CreateIoCompletionPort;
    void GetSocketCompletionPort(SOCKET socket, HANDLE& port, ULONG_PTR& key) {
        std::lock_guard<std::mutex> lock(g_asyncMutex);
        auto it = g_completionPorts.find(socket);
        if (it != g_completionPorts.end()) {
            port = it->second.handle;
            key = it->second.key;
        }
    }

    static HANDLE WINAPI Async_completionPort(HANDLE file, HANDLE port, ULONG_PTR key, DWORD threads) {
        CallScope call;
        HANDLE result = Real_CreateIoCompletionPort(file, port, key, threads);
        if (result && file != INVALID_HANDLE_VALUE) {
            Logger::ErrorScope preserveError;
            int type = 0, size = sizeof(type);
            if (!getsockopt(reinterpret_cast<SOCKET>(file), SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type),
                            &size)) {
                std::lock_guard<std::mutex> lock(g_asyncMutex);
                g_completionPorts.emplace(reinterpret_cast<SOCKET>(file), CompletionPort{result, key});
            }
        }
        return result;
    }

    static decltype(&WSAPoll) Real_WSAPoll = WSAPoll;
    static decltype(&getsockopt) Real_getsockopt = getsockopt;
    static decltype(&getpeername) Real_getpeername = getpeername;
    static decltype(&WSAEnumNetworkEvents) Real_WSAEnumNetworkEvents = WSAEnumNetworkEvents;
    static decltype(&WSASend) Real_WSASend = WSASend;
    static decltype(&WSARecv) Real_WSARecv = WSARecv;
    static decltype(&WSAEventSelect) Real_eventSelect;
    static decltype(&WSAAsyncSelect) Real_asyncSelect;

    static void NotifyConnection(AsyncConnection& connection) {
        connection.completedEvents = connection.events & (FD_CONNECT | (connection.error ? 0 : FD_WRITE));
        if (connection.window) {
            if (connection.completedEvents & FD_CONNECT)
                PostMessageW(connection.window, connection.message, connection.socket,
                             WSAMAKESELECTREPLY(FD_CONNECT, connection.error));
            if (connection.completedEvents & FD_WRITE)
                PostMessageW(connection.window, connection.message, connection.socket, WSAMAKESELECTREPLY(FD_WRITE, 0));
            connection.completedEvents = 0;
        } else if (connection.event && connection.completedEvents) {
            WSASetEvent(connection.event);
        }
    }

    void NotifyUdpWriteReady(SOCKET socket) {
        std::lock_guard<std::mutex> lock(g_asyncMutex);
        auto it = g_connections.find(socket);
        if (it == g_connections.end() || !(it->second->events & FD_WRITE))
            return;

        auto& registration = *it->second;
        if (registration.window) {
            PostMessageW(registration.window, registration.message, socket, WSAMAKESELECTREPLY(FD_WRITE, 0));
        } else if (registration.event) {
            registration.completedEvents |= FD_WRITE;
            WSASetEvent(registration.event);
        }
    }

    static void CALLBACK ConnectWorker(PTP_CALLBACK_INSTANCE instance, void* context) {
        CallbackMayRunLong(instance);

        // the callback owns the context; the connection is shared with socket hooks
        std::unique_ptr<std::shared_ptr<AsyncConnection>> owner(
            static_cast<std::shared_ptr<AsyncConnection>*>(context));

        auto connection = *owner;
        const uint64_t started = connection->deadline - g_cfg.connectTimeout;

        int error = 0;
        ProxyFailure failure;
        try {
            if (ConnectViaProxy(connection->transport, connection->destination, connection->deadline, failure))
                error = WSAGetLastError();
        } catch (...) {
            error = WSAENOBUFS;
            failure.stage = "worker";
        }

        std::lock_guard<std::mutex> lock(g_asyncMutex);

        if (connection->cancelled)
            return;

        connection->error = error;
        if (connection->restoreBlocking) {
            u_long blocking = 0;
            if (Hooks::Real_ioctlsocket(connection->socket, FIONBIO, &blocking) && !error) {
                connection->error = WSAGetLastError();
                failure.stage = "restore_socket_mode";
            }
        }
        // The duplicate is only needed while the worker can outlive the caller's handle.
        if (Hooks::Real_closesocket(connection->transport) == 0)
            connection->transport = INVALID_SOCKET;
        connection->pending = false;
        g_connectionChanged.notify_all();

        // the application's notifications must not expose the socks handshake
        if (!connection->error && connection->window)
            Real_asyncSelect(connection->socket, connection->window, connection->message,
                             connection->events & ~FD_CONNECT);
        else if (!connection->error && connection->event)
            Real_eventSelect(connection->socket, connection->event, connection->events & ~FD_CONNECT);

        NotifyConnection(*connection);
        WEAVE_LOG(connection->error ? Severity::Warn : Severity::Debug,
                   "event=tcp.connect.completed connection=%llu socket=%llu stage=%s wsa_error=%d "
                   "socks_rep=0x%02X elapsed_ms=%llu",
                   connection->id, (ULONG_PTR)connection->socket, connection->error ? failure.stage : "ready",
                   connection->error, failure.reply, GetTickCount64() - started);
    }

    int BeginTcpConnect(SOCKET socket, const sockaddr_in& destination, uint64_t deadline, uint64_t connectionId) {
        std::lock_guard<std::mutex> lock(g_asyncMutex);
        auto& connection = g_connections[socket];
        if (connection && connection->started) {
            int error = WSAEISCONN;
            if (connection->pending)
                error = WSAEALREADY;
            else if (connection->error)
                error = connection->error;
            WSASetLastError(error);
            return SOCKET_ERROR;
        }

        if (!connection)
            connection = std::make_shared<AsyncConnection>();
        connection->socket = socket;
        connection->destination = destination;
        connection->deadline = deadline;
        connection->id = connectionId;

        WSAPROTOCOL_INFOW protocol = {};
        if (WSADuplicateSocketW(socket, GetCurrentProcessId(), &protocol))
            return SOCKET_ERROR;

        connection->transport =
            WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &protocol, 0, WSA_FLAG_OVERLAPPED);

        if (connection->transport == INVALID_SOCKET)
            return SOCKET_ERROR;

        int result = 0;
        if (connection->window)
            result = Real_asyncSelect(socket, connection->window, 0, 0);
        else if (connection->event)
            result = Real_eventSelect(socket, nullptr, 0);
        if (result != 0) {
            Logger::ErrorScope preserveError;
            Hooks::Real_closesocket(connection->transport);
            connection->transport = INVALID_SOCKET;
            return SOCKET_ERROR;
        }

        auto context = std::make_unique<std::shared_ptr<AsyncConnection>>(connection);

        if (!SubmitWork(ConnectWorker, context.get(), nullptr)) {
            Hooks::Real_closesocket(connection->transport);
            connection->transport = INVALID_SOCKET;
            if (connection->window)
                Real_asyncSelect(socket, connection->window, connection->message, connection->events);
            else if (connection->event)
                Real_eventSelect(socket, connection->event, connection->events);
            WSASetLastError(WSAENOBUFS);
            return SOCKET_ERROR;
        }

        context.release();
        connection->started = true;
        WSASetLastError(WSAEWOULDBLOCK);

        return SOCKET_ERROR;
    }

    void ForgetAsyncSocket(SOCKET socket) {
        std::lock_guard<std::mutex> lock(g_asyncMutex);
        g_completionPorts.erase(socket);
        auto it = g_connections.find(socket);

        if (it == g_connections.end())
            return;
        it->second->cancelled = true;
        g_connectionChanged.notify_all();

        if (it->second->transport != INVALID_SOCKET && it->second->pending)
            shutdown(it->second->transport, SD_BOTH);
        g_connections.erase(it);
    }

    bool SetConnectingSocketMode(SOCKET socket, bool nonblocking, int& result) {
        std::lock_guard<std::mutex> lock(g_asyncMutex);

        auto it = g_connections.find(socket);
        if (it == g_connections.end() || !it->second->started || !it->second->pending)
            return false;
        auto& connection = *it->second;

        if (!nonblocking && connection.events) {
            result = SOCKET_ERROR;
            WSASetLastError(WSAEINVAL);
        } else {
            connection.restoreBlocking = !nonblocking;
            result = 0;
        }

        return true;
    }

    static int SocketError(SOCKET socket, bool wait = false) {
        std::unique_lock<std::mutex> lock(g_asyncMutex);

        auto it = g_connections.find(socket);
        if (it == g_connections.end() || !it->second->started)
            return 0;

        auto connection = it->second;
        if (wait && connection->restoreBlocking)
            g_connectionChanged.wait(lock, [&] { return !connection->pending || connection->cancelled; });

        if (connection->cancelled)
            return WSAENOTSOCK;

        return connection->pending ? WSAEWOULDBLOCK : connection->error;
    }

    static int WSAAPI Async_send(SOCKET s, const char* buffer, int length, int flags) {
        CallScope call;
        if (!call)
            return Hooks::Real_send(s, buffer, length, flags);

        sockaddr_in peer;

        if (GetUdpPeer(s, peer))
            return Mine_sendto(s, buffer, length, flags, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));

        int error = SocketError(s, true);
        if (!error)
            return Hooks::Real_send(s, buffer, length, flags);

        WSASetLastError(error);

        return SOCKET_ERROR;
    }

    static int WSAAPI Async_recv(SOCKET s, char* buffer, int length, int flags) {
        CallScope call;
        if (!call)
            return Hooks::Real_recv(s, buffer, length, flags);

        if (IsTrackedUdpSocket(s))
            return Mine_recvfrom(s, buffer, length, flags, nullptr, nullptr);

        int error = SocketError(s, true);
        if (!error)
            return Hooks::Real_recv(s, buffer, length, flags);

        WSASetLastError(error);

        return SOCKET_ERROR;
    }

    static int WSAAPI Async_WSASend(SOCKET s, LPWSABUF buffers, DWORD count, LPDWORD bytes, DWORD flags,
        LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE callback) {
        CallScope call;
        if (!call)
            return Real_WSASend(s, buffers, count, bytes, flags, overlapped, callback);

        sockaddr_in peer;
        if (GetUdpPeer(s, peer))
            return Mine_WSASendTo(s, buffers, count, bytes, flags, reinterpret_cast<const sockaddr*>(&peer),
                                  sizeof(peer), overlapped, callback);
        int error = SocketError(s, overlapped == nullptr);
        if (!error)
            return Real_WSASend(s, buffers, count, bytes, flags, overlapped, callback);

        WSASetLastError(error);

        return SOCKET_ERROR;
    }

    static int WSAAPI Async_WSARecv(SOCKET s, LPWSABUF buffers, DWORD count, LPDWORD bytes, LPDWORD flags,
        LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE callback) {
        CallScope call;
        if (!call)
            return Real_WSARecv(s, buffers, count, bytes, flags, overlapped, callback);

        if (IsTrackedUdpSocket(s))
            return Mine_WSARecvFrom(s, buffers, count, bytes, flags, nullptr, nullptr, overlapped, callback);

        int error = SocketError(s, overlapped == nullptr);
        if (!error)
            return Real_WSARecv(s, buffers, count, bytes, flags, overlapped, callback);

        WSASetLastError(error);

        return SOCKET_ERROR;
    }

    static int WSAAPI Async_getpeername(SOCKET s, sockaddr* address, int* length) {
        CallScope call;
        if (!call)
            return Real_getpeername(s, address, length);

        sockaddr_in peer;
        if (!GetUdpPeer(s, peer)) {
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(g_asyncMutex);
                auto it = g_connections.find(s);
                if (it != g_connections.end() && it->second->started) {
                    if (it->second->pending || it->second->error) {
                        WSASetLastError(WSAENOTCONN);
                        return SOCKET_ERROR;
                    }
                    peer = it->second->destination;
                    found = true;
                }
            }
            if (!found) {
                std::shared_lock<std::shared_mutex> lock(g_stateMutex);
                auto it = g_tcpConnections.find(s);
                if (it == g_tcpConnections.end() || !it->second.connected) {
                    lock.unlock();
                    return Real_getpeername(s, address, length);
                }
                peer = it->second.peer;
            }
        }

        if (!address || !length || *length < static_cast<int>(sizeof(peer))) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        memcpy(address, &peer, sizeof(peer));
        *length = sizeof(peer);

        return 0;
    }

    static int WSAAPI Async_getsockopt(SOCKET s, int level, int option, char* value, int* size) {
        CallScope call;
        if (!call)
            return Real_getsockopt(s, level, option, value, size);

        if (level == SOL_SOCKET && option == SO_ERROR && value && size && *size >= sizeof(int)) {
            std::lock_guard<std::mutex> lock(g_asyncMutex);
            auto it = g_connections.find(s);
            if (it != g_connections.end() && it->second->started && (it->second->pending || it->second->error)) {
                auto& connection = *it->second;
                const int error = connection.errorReported ? 0 : connection.error;
                memcpy(value, &error, sizeof(error));
                connection.errorReported = connection.error != 0;
                *size = sizeof(int);
                return 0;
            }
        }
        return Real_getsockopt(s, level, option, value, size);
    }

    static int WSAAPI Async_eventSelect(SOCKET s, WSAEVENT event, long events) {
        CallScope call;
        if (!call)
            return Real_eventSelect(s, event, events);
        std::lock_guard<std::mutex> lock(g_asyncMutex);

        auto it = g_connections.find(s);
        const bool suppress = it != g_connections.end() && it->second->started &&
                              (it->second->pending || it->second->error);
        int result = Real_eventSelect(s, suppress ? nullptr : event, suppress ? 0 : events);
        if (result != 0)
            return result;

        auto& connection = g_connections[s];
        if (!connection) {
            connection = std::make_shared<AsyncConnection>();
            connection->socket = s;
        }

        connection->event = event;
        connection->window = nullptr;
        connection->events = events;
        connection->completedEvents = 0;
        connection->restoreBlocking = false;
        if (connection->started && !connection->pending)
            NotifyConnection(*connection);

        return 0;
    }

    static int WSAAPI Async_asyncSelect(SOCKET s, HWND window, UINT message, long events) {
        CallScope call;
        if (!call)
            return Real_asyncSelect(s, window, message, events);
        std::lock_guard<std::mutex> lock(g_asyncMutex);

        auto it = g_connections.find(s);
        const bool suppress = it != g_connections.end() && it->second->started &&
                              (it->second->pending || it->second->error);
        int result = Real_asyncSelect(s, window, message, suppress ? 0 : events);
        if (result != 0)
            return result;

        auto& connection = g_connections[s];
        if (!connection) {
            connection = std::make_shared<AsyncConnection>();
            connection->socket = s;
        }

        connection->window = window;
        connection->message = message;
        connection->event = nullptr;
        connection->events = events;
        connection->completedEvents = 0;
        connection->restoreBlocking = false;
        if (connection->started && !connection->pending)
            NotifyConnection(*connection);

        return 0;
    }

    static int WSAAPI Async_enumEvents(SOCKET s, WSAEVENT event, LPWSANETWORKEVENTS events) {
        CallScope call;
        if (!call)
            return Real_WSAEnumNetworkEvents(s, event, events);

        const bool udpWritePending = IsUdpWritePending(s);
        std::lock_guard<std::mutex> lock(g_asyncMutex);

        int result = Real_WSAEnumNetworkEvents(s, event, events);
        auto it = g_connections.find(s);
        if (!result && events && it != g_connections.end()) {
            auto& connection = *it->second;
            if (connection.started && connection.pending) {
                *events = {};
            } else {
                if (udpWritePending)
                    events->lNetworkEvents &= ~FD_WRITE;
                events->lNetworkEvents |= connection.completedEvents;
                if (connection.completedEvents & FD_CONNECT)
                    events->iErrorCode[FD_CONNECT_BIT] = connection.error;
                if (connection.completedEvents & FD_WRITE)
                    events->iErrorCode[FD_WRITE_BIT] = 0;
                connection.completedEvents = 0;
            }
        }

        return result;
    }

    static int WSAAPI Async_select(int ignored, fd_set* read, fd_set* write, fd_set* except, const timeval* timeout) {
        CallScope call;
        if (!call)
            return Hooks::Real_select(ignored, read, write, except, timeout);

        // let Winsock handle invalid timeouts before converting them to unsigned milliseconds
        if (timeout && (timeout->tv_sec < 0 || timeout->tv_usec < 0))
            return Hooks::Real_select(ignored, read, write, except, timeout);

        fd_set* inputs[] = {read, write, except};
        fd_set local[3]{};
        fd_set* sets[] = {&local[0], &local[1], &local[2]};
        std::unique_ptr<SOCKET[]> storage[3];
        // Winsock's counted array has the capacity chosen by the caller.
        constexpr size_t header = offsetof(fd_set, fd_array);
        auto sockets = [](fd_set* set) {
            return reinterpret_cast<SOCKET*>(reinterpret_cast<char*>(set) + offsetof(fd_set, fd_array));
        };
        for (int i = 0; i < 3; ++i) {
            if (!inputs[i] || inputs[i]->fd_count <= FD_SETSIZE)
                continue;
            const size_t count = inputs[i]->fd_count;
            if (count <= (SIZE_MAX - header) / sizeof(SOCKET))
                storage[i].reset(new (std::nothrow) SOCKET[count + header / sizeof(SOCKET)]);
            if (!storage[i]) {
                WSASetLastError(WSAENOBUFS);
                return SOCKET_ERROR;
            }
            sets[i] = reinterpret_cast<fd_set*>(storage[i].get());
        }
        uint64_t deadline = UINT64_MAX;
        if (timeout) {
            const uint64_t milliseconds =
                timeout->tv_sec * 1000ULL + (static_cast<uint64_t>(timeout->tv_usec) + 999) / 1000;
            deadline = GetTickCount64() + milliseconds;
        }
        bool waitedForConnection = false;
        for (;;) {

            bool tracked = false;
            std::vector<SOCKET> failed;
            for (int index = 0; index < 3; ++index) {
                sets[index]->fd_count = 0;
                if (!inputs[index])
                    continue;
                for (u_int i = 0; i < inputs[index]->fd_count; ++i) {
                    SOCKET s = sockets(inputs[index])[i];
                    int error = SocketError(s);
                    if (!error && index == 1 && IsUdpWritePending(s))
                        error = WSAEWOULDBLOCK;
                    if (!error) {
                        sockets(sets[index])[sets[index]->fd_count++] = s;
                        continue;
                    }
                    tracked = true;
                    if (index == 2 && error != WSAEWOULDBLOCK)
                        failed.push_back(s);
                }
            }

            if (!tracked) {
                // preserve the original microsecond timeout when no proxy connection is pending
                if (!waitedForConnection)
                    return Hooks::Real_select(ignored, read, write, except, timeout);

                const uint64_t now = GetTickCount64();
                const uint64_t remaining = now < deadline ? deadline - now : 0;
                timeval rest = {};
                if (timeout) {
                    rest.tv_sec = static_cast<long>(remaining / 1000);
                    rest.tv_usec = static_cast<long>((remaining % 1000) * 1000);
                }
                return Hooks::Real_select(ignored, read, write, except, timeout ? &rest : nullptr);
            }

            waitedForConnection = true;
            timeval slice = {};
            int result = 0;

            if (sets[0]->fd_count || sets[1]->fd_count || sets[2]->fd_count) {
                result = Hooks::Real_select(ignored, sets[0], sets[1], sets[2], &slice);
                if (result == SOCKET_ERROR)
                    return result;
            }

            for (SOCKET s : failed)
                sockets(sets[2])[sets[2]->fd_count++] = s;

            result = sets[0]->fd_count + sets[1]->fd_count + sets[2]->fd_count;
            if (result || GetTickCount64() >= deadline) {
                for (int i = 0; i < 3; ++i)
                    if (inputs[i])
                        memcpy(inputs[i], sets[i], header + sizeof(SOCKET) * sets[i]->fd_count);
                return result;
            }

            const uint64_t now = GetTickCount64();
            if (now < deadline)
                Sleep(static_cast<DWORD>(std::min(10ULL, deadline - now)));
        }
    }

    static int WSAAPI Async_poll(LPWSAPOLLFD descriptors, ULONG count, INT timeout) {
        CallScope call;
        if (!call)
            return Real_WSAPoll(descriptors, count, timeout);

        if (!descriptors)
            return Real_WSAPoll(descriptors, count, timeout);

        const uint64_t deadline = timeout < 0 ? UINT64_MAX : GetTickCount64() + timeout;
        for (;;) {
            std::vector<WSAPOLLFD> ready(descriptors, descriptors + count);
            bool tracked = false;
            ULONG valid = 0;
            for (ULONG i = 0; i < count; ++i) {
                if (SocketError(ready[i].fd)) {
                    tracked = true;
                    ready[i].fd = INVALID_SOCKET;
                } else {
                    ++valid;
                    if ((ready[i].events & POLLOUT) && IsUdpWritePending(ready[i].fd)) {
                        ready[i].events &= ~POLLOUT;
                        tracked = true;
                    }
                }
            }
            if (!tracked)
                return Real_WSAPoll(descriptors, count, timeout < 0 ? -1 : RemainingTimeout(deadline));

            int result = valid ? Real_WSAPoll(ready.data(), count, 0) : 0;
            if (result == SOCKET_ERROR)
                return result;
            result = 0;

            for (ULONG i = 0; i < count; ++i) {
                int error = SocketError(descriptors[i].fd);
                if (error == WSAEWOULDBLOCK)
                    descriptors[i].revents = 0;
                else if (error)
                    descriptors[i].revents = POLLERR;
                else if (ready[i].fd == INVALID_SOCKET)
                    descriptors[i].revents = 0;
                else
                    descriptors[i].revents = ready[i].revents;
                if (descriptors[i].revents)
                    ++result;
            }

            if (result || GetTickCount64() >= deadline)
                return result;
            Sleep(1);
        }
    }

    bool InstallAsyncHooks() {
        if (MH_CreateHookApi(L"kernel32.dll", "CreateIoCompletionPort", (void*)Async_completionPort,
                             (void**)&Real_CreateIoCompletionPort) != MH_OK)
            return false;

        struct Hook {
            const char* name;
            void* replacement;
            void** original;
        };

        const Hook hooks[] = {{"select", (void*)Async_select, (void**)&Hooks::Real_select},
                              {"WSAPoll", (void*)Async_poll, (void**)&Real_WSAPoll},
                              {"getsockopt", (void*)Async_getsockopt, (void**)&Real_getsockopt},
                              {"getpeername", (void*)Async_getpeername, (void**)&Real_getpeername},
                              {"WSAEnumNetworkEvents", (void*)Async_enumEvents, (void**)&Real_WSAEnumNetworkEvents},
                              {"send", (void*)Async_send, (void**)&Hooks::Real_send},
                              {"recv", (void*)Async_recv, (void**)&Hooks::Real_recv},
                              {"WSASend", (void*)Async_WSASend, (void**)&Real_WSASend},
                              {"WSARecv", (void*)Async_WSARecv, (void**)&Real_WSARecv}};
        for (const auto& hook : hooks) {
            MH_STATUS result = MH_CreateHookApi(L"ws2_32.dll", hook.name, hook.replacement, hook.original);
            if (result != MH_OK) {
                LOG_ERROR("event=hooks.create.failed api=%s status=%d", hook.name, result);
                return false;
            }
        }

        Real_eventSelect = Hooks::Real_WSAEventSelect;
        Real_asyncSelect = Hooks::Real_WSAAsyncSelect;

        Hooks::Real_WSAEventSelect = Async_eventSelect;
        Hooks::Real_WSAAsyncSelect = Async_asyncSelect;

        return true;
    }

    bool HasAsyncConnections() {
        std::lock_guard<std::mutex> lock(g_asyncMutex);
        for (const auto& entry : g_connections)
            if (entry.second->started)
                return true;
        return false;
    }

}
