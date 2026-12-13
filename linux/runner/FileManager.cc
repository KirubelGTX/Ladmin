// FileManager.cc — PC-side fo protocol file receiver (v1 simple, adb pull based).
// Gets android.src:windows.dst payload from Android (label kept as "windows." on
// the wire for Android compatibility), strips the labels, adds /home/Arch base
// path, runs adb pull directly. No Flutter, no Dart, pure C++ only. 🧠
// calls: push_log (logs.cc)
#include "FileManager.h"
#include <string>
#include <cstdlib>

extern "C" void push_log(const char* entry);

// function:file_receiver_handle_rq — parses android.src:windows.dst payload, strips the
// android./windows. labels, adds /home/Arch base path, then runs adb pull to copy the
// file straight from phone to PC. calls: push_log, system.
void file_receiver_handle_rq(const std::string& payload) {
    // strip null bytes and control chars — Android packet may have garbage 🧹
    std::string clean;
    for (char c : payload) {
        if (c >= 32 && c != 127) clean += c;
    }

    // split at FIRST colon — android part never has colons in it
    size_t colonPos = clean.find(':');
    if (colonPos == std::string::npos) { push_log("❌ fo rejected — missing colon separator"); return; }
    std::string androidPart = clean.substr(0, colonPos);
    std::string windowsPart = clean.substr(colonPos + 1);

    // strip "android." label prefix
    const std::string androidLabel = "android.";
    if (androidPart.rfind(androidLabel, 0) != 0) { push_log("❌ fo rejected — missing android. label"); return; }
    std::string androidSrc = androidPart.substr(androidLabel.size());

    // strip "windows." label prefix (kept on wire for Android compatibility)
    const std::string windowsLabel = "windows.";
    if (windowsPart.rfind(windowsLabel, 0) != 0) { push_log("❌ fo rejected — missing windows. label"); return; }
    std::string linuxDst = "/home/Arch" + windowsPart.substr(windowsLabel.size());

    push_log(("📥 fo received — android:" + androidSrc + " linux:" + linuxDst).c_str());

    std::string cmd = "adb pull " + androidSrc + " " + linuxDst;
    system(cmd.c_str());
    push_log(("📦 adb pull fired → " + cmd).c_str());
}