// DaemonSocketManager.cc — owns the REAL unix domain socket connections to
// LocalBlaster (command + message) for Ladmin PC side. Ported from
// Android's DaemonSocketManager.cc (JNI version) — same socket paths, same
// connect/send/receive logic, but no JNI: incoming message-socket data goes
// straight into protocol_handle() instead of calling back into Kotlin.
// No Flutter, no Dart UI logic — pure C++ socket plumbing only. 🧠
#include <string>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <atomic>
#include <chrono>
#include <mutex>
#include <condition_variable>

#define SOCKET_DIR "/data/admin/LocalBlaster"
#define COMMAND_SOCKET_PATH SOCKET_DIR "/command"
#define MESSAGE_SOCKET_PATH SOCKET_DIR "/message"

// forward declaration from protocol.cc 🔗 — incoming message-socket data is
// treated exactly like an incoming phone message, same as file_watcher.cc did
extern bool protocol_handle(const std::string& text);

// forward declaration from Loader.cc 🔗
extern "C" bool kill_localblaster();

// forward declaration from within this file 🔗
extern "C" bool daemon_socket_is_connected();

// forward declaration from logs.cc 📋
extern "C" __attribute__((visibility("default"))) void push_log(const char* entry);

// fd:g_messageFd / g_commandFd — the two live socket fds, -1 when not connected 🔌
static std::atomic<int> g_messageFd{-1};
static std::atomic<int> g_commandFd{-1};
// g_connected — reflects whether both fds are live
static std::atomic<bool> g_connected(false);
// g_connectMutex — serializes supervisor connects + teardowns
static std::mutex g_connectMutex;
// g_supervisorStarted — one-time guard for supervisor thread
static std::atomic<bool> g_supervisorStarted{false};
// g_commandPathMutex / g_commandPathCv / g_enterPathReceived — used to signal when daemon asks "enter path" 📋
static std::mutex g_commandPathMutex;
static std::condition_variable g_commandPathCv;
static bool g_enterPathReceived = false;

// function:dir_has_entries — opens SOCKET_DIR and checks whether it contains
// BOTH "command" and "message" entries. calls: opendir, readdir, closedir.
static bool dir_has_entries() {
    DIR* d = opendir(SOCKET_DIR);
    if (!d) return false;

    bool hasCommand = false;
    bool hasMessage = false;
    struct dirent* entry;
    while ((entry = readdir(d)) != nullptr) {
        if (strcmp(entry->d_name, "command") == 0) hasCommand = true;
        if (strcmp(entry->d_name, "message") == 0) hasMessage = true;
    }
    closedir(d);
    return hasCommand && hasMessage;
}

// function:connect_one — opens a raw AF_UNIX socket and connects to the given
// filesystem path. returns the fd, or -1 on failure. calls: socket, connect.
static int connect_one(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        close(fd);
        return -1;
    }
    return fd;
}

// function:write_raw — writes the payload bytes straight through to the given
// fd, no length header, no changes. used for the command socket, which
// speaks plain text with the daemon. calls: write.
static bool write_raw(int fd, const char* data, size_t len) {
    if (fd == -1) return false;
    size_t totalWritten = 0;
    while (totalWritten < len) {
        ssize_t written = write(fd, data + totalWritten, len - totalWritten);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) return false;
        totalWritten += written;
    }
    return true;
}

// function:pusher — single passthrough for all log pushes in this file. if the
// connected message appears twice within 2 seconds (and no hard_check is already
// in flight), waits 2s then calls hard_check once. the connect log produced by
// that hard_check's own reconnect is treated as a fresh baseline, never re-triggering.
// calls: push_log, hard_check, std::this_thread::sleep_for.
static void pusher(const std::string& entry) {
    static std::chrono::steady_clock::time_point lastConnectedTime;
    static bool firstConnected = false;
    static std::atomic<bool> hardCheckInFlight(false);

    push_log(entry.c_str());

    if (entry == "🔌 DaemonSocketManager: connected to LocalBlaster") {
        if (hardCheckInFlight.load()) {
            // this "connected" is our own hard_check's reconnect — reset baseline, do not re-trigger
            lastConnectedTime = std::chrono::steady_clock::now();
            firstConnected = true;
            hardCheckInFlight.store(false);
            return;
        }
        auto now = std::chrono::steady_clock::now();
        if (firstConnected && (now - lastConnectedTime) <= std::chrono::seconds(2)) {
            pusher("🔌 DaemonSocketManager: duplicate connect detected — running kill_localblaster in 2s...");
            hardCheckInFlight.store(true);
            std::this_thread::sleep_for(std::chrono::seconds(2));
            kill_localblaster();
            firstConnected = false;
        } else {
            firstConnected = true;
            lastConnectedTime = now;
        }
    }
}

// function:receive_loop_raw — background thread reused for BOTH message and
// command sockets. does ONE read() per loop of whatever bytes are available
// right now, and hands them straight to protocol_handle(), no header
// parsing, no newline wait, no addition or subtraction. on close, marks its
// own fd dead and clears g_connected so a future connect_all can reconnect.
// calls: read, protocol_handle, pusher.
static void receive_loop_raw(int fd, const char* label, bool useProtocol, std::atomic<int>* fdPtr) {
    char buf[2048];
    std::string streamBuffer;

    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n <= 0) {
            pusher(std::string("🔌 DaemonSocketManager: ") + label + " socket closed");
            if (fdPtr != nullptr) {
                int expected = fd;
                fdPtr->compare_exchange_strong(expected, -1);
            }
            close(fd);
            g_connected.store(false);
            break;
        }
        buf[n] = '\0';
        streamBuffer.append(buf, n);

        // Frame line-based socket streams correctly on the client receiver end
        size_t pos;
        while ((pos = streamBuffer.find('\n')) != std::string::npos) {
            std::string msg = streamBuffer.substr(0, pos);
            streamBuffer.erase(0, pos + 1);

            if (!msg.empty() && msg.back() == '\r') {
                msg.pop_back();
            }
            if (msg.empty()) continue;

            if (useProtocol) {
                // message socket — run through protocol first, only log if protocol didn't handle it
                if (!protocol_handle(msg)) {
                    pusher(std::string("📋 ") + label + ": " + msg);
                }
            } else {
                // command socket — check enter path and state transitions on client side
                if (msg.find("enter path") != std::string::npos) {
                    {
                        std::lock_guard<std::mutex> lock(g_commandPathMutex);
                        g_enterPathReceived = true;
                    }
                    g_commandPathCv.notify_all();
                }
                pusher(std::string("📋 ") + label + ": " + msg);
            }
        }

        // Handle binary or raw unbuffered message socket frames
        if (useProtocol && !streamBuffer.empty() && streamBuffer.find('\n') == std::string::npos) {
            if (!protocol_handle(streamBuffer)) {
                pusher(std::string("📋 ") + label + ": " + streamBuffer);
            }
            streamBuffer.clear();
        }
    }
}

// function:daemon_socket_wait_for_sockets — sleeps 500ms then checks
// dir_has_entries, retries up to 5 total attempts. calls: dir_has_entries, usleep.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_wait_for_sockets() {
    for (int attempt = 0; attempt < 5; attempt++) {
        usleep(500000); // 500ms
        if (dir_has_entries()) return true;
    }
    return false;
}

// function:supervisorLoop — persistent background thread. keeps both LocalBlaster
// sockets alive forever: watchdog when both live, tears down when either dead,
// waits for socket files (3s retry), connects both (3s retry on fail), spawns
// receive threads on success. never gives up. calls: dir_has_entries, connect_one,
// receive_loop_raw, pusher.
static void supervisorLoop() {
    while (true) {
        // fast path — both alive, sleep and re-check
        if (g_messageFd.load() != -1 && g_commandFd.load() != -1) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }

        // tear down any stale fds
        {
            std::lock_guard<std::mutex> lock(g_connectMutex);
            int m = g_messageFd.exchange(-1);
            if (m != -1) shutdown(m, SHUT_RDWR);
            int c = g_commandFd.exchange(-1);
            if (c != -1) shutdown(c, SHUT_RDWR);
            g_connected.store(false);
        }

        // wait for both socket files to appear
        while (!dir_has_entries()) {
            pusher("⏳ DaemonSocketManager: sockets missing — retrying in 3s");
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }

        // connect both under mutex
        int newM = -1, newC = -1;
        {
            std::lock_guard<std::mutex> lock(g_connectMutex);
            if (g_messageFd.load() != -1 || g_commandFd.load() != -1) {
                continue; // somebody beat us, restart loop
            }
            newM = connect_one(MESSAGE_SOCKET_PATH);
            newC = connect_one(COMMAND_SOCKET_PATH);
            if (newM != -1 && newC != -1) {
                g_messageFd.store(newM);
                g_commandFd.store(newC);
            } else {
                if (newM != -1) close(newM);
                if (newC != -1) close(newC);
                newM = newC = -1;
            }
        }

        if (newM != -1 && newC != -1) {
            std::thread(receive_loop_raw, newM, "message", true, &g_messageFd).detach();
            std::thread(receive_loop_raw, newC, "command", false, &g_commandFd).detach();
            g_connected.store(true);
            pusher("🔌 DaemonSocketManager: connected to LocalBlaster");
        } else {
            pusher("❌ DaemonSocketManager: connect failed — retrying in 3s");
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }
    }
}

// function:daemon_socket_connect_all — spawns supervisor thread once (idempotent),
// returns whether both sockets are currently live. supervisor owns all
// connect/reconnect logic from there. calls: daemon_socket_is_connected,
// std::thread.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_connect_all() {
    if (!g_supervisorStarted.exchange(true)) {
        std::thread(supervisorLoop).detach();
    }
    return daemon_socket_is_connected();
}

// function:daemon_socket_is_connected — reports whether both fds are
// currently live. calls: nothing.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_is_connected() {
    return g_messageFd.load() != -1 && g_commandFd.load() != -1;
}

// function:daemon_socket_reset_and_clean — resets fds to -1 and g_connected back to
// false (so a future connect_all can reconnect), and deletes the command/message
// socket files off disk. does NOT close the fds first. calls: unlink.
extern "C" __attribute__((visibility("default"))) void daemon_socket_reset_and_clean() {
    std::lock_guard<std::mutex> lock(g_connectMutex);
    int m = g_messageFd.exchange(-1);
    if (m != -1) shutdown(m, SHUT_RDWR);
    int c = g_commandFd.exchange(-1);
    if (c != -1) shutdown(c, SHUT_RDWR);
    g_connected.store(false);
    unlink(COMMAND_SOCKET_PATH);
    unlink(MESSAGE_SOCKET_PATH);
    pusher("🔌 DaemonSocketManager: reset and cleaned up socket files");
}

// function:daemon_socket_send_message — writes bytes on the current message fd.
// returns false if fd is dead — supervisor reconnects in ≤1s. calls: write_raw.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_send_message(const char* message) {
    size_t len = strlen(message);
    int fd = g_messageFd.load();
    if (fd == -1) return false;
    return write_raw(fd, message, len);
}

// function:daemon_socket_send_command — writes one framed command line on the
// current command fd. returns false if fd is dead — supervisor reconnects in ≤1s.
// calls: write_raw.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_send_command(const char* message) {
    std::string framed = std::string(message) + "\n";
    int fd = g_commandFd.load();
    if (fd == -1) return false;
    return write_raw(fd, framed.c_str(), framed.size());
}

// function:daemon_socket_wait_for_enter_path — waits up to timeout_ms for the
// daemon to reply "enter path" on the command socket. resets flag before waiting.
// calls: std::condition_variable::wait_for.
extern "C" __attribute__((visibility("default"))) bool daemon_socket_wait_for_enter_path(int timeout_ms) {
    std::unique_lock<std::mutex> lock(g_commandPathMutex);
    g_enterPathReceived = false;
    return g_commandPathCv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [] { return g_enterPathReceived; });
}