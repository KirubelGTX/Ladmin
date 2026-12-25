// NotificationHistory.cc — permanent notification archive for Ladmin PC side.
// protocol.cc calls notification_handle() on every cm:NT packet. Parses the
// new format: iconId:contentId:imageId(or NOIMG):appName:pkg. Waits for all
// frames to arrive via LocalBlaster command socket, grabs content text from
// clip_stream_in and icon/image PNG from video_stream_in via CASHMEM, saves
// a timestamped folder with info.txt + icon.png + image.png, posts a desktop
// notification, and pushes live to Dart via port. 🧠
#include "NotificationHistory.h"
#include "Notification.h"
#include <string>
#include <vector>
#include <array>
#include <algorithm>
#include <sys/stat.h>
#include <dirent.h>
#include <fstream>
#include <chrono>
#include <cstring>
#include <ftw.h>
#include <cstdio>
#include <unistd.h>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>

static const char* HISTORY_DIR = "/data/admin/NotificationHistory";
#define CASHMEM_SOCK_PATH  "/data/admin/SMD/command"
#define DAEMON_CMD_SOCKET  "/data/admin/LocalBlaster/command"
#define STREAM_HEADER_SIZE 8

// g_notificationPort — Dart's live-update port 🔌
static Dart_Port g_notificationPort = ILLEGAL_PORT;

// last 4 arrived video frameIds and clip frameIds seen from FRAME_ARRIVED 🔄
static std::mutex g_arrivedMutex;
static std::condition_variable g_arrivedCv;
static std::array<uint32_t, 10> g_lastVideoIds{0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static std::array<uint32_t, 10> g_lastClipIds{0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static std::array<uint32_t, 10> g_lastNotifIds{0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static size_t g_videoIdHead = 0;
static size_t g_clipIdHead  = 0;
static size_t g_notifIdHead = 0;

// persistent mmaps for clip_stream_in and video_stream_in 🗺️
static std::mutex g_mapMutex;
static uint8_t* g_clipInPtr   = nullptr;
static size_t   g_clipInSize  = 0;
static uint8_t* g_videoInPtr  = nullptr;
static size_t   g_videoInSize = 0;
static std::atomic<bool> g_clipInMapped{false};
static std::atomic<bool> g_videoInMapped{false};

// function:cashmem_notif_stay_alive_loop — background thread. keeps a persistent
// connection to CASHMEM alive just to detect when it dies. on death unmaps both
// clip_stream_in and video_stream_in and clears mapped flags so next use remaps. 🗺️
static void cashmem_notif_stay_alive_loop() {
    while (true) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(3); continue; }

        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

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

        // CASHMEM died — unmap everything and clear 🧹
        std::lock_guard<std::mutex> lock(g_mapMutex);
        if (g_clipInPtr)  { munmap(g_clipInPtr,  g_clipInSize);  g_clipInPtr  = nullptr; g_clipInSize  = 0; g_clipInMapped.store(false);  }
        if (g_videoInPtr) { munmap(g_videoInPtr, g_videoInSize); g_videoInPtr = nullptr; g_videoInSize = 0; g_videoInMapped.store(false); }
        close(sock);
        sleep(3);
    }
}

// function:cashmem_get_fd — connects to CASHMEM, sends "give <name>",
// receives real fd via SCM_RIGHTS. retries every 3s if not available.
// calls: socket, connect, send, recvmsg.
static int cashmem_get_fd(const char* name) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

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
        if (sock < 0) return -1;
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

// function:ensure_clip_in_mapped — maps clip_stream_in ONCE with full retry +
// size check. starts stay-alive thread on first successful map. calls: cashmem_get_fd.
static bool ensure_notif_in_mapped() {
    if (g_clipInMapped.load()) return true;
    while (true) {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        if (g_clipInMapped.load()) return true;
        int fd = cashmem_get_fd("notification_in");
        if (fd < 0) { sleep(3); continue; }
        struct stat st{};
        if (fstat(fd, &st) != 0) { close(fd); sleep(3); continue; }
        void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) { sleep(3); continue; }
        if ((size_t)st.st_size < STREAM_HEADER_SIZE) { munmap(p, (size_t)st.st_size); sleep(3); continue; }
        g_clipInPtr  = (uint8_t*)p;
        g_clipInSize = (size_t)st.st_size;
        g_clipInMapped.store(true);

        static bool stayAliveStarted = false;
        if (!stayAliveStarted) {
            stayAliveStarted = true;
            std::thread(cashmem_notif_stay_alive_loop).detach();
        }
        return true;
    }
}

// function:ensure_video_in_mapped — maps video_stream_in ONCE with full retry +
// size check. stay-alive thread already started by ensure_clip_in_mapped. calls: cashmem_get_fd.
static bool ensure_video_in_mapped() {
    if (g_videoInMapped.load()) return true;
    while (true) {
        std::lock_guard<std::mutex> lock(g_mapMutex);
        if (g_videoInMapped.load()) return true;
        int fd = cashmem_get_fd("video_stream_in");
        if (fd < 0) { sleep(3); continue; }
        struct stat st{};
        if (fstat(fd, &st) != 0) { close(fd); sleep(3); continue; }
        void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) { sleep(3); continue; }
        if ((size_t)st.st_size < STREAM_HEADER_SIZE) { munmap(p, (size_t)st.st_size); sleep(3); continue; }
        g_videoInPtr  = (uint8_t*)p;
        g_videoInSize = (size_t)st.st_size;
        g_videoInMapped.store(true);

        static bool stayAliveStarted = false;
        if (!stayAliveStarted) {
            stayAliveStarted = true;
            std::thread(cashmem_notif_stay_alive_loop).detach();
        }
        return true;
    }
}

// function:grab_clip_frame — walks clip_stream_in ring looking for expectedId,
// returns raw text (id prefix stripped). returns empty string if not found.
// calls: ensure_clip_in_mapped.
static std::string grab_notif_frame(uint32_t expectedId) {
    if (!ensure_notif_in_mapped()) return "";
    size_t   ringSize = g_clipInSize - STREAM_HEADER_SIZE;
    uint8_t* ring     = g_clipInPtr + STREAM_HEADER_SIZE;

    for (int attempt = 0; attempt < 20; attempt++) {
        uint32_t seqBefore = 0;
        memcpy(&seqBefore, g_clipInPtr + 4, sizeof(uint32_t));
        if (seqBefore & 1) { usleep(500); continue; }

        uint32_t writePos = 0;
        memcpy(&writePos, g_clipInPtr, sizeof(uint32_t));

        std::string found;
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
                    found.assign((const char*)(ring + pos + 4), frameLen - 4);
                    foundIt = true;
                    foundPos = pos; foundLen = frameLen;
                    break;
                }
            }
            pos += frameLen;
            if (pos >= ringSize) pos = 0;
        }

        uint32_t seqAfter = 0;
        memcpy(&seqAfter, g_clipInPtr + 4, sizeof(uint32_t));
        if (seqAfter != seqBefore) { usleep(500); continue; }

        if (foundIt) memset(ring + foundPos, 0, foundLen); // copied safely, wipe this frame only (length + header stay) 🧽
        return foundIt ? found : "";
    }
    return "";
}

// function:grab_video_frame — walks video_stream_in ring looking for expectedId,
// returns raw PNG bytes (id prefix stripped). returns empty vector if not found.
// calls: ensure_video_in_mapped.
static std::vector<uint8_t> grab_video_frame(uint32_t expectedId) {
    if (!ensure_video_in_mapped()) return {};
    size_t   ringSize = g_videoInSize - STREAM_HEADER_SIZE;
    uint8_t* ring     = g_videoInPtr + STREAM_HEADER_SIZE;

    for (int attempt = 0; attempt < 20; attempt++) {
        uint32_t seqBefore = 0;
        memcpy(&seqBefore, g_videoInPtr + 4, sizeof(uint32_t));
        if (seqBefore & 1) { usleep(500); continue; }

        uint32_t writePos = 0;
        memcpy(&writePos, g_videoInPtr, sizeof(uint32_t));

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
                    found.assign(ring + pos + 4, ring + pos + 4 + (frameLen - 4));
                    foundIt = true;
                    foundPos = pos; foundLen = frameLen;
                    break;
                }
            }
            pos += frameLen;
            if (pos >= ringSize) pos = 0;
        }

        uint32_t seqAfter = 0;
        memcpy(&seqAfter, g_videoInPtr + 4, sizeof(uint32_t));
        if (seqAfter != seqBefore) { usleep(500); continue; }

        if (foundIt) memset(ring + foundPos, 0, foundLen); // copied safely, wipe this frame only (length + header stay) 🧽
        return foundIt ? found : std::vector<uint8_t>{};
    }
    return {};
}

// function:now_timestamp — builds sortable timestamp string. calls: none.
static std::string now_timestamp() {
    auto now = std::chrono::system_clock::now();
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", std::localtime(&t));
    char full[40];
    snprintf(full, sizeof(full), "%s-%03lld", buf, (long long)ms.count());
    return std::string(full);
}

// function:save_png — writes raw PNG bytes to file on disk. calls: fopen, fwrite.
static void save_png(const std::string& path, const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fwrite(bytes.data(), 1, bytes.size(), f);
    fclose(f);
}



// function:notif_daemon_listener_loop — persistent background thread. connects once
// to LocalBlaster command socket, reads FRAME_ARRIVED lines forever, updates
// g_lastVideoIds and g_lastClipIds rings. retries every 3s on disconnect. calls: socket, connect, recv.
static void notif_daemon_listener_loop() {
    while (true) {
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0) { sleep(3); continue; }
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, DAEMON_CMD_SOCKET, sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(sock); sleep(3); continue;
        }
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
                const std::string vpfx = "FRAME_ARRIVED: video ";
                const std::string cpfx = "FRAME_ARRIVED: clip ";
                const std::string npfx = "FRAME_ARRIVED: notification ";
                if (line.rfind(vpfx, 0) == 0) {
                    uint32_t id = (uint32_t)atoi(line.substr(vpfx.size()).c_str());
                    { std::lock_guard<std::mutex> lock(g_arrivedMutex);
                      g_lastVideoIds[g_videoIdHead % 10] = id;
                      g_videoIdHead++; }
                    g_arrivedCv.notify_all();
                } else if (line.rfind(cpfx, 0) == 0) {
                    uint32_t id = (uint32_t)atoi(line.substr(cpfx.size()).c_str());
                    { std::lock_guard<std::mutex> lock(g_arrivedMutex);
                      g_lastClipIds[g_clipIdHead % 10] = id;
                      g_clipIdHead++; }
                    g_arrivedCv.notify_all();
                } else if (line.rfind(npfx, 0) == 0) {
                    uint32_t id = (uint32_t)atoi(line.substr(npfx.size()).c_str());
                    { std::lock_guard<std::mutex> lock(g_arrivedMutex);
                      g_lastNotifIds[g_notifIdHead % 10] = id;
                      g_notifIdHead++; }
                    g_arrivedCv.notify_all();
                }
            }
        }
        close(sock); sleep(3);
    }
}

// function:wait_for_video_id — waits on g_arrivedCv until wantedId appears or deadline passes. calls: id_in_last4_video.
static void wait_for_video_id(uint32_t wantedId, std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(g_arrivedMutex);
    g_arrivedCv.wait_until(lock, deadline, [&]{
        for (auto v : g_lastVideoIds) if (v == wantedId && wantedId != 0) return true;
        return false;
    });
}

// function:wait_for_clip_id — waits on g_arrivedCv until wantedId appears or deadline passes. calls: id_in_last4_clip.
static void wait_for_notif_id(uint32_t wantedId, std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(g_arrivedMutex);
    g_arrivedCv.wait_until(lock, deadline, [&]{
        for (auto v : g_lastNotifIds) if (v == wantedId && wantedId != 0) return true;
        return false;
    });
}

// function:notification_handle — parses iconId:contentId:imageId(NOIMG):appName:pkg,
// waits for all frames, grabs from CASHMEM rings, saves to disk, posts desktop notif,
// pushes to Dart. calls: wait_for_video_id, wait_for_clip_id, grab_clip_frame,
// grab_video_frame, save_png, Notification::post, Dart_PostCObject_DL.
extern "C" __attribute__((visibility("default"))) void notification_handle(const char* payload) {
    std::string raw(payload);

    // parse iconId:contentId:imageId:appName:pkg 🎯
    auto splitNext = [](const std::string& s, size_t& pos) -> std::string {
        size_t colon = s.find(':', pos);
        std::string token = (colon == std::string::npos) ? s.substr(pos) : s.substr(pos, colon - pos);
        pos = (colon == std::string::npos) ? s.size() : colon + 1;
        return token;
    };

    size_t pos = 0;
    std::string iconIdStr   = splitNext(raw, pos);
    std::string contentIdStr = splitNext(raw, pos);
    std::string imageIdStr  = splitNext(raw, pos);
    std::string appName     = splitNext(raw, pos);
    std::string pkg         = raw.substr(pos); // rest is pkg

    uint32_t iconId    = (uint32_t)atoi(iconIdStr.c_str());
    uint32_t contentId = (uint32_t)atoi(contentIdStr.c_str());
    uint32_t imageId   = (imageIdStr == "NOIMG") ? 0 : (uint32_t)atoi(imageIdStr.c_str());
    bool hasImage = (imageId != 0);

    if (iconId == 0 || contentId == 0) return; // malformed, drop it 💀

    // spin background thread so protocol.cc never blocks 🔥
    std::thread([iconId, contentId, imageId, hasImage, appName, pkg]() {

        // wait max 5s per frame independently, post with whatever arrived 🕐
        wait_for_notif_id(contentId, std::chrono::steady_clock::now() + std::chrono::seconds(5));
        wait_for_video_id(iconId, std::chrono::steady_clock::now() + std::chrono::seconds(5));
        if (hasImage) wait_for_video_id(imageId, std::chrono::steady_clock::now() + std::chrono::seconds(5));

        // grab content text from notification_in 📝
        std::string content = grab_notif_frame(contentId);
        if (content.empty()) content = "(no content)";

        // grab icon PNG from video_stream_in 🖼️
        std::vector<uint8_t> iconPng = grab_video_frame(iconId);

        // grab image PNG from video_stream_in if exists 🖼️
        std::vector<uint8_t> imagePng;
        if (hasImage) imagePng = grab_video_frame(imageId);

        // save to disk 💾
        std::string timestamp = now_timestamp();
        mkdir(HISTORY_DIR, 0777);
        std::string folder = std::string(HISTORY_DIR) + "/" + timestamp;
        mkdir(folder.c_str(), 0777);

        // write info.txt 📝
        std::ofstream out(folder + "/info.txt");
        if (out.is_open()) {
            out << "app_name: "  << appName  << "\n";
            out << "package: "   << pkg      << "\n";
            out << "content: "   << content  << "\n";
            out << "timestamp: " << timestamp << "\n";
            out << "has_image: " << (hasImage ? "yes" : "no") << "\n";
            out.close();
        }

        // save icon.png 🖼️
        if (!iconPng.empty()) save_png(folder + "/icon.png", iconPng);

        // save image.png if exists 🖼️
        if (!imagePng.empty()) save_png(folder + "/image.png", imagePng);

        // post rich desktop notification with icon + big image 🔔🖼️
        std::string iconFile  = folder + "/icon.png";
        std::string imageFile = folder + "/image.png";
        const char* imageArg  = hasImage ? imageFile.c_str() : nullptr;
        Notification::postRich(appName.c_str(), content.c_str(),
                               iconFile.c_str(), imageArg);

        // push to Dart 📡
        if (g_notificationPort != ILLEGAL_PORT) {
            std::string msg = appName + "|" + pkg + "|" + content + "|" + timestamp + "|" + (hasImage ? "yes" : "no");
            Dart_CObject obj;
            obj.type = Dart_CObject_kString;
            obj.value.as_string = const_cast<char*>(msg.c_str());
            Dart_PostCObject_DL(g_notificationPort, &obj);
        }

    }).detach();
}

// function:notification_register_port — stores the Dart port for future live pushes.
// starts the persistent daemon listener thread on first call. calls: std::thread.
extern "C" __attribute__((visibility("default"))) void notification_register_port(Dart_Port port) {
    g_notificationPort = port;
    static bool listenerStarted = false;
    if (!listenerStarted) {
        listenerStarted = true;
        std::thread(notif_daemon_listener_loop).detach();
    }
}

// function:notification_report_clip_arrived — called from clipboard_watcher when FRAME_ARRIVED: clip fires.
// updates the last 4 clip ids ring so notification_handle cross-check works. calls: none.
extern "C" __attribute__((visibility("default"))) void notification_report_clip_arrived(uint32_t frameId) {
    { std::lock_guard<std::mutex> lock(g_arrivedMutex);
      g_lastClipIds[g_clipIdHead % 10] = frameId;
      g_clipIdHead++; }
    g_arrivedCv.notify_all();
}

// function:notification_report_video_arrived — called from ActiveWindow when FRAME_ARRIVED: video fires.
// updates the last 4 video ids ring so notification_handle cross-check works. calls: none.
extern "C" __attribute__((visibility("default"))) void notification_report_video_arrived(uint32_t frameId) {
    { std::lock_guard<std::mutex> lock(g_arrivedMutex);
      g_lastVideoIds[g_videoIdHead % 10] = frameId;
      g_videoIdHead++; }
    g_arrivedCv.notify_all();
}

// function:list_notification_folders — reads all timestamped folder names, sorted newest first. calls: opendir, readdir.
static std::vector<std::string> list_notification_folders() {
    std::vector<std::string> folders;
    DIR* dir = opendir(HISTORY_DIR);
    if (!dir) return folders;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        folders.push_back(name);
    }
    closedir(dir);
    std::sort(folders.rbegin(), folders.rend());
    return folders;
}

// function:get_notification_count — returns how many notification folders exist. calls: list_notification_folders.
extern "C" __attribute__((visibility("default"))) int get_notification_count() {
    return (int)list_notification_folders().size();
}

// function:_notif_delete_cb — nftw() callback for recursive delete. calls: remove, rmdir.
static int _notif_delete_cb(const char* path, const struct stat*, int typeflag, struct FTW*) {
    if (typeflag == FTW_D || typeflag == FTW_DP) rmdir(path);
    else remove(path);
    return 0;
}

// function:clear_all_notifications — deletes every archived notification folder. calls: list_notification_folders, nftw.
extern "C" __attribute__((visibility("default"))) bool clear_all_notifications() {
    auto folders = list_notification_folders();
    for (const auto& folder : folders) {
        std::string fullPath = std::string(HISTORY_DIR) + "/" + folder;
        nftw(fullPath.c_str(), _notif_delete_cb, 16, FTW_DEPTH | FTW_PHYS);
    }
    return true;
}

// function:get_notification_entry — reads folder at index info.txt into outBuf. calls: list_notification_folders, ifstream.
extern "C" __attribute__((visibility("default"))) int get_notification_entry(int index, char* outBuf, int bufSize) {
    auto folders = list_notification_folders();
    if (index < 0 || index >= (int)folders.size()) return 0;
    std::ifstream in(std::string(HISTORY_DIR) + "/" + folders[index] + "/info.txt");
    if (!in.is_open()) return 0;
    std::string appName, pkg, content, timestamp, hasImage;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("app_name: ", 0) == 0)  appName   = line.substr(10);
        else if (line.rfind("package: ", 0) == 0)   pkg       = line.substr(9);
        else if (line.rfind("content: ", 0) == 0)   content   = line.substr(9);
        else if (line.rfind("timestamp: ", 0) == 0) timestamp = line.substr(11);
        else if (line.rfind("has_image: ", 0) == 0) hasImage  = (line.substr(11) == "yes") ? "yes" : "no";
    }
    in.close();
    std::string result = appName + "|" + pkg + "|" + content + "|" + timestamp + "|" + hasImage;
    if ((int)result.size() >= bufSize) result = result.substr(0, bufSize - 1);
    strncpy(outBuf, result.c_str(), bufSize - 1);
    outBuf[bufSize - 1] = '\0';
    return 1;
}