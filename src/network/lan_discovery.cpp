#include "airscreen_network.h"
#include "airscreen_protocol.h"
#include "airscreen_utils.h"

#include <algorithm>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

namespace airscreen::net {

struct LocalInterfaceEndpoint {
    std::string ip;
    std::string broadcast_ip;
    AirScreenNetMedium medium = AS_NET_WIFI_5G;
    int metric_score = 60;
};

// Enumerates all active IPv4 network adapters and ranks them:
// USB4/Thunderbolt P2P (100) > Gigabit/USB-C Wired Ethernet (95) > 5GHz Wi-Fi (60) > 2.4GHz Wi-Fi (30)
std::vector<LocalInterfaceEndpoint> EnumerateScoredInterfaces() {
    std::vector<LocalInterfaceEndpoint> endpoints;
    ULONG bufLen = 32768;
    std::vector<BYTE> buffer(bufLen);
    auto* pAddresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());

    DWORD ret = GetAdaptersAddresses(
        AF_INET,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr,
        pAddresses,
        &bufLen);

    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(bufLen);
        pAddresses = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
        ret = GetAdaptersAddresses(
            AF_INET,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr,
            pAddresses,
            &bufLen);
    }

    if (ret != NO_ERROR) return endpoints;

    for (auto* curr = pAddresses; curr != nullptr; curr = curr->Next) {
        if (curr->OperStatus != IfOperStatusUp) continue;
        if (curr->IfType == IF_TYPE_SOFTWARE_LOOPBACK || curr->IfType == 131 /* IF_TYPE_TUNNEL */) continue;

        std::wstring desc(curr->Description ? curr->Description : L"");
        if (desc.find(L"Wintun") != std::wstring::npos ||
            desc.find(L"WireGuard") != std::wstring::npos ||
            desc.find(L"TAP-") != std::wstring::npos ||
            desc.find(L"Tailscale") != std::wstring::npos ||
            desc.find(L"ZeroTier") != std::wstring::npos ||
            desc.find(L"Hyper-V Virtual Ethernet") != std::wstring::npos) {
            continue;
        }
        AirScreenNetMedium medium = AS_NET_WIFI_5G;
        int score = 60;

        if (desc.find(L"USB4") != std::wstring::npos || desc.find(L"Thunderbolt") != std::wstring::npos) {
            medium = AS_NET_USB4_P2P;
            score = 100;
        } else if (curr->IfType == IF_TYPE_ETHERNET_CSMACD) {
            medium = AS_NET_ETHERNET;
            score = 95;
        } else if (curr->IfType == IF_TYPE_IEEE80211) {
            medium = (curr->TransmitLinkSpeed > 150000000ULL) ? AS_NET_WIFI_5G : AS_NET_WIFI_24G;
            score = (medium == AS_NET_WIFI_5G) ? 60 : 35;
        }

        for (auto* ua = curr->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);

            char ipStr[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &sin->sin_addr, ipStr, sizeof(ipStr));

            uint32_t ipHost = ntohl(sin->sin_addr.s_addr);
            uint8_t prefixLen = ua->OnLinkPrefixLength > 0 && ua->OnLinkPrefixLength <= 32 ? ua->OnLinkPrefixLength : 24;
            uint32_t mask = (prefixLen == 32) ? 0xFFFFFFFFU : (~0U << (32 - prefixLen));
            uint32_t bcastHost = (ipHost & mask) | (~mask);

            in_addr bcastAddr = {};
            bcastAddr.s_addr = htonl(bcastHost);
            char bcastStr[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &bcastAddr, bcastStr, sizeof(bcastStr));

            endpoints.push_back({ ipStr, bcastStr, medium, score });
        }
    }

    std::sort(endpoints.begin(), endpoints.end(), [](const LocalInterfaceEndpoint& a, const LocalInterfaceEndpoint& b) {
        return a.metric_score > b.metric_score;
    });
    return endpoints;
}

} // namespace airscreen::net
#endif
