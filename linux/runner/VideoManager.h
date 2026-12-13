// VideoManager.h — declares functions for VideoManager.cc so protocol.cc
// and Dart FFI can use them. 🎥
#pragma once
#include "dart_api_dl.h"

// function:video_manager_handle_sn — call from protocol.cc with vd:sn payload "[frameId]:[WxH]".
extern "C" __attribute__((visibility("default"))) void video_manager_handle_sn(const char* payload);

// function:video_manager_handle_cn — call from protocol.cc with vd:cn payload "[WxH]:[fps]". starts continuous streaming.
extern "C" __attribute__((visibility("default"))) void video_manager_handle_cn(const char* payload);

// function:video_manager_handle_cs — call from protocol.cc to stop streaming.
extern "C" __attribute__((visibility("default"))) void video_manager_handle_cs(const char* payload);

// function:video_manager_register_port — Dart calls this once to hook into live frame pushes.
extern "C" __attribute__((visibility("default"))) void video_manager_register_port(Dart_Port port);