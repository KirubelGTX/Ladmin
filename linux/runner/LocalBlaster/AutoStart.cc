// AutoStart.cc — skips the manual START questions: picks an interface by prefix, grabs MACs and jumps straight to BLASTING,
// either on command (START_D_WLAN / START_D_AP) or at daemon startup from the auto file.
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include <thread>
#include "AutoStart.h"
#include "Config.h"
#include "Globals.h"
#include "ModeState.h"
#include "PcapLink.h"
#include "MacParse.h"
#include "SendAll.h"
#include "Listener.h"

// function:handle_auto_start — shared logic for START_D_WLAN/START_D_AP: finds iface by prefix, reads MACs, opens it and jumps to BLASTING. calls: find_iface_by_prefix, get_mac_of_interface, read_receiver_mac_from_file, open_chosen_interface.
void handle_auto_start(int fd, const std::string& prefix) {
    if (mode != NAPPING) {
        send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
        return;
    }

    std::string ifaceName;
    int matchCount = 0;
    find_iface_by_prefix(prefix, ifaceName, matchCount);
    if (matchCount == 0) {
        send_to_client(fd, "no match found\n");
        return;
    }

    if (!get_mac_of_interface(ifaceName, srcMac)) {
        send_to_client(fd, "failed to read sender mac\n");
        return;
    }

    int recvState = read_receiver_mac_from_file(dstMac);
    if (recvState == 0) {
        send_to_client(fd, "receiver unknown\n");
        return;
    }
    if (recvState == 1) {
        send_to_client(fd, "receiver invalid\n");
        return;
    }

    chosenIfaceName = ifaceName;
    if (!open_chosen_interface(chosenIfaceName)) {
        send_to_client(fd, "failed to open interface, back to nap\n");
        return;
    }

    mode = BLASTING;
    sniffThreadShouldRun = true;
    sniffThread = std::thread(blast_listener_thread);

    char macbufSrc[18], macbufDst[18];
    snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
             srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
    snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
             dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);

    std::string reply;
    if (matchCount > 1) {
        reply += "multiple matches found, using first\n";
    }
    reply += "blasting started on interface " + chosenIfaceName +
    " with sender mac " + macbufSrc +
    " and receiver mac " + macbufDst + "\n";
    send_to_client(fd, reply);
}

// function:check_auto_file — reads the auto file at startup (mode/sender_mac/receiver_mac), jumps to BLASTING if valid, else saves what is missing in lastAutoError. calls: find_iface_by_prefix, parse_mac, open_chosen_interface.
void check_auto_file() {
    std::string path = std::string(SOCKET_DIR) + "/auto";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;

    std::string modeStr, senderStr, receiverStr;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        if (l.rfind("mode=", 0) == 0) modeStr = l.substr(5);
        else if (l.rfind("sender_mac=", 0) == 0) senderStr = l.substr(11);
        else if (l.rfind("receiver_mac=", 0) == 0) receiverStr = l.substr(13);
    }
    fclose(f);

    std::vector<std::string> problems;
    bool modeValid = (modeStr == "ap" || modeStr == "wl");
    if (!modeValid) problems.push_back("mode is missing or invalid");
    if (senderStr.empty()) problems.push_back("sender_mac is missing");
    if (receiverStr.empty()) problems.push_back("receiver_mac is missing");

    std::string ifaceName;
    if (modeValid) {
        int matchCount = 0;
        find_iface_by_prefix(modeStr, ifaceName, matchCount);
        if (matchCount == 0) problems.push_back("no interface starting with '" + modeStr + "' found in interface list");
    }

    unsigned char parsedSrc[6], parsedDst[6];
    if (!senderStr.empty() && !parse_mac(senderStr, parsedSrc)) problems.push_back("sender_mac is invalid");
    if (!receiverStr.empty() && !parse_mac(receiverStr, parsedDst)) problems.push_back("receiver_mac is invalid");

    if (!problems.empty()) {
        std::string msg = "auto start failed: ";
        for (size_t i = 0; i < problems.size(); i++) {
            msg += problems[i];
            if (i + 1 < problems.size()) msg += ", ";
        }
        msg += "\n";
        lastAutoError = msg;
        return;
    }

    memcpy(srcMac, parsedSrc, 6);
    memcpy(dstMac, parsedDst, 6);
    chosenIfaceName = ifaceName;
    if (!open_chosen_interface(chosenIfaceName)) return;

    mode = BLASTING;
    sniffThreadShouldRun = true;
    sniffThread = std::thread(blast_listener_thread);
}
