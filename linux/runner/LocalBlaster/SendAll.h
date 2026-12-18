// SendAll.h — declarations for socket send helpers and client broadcast/log helpers.
#pragma once
#include <string>
#include <cstddef>
#include <cstdint>

bool send_all(int fd, const void* data, size_t len, int flags);
void send_to_client(int fd, const std::string& msg);
void send_best_effort(int fd, const void* data, size_t len);
void send_progress(uint32_t current, uint32_t total);
void send_stream_debug_msg(const std::string& msg);
void maybe_log_packet_event(const std::string& msg);
