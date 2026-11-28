#include "pch.h"
#include "src/core/config.hpp"
#include "src/core/utils.hpp"

namespace weave {
    Config g_cfg;
    sockaddr_in g_proxyAddr;
    static std::atomic<ULONG> g_resolvedProxy{INADDR_NONE};
    static thread_local bool g_resolvingProxy = false;

    bool IsResolvingProxy() {
        return g_resolvingProxy;
    }

    bool ResolveIpv4(const char* name, in_addr& address, uint64_t deadline) {
        const int remaining = RemainingTimeout(deadline);
        if (remaining == 0) {
            WSASetLastError(WSAETIMEDOUT);
            return false;
        }

        wchar_t hostname[256];
        if (!MultiByteToWideChar(CP_ACP, 0, name, -1, hostname, _countof(hostname))) {
            WSASetLastError(WSAEINVAL);
            return false;
        }

        const bool wasResolving = g_resolvingProxy;
        g_resolvingProxy = true;

        struct ResolveScope {
            bool previous;
            ~ResolveScope() {
                g_resolvingProxy = previous;
            }
        } scope{wasResolving};

        ADDRINFOEXW hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        timeval timeout{remaining / 1000, (remaining % 1000) * 1000};
        OVERLAPPED lookup{};
        lookup.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!lookup.hEvent) {
            WSASetLastError(WSAENOBUFS);
            return false;
        }

        HANDLE request = nullptr;
        PADDRINFOEXW result = nullptr;
        int error = GetAddrInfoExW(hostname, nullptr, NS_DNS, nullptr, &hints, &result,
                                   &timeout, &lookup, nullptr, &request);
        if (error == WSA_IO_PENDING) {
            const auto wait = WaitForSingleObject(lookup.hEvent, RemainingTimeout(deadline));
            if (wait == WAIT_OBJECT_0) {
                error = GetAddrInfoExOverlappedResult(&lookup);
            } else {
                GetAddrInfoExCancel(&request);
                WaitForSingleObject(lookup.hEvent, INFINITE);
                error = wait == WAIT_TIMEOUT ? WSAETIMEDOUT : WSAEINVAL;
            }
        }
        CloseHandle(lookup.hEvent);
        if (!error && result)
            address = reinterpret_cast<const sockaddr_in*>(result->ai_addr)->sin_addr;
        else if (!error)
            error = WSAHOST_NOT_FOUND;
        if (result)
            FreeAddrInfoExW(result);
        if (error) {
            WSASetLastError(error);
            return false;
        }
        return true;
    }

    bool GetProxyAddress(sockaddr_in& address, uint64_t deadline) {
        address = g_proxyAddr;
        if (address.sin_addr.s_addr != INADDR_NONE)
            return true;

        auto cached = g_resolvedProxy.load();
        if (cached == INADDR_NONE) {
            if (!ResolveIpv4(g_cfg.host.c_str(), address.sin_addr, deadline))
                return false;
            if (g_resolvedProxy.compare_exchange_strong(cached, address.sin_addr.s_addr))
                return true;
        }
        address.sin_addr.s_addr = cached;
        return true;
    }

    bool IsProxyAddress(const sockaddr_in& address) {
        const auto known = g_proxyAddr.sin_addr.s_addr != INADDR_NONE
            ? g_proxyAddr.sin_addr.s_addr : g_resolvedProxy.load();
        return known != INADDR_NONE && known == address.sin_addr.s_addr &&
               g_proxyAddr.sin_port == address.sin_port;
    }

    void ResetProxyAddress() {
        g_proxyAddr = {};
        g_proxyAddr.sin_family = AF_INET;
        g_proxyAddr.sin_port = htons(g_cfg.port);
        if (inet_pton(AF_INET, g_cfg.host.c_str(), &g_proxyAddr.sin_addr) != 1)
            g_proxyAddr.sin_addr.s_addr = INADDR_NONE;
        g_resolvedProxy.store(INADDR_NONE);
    }
}
