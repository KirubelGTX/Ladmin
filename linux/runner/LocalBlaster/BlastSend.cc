// BlastSend.cc — builds ethernet frames (or USB typed packets) for each lane and sends them: handshake 0x9999,
// file data 0x9997, speed test 0x9996, and plain messages (with one-shot IP_MODE).
#include <string.h>
#include <vector>
#include "BlastSend.h"
#include "Config.h"
#include "Globals.h"
#include "UsbLink.h"
#include "PcapLink.h"

// function:blast_file_packet — sends a raw file-transfer frame as-is on 0x9999 / USB type 0x01, no size cap, no IP_MODE. calls: pcap_sendpacket_safe, g_usbc_send_fn.
int blast_file_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_NORMAL, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_file_data_packet — sends a file-transfer DATA frame on its own lane (0x9997 / USB type 0x03). calls: pcap_sendpacket_safe, g_usbc_send_fn.
int blast_file_data_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_FILE, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE_FILE >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE_FILE & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_speedtest_packet — sends one speed-test payload on its own lane (0x9996 / USB type 0x04). calls: pcap_sendpacket_safe, g_usbc_send_fn.
int blast_speedtest_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_SPEEDTEST, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE_SPEEDTEST >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE_SPEEDTEST & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_message — sends next message via 0x0800 + 0xFFFF (if IP_MODE active) then auto-resets to 0x9999. calls: pcap_sendpacket_safe, g_usbc_send_fn.
int blast_message(const char* message, size_t msgLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_NORMAL, message, msgLen) < 0 ? -1 : 0;
    }
    unsigned char frame[16 + 1024];
    if (msgLen > 1024) msgLen = 1024; // simple safety cap

    memcpy(frame, dstMac, 6);
    memcpy(frame + 6, srcMac, 6);

    size_t headerLen = 14;
    if (useIpMode) {
        frame[12] = 0x08;
        frame[13] = 0x00;
        frame[14] = 0xFF; // Full 11111111 byte 1
        frame[15] = 0xFF; // Full 11111111 byte 2
        headerLen = 16;
        useIpMode = false; // ONE-SHOT RESET: reverts straight back to 0x9999 after sending!
    } else {
        frame[12] = (OUR_ETHERTYPE >> 8) & 0xFF;
        frame[13] = OUR_ETHERTYPE & 0xFF;
    }

    memcpy(frame + headerLen, message, msgLen);

    size_t totalLen = headerLen + msgLen;
    if (pcap_sendpacket_safe(frame, (int)totalLen) != 0) {
        return -1;
    }
    return 0;
}
