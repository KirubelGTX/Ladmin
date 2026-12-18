// PcapLink.h — declarations for the libpcap wire: handles, safe send, interface list/find/open.
#pragma once
#include <pcap.h>
#include <string>
#include <vector>

extern pcap_t* pcapHandle;
extern pcap_t* pcapSendHandle;
extern std::vector<std::string> lastIfaceList;

int pcap_sendpacket_safe(const unsigned char* packet, int len);
std::string get_interface_list_string(std::vector<std::string>& outNames);
bool open_chosen_interface(const std::string& ifaceName);
void find_iface_by_prefix(const std::string& prefix, std::string& outFirst, int& outCount);
