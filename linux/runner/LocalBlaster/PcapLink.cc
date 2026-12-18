// PcapLink.cc — owns the libpcap capture + transmit handles and everything that lists, finds or opens interfaces.
#include <pcap.h>
#include <mutex>
#include <string>
#include <vector>
#include "PcapLink.h"

pcap_t* pcapHandle = nullptr;      // capture/listener handle
pcap_t* pcapSendHandle = nullptr;  // dedicated transmit handle
static std::mutex pcapSendMutex;         // only serializes transmitters

// function:pcap_sendpacket_safe — sends one raw frame on the transmit handle under a mutex, -1 if no handle. calls: pcap_sendpacket.
int pcap_sendpacket_safe(const unsigned char* packet, int len) {
    std::lock_guard<std::mutex> lock(pcapSendMutex);

    if (!pcapSendHandle) return -1;

    return pcap_sendpacket(pcapSendHandle, packet, len);
}

// stored interface list from the last time we asked, so we can resolve the
// number the client picks back into an interface name.
std::vector<std::string> lastIfaceList;

// function:get_interface_list_string — enumerates interfaces and builds a numbered list string to send to a client. calls: pcap_findalldevs, pcap_freealldevs.
std::string get_interface_list_string(std::vector<std::string>& outNames) {
    pcap_if_t* alldevs;
    char errbuf[PCAP_ERRBUF_SIZE];
    outNames.clear();

    if (pcap_findalldevs(&alldevs, errbuf) == -1) {
        return std::string("error listing interfaces: ") + errbuf;
    }

    std::string listStr;
    pcap_if_t* d;
    int i = 0;
    for (d = alldevs; d != nullptr; d = d->next, i++) {
        outNames.push_back(d->name);
        listStr += "[" + std::to_string(i) + "] " + d->name;
        if (d->description) {
            listStr += " - ";
            listStr += d->description;
        }
        listStr += "\n";
    }

    pcap_freealldevs(alldevs);
    return listStr;
}

// function:open_chosen_interface — opens the picked interface as a capture handle + a separate transmit handle. calls: pcap_create, pcap_set_*, pcap_activate, pcap_open_live.
bool open_chosen_interface(const std::string& ifaceName) {
    char errbuf[PCAP_ERRBUF_SIZE];

    // Capture handle.
    pcapHandle = pcap_create(ifaceName.c_str(), errbuf);
    if (!pcapHandle) {
        return false;
    }

    if (pcap_set_snaplen(pcapHandle, 65535) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    if (pcap_set_promisc(pcapHandle, 1) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    // Keep the original fast 1ms capture timeout.
    if (pcap_set_timeout(pcapHandle, 1) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    int bufferResult = pcap_set_buffer_size(
        pcapHandle, 16 * 1024 * 1024
    );
    (void)bufferResult;

    if (pcap_activate(pcapHandle) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    // Separate handle ONLY for transmission.
    // This prevents packet injection from contending with capture.
    pcapSendHandle = pcap_open_live(
        ifaceName.c_str(),
        65535,
        0,
        1,
        errbuf
    );

    if (!pcapSendHandle) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    return true;
}

// function:find_iface_by_prefix — returns the first interface name starting with prefix into outFirst and counts all matches into outCount. calls: pcap_findalldevs, pcap_freealldevs.
void find_iface_by_prefix(const std::string& prefix, std::string& outFirst, int& outCount) {
    pcap_if_t* alldevs;
    char errbuf[PCAP_ERRBUF_SIZE];
    outFirst = "";
    outCount = 0;

    if (pcap_findalldevs(&alldevs, errbuf) == -1) {
        return;
    }

    for (pcap_if_t* d = alldevs; d != nullptr; d = d->next) {
        std::string name = d->name;
        if (name.compare(0, prefix.size(), prefix) == 0) {
            if (outCount == 0) outFirst = name;
            outCount++;
        }
    }

    pcap_freealldevs(alldevs);
}
