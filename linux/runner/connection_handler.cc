// connection_handler.cc — handles the rrr command coming from protocol.cc.
// takes the payload from cm:rrr (e.g. w1e2r3t4), builds target SSID Admin-w1e2r3t4,
// scans directly for it via wifi_controller's scan_once, loops until found.
// on found: shows tray notification "found" + pushes to logs.
// on not found: shows tray notification "notfound" + scans again.
// no Flutter, no Dart, pure C++ only. 🧠
// calls: scan_once (wifi_controller.cc), push_log (logs.cc),
//        Notification::post (Notification.cc).
#include "connection_handler.h"
#include "Notification.h"
#include <openssl/sha.h>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>

// forward-declare pm_get_full_hash from password_manager.cc 🔐
extern "C" int pm_get_full_hash(char* outBuf, int bufSize);

// forward-declare push_log from logs.cc 🗂️
extern "C" void push_log(const char* entry);

// forward-declare scan_once from wifi_controller.cc 📡
extern "C" void scan_once(std::vector<std::string>& outSsids, std::vector<std::string>& outAdminSsids);



// function:derive_r2 — SHA-512 hashes masterHash+r1 and returns first 8 chars as r2 password 🔑
// calls: SHA512.
static std::string derive_r2(const std::string& masterHash, const std::string& r1) {
    std::string input = masterHash + r1;
    unsigned char hash[64];
    SHA512((const unsigned char*)input.data(), input.size(), hash);
    std::ostringstream ss;
    for (int i = 0; i < 4; i++) ss << std::hex << std::setw(2) << std::setfill('0') << (int)hash[i];
    return ss.str(); // first 8 hex chars = r2 🎯
}

// function:connect_to_ssid — runs nmcli device wifi connect with the given ssid and password. calls: system.
static bool connect_to_ssid(const std::string& ssid, const std::string& password) {
    std::string cmd = "nmcli device wifi connect '" + ssid + "' password '" + password + "' 2>/dev/null";
    int result = system(cmd.c_str());
    return result == 0;
}

// function:connection_handle_rrr — receives payload from protocol rrr command,
// builds target SSID name, loops: scan directly → check if Admin-<payload> found.
// found → tray "found" + push log. not found → tray "notfound" + scan again. 🔁
// calls: scan_once, push_log, show_tray_notification.
void connection_handle_rrr(const std::string& payload) {

    // spawn background thread so we never block protocol or the sniffer 🔒
    std::thread([payload]() {

        // build the target SSID we are looking for — Admin-<payload> 🎯
        std::string targetSsid = "Admin-" + payload;

        std::string logLine = "🔍 RRR: looking for SSID: " + targetSsid;
        push_log(logLine.c_str());

        while (true) {
            std::vector<std::string> ssids, adminSsids;
            scan_once(ssids, adminSsids);

            bool found = false;
            for (const auto& s : adminSsids) {
                if (s == targetSsid) { found = true; break; }
            }

            if (found) {
                // SSID found — log it and show tray 🎉
                std::string foundMsg = "✅ RRR: found SSID: " + targetSsid;
                push_log(foundMsg.c_str());
                Notification::post(("found: " + targetSsid).c_str());

                // derive r2 from masterHash + r1 (payload) 🔑
                char hashBuf[129] = {};
                std::string r2 = "";
                if (pm_get_full_hash(hashBuf, 129) == 1) {
                    r2 = derive_r2(std::string(hashBuf), payload);
                    push_log(("🔑 RRR: derived r2: " + r2).c_str());
                } else {
                    push_log("❌ RRR: failed to get master hash — cannot derive r2");
                    return;
                }

                // connect to Admin-<r1> with password r2 🔌
                push_log(("🔌 RRR: connecting to " + targetSsid + " with r2...").c_str());
                {
                    // write tried SSID and password to trial.txt 📝
                    int fd = open("/data/admin/trial.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                    if (fd != -1) {
                        std::string content = "tried: " + targetSsid + "\npassword: " + r2;
                        write(fd, content.c_str(), content.size());
                        close(fd);
                    }
                }
                bool connected = connect_to_ssid(targetSsid, r2);
                if (connected) {
                    push_log(("✅ RRR: connected to " + targetSsid + " 🎉").c_str());
                    Notification::post(("connected: " + targetSsid).c_str());
                } else {
                    push_log(("❌ RRR: nmcli connect failed for " + targetSsid).c_str());
                    Notification::post(("connect failed: " + targetSsid).c_str());
                }
                return; // done, stop the loop 🛑
            } else {
                // not found — show tray and loop again 🔄
                Notification::post(("notfound: " + targetSsid).c_str());
                std::string notFoundMsg = "❌ RRR: not found yet, retrying: " + targetSsid;
                push_log(notFoundMsg.c_str());
                // loop continues — scan_once already waits ~3s internally 🔁
            }
        }

    }).detach();
}