// VideoManager.cc — vd:cn / vd:sn / vd:cs handler. Spawns phoneview daemon
// (standalone GTK3+ffmpeg viewer) instead of decoding in-process. One video
// daemon at a time; snapshot spawns image daemon only if no video daemon
// running. vd:cs kills video daemon. Binary lives at <selfdir>/phoneview or
// <selfdir>/../runner/phoneview.
#include "VideoManager.h"
#include <string>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>

static std::atomic<pid_t> g_videoPid{-1};
static std::atomic<pid_t> g_imagePid{-1};
static std::mutex g_spawnMutex;

// function:find_phoneview_path — resolves <selfdir>/phoneview, falls back to <selfdir>/../runner/phoneview. empty on miss. calls: readlink, access.
static std::string find_phoneview_path() {
    char selfPath[4096];
    ssize_t len = readlink("/proc/self/exe", selfPath, sizeof(selfPath) - 1);
    if (len == -1) return "";
    selfPath[len] = '\0';
    std::string selfDir(selfPath);
    size_t slash = selfDir.find_last_of('/');
    if (slash != std::string::npos) selfDir = selfDir.substr(0, slash);

    std::string cand1 = selfDir + "/phoneview";
    if (access(cand1.c_str(), X_OK) == 0) return cand1;

    std::string cand2 = selfDir + "/../runner/phoneview";
    if (access(cand2.c_str(), X_OK) == 0) return cand2;

    return "";
}

// function:kill_pid_ref — SIGTERM pid in ref if > 0, waitpid non-blocking, set -1. calls: kill, waitpid.
static void kill_pid_ref(std::atomic<pid_t>& pidRef) {
    pid_t pid = pidRef.exchange(-1);
    if (pid > 0) {
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, WNOHANG);
    }
}

// function:spawn_one — fork+exec phoneview <mode> <codec> <block>. returns child pid or -1. calls: fork, execl, _exit.
static pid_t spawn_one(const char* mode, const char* codec, const char* block, const char* frameId) {
    std::string path = find_phoneview_path();
    if (path.empty()) {
        fprintf(stderr, "[VideoManager] phoneview binary not found\n");
        return -1;
    }
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        if (frameId) execl(path.c_str(), "phoneview", mode, codec, block, frameId, (char*)nullptr);
        else execl(path.c_str(), "phoneview", mode, codec, block, (char*)nullptr);
        _exit(127);
    }
    return p;
}

extern "C" {

// function:video_manager_handle_cn — vd:cn stream start. kill old video daemon, spawn fresh. calls: kill_pid_ref, spawn_one.
__attribute__((visibility("default"))) void video_manager_handle_cn(const char* payload) {
    (void)payload;
    std::lock_guard<std::mutex> lock(g_spawnMutex);
    kill_pid_ref(g_videoPid);
    pid_t p = spawn_one("video", "h265", "vd_stream_in", nullptr);
    if (p > 0) g_videoPid = p;
}

// function:video_manager_handle_sn — vd:sn one-shot. no-op if video daemon running (renders snapshot anyway). else spawn image daemon. calls: kill_pid_ref, spawn_one.
__attribute__((visibility("default"))) void video_manager_handle_sn(const char* payload) {
    std::lock_guard<std::mutex> lock(g_spawnMutex);
    if (g_videoPid.load() > 0) return;
    kill_pid_ref(g_imagePid);

    std::string frameIdStr;
    if (payload) {
        std::string p(payload);
        size_t open = p.find('[');
        size_t close = p.find(']', open);
        if (open != std::string::npos && close != std::string::npos && close > open) {
            frameIdStr = p.substr(open + 1, close - open - 1);
        }
    }

    pid_t p = spawn_one("image", "h265", "vd_stream_in", frameIdStr.empty() ? nullptr : frameIdStr.c_str());
    if (p > 0) g_imagePid = p;
}

// function:video_manager_handle_cs — vd:cs stream stop. kill video daemon only. calls: kill_pid_ref.
__attribute__((visibility("default"))) void video_manager_handle_cs(const char* payload) {
    (void)payload;
    std::lock_guard<std::mutex> lock(g_spawnMutex);
    kill_pid_ref(g_videoPid);
}

// function:video_manager_register_port — no-op stub kept for FFI safety. calls: nothing.
__attribute__((visibility("default"))) void video_manager_register_port(Dart_Port port) {
    (void)port;
}

} // extern "C"