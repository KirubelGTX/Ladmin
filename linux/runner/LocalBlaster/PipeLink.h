// PipeLink.h — declarations for the NetCon pipe wire: USB-style send/recv plus the start, stop and connected-check calls.
#pragma once
#include <cstdint>
#include <cstddef>

int pipe_send(uint8_t type, const void* data, size_t len);
int pipe_recv(uint8_t* type, void* buf, size_t cap);
void pipe_link_start();
void pipe_link_stop();
bool pipe_link_connected();
