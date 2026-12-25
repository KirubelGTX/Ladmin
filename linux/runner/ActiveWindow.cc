// ActiveWindow.cc — holds the phone's currently active app/window package name
// for Ladmin PC side. protocol.cc calls active_window_handle() every time a
// cm:AC packet arrives from Android. now also extracts the frameId from the
// payload (appName:packageName:frameId), waits on LocalBlaster's command
// socket for FRAME_ARRIVED: video <frameId>, then grabs the icon PNG bytes
// from video_stream_in via CASHMEM and pushes them to Dart via a second port. 🧠
#include "ActiveWindow.h"
#include "NotificationHistory.h"
#include <string>
#include <thread>

#include <atomic>
#include <mutex>
#include <cstring>
#include <vector>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define DAEMON_CMD_SOCKET  "/data/admin/LocalBlaster/command"
#define CASHMEM_SOCKET     "/data/admin/SMD/command"
#define VIDEO_IN_BLOCK     "video_stream_in"
#define STREAM_HEADER_SIZE 8

// g_phoneActiveWindow — holds the last known active window payload 📱
static std::string g_phoneActiveWindow = "no data";

// g_activeWindowPort — Dart's live text-update port 🔌
static Dart_Port g_activeWindowPort = ILLEGAL_PORT;

// g_iconPort — Dart's live icon-bytes port 🖼️
static Dart_Port g_iconPort = ILLEGAL_PORT;

// g_wantedFrameId — the frameId we're currently waiting to grab 🎯
// g_lastArrivedFrameId — the most recent frameId the daemon told us has fully arrived 📥
static std::atomic<uint32_t> g_wantedFrameId{0};
static std::atomic<uint32_t> g_lastArrivedFrameId{0};
static std::mutex g_iconPostMutex; // keeps "which icon is wanted" + posting in step 🔒

// g_videoInPtr/g_videoInSize — video_stream_in mmapped ONCE at first use and kept forever,
// no more repeated CASHMEM connect/give/mmap/close per frame grab 🗺️
static void* g_videoInPtr = nullptr;
static size_t g_videoInSize = 0;
static std::atomic<bool> g_videoInMapped{false};

// function:cashmem_get_fd — connects to CASHMEM, sends "give <name>",
// receives real fd via SCM_RIGHTS. returns fd or -1 on failure.
// calls: socket, connect, send, recvmsg.
static int cashmem_get_fd(const char* name) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CASHMEM_SOCKET, sizeof(addr.sun_path) - 1);

    while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(sock);
        sleep(3);
        sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) return -1;
    }

    std::string cmd = std::string("give ") + name + "\n";
    send(sock, cmd.c_str(), cmd.size(), 0);

    char textbuf[256];
    struct iovec io;
    io.iov_base = textbuf;
    io.iov_len  = sizeof(textbuf) - 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));

    struct msghdr msg{};
    msg.msg_iov        = &io;
    msg.msg_iovlen     = 1;
    msg.msg_control    = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &msg, 0);
    close(sock);
    if (n <= 0) {
        sleep(3);
        sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(3); return -1; }
        while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock);
            sleep(3);
            sock = socket(AF_UNIX, SOCK_STREAM, 0);
            if (sock < 0) return -1;
        }
        std::string cmd2 = std::string("give ") + name + "\n";
        send(sock, cmd2.c_str(), cmd2.size(), 0);
        n = recvmsg(sock, &msg, 0);
        close(sock);
        if (n <= 0) return -1;
    }

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
        return -1;

    int fd = -1;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

// function:cashmem_stay_alive_loop — background thread. keeps a persistent
// connection to CASHMEM alive just to detect when it dies. on death, unmaps
// video_stream_in and clears the mapped flag so next grab remaps it. 🗺️
static void cashmem_stay_alive_loop() {
    while (true) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(3); continue; }

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, CASHMEM_SOCKET, sizeof(addr.sun_path) - 1);

        while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock);
            sleep(3);
            sock = socket(AF_UNIX, SOCK_STREAM, 0);
            if (sock < 0) { sock = -1; break; }
        }
        if (sock < 0) { sleep(3); continue; }

        // drain forever — recv returns 0 when CASHMEM dies 💀
        char drain[64];
        while (recv(sock, drain, sizeof(drain), 0) > 0) {}

        // CASHMEM died — unmap and clear so next grab remaps 🧹
        if (g_videoInMapped.load()) {
            munmap(g_videoInPtr, g_videoInSize);
            g_videoInPtr   = nullptr;
            g_videoInSize  = 0;
            g_videoInMapped.store(false);
        }
        close(sock);
        sleep(3);
    }
}

// function:ensure_video_in_mapped — maps video_stream_in ONCE and keeps it mapped
// forever. retries fd grab + mmap + size check until valid. starts stay-alive
// thread on first successful map. calls: cashmem_get_fd.
static bool ensure_video_in_mapped() {
    if (g_videoInMapped.load()) return true;

    // retry until we get a valid mapped fd 🔁
    while (true) {
        int fd = cashmem_get_fd(VIDEO_IN_BLOCK);
        if (fd < 0) { sleep(3); continue; }

        struct stat st{};
        if (fstat(fd, &st) != 0) { close(fd); sleep(3); continue; }

        void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) { sleep(3); continue; }

        if ((size_t)st.st_size < STREAM_HEADER_SIZE) {
            munmap(p, (size_t)st.st_size);
            sleep(3);
            continue;
        }

        g_videoInPtr  = p;
        g_videoInSize = (size_t)st.st_size;
        g_videoInMapped.store(true);

        // start stay-alive thread once on first successful map 🔥
        static bool stayAliveStarted = false;
        if (!stayAliveStarted) {
            stayAliveStarted = true;
            std::thread(cashmem_stay_alive_loop).detach();
        }
        return true;
    }
}

// function:grab_icon_frame — walks the already-mapped video_stream_in ring looking
// for a frame whose first 4 bytes match expectedId, pushes the raw PNG bytes
// (after stripping the 4-byte id prefix) to Dart via g_iconPort.
// calls: ensure_video_in_mapped, Dart_PostCObject_DL.
static void grab_icon_frame(uint32_t expectedId) {
    if (g_iconPort == ILLEGAL_PORT) return;
    if (!ensure_video_in_mapped()) return;
    static std::mutex grabMutex; // two threads can grab same icon, one at a time 🔒
    std::lock_guard<std::mutex> grabLock(grabMutex);

    uint8_t* base     = (uint8_t*)g_videoInPtr;
    size_t   ringSize = g_videoInSize - STREAM_HEADER_SIZE;
    uint8_t* ring     = base + STREAM_HEADER_SIZE;

    for (int attempt = 0; attempt < 20; attempt++) {
        uint32_t seqBefore = 0;
        memcpy(&seqBefore, base + 4, sizeof(uint32_t));
        if (seqBefore & 1) { usleep(500); continue; }

        uint32_t writePos = 0;
        memcpy(&writePos, base, sizeof(uint32_t));

        std::vector<uint8_t> found;
        bool foundIt = false;
        uint32_t foundPos = 0, foundLen = 0;

        uint32_t pos = 0;
        while (pos != writePos) {
            if (pos + 4 > ringSize) { pos = 0; if (pos == writePos) break; }
            uint32_t frameLen = 0;
            memcpy(&frameLen, ring + pos, sizeof(uint32_t));
            if (frameLen == 0 || frameLen > ringSize) break;
            pos += 4;
            if (pos + frameLen > ringSize) pos = 0;

            if (frameLen >= 4) {
                uint32_t thisId = 0;
                memcpy(&thisId, ring + pos, sizeof(uint32_t));
                if (thisId == expectedId) {
                    size_t pngLen = frameLen - 4;
                    found.assign(ring + pos + 4, ring + pos + 4 + pngLen);
                    foundIt = true;
                    foundPos = pos; foundLen = frameLen;
                    break;
                }
            }
            pos += frameLen;
            if (pos >= ringSize) pos = 0;
        }

        uint32_t seqAfter = 0;
        memcpy(&seqAfter, base + 4, sizeof(uint32_t));
        if (seqAfter != seqBefore) { usleep(500); continue; }

        if (foundIt) {
            memset(ring + foundPos, 0, foundLen); // copied safely, wipe this frame only (length + header stay) 🧽
            Dart_CObject obj;
            obj.type = Dart_CObject_kTypedData;
            obj.value.as_typed_data.type   = Dart_TypedData_kUint8;
            obj.value.as_typed_data.length = (intptr_t)found.size();
            obj.value.as_typed_data.values = found.data();
            std::lock_guard<std::mutex> postLock(g_iconPostMutex);
            if (expectedId == g_wantedFrameId.load()) Dart_PostCObject_DL(g_iconPort, &obj); // stale icon never shown 🚫
        }
        return;
    }
}

// function:icon_listener_loop — background thread. connects to LocalBlaster
// command socket, reads lines forever, when FRAME_ARRIVED: video <id> matches
// g_pendingFrameId, calls grab_icon_frame. retries every 3s on disconnect.
// calls: grab_icon_frame.
static void icon_listener_loop() {
    while (true) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(3); continue; }

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, DAEMON_CMD_SOCKET, sizeof(addr.sun_path) - 1);

        while (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock);
            sleep(3);
            sock = socket(AF_UNIX, SOCK_STREAM, 0);
            if (sock < 0) { sock = -1; break; }
        }
        if (sock < 0) { sleep(3); continue; }

        std::string buffer;
        char buf[512];
        while (true) {
            ssize_t n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) break;
            buffer.append(buf, n);

            size_t nl;
            while ((nl = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, nl);
                buffer.erase(0, nl + 1);

                const std::string prefix = "FRAME_ARRIVED: video ";
                if (line.find(prefix) != std::string::npos) {
                    std::string afterPrefix = line.substr(line.find(prefix) + prefix.size());
                    std::string idStr;
                    for (char c : afterPrefix) if (c >= '0' && c <= '9') idStr += c;
                    if (idStr.empty()) continue;

                    uint32_t arrivedId = (uint32_t)strtoul(idStr.c_str(), nullptr, 10);

                    g_lastArrivedFrameId.store(arrivedId);
                    notification_report_video_arrived(arrivedId);
                    if (arrivedId == g_wantedFrameId.load()) {
                        grab_icon_frame(arrivedId);
                    }
                }
            }
        }
        close(sock);
        sleep(3);
    }
}

// function:active_window_handle — parses appName:packageName:frameId from payload,
// stores frameId as pending, pushes the text part to Dart. calls: Dart_PostCObject_DL.
extern "C" __attribute__((visibility("default"))) void active_window_handle(const char* payload) {
    std::string full(payload);

    // parse appName:packageName:WxH:frameId — strip last two parts 🎯
    std::string textPart = full;
    uint32_t frameId = 0; // 0 = this packet has no icon
    size_t lastColon = full.rfind(':');
    if (lastColon != std::string::npos) {
        std::string maybeId = full.substr(lastColon + 1);
        bool isNum = !maybeId.empty();
        for (char c : maybeId) if (c < '0' || c > '9') { isNum = false; break; }
        if (isNum) {
            frameId = (uint32_t)strtoul(maybeId.c_str(), nullptr, 10);
            // also strip the WxH part before frameId
            std::string withoutId = full.substr(0, lastColon);
            size_t prevColon = withoutId.rfind(':');
            if (prevColon != std::string::npos) {
                textPart = withoutId.substr(0, prevColon); // appName:packageName only
            } else {
                textPart = withoutId;
            }
        }
    }

    bool newIcon = false;
    {
        std::lock_guard<std::mutex> postLock(g_iconPostMutex);
        if (frameId == 0 || frameId != g_wantedFrameId.load()) { // new or no icon → clear old one 🧹
            g_wantedFrameId.store(frameId);
            newIcon = (frameId != 0);
            if (g_iconPort != ILLEGAL_PORT) {
                Dart_CObject nullObj;
                nullObj.type = Dart_CObject_kNull;
                Dart_PostCObject_DL(g_iconPort, &nullObj);
            }
        }
    }
    if (newIcon && g_lastArrivedFrameId.load() == frameId) grab_icon_frame(frameId);

    g_phoneActiveWindow = textPart;
    if (g_activeWindowPort == ILLEGAL_PORT) return;
    Dart_CObject obj;
    obj.type = Dart_CObject_kString;
    obj.value.as_string = const_cast<char*>(g_phoneActiveWindow.c_str());
    Dart_PostCObject_DL(g_activeWindowPort, &obj);
}

// function:active_window_register_port — stores Dart text port, immediately
// pushes current value. calls: Dart_PostCObject_DL.
extern "C" __attribute__((visibility("default"))) void active_window_register_port(Dart_Port port) {
    g_activeWindowPort = port;
    if (g_activeWindowPort == ILLEGAL_PORT) return;
    Dart_CObject obj;
    obj.type = Dart_CObject_kString;
    obj.value.as_string = const_cast<char*>(g_phoneActiveWindow.c_str());
    Dart_PostCObject_DL(g_activeWindowPort, &obj);
}

// function:active_window_register_icon_port — stores Dart icon-bytes port and
// starts the icon listener thread on first call. calls: std::thread.
extern "C" __attribute__((visibility("default"))) void active_window_register_icon_port(Dart_Port port) {
    g_iconPort = port;
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(icon_listener_loop).detach();
    }
}

// function:get_phone_active_window — returns current value directly. calls: nothing.
extern "C" __attribute__((visibility("default"))) const char* get_phone_active_window() {
    return g_phoneActiveWindow.c_str();
}