#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "net_protocol.h"

#include <cstdint>
#include <string>
#include <vector>

namespace net {

#ifdef _WIN32
    using SocketHandle = SOCKET;
    constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
    using SocketHandle = int;
    constexpr SocketHandle kInvalidSocket = -1;
#endif

    inline bool InitSockets() {
#ifdef _WIN32
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
        return true;
#endif
    }

    inline void ShutdownSockets() {
#ifdef _WIN32
        WSACleanup();
#endif
    }

    inline void CloseSocket(SocketHandle s) {
        if (s == kInvalidSocket) return;
#ifdef _WIN32
        closesocket(s);
#else
        close(s);
#endif
    }

    inline SocketHandle CreateUdpSocket() {
        return socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    }

    inline bool BindSocket(SocketHandle s, uint16_t port, bool loopback_only = false) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
        addr.sin_port = htons(port);
        return bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    }

    inline bool SetReuseAddr(SocketHandle s) {
        int val = 1;
#ifdef _WIN32
        return setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
            reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
#else
        return setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val)) == 0;
#endif
    }

    inline bool EnableBroadcast(SocketHandle s) {
        int val = 1;
#ifdef _WIN32
        return setsockopt(s, SOL_SOCKET, SO_BROADCAST,
            reinterpret_cast<const char*>(&val), sizeof(val)) == 0;
#else
        return setsockopt(s, SOL_SOCKET, SO_BROADCAST, &val, sizeof(val)) == 0;
#endif
    }

    inline bool SetReceiveTimeout(SocketHandle s, int milliseconds) {
#ifdef _WIN32
        DWORD timeout = (DWORD)milliseconds;
        return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
            reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0;
#else
        timeval tv{};
        tv.tv_sec = milliseconds / 1000;
        tv.tv_usec = (milliseconds % 1000) * 1000;
        return setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
    }

    inline std::string AddressToString(const sockaddr_in& addr) {
        char buf[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
        return std::string(buf) + ":" + std::to_string(ntohs(addr.sin_port));
    }

    inline sockaddr_in LoopbackAddress(uint16_t port) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);
        return addr;
    }

    inline sockaddr_in BroadcastAddress(uint16_t port) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_BROADCAST;
        addr.sin_port = htons(port);
        return addr;
    }

    inline std::vector<sockaddr_in> BroadcastAddresses(SocketHandle s, uint16_t port) {
        std::vector<sockaddr_in> addrs;
#ifdef _WIN32
        INTERFACE_INFO ifaces[64]{};
        DWORD bytes = 0;
        if (s != kInvalidSocket &&
            WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0,
                ifaces, sizeof(ifaces), &bytes, nullptr, nullptr) == 0) {
            DWORD count = bytes / sizeof(INTERFACE_INFO);
            for (DWORD i = 0; i < count; ++i) {
                const u_long flags = ifaces[i].iiFlags;
                if (!(flags & IFF_UP) || (flags & IFF_LOOPBACK) || !(flags & IFF_BROADCAST)) continue;
                if (ifaces[i].iiAddress.AddressIn.sin_family != AF_INET) continue;
                uint32_t ip = ifaces[i].iiAddress.AddressIn.sin_addr.s_addr;
                uint32_t mask = ifaces[i].iiNetmask.AddressIn.sin_addr.s_addr;
                uint32_t bcast = ip | ~mask;
                bool dup = false;
                for (const auto& existing : addrs) {
                    if (existing.sin_addr.s_addr == bcast) { dup = true; break; }
                }
                if (!dup) {
                    sockaddr_in a{};
                    a.sin_family = AF_INET;
                    a.sin_addr.s_addr = bcast;
                    a.sin_port = htons(port);
                    addrs.push_back(a);
                }
            }
        }
#else
        (void)s;
#endif
        bool has_global = false;
        for (const auto& existing : addrs) {
            if (existing.sin_addr.s_addr == INADDR_BROADCAST) { has_global = true; break; }
        }
        if (!has_global) {
            addrs.push_back(BroadcastAddress(port));
        }
        return addrs;
    }

    inline std::string LocalDeviceName(const char* fallback = "AudioRouter") {
#ifdef _WIN32
        // The ANSI variant returns code-page bytes, which are not valid UTF-8.
        wchar_t wide[MAX_COMPUTERNAME_LENGTH + 1] = {};
        DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(wide, &size) && size > 0) {
            char buf[(MAX_COMPUTERNAME_LENGTH + 1) * 3 + 1] = {};
            int len = WideCharToMultiByte(CP_UTF8, 0, wide, (int)size, buf, sizeof(buf) - 1,
                nullptr, nullptr);
            if (len > 0) return std::string(buf, (size_t)len);
        }
#else
        char buf[64] = {};
        if (gethostname(buf, sizeof(buf) - 1) == 0) return detail::SanitizeUtf8(buf);
#endif
        return fallback;
    }

}
