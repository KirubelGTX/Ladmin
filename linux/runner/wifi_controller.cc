// wifi_controller.cc — WiFi radio control, scanning, and connecting for
// Ladmin PC side, via NetworkManager over D-Bus (system bus). BLE/Bluetooth
// is NOT handled here — BluetoothManager.cc owns all of that.
#include <sdbus-c++/sdbus-c++.h>
#include "dart_api_dl.h"
#include "Reconstruction.h"
#include "Notification.h"
#include <openssl/sha.h>
#include <string>
#include <thread>
#include <mutex>
#include <queue>
#include <vector>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdlib>
#include <fstream>

static const char* NM_SERVICE = "org.freedesktop.NetworkManager";
static const char* NM_PATH = "/org/freedesktop/NetworkManager";
static const char* NM_IFACE = "org.freedesktop.NetworkManager";


// forward declaration from logs.cc 🔗
extern "C" void push_log(const char* entry);


// forward declaration from clipboard_watcher.cc 🔗
extern "C" void clipboard_watcher_reset();

static Dart_Port g_wifi_port = ILLEGAL_PORT;
std::queue<std::string> wifi_event_queue;
std::mutex wifi_event_mutex;

// forward declaration — g_wifi_loop_active is actually defined further down this same file 🔗
extern bool g_wifi_loop_active;
// forward declaration — start_auto_connect_loop is defined further down this same file 🔗
extern "C" const char* start_auto_connect_loop();
// forward declaration — g_admin_connected is actually defined further down this same file 🔗
extern bool g_admin_connected;

// fd:g_reload_port — Dart registers this so reload_and_connect can push RELOAD_OK/RELOAD_FAIL live 🔄
static Dart_Port g_reload_port = ILLEGAL_PORT;

// function:register_wifi_port — stores the Dart receive port for WiFi events and immediately pushes the current WiFi radio power state. calls: sdbus::createSystemBusConnection, proxy->getProperty, Dart_PostCObject_DL.
extern "C" __attribute__((visibility("default"))) void register_wifi_port(Dart_Port port) {
    g_wifi_port = port;
    if (g_wifi_port == ILLEGAL_PORT) return;

    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        bool isOn = proxy->getProperty("WirelessEnabled").onInterface(NM_IFACE).get<bool>();
        std::string msg = isOn ? "WIFI_POWER:ON" : "WIFI_POWER:OFF";
        Dart_CObject obj;
        obj.type = Dart_CObject_kString;
        obj.value.as_string = const_cast<char*>(msg.c_str());
        Dart_PostCObject_DL(g_wifi_port, &obj);
    } catch (...) {}
}

// function:register_reload_port — stores the Dart receive port for reload_and_connect results. calls: none.
extern "C" __attribute__((visibility("default"))) void register_reload_port(Dart_Port port) {
    g_reload_port = port;
}

// function:enable_wifi — turns the WiFi radio on by setting WirelessEnabled true via NetworkManager. calls: sdbus::createSystemBusConnection, proxy->setProperty.
extern "C" __attribute__((visibility("default"))) bool enable_wifi() {
    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        proxy->setProperty("WirelessEnabled").onInterface(NM_IFACE).toValue(true);
        return true;
    } catch (...) {
        return false;
    }
}

// function:disable_wifi — turns the WiFi radio off by setting WirelessEnabled false via NetworkManager. calls: sdbus::createSystemBusConnection, proxy->setProperty.
extern "C" __attribute__((visibility("default"))) bool disable_wifi() {
    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        proxy->setProperty("WirelessEnabled").onInterface(NM_IFACE).toValue(false);
        return true;
    } catch (...) {
        return false;
    }
}

// function:get_wifi_status — returns the current WiFi radio power state (1=on, 0=off, -1=error) by reading WirelessEnabled from NetworkManager. calls: sdbus::createSystemBusConnection, proxy->getProperty.
extern "C" __attribute__((visibility("default"))) int get_wifi_status() {
    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        bool isOn = proxy->getProperty("WirelessEnabled").onInterface(NM_IFACE).get<bool>();
        return isOn ? 1 : 0;
    } catch (...) {
        return -1;
    }
}

// function:disconnect_wifi — disconnects the currently active connection without turning off the WiFi radio, by calling DeactivateConnection on NetworkManager with the PrimaryConnection path. calls: sdbus::createSystemBusConnection, proxy->getProperty, proxy->callMethod.
extern "C" __attribute__((visibility("default"))) bool disconnect_wifi() {
    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        sdbus::ObjectPath activePath = proxy->getProperty("PrimaryConnection").onInterface(NM_IFACE).get<sdbus::ObjectPath>();
        if (activePath == "/" || activePath.empty()) return false;
        proxy->callMethod("DeactivateConnection").onInterface(NM_IFACE).withArguments(activePath);
        return true;
    } catch (...) {
        return false;
    }
}

// function:toggle_wifi — flips wifi radio: if currently on, turns it off; if off, turns it on. calls: get_wifi_status, enable_wifi, disable_wifi.
extern "C" __attribute__((visibility("default"))) void toggle_wifi() {
    if (get_wifi_status() == 1) {
        disable_wifi();
    } else {
        enable_wifi();
    }
}

// function:get_wifi_connected — returns 1 if currently connected to any network (PrimaryConnection is set), 0 otherwise. calls: sdbus::createSystemBusConnection, proxy->getProperty.
extern "C" __attribute__((visibility("default"))) int get_wifi_connected() {
    try {
        auto connection = sdbus::createSystemBusConnection();
        auto proxy = sdbus::createProxy(*connection, sdbus::ServiceName{NM_SERVICE}, sdbus::ObjectPath{NM_PATH});
        sdbus::ObjectPath path = proxy->getProperty("PrimaryConnection").onInterface(NM_IFACE).get<sdbus::ObjectPath>();
        return (path != "/" && !path.empty()) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// function:get_latest_wifi_event — pops and returns the oldest WiFi event string from the queue, or an empty string if the queue is empty. calls: none.
extern "C" __attribute__((visibility("default"))) const char* get_latest_wifi_event() {
    static char reply[256];
    std::lock_guard<std::mutex> lock(wifi_event_mutex);
    if (!wifi_event_queue.empty()) {
        strncpy(reply, wifi_event_queue.front().c_str(), sizeof(reply) - 1);
        reply[sizeof(reply) - 1] = '\0';
        wifi_event_queue.pop();
    } else {
        reply[0] = '\0';
    }
    return reply;
}

// function:start_wifi_notifications — launches a background thread that shells out to
// dbus-monitor watching NetworkManager's PrimaryConnection changes. On any such line, it
// re-checks the real current wifi state via get_wifi_connected() and pushes
// WIFI_CONNECTED/WIFI_DISCONNECTED to Dart. On disconnect, also restarts the screamer.
// calls: popen, get_wifi_connected, bm_start_screamer, push_log.
static bool g_wifi_monitor_running = false;
extern "C" __attribute__((visibility("default"))) bool start_wifi_notifications() {
    if (g_wifi_monitor_running) return true;
    g_wifi_monitor_running = true;

    std::thread([]() {
        try {
            const char* cmd =
                "dbus-monitor --system \"type='signal',path='/org/freedesktop/NetworkManager',"
                "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'\" "
                "2>/dev/null | grep --line-buffered PrimaryConnection";

            FILE* pipe = popen(cmd, "r");
            if (!pipe) {
                push_log("stopped: reason=popen failed");
                g_wifi_monitor_running = false;
                return;
            }

            char line[512];
            int lastConnected = -1; // -1 = unknown yet, forces first real state to log
            while (fgets(line, sizeof(line), pipe)) {
                int connected = get_wifi_connected();
                if (connected == lastConnected) continue; // no real change, skip spam
                lastConnected = connected;

                std::string msg = (connected == 1) ? "WIFI_CONNECTED" : "WIFI_DISCONNECTED";

                {
                    std::lock_guard<std::mutex> lock(wifi_event_mutex);
                    wifi_event_queue.push(msg);
                }
                if (g_wifi_port != ILLEGAL_PORT) {
                    Dart_CObject obj;
                    obj.type = Dart_CObject_kString;
                    obj.value.as_string = const_cast<char*>(msg.c_str());
                    Dart_PostCObject_DL(g_wifi_port, &obj);
                }

                push_log(connected == 1 ? "📶 wifi connected" : "📡 wifi disconnected");

                if (connected != 1) {
                    g_admin_connected = false;
                    
                    clipboard_watcher_reset();
                }
            }

            pclose(pipe);
            push_log("stopped: reason=pipe closed (dbus-monitor exited)");
            g_wifi_monitor_running = false;
        } catch (const std::exception& e) {
            push_log(("stopped: reason=" + std::string(e.what())).c_str());
            g_wifi_monitor_running = false;
        } catch (...) {
            push_log("stopped: reason=unknown exception");
            g_wifi_monitor_running = false;
        }
    }).detach();

    return true;
}
// function:stop_wifi_notifications — sets the monitor running flag to false, causing the monitor thread to exit its loop and release the proxy. calls: none (sets flag).
extern "C" __attribute__((visibility("default"))) bool stop_wifi_notifications() {
    g_wifi_monitor_running = false;
    return true;
}

// forward declaration from logs.cc 📋
extern "C" void push_log(const char* entry);
// forward declaration from password_manager.cc 🔐
extern "C" int pm_get_full_hash(char* outBuf, int bufSize);

// forward declaration from daemon_manager.cc 🔗
extern "C" bool daemon_check();
// forward declaration from Loader.cc 🔗
extern "C" bool kill_localblaster();
// forward declaration from ReceiverCheck.cc 🔗
extern "C" void receiver_check_ensure_file();
// forward declaration from DaemonSocketManager.cc 🔗
extern "C" bool daemon_socket_send_command(const char* msg);

// function:find_ssid_picker_path — resolves the folder this binary lives in via
// /proc/self/exe, then appends /ssid_picker — same bundle-dir trick daemon_manager.cc
// uses to find LocalBlaster. calls: readlink.
static std::string find_ssid_picker_path() {
    char selfPath[4096];
    ssize_t len = readlink("/proc/self/exe", selfPath, sizeof(selfPath) - 1);
    if (len == -1) return "";
    selfPath[len] = '\0';
    std::string selfDir(selfPath);
    size_t slash = selfDir.find_last_of('/');
    if (slash != std::string::npos) selfDir = selfDir.substr(0, slash);
    return selfDir + "/ssid_picker";
}

// function:launch_ssid_picker — clears any stale /tmp/ssid_choice.txt, launches ssid_picker
// with each Admin SSID as a quoted arg, blocks until the picker window closes, then reads
// back the chosen SSID. returns empty string if nothing was picked. calls: system, ifstream.
static std::string launch_ssid_picker(const std::vector<std::string>& adminSsids) {
    const char* choiceFile = "/tmp/ssid_choice.txt";
    remove(choiceFile);

    std::string pickerPath = find_ssid_picker_path();
    if (pickerPath.empty()) return "";

    std::string cmd = "'" + pickerPath + "'";
    for (const auto& ssid : adminSsids) {
        cmd += " '" + ssid + "'";
    }
    system(cmd.c_str());

    std::ifstream in(choiceFile);
    if (!in.is_open()) return "";
    std::string choice;
    std::getline(in, choice);
    in.close();
    return choice;
}

// function:scan_once — runs nmcli to rescan and list WiFi SSIDs, collects all SSIDs and Admin- matches. calls: popen, pclose.
extern "C" __attribute__((visibility("default"))) void scan_once(std::vector<std::string>& outSsids, std::vector<std::string>& outAdminSsids) {
    outSsids.clear();
    outAdminSsids.clear();

    system("nmcli device wifi rescan 2>/dev/null");
    std::this_thread::sleep_for(std::chrono::seconds(3));

    FILE* pipe = popen("nmcli -t -f SSID device wifi list 2>/dev/null", "r");
    if (!pipe) return;

    char line[256];
    while (fgets(line, sizeof(line), pipe)) {
        std::string ssid(line);
        while (!ssid.empty() && (ssid.back() == '\n' || ssid.back() == '\r')) ssid.pop_back();
        if (ssid.empty()) continue;
        outSsids.push_back(ssid);
        if (ssid.find("Admin-") == 0) outAdminSsids.push_back(ssid);
    }
    pclose(pipe);
}

static std::string get_current_ssid();

// function:get_current_ssid_c — C-callable wrapper around get_current_ssid, returns the active SSID (or empty string if none) in a static buffer. calls: get_current_ssid.
extern "C" __attribute__((visibility("default"))) const char* get_current_ssid_c() {
    static char buf[256];
    buf[0] = '\0';
    std::string ssid = get_current_ssid();
    if (!ssid.empty()) {
        strncpy(buf, ssid.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
    }
    return buf;
}

// function:get_current_ssid — asks nmcli which SSID is the active connection right now, returns empty string if none. calls: popen, pclose.
static std::string get_current_ssid() {
    FILE* pipe = popen("nmcli -t -f active,ssid device wifi list 2>/dev/null", "r");
    if (pipe == nullptr) return "";
    char line[256];
    std::string result;
    while (fgets(line, sizeof(line), pipe) != nullptr) {
        std::string entry(line);
        while (!entry.empty() && (entry.back() == '\n' || entry.back() == '\r')) entry.pop_back();
        if (entry.rfind("yes:", 0) == 0) {
            result = entry.substr(4);
            break;
        }
    }
    pclose(pipe);
    return result;
}

// function:connect_to_ssid — runs nmcli device wifi connect with the given ssid and password, confirms via get_wifi_connected. calls: system, get_wifi_connected.
static bool connect_to_ssid(const std::string& ssid, const std::string& password) {
    std::string cmd = "nmcli device wifi connect '" + ssid + "' password '" + password + "' 2>/dev/null";
    int result = system(cmd.c_str());
    std::this_thread::sleep_for(std::chrono::seconds(2));
    return result == 0 && get_wifi_connected() == 1;
}

// function:wifi_check_and_connect — Dart-facing entry point. just kicks the unified auto-connect loop. calls: start_auto_connect_loop.
extern "C" __attribute__((visibility("default"))) void wifi_check_and_connect() {
    // disabled — auto scan loop removed, only manual button scans
}

// function:push_reload_result — pushes RELOAD_OK or RELOAD_FAIL to Dart via g_reload_port. calls: Dart_PostCObject_DL.
static void push_reload_result(bool ok) {
    if (g_reload_port == ILLEGAL_PORT) return;
    std::string msg = ok ? "RELOAD_OK" : "RELOAD_FAIL";
    Dart_CObject obj;
    obj.type = Dart_CObject_kString;
    obj.value.as_string = const_cast<char*>(msg.c_str());
    Dart_PostCObject_DL(g_reload_port, &obj);
}

// function:reload_and_connect_worker — scans for Admin- SSIDs. 0 found -> fail. 1 found ->
// construct password + connect directly. 2+ found -> launch ssid_picker, use its choice.
// pushes RELOAD_OK/RELOAD_FAIL to Dart when done. calls: scan_once, pm_get_full_hash,
// construct, connect_to_ssid, launch_ssid_picker, push_log, push_reload_result.
static void reload_and_connect_worker() {
    push_log("🔄 Reload — scanning for Admin hotspot...");

    std::vector<std::string> ssids, adminSsids;
    scan_once(ssids, adminSsids);

    if (adminSsids.empty()) {
        push_log("❌ Reload — no Admin SSID found");
        push_reload_result(false);
        return;
    }

    std::string targetSsid;
    if (adminSsids.size() == 1) {
        targetSsid = adminSsids[0];
    } else {
        push_log("🔀 Reload — multiple Admin SSIDs found, opening picker...");
        targetSsid = launch_ssid_picker(adminSsids);
        if (targetSsid.empty()) {
            push_log("❌ Reload — no SSID chosen from picker");
            push_reload_result(false);
            return;
        }
    }

    char hashBuf[129] = {};
    if (pm_get_full_hash(hashBuf, sizeof(hashBuf)) != 1) {
        push_log("❌ Reload — cannot derive password, no master hash");
        push_reload_result(false);
        return;
    }
    std::string fullHash(hashBuf);

    std::string password = construct(fullHash, targetSsid);
    push_log(("🔑 Reload — connecting to " + targetSsid + "...").c_str());

    bool ok = connect_to_ssid(targetSsid, password);
    if (ok) {
        g_admin_connected = true;
        push_log(("✅ Reload — connected to " + targetSsid).c_str());
        Notification::post(("WiFi Connected: " + targetSsid).c_str());
    } else {
        push_log(("❌ Reload — tried password: " + password + " — failed to connect to " + targetSsid).c_str());
    }
    push_reload_result(ok);
}

// function:reload_and_connect — Dart-facing entry point. Spawns worker on background thread and detaches, so FFI call returns instantly. calls: reload_and_connect_worker.
extern "C" __attribute__((visibility("default"))) void reload_and_connect() {
    std::thread(reload_and_connect_worker).detach();
}

// flag — rest state until someone calls start_auto_connect_loop, then true while
// the loop is actively running, back to false once it connects successfully 🚩
bool g_wifi_loop_active = false;

// public flag — tracks our own last-known Admin- connection state, default disconnected 🚩
bool g_admin_connected = false;

// function:set_admin_connected — lets other files (like my_application.cc on startup) set our admin-connected flag directly. calls: none.
extern "C" __attribute__((visibility("default"))) void set_admin_connected(bool connected) {
    g_admin_connected = connected;
}

// function:is_admin_connected — lets other files (like the screamer button) check our admin-connected flag directly. calls: none.
extern "C" __attribute__((visibility("default"))) bool is_admin_connected() {
    return g_admin_connected;
}

// function:start_auto_connect_loop — checks g_wifi_loop_active first: if already running,
// returns "already enabled" and does nothing. otherwise flips the flag true, kicks off
// auto_connect_loop_worker on a detached background thread, returns "started" immediately.
// calls: auto_connect_loop_worker.
extern "C" __attribute__((visibility("default"))) const char* start_auto_connect_loop() {
    return "disabled";
}