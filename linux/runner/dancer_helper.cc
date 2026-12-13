// dancer_helper.cc — owns all dancer logic for Ladmin. checks wifi, sends echo,
// waits 2s for plain echo reply in logs, writes result to /data/admin/dancer/message.txt.
// called by protocol.cc when drq or dhr arrives. talks to layer2_engine + logs + password_manager.
// no Flutter, no Dart, pure C++ logic only. 🧠
#include "dancer_helper.h"
#include <string>
#include <thread>
#include <chrono>
#include <atomic>
#include <algorithm>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

// borrowed from layer2_engine.cc 🔗
extern "C" bool send_packet(const char* message);
extern "C" int get_wifi_status();
extern "C" int get_wifi_connected();

// borrowed from logs.cc 🔗
extern "C" void push_log(const char* entry);

// g_dancerEchoPayload — what we sent so we can spot it coming back 🔁
static std::string g_dancerEchoPayload;
static std::atomic<bool> g_dancerEchoReceived{false};
static std::atomic<bool> g_dancerEchoInFlight{false};

// function:dancer_write — writes message to /data/admin/dancer/message.txt and deletes watcher.txt to wake dancer. calls: mkdir, open, write, close, unlink.
static void dancer_write(const std::string& message) {
    mkdir("/data/admin", 0755);
    mkdir("/data/admin/dancer", 0755);

    int fd = open("/data/admin/dancer/message.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd != -1) {
        write(fd, message.c_str(), message.size());
        close(fd);
    }

    unlink("/data/admin/dancer/watcher.txt");
    push_log(("📤 dancer_helper → dancer: " + message).c_str());
}

// function:dancer_helper_notify_echo — call this from protocol when plain echo reply arrives. calls: push_log.
void dancer_helper_notify_echo(const std::string& payload) {
    std::string cleaned = payload;
    cleaned.erase(std::remove(cleaned.begin(), cleaned.end(), '\x00'), cleaned.end());
    while (!cleaned.empty() && (cleaned.back() == '\r' || cleaned.back() == '\n' || cleaned.back() == ' ')) cleaned.pop_back();
    if (!g_dancerEchoPayload.empty() && cleaned == g_dancerEchoPayload) {
        g_dancerEchoReceived.store(true);
        push_log("🔁 dancer echo came back — chill!");
    }
}

// function:dancer_helper_handle_drq — checks wifi on → connected → sends echo → waits 2s → writes chill or start to dancer. calls: get_wifi_status, get_wifi_connected, send_packet, dancer_write, push_log.
void dancer_helper_handle_drq() {
    push_log("📥 dancer drq — checking wifi...");

    if (get_wifi_status() != 1) {
        push_log("📴 wifi off → dancer start");
        dancer_write("drq|start");
        return;
    }

    if (get_wifi_connected() != 1) {
        push_log("📴 wifi on no SSID → dancer start");
        dancer_write("drq|start");
        return;
    }

    if (g_dancerEchoInFlight.load()) {
        push_log("⚠ dancer echo already in flight — skipping");
        return;
    }

    g_dancerEchoReceived.store(false);
    g_dancerEchoInFlight.store(true);
    // monotonic millisecond tick, Linux equivalent of GetTickCount64() 🕐
    long long tickMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
    const std::string payload = std::to_string(tickMs);
    g_dancerEchoPayload = payload;
    const std::string echoMsg = "cm:ech|LA:AA|" + payload;
    send_packet(echoMsg.c_str());
    push_log(("📤 dancer echo sent: " + payload).c_str());

    std::thread([payload]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        if (g_dancerEchoReceived.load()) {
            push_log("✅ dancer echo confirmed → chill");
            dancer_write("drq|chill");
        } else {
            push_log("❌ dancer echo timeout → start");
            dancer_write("drq|start");
        }
        g_dancerEchoPayload.clear();
        g_dancerEchoInFlight.store(false);
    }).detach();
}