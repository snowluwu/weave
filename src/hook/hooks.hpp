#pragma once

#include "pch.h"

namespace weave {

    struct UdpAssociation {
        enum class Status {
            Idle,
            Associating,
            PendingAssociate,
            Associated
        };

        Status status = Status::Idle;
        SOCKET ctrlSocket = INVALID_SOCKET;
        sockaddr_in relayAddr = {};
        sockaddr_in peer = {};
        bool connected = false;

        // The flow ID distinguishes socket lifetimes when Winsock reuses a handle.
        uint64_t flowId = 0;
        // Duplicated handles share a socket but have independent I/O lifetimes.
        uint64_t socketId = 0;
        uint64_t createdAt = 0, attemptStartedAt = 0, lastSummaryAt = 0;
        uint64_t attempts = 0, generation = 0;
        uint64_t retryAt = 0;
        uint64_t txPackets = 0, rxPackets = 0, txBytes = 0, rxBytes = 0;
        uint64_t reportedTx = 0, reportedRx = 0;
        uint64_t lastTxAt = 0, lastRxAt = 0;
        uint64_t firstTxGeneration = 0, firstRxGeneration = 0;
        uint64_t ioErrors = 0, wouldBlock = 0, blockedSends = 0, pendingIo = 0;
        bool loggedInvalidHeader = false;
        uint64_t lastIoErrorLogAt = 0;
        uint64_t maxSendQueueWaitMs = 0;

        int lastIoError = 0, lastAssociationError = 0;
        const char* associationStage = "none";
        uint8_t socksReply = 0;
        sockaddr_in destination = {};

        bool suppressUdpConnReset = false;
        bool associationQueued = false;
        bool writePending = false;
    };

    extern std::shared_mutex g_stateMutex;
    extern std::condition_variable_any g_udpAssociationChanged;
    extern std::map<SOCKET, UdpAssociation> g_udpMap;
    extern std::set<SOCKET> g_nonBlockingSockets;

    struct TcpConnection {
        uint64_t id = 0;
        uint64_t startedAt = 0;
        sockaddr_in peer = {};
        bool connected = false;
    };

    extern std::map<SOCKET, TcpConnection> g_tcpConnections;

    namespace Hooks {

        // use the exact Windows function type, including its calling convention
        extern decltype(&send) Real_send;
        extern decltype(&recv) Real_recv;

        extern decltype(&connect) Real_connect;
        extern decltype(&WSAConnect) Real_WSAConnect;
        extern decltype(&select) Real_select;
        extern decltype(&bind) Real_bind;
        extern decltype(&closesocket) Real_closesocket;
        extern decltype(&sendto) Real_sendto;
        extern decltype(&recvfrom) Real_recvfrom;
        extern decltype(&WSASendTo) Real_WSASendTo;
        extern decltype(&WSARecvFrom) Real_WSARecvFrom;
        extern decltype(&WSASendMsg) Real_WSASendMsg;
        extern decltype(&WSAIoctl) Real_WSAIoctl;
        extern decltype(&WSAGetOverlappedResult) Real_WSAGetOverlappedResult;
        extern decltype(&WSAEventSelect) Real_WSAEventSelect;
        extern decltype(&WSAAsyncSelect) Real_WSAAsyncSelect;
        extern decltype(&ioctlsocket) Real_ioctlsocket;
        extern decltype(&GetQueuedCompletionStatus) Real_GetQueuedCompletionStatus;
        extern decltype(&GetQueuedCompletionStatusEx) Real_GetQueuedCompletionStatusEx;
        extern decltype(&GetOverlappedResult) Real_GetOverlappedResult;
        extern decltype(&GetOverlappedResultEx) Real_GetOverlappedResultEx;

        bool Install();
        void Remove();

    }

    extern "C" {
    int WSAAPI Mine_connect(SOCKET s, const sockaddr* name, int namelen);
    int WSAAPI Mine_WSAConnect(SOCKET s, const sockaddr* name, int namelen, LPWSABUF callerData,
                               LPWSABUF calleeData, LPQOS socketQos, LPQOS groupQos);
    int WSAAPI Mine_bind(SOCKET s, const sockaddr* addr, int namelen);
    int WSAAPI Mine_closesocket(SOCKET s);
    int WSAAPI Mine_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int tolen);
    int WSAAPI Mine_recvfrom(SOCKET s, char* buf, int len, int flags, sockaddr* from, int* fromlen);
    int WSAAPI Mine_WSASendTo(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD bytesSentOut,
                              DWORD dwFlags, const sockaddr* lpTo, int iTolen, LPWSAOVERLAPPED lpOverlapped,
                              LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    int WSAAPI Mine_WSARecvFrom(SOCKET s, LPWSABUF lpBuffers, DWORD dwBufferCount, LPDWORD bytesReceivedOut,
                                LPDWORD lpFlags, sockaddr* lpFrom, LPINT lpFromlen, LPWSAOVERLAPPED lpOverlapped,
                                LPWSAOVERLAPPED_COMPLETION_ROUTINE completionRoutine);
    BOOL WSAAPI Mine_WSAGetOverlappedResult(SOCKET s, LPWSAOVERLAPPED lpOverlapped, LPDWORD lpcbTransfer, BOOL fWait,
                                            LPDWORD lpdwFlags);
    int WSAAPI Mine_WSAEventSelect(SOCKET s, WSAEVENT hEventObject, long lNetworkEvents);
    int WSAAPI Mine_WSAAsyncSelect(SOCKET s, HWND hWnd, unsigned int wMsg, long lEvent);
    int WSAAPI Mine_ioctlsocket(SOCKET s, long cmd, u_long* argp);
    BOOL WINAPI Mine_GetQueuedCompletionStatus(HANDLE CompletionPort, LPDWORD bytesTransferred,
                                               PULONG_PTR lpCompletionKey, LPOVERLAPPED* lpOverlapped,
                                               DWORD dwMilliseconds);
    BOOL WINAPI Mine_GetQueuedCompletionStatusEx(HANDLE CompletionPort, LPOVERLAPPED_ENTRY entries,
                                                 ULONG ulCount, PULONG entriesRemoved, DWORD dwMilliseconds,
                                                 BOOL fAlertable);
    BOOL WINAPI Mine_GetOverlappedResult(HANDLE hFile, LPOVERLAPPED lpOverlapped, LPDWORD bytesTransferred,
                                         BOOL bWait);
    BOOL WINAPI Mine_GetOverlappedResultEx(HANDLE hFile, LPOVERLAPPED lpOverlapped, LPDWORD bytesTransferred,
                                           DWORD dwMilliseconds, BOOL bAlertable);
    }

}
