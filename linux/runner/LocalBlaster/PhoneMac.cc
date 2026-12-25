// PhoneMac.cc — finds the phone's MAC when the phone is the hotspot (gateway).
// Reads the gateway IP from /proc/net/route, then its MAC from /proc/net/arp.
#include <arpa/inet.h>
#include <fstream>
#include <sstream>
#include "PhoneMac.h"
#include "MacParse.h"

// function:find_gateway_mac — writes the MAC of ifaceName's default gateway into out, false if unknown. calls: inet_ntoa, parse_mac.
bool find_gateway_mac(const std::string& ifaceName, unsigned char* out) {
    std::ifstream routes("/proc/net/route");
    std::string line, gatewayIp;
    while (std::getline(routes, line)) {
        std::istringstream fields(line);
        std::string iface, dest, gateway;
        fields >> iface >> dest >> gateway;
        if (iface != ifaceName || dest != "00000000") continue;
        in_addr addr{};
        addr.s_addr = (in_addr_t)std::stoul(gateway, nullptr, 16);
        gatewayIp = inet_ntoa(addr);
        break;
    }
    if (gatewayIp.empty()) return false;

    std::ifstream arp("/proc/net/arp");
    while (std::getline(arp, line)) {
        std::istringstream fields(line);
        std::string ip, hwType, flags, mac, mask, device;
        fields >> ip >> hwType >> flags >> mac >> mask >> device;
        // flags 0x0 = incomplete entry, its MAC is all zeros
        if (ip == gatewayIp && device == ifaceName && flags != "0x0") return parse_mac(mac, out);
    }
    return false;
}