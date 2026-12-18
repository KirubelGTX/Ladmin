// CashMem.cc — talks to the CASHMEM daemon: fetches shared-memory fds, maps all 10 streaming blocks,
// unmaps them, and keeps them alive with a retry loop.
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <string>
#include "CashMem.h"
#include "SendAll.h"
#include "Config.h"

StreamBlock g_videoOut, g_videoIn, g_audioOut, g_audioIn, g_clipOut, g_clipIn;
StreamBlock g_vdOut, g_vdIn;
StreamBlock g_notifOut, g_notifIn;
uint32_t g_videoLastReadPos = 0;
uint32_t g_audioLastReadPos = 0;
uint32_t g_clipLastReadPos = 0;
uint32_t g_vdLastReadPos = 0;
uint32_t g_notifLastReadPos = 0;
static std::mutex streamMutex; // now used only by cashmem_mmap_block / cashmem_unmap_all
std::mutex g_videoMutex;
std::mutex g_audioMutex;
std::mutex g_clipMutex;
std::mutex g_vdMutex;
std::mutex g_notifMutex;

// function:cashmem_get_fd — ONE attempt: connect to CASHMEM, send "give <name>", receive the fd via SCM_RIGHTS, -1 on failure. calls: socket, connect, send_all, recvmsg.
int cashmem_get_fd(const char* name) {
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(sock);
        return -1;
    }

    std::string cmd = std::string("give ") + name + "\n";
    send_all(sock, cmd.c_str(), cmd.size(), 0);

    char textbuf[256];
    struct iovec io;
    io.iov_base = textbuf;
    io.iov_len = sizeof(textbuf) - 1;

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &msg, 0);
    close(sock);
    if (n <= 0) return -1;

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) return -1;

    int fd = -1;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

// function:cashmem_mmap_block — ONE attempt: grab fd from CASHMEM, fstat, mmap, fill the StreamBlock, false on failure. calls: cashmem_get_fd, fstat, mmap.
bool cashmem_mmap_block(const char* name, StreamBlock* outBlock) {
    int fd = cashmem_get_fd(name);
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return false;
    }

    void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd); // mmap keeps its own reference, safe to close fd right after
    if (p == MAP_FAILED) return false;
    if ((size_t)st.st_size < STREAM_HEADER_SIZE) {
        munmap(p, (size_t)st.st_size);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(streamMutex);
        outBlock->ptr = (uint8_t*)p;
        outBlock->size = (size_t)st.st_size;
        // seed local writePos from the shared header instead of assuming 0 —
        // prevents 1-2 bad frames on LocalBlaster restart when the shared
        // block was left at a nonzero position by the previous session
        uint32_t seed = 0;
        memcpy(&seed, outBlock->ptr, sizeof(uint32_t));
        outBlock->writePos = seed;
    }
    return true;
}

// function:cashmem_mmap_all — tries every streaming block ONCE, true only if all 10 mapped. calls: cashmem_mmap_block.
bool cashmem_mmap_all() {
    bool ok = true;
    ok = cashmem_mmap_block("video_stream", &g_videoOut)              && ok;
    ok = cashmem_mmap_block("video_stream_in", &g_videoIn)            && ok;
    ok = cashmem_mmap_block("audio_stream", &g_audioOut)              && ok;
    ok = cashmem_mmap_block("audio_stream_in", &g_audioIn)            && ok;
    ok = cashmem_mmap_block("clip_stream", &g_clipOut)                && ok;
    ok = cashmem_mmap_block("clip_stream_in", &g_clipIn)              && ok;
    ok = cashmem_mmap_block("vd_stream", &g_vdOut)                    && ok;
    ok = cashmem_mmap_block("vd_stream_in", &g_vdIn)                  && ok;
    ok = cashmem_mmap_block("notification_out", &g_notifOut)          && ok;
    ok = cashmem_mmap_block("notification_in", &g_notifIn)            && ok;
    return ok;
}

// function:cashmem_unmap_all — munmaps every streaming block, clears it and resets all last-read positions. calls: munmap.
void cashmem_unmap_all() {
    std::lock_guard<std::mutex> lock(streamMutex);
    if (g_videoOut.ptr) { munmap(g_videoOut.ptr, g_videoOut.size); g_videoOut.ptr = nullptr; g_videoOut.size = 0; g_videoOut.writePos = 0; }
    if (g_videoIn.ptr)  { munmap(g_videoIn.ptr,  g_videoIn.size);  g_videoIn.ptr  = nullptr; g_videoIn.size  = 0; g_videoIn.writePos  = 0; }
    if (g_audioOut.ptr) { munmap(g_audioOut.ptr, g_audioOut.size); g_audioOut.ptr = nullptr; g_audioOut.size = 0; g_audioOut.writePos = 0; }
    if (g_audioIn.ptr)  { munmap(g_audioIn.ptr,  g_audioIn.size);  g_audioIn.ptr  = nullptr; g_audioIn.size  = 0; g_audioIn.writePos  = 0; }
    if (g_clipOut.ptr)  { munmap(g_clipOut.ptr,  g_clipOut.size);  g_clipOut.ptr  = nullptr; g_clipOut.size  = 0; g_clipOut.writePos  = 0; }
    if (g_clipIn.ptr)   { munmap(g_clipIn.ptr,   g_clipIn.size);   g_clipIn.ptr   = nullptr; g_clipIn.size   = 0; g_clipIn.writePos   = 0; }
    if (g_vdOut.ptr)    { munmap(g_vdOut.ptr,    g_vdOut.size);    g_vdOut.ptr    = nullptr; g_vdOut.size    = 0; g_vdOut.writePos    = 0; }
    if (g_vdIn.ptr)     { munmap(g_vdIn.ptr,     g_vdIn.size);     g_vdIn.ptr     = nullptr; g_vdIn.size     = 0; g_vdIn.writePos     = 0; }
    if (g_notifOut.ptr) { munmap(g_notifOut.ptr, g_notifOut.size); g_notifOut.ptr = nullptr; g_notifOut.size = 0; g_notifOut.writePos = 0; }
    if (g_notifIn.ptr)  { munmap(g_notifIn.ptr,  g_notifIn.size);  g_notifIn.ptr  = nullptr; g_notifIn.size  = 0; g_notifIn.writePos  = 0; }
    g_videoLastReadPos = 0;
    g_audioLastReadPos = 0;
    g_clipLastReadPos = 0;
    g_vdLastReadPos = 0;
    g_notifLastReadPos = 0;
}

// function:cashmem_keeper_loop — permanent thread: opens ctrl socket, maps all blocks once, drains ctrl until CASHMEM dies, then unmaps + retries in 3s. calls: cashmem_mmap_all, cashmem_unmap_all, socket, connect, recv.
void cashmem_keeper_loop() {
    while (true) {
        // open ctrl FIRST — death during mmap is then detected via ctrl recv=0
        int ctrl = socket(AF_UNIX, SOCK_STREAM, 0);
        if (ctrl < 0) { sleep(3); continue; }

        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, CASHMEM_SOCK_PATH, sizeof(addr.sun_path) - 1);

        if (connect(ctrl, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            close(ctrl);
            cashmem_unmap_all();
            sleep(3);
            continue;
        }

        // try to map all blocks ONCE — any failure aborts and retries everything
        if (!cashmem_mmap_all()) {
            close(ctrl);
            cashmem_unmap_all();
            sleep(3);
            continue;
        }

        // drain forever — recv returns 0 when CASHMEM dies
        char drain[64];
        while (recv(ctrl, drain, sizeof(drain), 0) > 0) {}
        close(ctrl);

        cashmem_unmap_all();
        sleep(3);
    }
}
