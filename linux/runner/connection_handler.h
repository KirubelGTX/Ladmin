// connection_handler.h — declares connection_handle_rrr so protocol.cpp can call it.
// handles rrr command: scans for Admin-<payload> SSID, loops until found.
// on found: tray "found" + push log. on not found: tray "notfound" + retry. 🔁

#pragma once
#include <string>

// function:connection_handle_rrr — receives payload from rrr command, loops scanning
// for Admin-<payload> SSID until found, then notifies via tray + logs.
void connection_handle_rrr(const std::string& payload);
