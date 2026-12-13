// NotificationHistory.h — declares functions for NotificationHistory.cc so
// protocol.cc and Dart FFI can use them. 🧠
#pragma once
#include "dart_api_dl.h"

// function:notification_handle — call this from protocol.cc with the cm:NT payload (format: appName:pkg:content).
extern "C" __attribute__((visibility("default"))) void notification_handle(const char* payload);

// function:notification_register_port — Dart calls this once to hook into live updates.
extern "C" __attribute__((visibility("default"))) void notification_register_port(Dart_Port port);

// function:get_notification_count — returns how many notifications are archived on disk.
extern "C" __attribute__((visibility("default"))) int get_notification_count();

// function:get_notification_entry — copies entry at index (newest first) into outBuf as "appName|pkg|content|timestamp|hasImage". returns 1 on success, 0 if out of range.
extern "C" __attribute__((visibility("default"))) int get_notification_entry(int index, char* outBuf, int bufSize);

// function:clear_all_notifications — deletes every archived notification folder off disk.
extern "C" __attribute__((visibility("default"))) bool clear_all_notifications();

// function:notification_report_clip_arrived — call from clipboard_watcher when FRAME_ARRIVED: clip fires.
extern "C" __attribute__((visibility("default"))) void notification_report_clip_arrived(uint32_t frameId);

// function:notification_report_video_arrived — call from ActiveWindow when FRAME_ARRIVED: video fires.
extern "C" __attribute__((visibility("default"))) void notification_report_video_arrived(uint32_t frameId);