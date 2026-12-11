#pragma once

#include "pch.h"

namespace weave {

    extern "C" {
    int WSAAPI Mine_WSAIoctl(SOCKET s, DWORD ioControlCode, LPVOID inBuffer, DWORD inSize, LPVOID outBuffer,
                             DWORD outSize, LPDWORD bytesReturned, LPWSAOVERLAPPED overlapped,
                             LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    int WSAAPI Mine_WSASendMsg(SOCKET s, LPWSAMSG message, DWORD flags, LPDWORD bytesSent,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    int WSAAPI Mine_WSARecvMsg(SOCKET s, LPWSAMSG message, LPDWORD bytesReceived,
                               LPWSAOVERLAPPED overlapped, LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    }

}
