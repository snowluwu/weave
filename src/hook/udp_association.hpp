#pragma once

#include "src/hook/hooks.hpp"

namespace weave {
    enum class UdpSendMode {
        Blocking,
        Nonblocking
    };

    struct UdpRelay {
        sockaddr_in address = {};
        uint64_t flowId = 0;
        uint64_t generation = 0;
    };

    void MaintainUdpAssociations();
    bool BindUdpSocket(SOCKET socket);
    bool TrackUdpSocket(SOCKET socket, bool duplicatesOnly = false);
    bool IsDirectUdpDestination(const sockaddr_in& destination);
    bool GetUdpRelayForSend(SOCKET socket, UdpRelay& relay, const sockaddr_in& destination, const char* api,
                            UdpSendMode mode, uint64_t expectedFlow = 0, uint64_t deadline = 0);
    void MarkUdpAssociationPending(SOCKET socket, const UdpRelay& relay, const char* reason, int error);
    // Pass a snapshot or hold the state lock.
    void LogUdpSummary(SOCKET socket, UdpAssociation& association, const char* event);
}
