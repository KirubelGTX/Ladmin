// protocol.cc — PC-side protocol traffic cop. receives cm:drq, cm:ech,
// FL:, fo: signals from Android and dispatches to the right handler. 🚦
// drq → dancer_helper.cc. ech → reply back. clipboard (cp) removed —
// clipboard_watcher.cc is now fully self-contained for that.
#include "protocol.h"
#include "ActiveWindow.h"
#include "NotificationHistory.h"
#include "Notification.h"
#include "dancer_helper.h"
#include "connection_handler.h"
#include "Notification.h"
#include "FileManager.h"
#include "FileBrowser.h"
#include <string>
#include <vector>
#include <sstream>
#include <cstdio>
#include <unistd.h>
#include <chrono>

// forward declarations from layer2_engine.cc 🔗
extern "C" bool send_packet(const char* message);

// forward declaration from logs.cc 🔗
extern "C" void push_log(const char* entry);

// forward declarations from VideoManager.cc 🎥
extern "C" __attribute__((visibility("default"))) void video_manager_handle_sn(const char* payload);
extern "C" __attribute__((visibility("default"))) void video_manager_handle_cn(const char* payload);
extern "C" __attribute__((visibility("default"))) void video_manager_handle_cs(const char* payload);

// forward declarations from FileBrowser.cc 🔗
void fl_handle_sn(const std::string& sender, const std::string& payload);
void fl_handle_sna(const std::string& sender, const std::string& payload);
void fl_handle_snc(const std::string& sender, const std::string& payload);
void fl_handle_snca(const std::string& sender, const std::string& payload);
void fl_handle_rc(const std::string& sender, const std::string& payload);
void fl_handle_rcc(const std::string& sender, const std::string& payload);

// function:protocol_handle — traffic cop. parses packet, dispatches drq to dancer_helper,
// handles echo reply from Android (plain text or structured). calls: dancer_helper_handle_drq,
// dancer_helper_notify_echo, send_packet, push_log.
bool protocol_handle(const std::string& text) {
    // format: signal|sender:receiver|mode|payload
    std::vector<std::string> parts;
    {
        std::string s = text;
        size_t pos;
        while ((pos = s.find('|')) != std::string::npos) {
            parts.push_back(s.substr(0, pos));
            s = s.substr(pos + 1);
        }
        parts.push_back(s);
    }

    // plain echo reply from Android — naked payload, no structure 🔁
    if (parts.size() < 3) {
        dancer_helper_notify_echo(text);
        return false;
    }

    // check receiver is 'LA' 🎯
    const std::string& peers = parts[1];
    const size_t colonPos = peers.find(':');
    if (colonPos == std::string::npos) return false;
    const std::string receiver = peers.substr(colonPos + 1);
    if (receiver != "LA") return false;

    // parse signal 🔍
    const std::string& signal = parts[0];
    const size_t sigColon = signal.find(':');
    const std::string sigType = (sigColon == std::string::npos) ? signal : signal.substr(0, sigColon);
    const std::string sigCmd  = (sigColon == std::string::npos) ? "" : signal.substr(sigColon + 1);

    const std::string payload = parts.size() > 2 ? parts[2] : "";

    if (sigType == "cm") {
        // echo from Android — reply back with plain payload 🔁
        if (sigCmd == "ecs") {
            std::string reply = "cm:eca|LA:AA|" + payload;
            send_packet(reply.c_str());
            push_log(("🔁 echo reply → " + reply).c_str());
            return true;
        }
        if (sigCmd == "eca") {
            push_log(("🔁 echo reply → cm:eca|AA:LA|" + payload).c_str());
            return true;
        }
        if (sigCmd == "drq") { dancer_helper_handle_drq(); return true; }
        if (sigCmd == "AC") { push_log(("📱 " + text).c_str()); active_window_handle(payload.c_str()); return true; }
        if (sigCmd == "NT") {
            push_log(("🔔 " + text).c_str());
            notification_handle(payload.c_str());
            return true;
        }
        if (sigCmd == "rrr") { connection_handle_rrr(payload); return true; }
        if (sigCmd == "adb") {
            // split payload by ':' to check context block [0] 🎯
            std::vector<std::string> sub;
            {
                std::string s = payload;
                size_t pos;
                while ((pos = s.find(':')) != std::string::npos) {
                    sub.push_back(s.substr(0, pos));
                    s = s.substr(pos + 1);
                }
                sub.push_back(s);
            }
            const std::string context = sub.empty() ? "" : sub[0];

            if (context == "list_request") {
                push_log("📱 ADB DEVICES requested");
                std::string adbOut;
                {
                    FILE* pipe = popen("adb devices", "r");
                    if (pipe) {
                        char buf[256];
                        while (fgets(buf, sizeof(buf), pipe)) adbOut += buf;
                        pclose(pipe);
                    }
                }
                // parse: skip "List of devices attached", collect serials
                std::vector<std::string> serials;
                std::string line;
                std::istringstream iss(adbOut);
                while (std::getline(iss, line)) {
                    if (line.empty() || line.find("List of devices") != std::string::npos) continue;
                    size_t tab = line.find('\t');
                    if (tab == std::string::npos) continue;
                    std::string serial = line.substr(0, tab);
                    while (!serial.empty() && serial.back() == ' ') serial.pop_back();
                    if (!serial.empty()) serials.push_back(serial);
                }
                std::string reply = "cm:adb|LA:AA|device_count:" + std::to_string(serials.size());
                for (const auto& s : serials) reply += ":" + s;
                send_packet(reply.c_str());
                push_log(("📱 ADB response → " + reply).c_str());
                Notification::post(reply.c_str());
                return true;
            }

            if (context == "oblivion") {
                push_log("☠️ Oblivion — disconnecting all ADB devices");
                system("adb disconnect");
                return true;
            }

            if (context == "yeet") {
                const std::string ip = sub.size() > 1 ? sub[1] : "";
                const std::string port = sub.size() > 2 ? sub[2] : "";
                const std::string target = port.empty() ? ip : (ip + ":" + port);
                std::string cmd = "adb disconnect " + target;
                push_log(("🗑️ Yeet → " + target).c_str());
                system(cmd.c_str());
                return true;
            }

            if (context == "connect_request") {
                const std::string ip = sub.size() > 1 ? sub[1] : "";
                const std::string port = sub.size() > 2 ? sub[2] : "";
                const std::string target = port.empty() ? ip : (ip + ":" + port);
                push_log(("📡 ADB IP: " + target).c_str());
                Notification::post(target.c_str());
                std::string cmd = "adb connect " + target;
                system(cmd.c_str());
                return true;
            }
            return true;
        }
        return false;
    }

    if (sigType == "fo") {
        file_receiver_handle_rq(payload);
        return true;
    }

    if (sigType == "vd") {
        if (sigCmd == "sn") { video_manager_handle_sn(payload.c_str()); return true; }
        if (sigCmd == "cn") { video_manager_handle_cn(payload.c_str()); return true; }
        if (sigCmd == "cs") { video_manager_handle_cs(payload.c_str()); return true; }
        return false;
    }



    if (sigType == "FL") {
        const std::string sender = peers.substr(0, colonPos);
        if (sigCmd == "SNA") { fl_handle_sna(sender, payload); return true; }
        if (sigCmd == "SNCA") { fl_handle_snca(sender, payload); return true; }
        if (sigCmd == "RCA") { fl_handle_rc(sender, payload); return true; }
        if (sigCmd == "RCCA") { fl_handle_rcc(sender, payload); return true; }
        if (sigCmd == "FA") {
            // phone sent us a directory listing — push it so Dart logStream catches it 📂
            push_log(("FL:FA|" + payload).c_str());
            return true;
        }
        if (sigCmd == "FR") {
            // phone is requesting a directory listing from us 📂
            fl_handle_fr(sender, payload, false);
            return true;
        }
        if (sigCmd == "FRA") {
            // android is requesting a directory listing from us — same as FR but reply uses FAA 📂
            fl_handle_fr(sender, payload, true);
            return true;
        }
        return false;
    }

    return false;
}