// MacParse.cc — turns text into numbers/MACs and reads MACs from the kernel or receiver.txt.
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <string>
#include "MacParse.h"
#include "Config.h"

// function:is_valid_number — checks whether a string is a plain non-negative integer (digits only, at least one digit). calls: nothing.
bool is_valid_number(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// function:parse_mac — parses a string like AA:BB:CC:DD:EE:FF into 6 raw bytes, true on success. calls: sscanf.
bool parse_mac(const std::string& s, unsigned char* out) {
    unsigned int b[6];
    int parsed = sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x",
                        &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
    if (parsed != 6) return false;
    for (int i = 0; i < 6; i++) out[i] = (unsigned char)b[i];
    return true;
}

// function:get_mac_of_interface — asks the kernel for the MAC of a named interface via SIOCGIFHWADDR into 6 raw bytes, true on success. calls: ioctl.
bool get_mac_of_interface(const std::string& ifaceName, unsigned char* out) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == -1) return false;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifaceName.c_str(), IFNAMSIZ - 1);

    if (ioctl(fd, SIOCGIFHWADDR, &ifr) == -1) {
        close(fd);
        return false;
    }

    memcpy(out, ifr.ifr_hwaddr.sa_data, 6);
    close(fd);
    return true;
}

// function:read_receiver_mac_from_file — reads receiver.txt and parses it as a MAC: 0 = file missing, 1 = invalid, 2 = valid (written into out). calls: parse_mac.
int read_receiver_mac_from_file(unsigned char* out) {
    std::string path = std::string(SOCKET_DIR) + "/receiver.txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return 0;

    char buf[64];
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 1;
    }
    fclose(f);

    std::string content(buf);
    while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
        content.pop_back();
    }

    if (!parse_mac(content, out)) return 1;
    return 2;
}
