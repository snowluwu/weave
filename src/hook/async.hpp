#pragma once

#include "src/hook/hooks.hpp"

namespace weave {

    int BeginTcpConnect(SOCKET socket, const sockaddr_in& destination, uint64_t deadline, uint64_t connectionId);
    void ForgetAsyncSocket(SOCKET socket);
    bool InstallAsyncHooks();
    void GetSocketCompletionPort(SOCKET socket, HANDLE& port, ULONG_PTR& key);
    bool SetConnectingSocketMode(SOCKET socket, bool nonblocking, int& result);
    void NotifyUdpWriteReady(SOCKET socket);

}
