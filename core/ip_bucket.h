#pragma once
#include <algorithm>
#include <string>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace core {
inline std::string ip_bucket_from_text(const std::string& ip, int bits = 64) {
    if (ip.empty() || ip.find('\0') != std::string::npos) return {};
    std::string clean = ip;
    if (clean.find(':') != std::string::npos) {
        const auto pct = clean.find('%');
        if (pct != std::string::npos) clean.erase(pct);
    }
    if (clean.empty() || clean.size() >= INET6_ADDRSTRLEN) return {};
    unsigned char bytes[16]{};
    char out[INET6_ADDRSTRLEN]{};
    if (inet_pton(AF_INET, clean.c_str(), bytes) == 1)
        return inet_ntop(AF_INET, bytes, out, sizeof(out)) ? out : "";
    if (inet_pton(AF_INET6, clean.c_str(), bytes) != 1 || bits < 0 || bits > 128) return {};
    constexpr unsigned char mapped[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
    if (std::equal(bytes, bytes + 12, mapped))
        return inet_ntop(AF_INET, bytes + 12, out, sizeof(out)) ? out : "";
    for (int i = bits; i < 128; ++i) bytes[i/8] &= ~(128u >> (i%8));
    return inet_ntop(AF_INET6, bytes, out, sizeof(out)) ? out : "";
}
inline bool is_loopback(const std::string& ip) {
    const auto address = ip_bucket_from_text(ip, 128);
    return address == "::1" || address.rfind("127.", 0) == 0;
}
inline std::string forwarded_address(const std::string& value) {
    const auto start = value.find_last_of(',') + 1;
    const auto first = value.find_first_not_of(" \t", start);
    if (first == std::string::npos) return {};
    return ip_bucket_from_text(value.substr(first, value.find_last_not_of(" \t") - first + 1), 128);
}
}
