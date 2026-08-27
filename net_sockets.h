#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <string>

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

    inline bool BindSocket(SocketHandle s, uint16_t port) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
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

    inline sockaddr_in BroadcastAddress(uint16_t port) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_BROADCAST;
        addr.sin_port = htons(port);
        return addr;
    }

    inline std::string LocalDeviceName(const char* fallback = "AudioRouter") {
#ifdef _WIN32
        char buf[64] = {};
        DWORD size = sizeof(buf);
        if (GetComputerNameA(buf, &size)) return std::string(buf);
#else
        char buf[64] = {};
        if (gethostname(buf, sizeof(buf)) == 0) return std::string(buf);
#endif
        return fallback;
    }

}
