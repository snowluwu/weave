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

    namespace {
        std::atomic<bool> g_controlSendReported{false};
    }

    int WSAAPI Mine_WSASendMsg(SOCKET s, LPWSAMSG message, DWORD flags, LPDWORD bytesSent,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        if (!message) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        CallScope call;
        sockaddr_in destination{};
        if (!call || IsResolvingProxy() || !message->lpBuffers || !message->dwBufferCount ||
            !GetProxiedUdpDestination(s, message->name, message->namelen, destination))
            return Hooks::Real_WSASendMsg(s, message, flags, bytesSent, overlapped, completionRoutine);

        // A control buffer carries per-packet options that WSASendTo cannot express. Sending
        // anyway would put the packet on the wire without the proxy, so the call is refused.
        if (message->Control.buf && message->Control.len != 0) {
            if (!g_controlSendReported.exchange(true))
                LOG_WARN("event=message.send.control_unsupported socket=%llu api=WSASendMsg", (ULONG_PTR)s);
            WSASetLastError(WSAEOPNOTSUPP);
            return SOCKET_ERROR;
        }

        return SendProxiedUdp(s, message->lpBuffers, message->dwBufferCount, bytesSent, flags, destination,
                              overlapped, completionRoutine);
    }

    int WSAAPI Mine_WSARecvMsg(SOCKET s, LPWSAMSG message, LPDWORD bytesReceived,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        if (!message) {
            WSASetLastError(WSAEFAULT);
            return SOCKET_ERROR;
        }

        CallScope call;
        const bool tracked = call && !IsResolvingProxy() && IsTrackedUdpSocket(s);
        LPFN_WSARECVMSG receive = nullptr;
        if (!tracked || message->Control.len) {
            // Resolve the extension against the provider that owns this socket.
            GUID identifier = WSAID_WSARECVMSG;
            DWORD returned = 0;
            if (Hooks::Real_WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &identifier, sizeof(identifier),
                                     &receive, sizeof(receive), &returned, nullptr, nullptr) == SOCKET_ERROR)
                return SOCKET_ERROR;
            if (!receive || returned != sizeof(receive)) {
                WSASetLastError(WSAEOPNOTSUPP);
                return SOCKET_ERROR;
            }
        }
        if (!tracked)
            return receive(s, message, bytesReceived, overlapped, completionRoutine);

        return ReceiveTrackedUdp(s, message->lpBuffers, message->dwBufferCount, bytesReceived, &message->dwFlags,
                                 message->name, message->name ? &message->namelen : nullptr, overlapped,
                                 completionRoutine, message, receive);
    }

    int WSAAPI Mine_WSAIoctl(SOCKET s, DWORD ioControlCode, LPVOID inBuffer, DWORD inSize, LPVOID outBuffer,
                             DWORD outSize, LPDWORD bytesReturned, LPWSAOVERLAPPED overlapped,
                             LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
        CallScope call;
        if (!call || IsResolvingProxy() || ioControlCode != SIO_GET_EXTENSION_FUNCTION_POINTER || overlapped ||
            !inBuffer || inSize < sizeof(GUID) || !outBuffer || outSize < sizeof(void*))
            return Hooks::Real_WSAIoctl(s, ioControlCode, inBuffer, inSize, outBuffer, outSize, bytesReturned,
                                        overlapped, completionRoutine);

        // Preserve the request even if the caller uses the same input and output buffer.
        GUID requested{};
        memcpy(&requested, inBuffer, sizeof(requested));
        const int result = Hooks::Real_WSAIoctl(s, ioControlCode, inBuffer, inSize, outBuffer, outSize,
                                                bytesReturned, overlapped, completionRoutine);
        if (result != 0 || !bytesReturned || *bytesReturned != sizeof(void*) || !IsUdpSocket(s))
            return result;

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
            return result;

        memcpy(outBuffer, &replacement, sizeof(replacement));
        LOG_TRACE("event=message.extension socket=%llu api=%s", (ULONG_PTR)s, api);
        return 0;
    }

}
