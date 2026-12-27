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
#include "AdbManager.h"
#include "FileManager.h"
#include "FileBrowser.h"
#include <string>
#include <vector>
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

// function:protocol_handle — parses packet and dispatches it. calls: dancer_helper, AdbManager, FileBrowser, VideoManager, send_packet, push_log.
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
            // split only on the FIRST colon — context, then raw rest (may itself contain colons,
            // e.g. "[192.168.1.1:56738]"). AdbManager owns everything from here. 🎯
            const size_t firstColon = payload.find(':');
            const std::string context = (firstColon == std::string::npos) ? payload : payload.substr(0, firstColon);
            const std::string rest = (firstColon == std::string::npos) ? "" : payload.substr(firstColon + 1);

            if (context == "list_request") { adb_list_devices(); return true; }
            if (context == "oblivion") { adb_oblivion(); return true; }
            if (context == "yeet") { adb_yeet(rest); return true; }
            if (context == "connect_request") { adb_connect(rest); return true; }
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