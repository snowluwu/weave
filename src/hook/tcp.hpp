#pragma once

#include "src/hook/hooks.hpp"

namespace weave {

    struct ProxyFailure {
        const char* stage = "proxy_address";
        uint8_t reply = 0;
    };

    int ConnectToProxy(SOCKET s, uint64_t deadline, const char*& stage);
    int ConnectViaProxy(SOCKET s, const sockaddr_in& target, uint64_t deadline, ProxyFailure& failure);

}
