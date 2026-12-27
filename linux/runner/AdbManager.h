// AdbManager.h — declares every ADB operation: list devices, connect, disconnect (yeet), oblivion.
// protocol.cc forwards cm:adb commands here instead of handling adb logic inline.
#pragma once
#include <string>

// function:adb_list_devices — sends device list to Android. calls: see AdbManager.cc.
void adb_list_devices();
// function:adb_connect — connects to target. calls: see AdbManager.cc.
void adb_connect(const std::string& target);
// function:adb_yeet — disconnects target. calls: see AdbManager.cc.
void adb_yeet(const std::string& target);
// function:adb_oblivion — kills all adb processes. calls: system.
void adb_oblivion();