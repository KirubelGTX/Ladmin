// AdbManager.cc — owns every ADB device operation: listing, connect, disconnect (yeet), oblivion.
// Every adb call runs on a throwaway thread dropped to uid 1000 (raw syscall, not glibc setuid,
// so only that thread drops — main stays uid0); thread dies after returning output to main.
// protocol.cc forwards cm:adb list_request/connect_request/yeet/oblivion here, nothing parsed there.
#include "AdbManager.h"
#include "Notification.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sstream>
#include <vector>
#include <thread>
#include <unistd.h>
#include <sys/syscall.h>
#include <pwd.h>

// forward-declare send_packet from layer2_engine.cc 🔗
extern "C" bool send_packet(const char* message);

// forward-declare push_log from logs.cc 🗂️
extern "C" void push_log(const char* entry);

// function:strip_brackets — removes literal '[' and ']' chars from a target string. calls: nothing.
static std::string strip_brackets(const std::string& s) {
    std::string out;
    for (char c : s) if (c != '[' && c != ']') out += c;
    return out;
}

// function:run_adb_as_uid1000 — runs cmd on a throwaway thread dropped to uid 1000 via raw syscall (only that thread drops), with HOME set to uid1000's real home so adb doesn't touch /root. captures stdout, joins, returns it. calls: getpwuid_r, syscall, popen.
static std::string run_adb_as_uid1000(const std::string& cmd) {
    std::string output;
    std::thread worker([&]() {
        syscall(SYS_setresgid, 1000, 1000, 1000); // group first — dropping uid first would block this
        syscall(SYS_setresuid, 1000, 1000, 1000); // only this thread's creds change, not the process
        struct passwd pwBuf;
        struct passwd* pw = nullptr;
        char pwStrBuf[4096];
        getpwuid_r(1000, &pwBuf, pwStrBuf, sizeof(pwStrBuf), &pw);
        std::string home = pw ? pw->pw_dir : "";
        std::string fullCmd = home.empty() ? cmd : ("HOME=" + home + " " + cmd);
        FILE* pipe = popen(fullCmd.c_str(), "r");
        if (pipe) {
            char buf[256];
            while (fgets(buf, sizeof(buf), pipe)) output += buf;
            pclose(pipe);
        }
    });
    worker.join(); // main thread waits here, stays uid0 the whole time
    return output;
}

// function:adb_list_devices — runs "adb devices" (uid1000 thread), builds device_count reply, sends + logs it. calls: run_adb_as_uid1000, send_packet, push_log, Notification::post.
void adb_list_devices() {
    push_log("📱 ADB DEVICES requested");
    std::string adbOut = run_adb_as_uid1000("adb devices");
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
    for (size_t i = 0; i < serials.size(); ++i) reply += (i == 0 ? ":" : ",") + serials[i];
    send_packet(reply.c_str());
    push_log(("📱 ADB response → " + reply).c_str());
    Notification::post(reply.c_str());
}

// function:adb_connect — strips brackets, runs "adb connect <target>" (uid1000 thread), logs output + notifies. calls: strip_brackets, run_adb_as_uid1000, push_log, Notification::post.
void adb_connect(const std::string& target) {
    std::string clean = strip_brackets(target);
    push_log(("📡 ADB IP: " + clean).c_str());
    Notification::post(clean.c_str());
    std::string output = run_adb_as_uid1000("adb connect " + clean);
    if (!output.empty()) push_log(("📡 adb connect → " + output).c_str());
}

// function:adb_yeet — strips brackets, runs "adb disconnect <target>" (uid1000 thread), logs output. calls: strip_brackets, run_adb_as_uid1000, push_log.
void adb_yeet(const std::string& target) {
    std::string clean = strip_brackets(target);
    std::string output = run_adb_as_uid1000("adb disconnect " + clean);
    push_log(("🗑️ Yeet → " + clean + (output.empty() ? "" : (" → " + output))).c_str());
}

// function:adb_oblivion — special case: stays uid0, no thread-drop. runs "killall -9 adb" directly. calls: push_log.
void adb_oblivion() {
    push_log("☠️ Oblivion — killall -9 adb");
    system("killall -9 adb");
}