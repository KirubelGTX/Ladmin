// dancer_helper.h — declares dancer helper functions so protocol.cpp can call them.
// owns all dancer-related logic: wifi check, echo test, file writes to dancer folder.
#pragma once
#include <string>

// function:dancer_helper_handle_drq — checks wifi, sends echo, waits 2s, writes drq|start or drq|chill to dancer.
void dancer_helper_handle_drq();

// function:dancer_helper_notify_echo — call this from protocol when plain echo reply arrives matching dancer echo payload.
void dancer_helper_notify_echo(const std::string& payload);