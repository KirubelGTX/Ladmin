// ActiveWindow.h — declares functions for ActiveWindow.cc so protocol.cc
// and Dart FFI can use them. 🧠
#pragma once
#include "dart_api_dl.h"

// function:active_window_handle — call this from protocol.cc with the cm:AC payload.
extern "C" __attribute__((visibility("default"))) void active_window_handle(const char* payload);

// function:active_window_register_port — Dart calls this once to hook into live updates.
extern "C" __attribute__((visibility("default"))) void active_window_register_port(Dart_Port port);

// function:get_phone_active_window — returns the current phone active window value, straight from C++.
extern "C" __attribute__((visibility("default"))) const char* get_phone_active_window();

// function:active_window_register_icon_port — Dart calls this once to receive icon bytes live.
extern "C" __attribute__((visibility("default"))) void active_window_register_icon_port(Dart_Port port);