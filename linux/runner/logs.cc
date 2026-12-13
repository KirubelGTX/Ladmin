// logs.cc — simple ring buffer log store for Ladmin PC side.
// Stores up to 200 log entries, exposes get_log_count and get_log_entry
// so Dart can pull logs via FFI. Live updates pushed via Dart_Port using
// the same safe cross-thread pattern as packets/wifi/bluetooth. Thread-safe
// via mutex. 🗂️
#include <string>
#include <vector>
#include <mutex>
#include <cstring>
#include <algorithm>
#include "dart_api_dl.h"

#define MAX_LOGS 200

// g_logs — ring buffer of log strings 🗂️
static std::vector<std::string> g_logs;
static std::mutex g_logMutex;

// g_logPort — Dart registers this so push_log can fire live into the UI stream 🔥
static Dart_Port g_logPort = ILLEGAL_PORT;

// g_logListeners — C++-side callbacks that fire on every push_log, for code that needs to wait for a specific line (like FILETRANSUC) 🔔
static std::vector<void(*)(const std::string&)> g_logListeners;
static std::mutex g_listenerMutex;

// function:register_log_listener — adds a C++ callback that fires on every future push_log call. calls: none.
extern "C" __attribute__((visibility("default"))) void register_log_listener(void(*cb)(const std::string&)) {
    std::lock_guard<std::mutex> lock(g_listenerMutex);
    g_logListeners.push_back(cb);
}

// function:unregister_log_listener — removes a previously registered log listener callback. calls: none.
extern "C" __attribute__((visibility("default"))) void unregister_log_listener(void(*cb)(const std::string&)) {
    std::lock_guard<std::mutex> lock(g_listenerMutex);
    g_logListeners.erase(std::remove(g_logListeners.begin(), g_logListeners.end(), cb), g_logListeners.end());
}

// function:register_log_port — Dart calls this once at startup to hook into push_log's live stream. calls: none.
extern "C" __attribute__((visibility("default"))) void register_log_port(Dart_Port port) {
    g_logPort = port;
}

// function:push_log — adds a log entry to the ring buffer, evicting oldest if full, and pushes it live to Dart via port (safe across threads, unlike a raw function-pointer callback). calls: Dart_PostCObject_DL.
extern "C" __attribute__((visibility("default"))) void push_log(const char* entry) {
    std::string copy(entry); // own our copy before anything else can touch it
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if ((int)g_logs.size() >= MAX_LOGS) g_logs.erase(g_logs.begin());
        g_logs.push_back(copy);
    }
    if (g_logPort != ILLEGAL_PORT) {
        Dart_CObject obj;
        obj.type = Dart_CObject_kString;
        obj.value.as_string = const_cast<char*>(copy.c_str());
        Dart_PostCObject_DL(g_logPort, &obj); // 🔥 fire live to Dart, safely copied by the VM
    }
    // fire C++-side listeners too, so native code can wait for specific lines like FILETRANSUC 🔔
    {
        std::vector<void(*)(const std::string&)> listenersCopy;
        {
            std::lock_guard<std::mutex> lock(g_listenerMutex);
            listenersCopy = g_logListeners;
        }
        for (auto cb : listenersCopy) cb(copy);
    }
}

// function:get_log_count — returns current number of log entries in the buffer. calls: none.
extern "C" __attribute__((visibility("default"))) int get_log_count() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    return (int)g_logs.size();
}

// function:get_log_entry — copies log entry at given index into outBuf. returns 1 on success, 0 if out of range. calls: none.
extern "C" __attribute__((visibility("default"))) int get_log_entry(int index, char* outBuf, int bufSize) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (index < 0 || index >= (int)g_logs.size() || bufSize < 1) return 0;
    strncpy(outBuf, g_logs[index].c_str(), bufSize - 1);
    outBuf[bufSize - 1] = '\0';
    return 1;
}

// function:clear_logs — clears all log entries from the buffer. calls: none.
extern "C" __attribute__((visibility("default"))) void clear_logs() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logs.clear();
}