// BlastSend.h — declarations for the blast_* functions that put one payload on the wire (pcap or USB).
#pragma once
#include <cstddef>

int blast_file_packet(const unsigned char* payload, size_t payloadLen);
int blast_file_data_packet(const unsigned char* payload, size_t payloadLen);
int blast_speedtest_packet(const unsigned char* payload, size_t payloadLen);
int blast_message(const char* message, size_t msgLen);
