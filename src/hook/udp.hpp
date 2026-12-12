#pragma once

#include <mswsock.h>

#include "src/hook/hooks.hpp"

namespace weave {

    bool IsUdpWritePending(SOCKET socket);

    struct UdpFlow {
        SOCKET socket;
        uint64_t flowId;

        bool operator<(const UdpFlow& other) const {
            if (socket != other.socket)
                return socket < other.socket;
            return flowId < other.flowId;
        }
    };

    int ConnectUdpSocket(SOCKET socket, const sockaddr* address, int length, decltype(&connect) directConnect);
    bool GetUdpPeer(SOCKET socket, sockaddr_in& peer);
    bool IsTrackedUdpSocket(SOCKET socket);
    bool GetProxiedUdpDestination(SOCKET s, const sockaddr* address, int length, sockaddr_in& destination);
    int SendProxiedUdp(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD bytesSentOut,
                       DWORD dwFlags, const sockaddr_in& destination, LPWSAOVERLAPPED lpOverlapped,
                       LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    int ReceiveTrackedUdp(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD bytesReceivedOut,
                          LPDWORD lpFlags, sockaddr* lpFrom, LPINT lpFromlen, LPWSAOVERLAPPED lpOverlapped,
                          LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine,
                          LPWSAMSG message = nullptr, LPFN_WSARECVMSG receive = nullptr);
    BOOL WINAPI Mine_CancelIoEx(HANDLE file, LPOVERLAPPED overlapped);

}
