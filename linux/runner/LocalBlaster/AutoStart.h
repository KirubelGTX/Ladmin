// AutoStart.h — declarations for the two auto-start paths: START_D_WLAN/START_D_AP command and the startup auto file.
#pragma once
#include <string>

void handle_auto_start(int fd, const std::string& prefix);
void check_auto_file();
