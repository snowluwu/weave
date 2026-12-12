#include "pch.h"
#include "src/hook/message.hpp"
#include "src/hook/hooks.hpp"
#include "src/hook/udp.hpp"
#include "src/core/config.hpp"
#include "src/core/logger.hpp"
#include "src/core/runtime.hpp"
#include "src/core/utils.hpp"

#include <mswsock.h>

namespace weave {

    // ws2_32 exports WSASendMsg but not WSARecvMsg, which only the provider hands out
    using SendMessageFn = decltype(&WSASendMsg);
    using ReceiveMessageFn = INT(WSAAPI*)(SOCKET, LPWSAMSG, LPDWORD, LPWSAOVERLAPPED,
                                          LPWSAOVERLAPPED_COMPLETION_ROUTINE);

    namespace {

        std::mutex g_receiveMutex;
        ReceiveMessageFn g_realReceive = nullptr;
        bool g_receiveResolved = false;
        std::atomic<bool> g_controlSendReported{ false };
        std::atomic<bool> g_controlReceiveReported{ false };

        // The provider returns these entry points only through an ioctl, so the lookup needs
        // a live socket. It cannot run at hook time: Weave starts before the client calls
        // WSAStartup, and socket() fails until it has.
        ReceiveMessageFn RealReceiveMessage() {
            std::lock_guard<std::mutex> lock(g_receiveMutex);
            if (g_receiveResolved)
                return g_realReceive;

            const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (probe == INVALID_SOCKET)
                return nullptr;

            void* pointer = nullptr;
            DWORD returned = 0;
            GUID identifier = WSAID_WSARECVMSG;
            // bypass the detour: Mine_WSAIoctl would answer with the wrapper itself
            if (Hooks::Real_WSAIoctl(probe, SIO_GET_EXTENSION_FUNCTION_POINTER, &identifier, sizeof(identifier),
                                     &pointer, sizeof(pointer), &returned, nullptr, nullptr) == 0)
                g_realReceive = reinterpret_cast<ReceiveMessageFn>(pointer);
            closesocket(probe);

            g_receiveResolved = true;
            LOG_DEBUG("event=message.provider receive=%p", reinterpret_cast<void*>(g_realReceive));
            return g_realReceive;
        }

    }

    int WSAAPI Mine_WSASendMsg(SOCKET s, LPWSAMSG message, DWORD flags, LPDWORD bytesSent,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        if (!message) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        CallScope call;
        if (!call || IsResolvingProxy() || !IsUdpSocket(s))
            return Hooks::Real_WSASendMsg(s, message, flags, bytesSent, overlapped, completionRoutine);

        // A control buffer carries per-packet options that WSASendTo cannot express. Sending
        // anyway would put the packet on the wire without the proxy, so the call is refused.
        if (message->Control.buf && message->Control.len != 0) {
            if (!g_controlSendReported.exchange(true))
                LOG_WARN("event=message.send.control_unsupported socket=%llu api=WSASendMsg", (ULONG_PTR)s);
            WSASetLastError(WSAEOPNOTSUPP);
            return SOCKET_ERROR;
        }

        return Mine_WSASendTo(s, message->lpBuffers, message->dwBufferCount, bytesSent, flags, message->name,
                              message->namelen, overlapped, completionRoutine);
    }

    int WSAAPI Mine_WSARecvMsg(SOCKET s, LPWSAMSG message, LPDWORD bytesReceived,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        if (!message) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        CallScope call;
        if (!call || IsResolvingProxy()) {
            const auto real = RealReceiveMessage();
            if (!real) {
                WSASetLastError(WSAEOPNOTSUPP);
                return SOCKET_ERROR;
            }
            return real(s, message, bytesReceived, overlapped, completionRoutine);
        }

        if (!IsUdpSocket(s)) {
            const auto real = RealReceiveMessage();
            if (!real) {
                WSASetLastError(WSAEOPNOTSUPP);
                return SOCKET_ERROR;
            }
            return real(s, message, bytesReceived, overlapped, completionRoutine);
        }

        // the socks5 header is removed by the WSARecvFrom path, and ancillary data has no
        // equivalent there, so a requested control buffer is reported as empty
        if (message->Control.buf && message->Control.len != 0 && !g_controlReceiveReported.exchange(true))
            LOG_DEBUG("event=message.receive.control_dropped socket=%llu api=WSARecvMsg", (ULONG_PTR)s);
        message->Control.len = 0;

        // every pointer stays inside the caller owned WSAMSG, so an overlapped completion
        // can still write into it after this frame is gone
        return Mine_WSARecvFrom(s, message->lpBuffers, message->dwBufferCount, bytesReceived, &message->dwFlags,
                                message->name, message->name ? &message->namelen : nullptr, overlapped,
                                completionRoutine);
    }

    int WSAAPI Mine_WSAIoctl(SOCKET s, DWORD ioControlCode, LPVOID inBuffer, DWORD inSize, LPVOID outBuffer,
                             DWORD outSize, LPDWORD bytesReturned, LPWSAOVERLAPPED overlapped,
                             LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        CallScope call;
        if (!call || IsResolvingProxy() || ioControlCode != SIO_GET_EXTENSION_FUNCTION_POINTER || overlapped ||
            !inBuffer || inSize < sizeof(GUID) || !outBuffer || outSize < sizeof(void*))
            return Hooks::Real_WSAIoctl(s, ioControlCode, inBuffer, inSize, outBuffer, outSize, bytesReturned,
                                        overlapped, completionRoutine);

        // the caller holds a live socket here, so the provider is initialized and its type is
        // known; a stream socket keeps the original pointer because no translation applies
        if (!IsUdpSocket(s))
            return Hooks::Real_WSAIoctl(s, ioControlCode, inBuffer, inSize, outBuffer, outSize, bytesReturned,
                                        overlapped, completionRoutine);

        const GUID requested = *static_cast<const GUID*>(inBuffer);
        void* replacement = nullptr;
        const char* api = nullptr;

        if (IsEqualGUID(requested, WSAID_WSASENDMSG)) {
            replacement = reinterpret_cast<void*>(&Mine_WSASendMsg);
            api = "WSASendMsg";
        } else if (IsEqualGUID(requested, WSAID_WSARECVMSG)) {
            replacement = reinterpret_cast<void*>(&Mine_WSARecvMsg);
            api = "WSARecvMsg";
        }

        if (!replacement)
            return Hooks::Real_WSAIoctl(s, ioControlCode, inBuffer, inSize, outBuffer, outSize, bytesReturned,
                                        overlapped, completionRoutine);

        *static_cast<void**>(outBuffer) = replacement;
        if (bytesReturned)
            *bytesReturned = sizeof(void*);

        LOG_TRACE("event=message.extension socket=%llu api=%s", (ULONG_PTR)s, api);
        return 0;
    }

}
