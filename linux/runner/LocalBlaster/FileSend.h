// FileSend.h — sender side of file transfer: send thread control, data packet builder, batch sender.
#pragma once
#include <cstdint>
#include <cstddef>

void join_ft_threads_if_needed();
void restart_send_thread(uint32_t startPacket);
int build_and_send_data_packet(uint32_t counter, uint32_t total, uint32_t offset, size_t dataLen);
size_t ft_packet_data_len(uint32_t packetIndex);
void file_send_thread_func(uint32_t startPacket = 0);
