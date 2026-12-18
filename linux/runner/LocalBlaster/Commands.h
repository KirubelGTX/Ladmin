// Commands.h — declarations for the two socket data handlers: command socket lines and message socket payloads.
#pragma once
#include <string>
#include <cstddef>

void handle_command_data(int fd, const std::string& data);
void handle_message_data(int fd, const char* data, size_t len);
