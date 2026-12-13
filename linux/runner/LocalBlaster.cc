// LocalBlaster.cc — background daemon (Linux + Android). Creates two unix
// sockets under /data/admin/LocalBlaster/ ("command" and "message"), naps
// until a client sends START on command, walks that client (or any client,
// no session locking) through picking an interface + sender MAC + receiver
// MAC + y/n confirm, then switches to blasting mode where anything sent to
// "message" gets fired out as a raw 0x9999 Ethernet frame via libpcap.
// START_D_WLAN / START_D_AP auto-pick a wl*/ap* interface, auto-grab its
// MAC as sender, read receiver.txt for receiver MAC, and skip straight to
// blasting mode without asking anything.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <pcap.h>
#include <vector>
#include <string>
#include <thread>
#include <mutex>
#include <atomic>
#include <array>
#include <sys/ioctl.h>
#include <net/if.h>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <queue>
#include <condition_variable>
#include <sys/mman.h>
#include <algorithm>
#include <dlfcn.h>

// xxHash is vendored next to LocalBlaster.cc. XXH_INLINE_ALL keeps the
// implementation in this translation unit, so no separate xxhash library is needed.
#define XXH_INLINE_ALL
#include "xxhash.h"
#undef XXH_INLINE_ALL

#define OUR_ETHERTYPE 0x9999
#define OUR_ETHERTYPE_FILE 0x9997
#define OUR_ETHERTYPE_STREAM 0x9998
#define OUR_ETHERTYPE_SPEEDTEST 0x9996
#define SOCKET_DIR "/data/admin/LocalBlaster"
#define COMMAND_SOCKET_PATH SOCKET_DIR "/command"
#define MESSAGE_SOCKET_PATH SOCKET_DIR "/message"
#define CASHMEM_SOCK_PATH "/data/admin/SMD/command"
#define STREAM_HEADER_SIZE 8
#define STREAM_CHUNK_SIZE 1400
#define TRANSFER_DIR "/data/admin/LocalBlaster/Transfer"
#define UNFINISHED_PREFIX "unfinished"


// mode — global state machine variable, daemon checks this constantly to
// know what to do with incoming data on the command/message sockets.
enum Mode {
    NAPPING,
    WAITING_IFACE,
    WAITING_SRC_MAC,
    WAITING_DST_MAC,
    CONFIRM,
    BLASTING,
    PATH_WAITING,
    DAEMON_WAITING,
    FILE_SENDING,
    FILE_RECEIVING,
    CONFIRMATION_WAIT
};

static std::atomic<Mode> mode(NAPPING);
// function:mode_name — converts the current Mode enum into a readable lowercase string for error/status replies.
const char* mode_name() {
    switch (mode) {
        case NAPPING: return "napping";
        case WAITING_IFACE: return "waiting iface";
        case WAITING_SRC_MAC: return "waiting sender mac";
        case WAITING_DST_MAC: return "waiting receiver mac";
        case CONFIRM: return "confirm";
        case BLASTING: return "blasting";
        case PATH_WAITING: return "path waiting";
        case DAEMON_WAITING: return "daemon waiting";
        case FILE_SENDING: return "file sending";
        case FILE_RECEIVING: return "file receiving";
        case CONFIRMATION_WAIT: return "confirmation wait";
        default: return "unknown";
    }
}
static pcap_t* pcapHandle = nullptr;      // capture/listener handle
static pcap_t* pcapSendHandle = nullptr;  // dedicated transmit handle
static std::mutex pcapSendMutex;         // only serializes transmitters

static int pcap_sendpacket_safe(const unsigned char* packet, int len) {
    std::lock_guard<std::mutex> lock(pcapSendMutex);

    if (!pcapSendHandle) return -1;

    return pcap_sendpacket(pcapSendHandle, packet, len);
}

static std::string chosenIfaceName;
static unsigned char srcMac[6];
static unsigned char dstMac[6];
static std::string lastAutoError; // holds the last auto_file error, empty if none
static bool useIpMode = false; // tracks if IP_MODE (0x0800 + 0xFFFF) is active for outgoing blasts

// USB link mode — g_linkMode switches the wire between pcap (LOCAL) and
// usbc.so (USB). SWITCH USB / SWITCH LOCAL commands flip it at runtime.
// All send paths + the listener thread branch on this.
enum LinkMode { LINK_LOCAL = 0, LINK_USB = 1 };
static std::atomic<int> g_linkMode(LINK_LOCAL);
static void* g_usbc_handle = nullptr;
static int (*g_usbc_init)(void) = nullptr;
static int (*g_usbc_send_fn)(uint8_t, const void*, size_t) = nullptr;
static int (*g_usbc_recv_fn)(uint8_t*, void*, size_t) = nullptr;
static int (*g_usbc_deinit)(void) = nullptr;

#define USBC_TYPE_NORMAL 0x01
#define USBC_TYPE_STREAM 0x02
#define USBC_TYPE_FILE 0x03
#define USBC_TYPE_SPEEDTEST 0x04

// --- file transfer globals ---
static bool ftIsUploader = false; // true if this side ran FILE_U, false if FILE_D
static std::string ftLocalPath;   // path on THIS device
static std::string ftRemotePath;  // path on THE OTHER device
static int ftFd = -1; // open file descriptor for current transfer (read side on uploader, write side on downloader)
static uint32_t ftTotalPackets = 0; // total packet count for current transfer
static uint8_t* ftFileBuffer = nullptr; // sender-side mmap buffer 🚀
static size_t ftExactFileSize = 0; // sender-side exact file size
static size_t ftMapSize = 0; // sender-side mmap length (file size + slack)
static uint8_t* ftRecvBuffer = nullptr; // receiver-side anonymous mmap buffer 📥
static size_t ftRecvMapSize = 0; // receiver-side mmap length (file size + slack)
static size_t ftRecvExactSize = 0; // receiver-side exact file size (from payload)
static std::vector<bool> ftPacketGot; // downloader: which packet numbers arrived
static uint32_t ftCurrentBatchEnd = UINT32_MAX; // downloader: last packet index of the batch we're waiting to confirm (UINT32_MAX = none pending)
static std::thread ftSendThread; // FILE_SENDING worker thread
static std::atomic<bool> ftSendThreadShouldRun(false);
static std::mutex ftSendThreadMutex; // protects join+reassign of ftSendThread, prevents two threads racing to construct into it at once
static std::thread ftTimerThread; // ticks during FILE_RECEIVING + CONFIRMATION_WAIT
static std::atomic<bool> ftTimerThreadShouldRun(false);
static std::atomic<bool> ftPcLooping(false); // true when receiver is stuck sending PC on silence
static std::atomic<bool> ftPcResumeScheduled(false); // true while a PC-triggered resume thread is in flight, blocks duplicate spawns
static std::atomic<uint64_t> ftSessionGeneration(0); // bumped on every full reset, invalidates stale detached PC-resume threads
static std::atomic<uint64_t> ftSendEpoch(0); // bumped every time a new batch send starts, invalidates stale detached PC-resume threads from an OLDER batch
static std::chrono::steady_clock::time_point ftLastPcSentAt; // rate-limits the PC loop to every 2s
static std::chrono::steady_clock::time_point ftLastDataRecvAt; // tracks last data packet time ⏱️
static std::chrono::steady_clock::time_point ftLastPrReqAt;   // rate-limits NACK PR requests 🛑
static std::chrono::steady_clock::time_point ftLastActivityAt; // 10s idle watchdog — resets on any transfer-mode activity ⏱️
static const int FT_IDLE_TIMEOUT_SEC = 10; // abort transfer if no activity for this long
static std::mutex ftMutex; // protects ftPacketGot between listener thread + timer thread
static std::atomic<uint32_t> ftPacketsWritten(0);
static std::atomic<int> g_unfinishedN(0);

// --- big mode globals (>500MB files, 500MB sliding chunk window) 🧩 ---
static std::atomic<bool>     ftBigMode(false);         // true while transfer is big-chunked
static std::atomic<uint32_t> ftBigTotalChunks(0);      // how many chunks in total
static std::atomic<uint32_t> ftBigCurrentChunk(0);     // 0-based chunk index currently being transferred
static std::atomic<uint64_t> ftBigFileSize(0);         // whole file size across all chunks

#define FT_MAX_FILE_SIZE (500ULL * 1024 * 1024)
#define FT_DATA_SIZE 1460
#define FT_HEADER_SIZE 17
#define FT_BATCH_SIZE 2048
// big mode — files >500MB get split into 500MB chunks, 505MB sliding RAM window each side 🧩
#define FT_BIG_CHUNK_SIZE  (500ULL * 1024 * 1024)
#define FT_BIG_BUFFER_SIZE (505ULL * 1024 * 1024)
#define FT_BIG_THRESHOLD   (500ULL * 1024 * 1024)

// --- receiver-side XXH64 verification worker ---
// The pcap listener only copies the packet into this fixed-size task and queues it.
// XXH64 verification happens here, off the hot packet-capture path. A failed hash is
// deliberately treated as a missing packet: it is never marked in ftPacketGot, so
// the existing PR recovery logic will request it again.
struct HashTask {
    uint32_t counter;
    uint32_t total;
    size_t offset;
    uint16_t dataLen;
    uint64_t expectedHash;
    std::array<uint8_t, FT_DATA_SIZE> data;
};

static std::queue<HashTask> ftHashQueue;
static std::mutex ftHashMutex;
static std::condition_variable ftHashCV;
static std::thread ftHashThread;
static std::atomic<bool> ftHashThreadShouldRun(false);

// --- disk writer thread globals 🚀 ---
struct DiskTask {
    uint32_t counter;
    uint32_t total;
    size_t offset;
    uint16_t dataLen;
    std::array<uint8_t, FT_DATA_SIZE> data;
};

static std::queue<DiskTask> ftDiskQueue;
static std::mutex ftDiskMutex;
static std::condition_variable ftDiskCV;
static std::thread ftDiskThread;
static std::atomic<bool> ftDiskThreadShouldRun(false);

// ClientConn — tracks one connected client fd and which socket it belongs to
// (so we know whether it's a "command" client or a "message" client).
struct ClientConn {
    int fd;
    bool isCommand; // true = connected to command socket, false = message socket
    std::string pendingBuf; // accumulates command-socket bytes until full newline-terminated lines arrive
};

static std::vector<ClientConn> clients;
static std::mutex clientsMutex; // protects clients vector, touched by main loop + sniff thread

static std::thread sniffThread;
static std::atomic<bool> sniffThreadShouldRun(false);

// --- speed test globals (0x9996 / USB 0x04 lane) ---
// phase values: 0=NONE, 1=FORWARD_RECEIVE, 2=BACKWARD_RECEIVE
static std::atomic<bool> g_speedTestActive(false);
static std::atomic<int> g_speedTestPhase(0);
static std::atomic<uint64_t> g_speedTestBytes(0);
static std::chrono::steady_clock::time_point g_speedTestStart;
static std::atomic<uint64_t> g_speedTestForwardBytes(0);
static std::atomic<uint64_t> g_speedTestForwardMs(0);
static std::atomic<uint64_t> g_speedTestSentBytes(0);
static std::mutex g_speedTestMutex;

// ===== STREAMING (0x9998) — fully isolated from file-transfer state above =====
// one mmap'd shared block: pointer, total size, and our own write position
struct StreamBlock {
    uint8_t* ptr = nullptr;
    size_t size = 0;
    uint32_t writePos = 0; // only meaningful for outgoing blocks we write into (none right now, apps write those)
};

static StreamBlock g_videoOut, g_videoIn, g_audioOut, g_audioIn, g_clipOut, g_clipIn;
static StreamBlock g_vdOut, g_vdIn;
static StreamBlock g_notifOut, g_notifIn;
static uint32_t g_videoLastReadPos = 0;
static uint32_t g_audioLastReadPos = 0;
static uint32_t g_clipLastReadPos = 0;
static uint32_t g_vdLastReadPos = 0;
static uint32_t g_notifLastReadPos = 0;
static std::mutex streamMutex; // now used only by cashmem_mmap_block / cashmem_unmap_all
static std::mutex g_videoMutex;
static std::mutex g_audioMutex;
static std::mutex g_clipMutex;
static std::mutex g_vdMutex;
static std::mutex g_notifMutex;

// async sender queue — main loop enqueues STREAM_SEND, worker drains it
struct StreamSendJob { int fd; std::string streamType; };
static std::mutex g_sendJobMutex;
static std::condition_variable g_sendJobCv;
static std::vector<StreamSendJob> g_sendJobs;
static bool g_sendJobRunning = false;
static std::thread g_sendWorkerThread;

// async receiver writer queue — capture thread enqueues completed frames, writer drains
struct StreamWriteJob { StreamBlock* block; std::vector<uint8_t> data; std::string streamType; };
static std::mutex g_writeJobMutex;
static std::condition_variable g_writeJobCv;
static std::vector<StreamWriteJob> g_writeJobs;
static bool g_writeJobRunning = false;
static std::thread g_writeWorkerThread;

// sampled log counter — log STREAM_SENT only 1 in every 60 frames
static std::atomic<uint32_t> g_streamSentCounter{0};

// per-stream-type partial-frame reassembly state (incoming side)
struct StreamReassembly {
    std::vector<uint8_t> buf;
    uint32_t expectedLen = 0;
    uint16_t expectedChunkIdx = 0;
    bool active = false;
};static StreamReassembly g_videoReasm, g_audioReasm, g_clipReasm, g_vdReasm, g_notifReasm;

// forward declaration for the blast listener thread
void blast_listener_thread();
// forward declaration for the file send thread now takes a resume point
void file_send_thread_func(uint32_t startPacket = 0);
// forward declarations for resume-related worker threads (used by do_resume_from_state) 🔗
void ft_hash_verifier_thread_func();
void ft_disk_writer_thread_func();
void ft_timer_thread_func();
// forward declaration so streaming functions (defined above send_to_client
// in the file) can call it
void send_to_client(int fd, const std::string& msg);
// forward declaration so cashmem_get_fd (defined below) can call it
static bool send_all(int fd, const void* data, size_t len, int flags);
// forward declaration so streaming functions (defined above
// send_stream_debug_msg in the file) can call it
void send_stream_debug_msg(const std::string& msg);
// forward declaration so handle_stream_send (defined above send_best_effort
// in the file) can call it
static void send_best_effort(int fd, const void* data, size_t len);

// function:cashmem_get_fd — ONE attempt: connect to CASHMEM, send "give <name>",
// receive fd via recvmsg/SCM_RIGHTS. returns fd or -1 on any failure (no retry).
// caller (keeper_loop) decides when to retry. calls: socket, connect, send, recvmsg.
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

// function:cashmem_mmap_block — ONE attempt: grab fd from CASHMEM, fstat, mmap,
// fill the StreamBlock. returns false on any failure (no retry). caller decides.
// calls: cashmem_get_fd, fstat, mmap.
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

// function:cashmem_mmap_all — tries every streaming block ONCE (video/audio/clip/
// vd/notification, each _out and _in). returns true only if ALL 10 mapped.
// caller (keeper_loop) decides whether to retry. calls: cashmem_mmap_block.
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

// function:cashmem_unmap_all — munmaps all 6 streaming blocks and clears them, plus resets
// every last-read position so ring readers start fresh after remap. calls: munmap.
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

// function:cashmem_keeper_loop — permanent background thread. opens control socket
// FIRST (so any CASHMEM death during mmap is detected via ctrl recv=0), then tries
// to mmap all blocks once. if ctrl open or any mmap fails, unmap+retry in 3s. on
// healthy map, drains ctrl until CASHMEM dies, then unmap+retry in 3s.
// calls: cashmem_mmap_all, cashmem_unmap_all, socket, connect, recv.
static void cashmem_keeper_loop() {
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

// function:ring_read_new_frames — reads every whole [4-byte len][frame]
// entry written into block since *lastPos, wrapping around the ring if
// needed, collects them into outFrames, and advances *lastPos. never
// touches ftMutex/clientsMutex — uses streamMutex only. calls: nothing.
void ring_read_new_frames(StreamBlock* block, uint32_t* lastPos, std::vector<std::vector<uint8_t>>* outFrames, std::mutex& mtx) {
    std::lock_guard<std::mutex> lock(mtx);
    if (!block->ptr || block->size <= STREAM_HEADER_SIZE) return;

    // header: [4 bytes write pos][4 bytes reserved], data ring starts right after
    uint32_t currentWritePos = 0;
    memcpy(&currentWritePos, block->ptr, sizeof(uint32_t));

    size_t ringSize = block->size - STREAM_HEADER_SIZE;
    uint8_t* ringData = block->ptr + STREAM_HEADER_SIZE;

    uint32_t pos = *lastPos;
    while (pos != currentWritePos) {
        if (pos + 4 > ringSize) { pos = 0; if (pos == currentWritePos) break; }
        uint32_t frameLen = 0;
        memcpy(&frameLen, ringData + pos, sizeof(uint32_t));
        if (frameLen == 0xFFFFFFFFu && block == &g_vdOut) {
            if (pos == 0) break; // avoid infinite loop
            pos = 0;
            continue;
        }
        if (frameLen == 0 || frameLen > ringSize) break; // corrupt/empty, stop here
        pos += 4;
        if (pos + frameLen > ringSize) pos = 0; // wrap before reading frame body

        std::vector<uint8_t> frame(frameLen);
        memcpy(frame.data(), ringData + pos, frameLen);
        outFrames->push_back(std::move(frame));
        pos += frameLen;
        if (pos >= ringSize) pos = 0;
    }
    *lastPos = currentWritePos;
}



// function:ring_write_frame — writes one complete [4-byte len][frame] entry
// into the given INCOMING block at its current write pointer, wrapping if
// needed, then advances the write pointer stored in the block header.
// calls: nothing.
void ring_write_frame(StreamBlock* block, const uint8_t* data, uint32_t len, std::mutex& mtx) {
    std::lock_guard<std::mutex> lock(mtx);
    if (!block->ptr || block->size <= STREAM_HEADER_SIZE) return;

    size_t ringSize = block->size - STREAM_HEADER_SIZE;
    uint8_t* ringData = block->ptr + STREAM_HEADER_SIZE;
    if ((size_t)len + 4 > ringSize) return; // frame too big for this block, drop it

    uint32_t pos = block->writePos;
    if ((size_t)pos + 4 + len > ringSize) {
        // vd only: mark wrap with sentinel so reader knows to jump to 0
        if (block == &g_vdIn && (size_t)pos + 4 <= ringSize) {
            uint32_t sentinel = 0xFFFFFFFFu;
            memcpy(ringData + pos, &sentinel, sizeof(uint32_t));
        }
        pos = 0;
    }
    memcpy(ringData + pos, &len, sizeof(uint32_t));
    memcpy(ringData + pos + 4, data, len);
    pos += 4 + len;
    if (pos >= ringSize) pos = 0;

    block->writePos = pos;
    memcpy(block->ptr, &pos, sizeof(uint32_t)); // publish new write pos in header for readers
    // bump frame counter (header bytes 4-7) for vd block only
    if (block == &g_vdIn) {
        uint32_t cnt = 0;
        memcpy(&cnt, block->ptr + 4, sizeof(uint32_t));
        cnt += 1;
        memcpy(block->ptr + 4, &cnt, sizeof(uint32_t));
    }
}

// function:handle_stream_send — non-blocking public door. enqueues a job for
// the background sender worker and returns instantly, so main select() loop
// never blocks on pcap or USB. calls: g_sendJobCv.notify_one.
void handle_stream_send(int fd, const std::string& streamType) {
    std::lock_guard<std::mutex> lk(g_sendJobMutex);
    g_sendJobs.push_back({fd, streamType});
    g_sendJobCv.notify_one();
}

// forward declaration — handle_stream_send_worker is defined further down
static void handle_stream_send_worker(int fd, const std::string& streamType);

// function:handle_stream_send_worker_thread — background drain loop. pops
// jobs from g_sendJobs and calls handle_stream_send_worker for each. exits on
// g_sendJobRunning=false after draining. calls: handle_stream_send_worker.
static void handle_stream_send_worker_thread() {
    while (true) {
        StreamSendJob job;
        {
            std::unique_lock<std::mutex> lk(g_sendJobMutex);
            g_sendJobCv.wait(lk, []{ return !g_sendJobs.empty() || !g_sendJobRunning; });
            if (!g_sendJobRunning && g_sendJobs.empty()) return;
            job = g_sendJobs.front();
            g_sendJobs.erase(g_sendJobs.begin());
        }
        handle_stream_send_worker(job.fd, job.streamType);
    }
}

// function:handle_stream_send_worker — actual sender. only works while
// mode==BLASTING. reads new frames from outgoing ring, chops each into
// STREAM_CHUNK_SIZE pieces with chunkIdx, sends via pcap/usb.
// calls: ring_read_new_frames, pcap_sendpacket.
static void handle_stream_send_worker(int fd, const std::string& streamType) {
    if (mode != BLASTING) {
        // best_effort — never block this worker thread on a full socket
        std::string msg = "not blasting, can't stream, current state: " + std::string(mode_name()) + "\n";
        send_best_effort(fd, msg.data(), msg.size());
        return;
    }

    StreamBlock* block = nullptr;
    uint32_t* lastPos = nullptr;
    std::mutex* streamMtx = nullptr;
    if (streamType == "video") { block = &g_videoOut; lastPos = &g_videoLastReadPos; streamMtx = &g_videoMutex; }
    else if (streamType == "audio") { block = &g_audioOut; lastPos = &g_audioLastReadPos; streamMtx = &g_audioMutex; }
    else if (streamType == "clip") { block = &g_clipOut; lastPos = &g_clipLastReadPos; streamMtx = &g_clipMutex; }
    else if (streamType == "vd") { block = &g_vdOut; lastPos = &g_vdLastReadPos; streamMtx = &g_vdMutex; }
    else if (streamType == "notification") { block = &g_notifOut; lastPos = &g_notifLastReadPos; streamMtx = &g_notifMutex; }
    else {
        send_to_client(fd, "unknown stream type\n");
        return;
    }

    if (!block->ptr) {
        send_to_client(fd, "stream block not mapped\n");
        return;
    }

    std::vector<std::vector<uint8_t>> frames;
    ring_read_new_frames(block, lastPos, &frames, *streamMtx);

    // video-only: drop stale frames, keep only the newest 🎥
    if (streamType == "video" && frames.size() > 1) {
        frames.erase(frames.begin(), frames.end() - 1);
    }

    // preallocated buffers — reused per chunk, zero per-chunk heap allocs 🚀
    const size_t MAX_PKT = 1 + 4 + 2 + STREAM_CHUNK_SIZE;
    const size_t MAX_ETH = 14 + MAX_PKT;
    std::vector<unsigned char> pkt(MAX_PKT);
    std::vector<unsigned char> ethFrame(MAX_ETH);
    // pre-fill ethernet header once — MACs + ethertype never change
    memcpy(ethFrame.data(), dstMac, 6);
    memcpy(ethFrame.data() + 6, srcMac, 6);
    ethFrame[12] = (OUR_ETHERTYPE_STREAM >> 8) & 0xFF;
    ethFrame[13] = OUR_ETHERTYPE_STREAM & 0xFF;

    // ctrl byte depends only on streamType — pick once
    uint8_t streamCtrl = (streamType == "video") ? 0x00 :
                         (streamType == "audio") ? 0x01 :
                         (streamType == "clip") ? 0x02 :
                         (streamType == "notification") ? 0x04 : 0x03;

    for (auto& frame : frames) {
        uint32_t totalLen = (uint32_t)frame.size();
        size_t offset = 0;
        while (offset < frame.size()) {
            size_t chunkLen = frame.size() - offset;
            if (chunkLen > STREAM_CHUNK_SIZE) chunkLen = STREAM_CHUNK_SIZE;
            size_t pktLen = 1 + 4 + 2 + chunkLen;

            pkt[0] = streamCtrl;
            memcpy(pkt.data() + 1, &totalLen, sizeof(uint32_t));
            uint16_t chunkIdx = (uint16_t)(offset / STREAM_CHUNK_SIZE);
            memcpy(pkt.data() + 5, &chunkIdx, sizeof(uint16_t));
            memcpy(pkt.data() + 7, frame.data() + offset, chunkLen);

            if (g_linkMode == LINK_USB) {
                if (!g_usbc_send_fn) {
                    send_stream_debug_msg("STREAM_SEND failed (usb not loaded)");
                    offset += chunkLen;
                    continue;
                }
                if (g_usbc_send_fn(USBC_TYPE_STREAM, pkt.data(), pktLen) < 0) {
                    send_stream_debug_msg("STREAM_SEND failed for " + streamType + " chunk at offset " + std::to_string(offset));
                }
            } else {
                memcpy(ethFrame.data() + 14, pkt.data(), pktLen);
                if (pcap_sendpacket_safe(ethFrame.data(), (int)(14 + pktLen)) != 0) {
                    send_stream_debug_msg("STREAM_SEND failed for " + streamType + " chunk at offset " + std::to_string(offset));
                }
            }
            offset += chunkLen;
        }
        if (streamType != "vd") {
            uint32_t sc = g_streamSentCounter.fetch_add(1) + 1;
            if ((sc % 60) == 0) {
                send_stream_debug_msg("STREAM_SENT: " + streamType + " frame, " + std::to_string(totalLen) + " bytes");
            }
        }
    }

    // reply best-effort — never block the main loop if the client isn't reading 📡
    std::string doneMsg = "stream sent: " + std::to_string(frames.size()) + " frame(s)\n";
    send_best_effort(fd, doneMsg.data(), doneMsg.size());
}

// function:handle_stream_packet — called from blast_listener_thread on any
// incoming 0x9998 payload. reassembles by the 4-byte total-length prefix
// carried in the FIRST chunk only, buffers partial data per stream type,
// and once a full frame is collected writes it into the matching _in ring
// buffer. never touches mode/ftMutex/clientsMutex. calls: ring_write_frame.
void handle_stream_packet(const unsigned char* payload, int payloadLen, const std::string& streamType) {
    if (payloadLen < 7) return; // need ctrl 1B + len 4B + chunkIdx 2B
    if (payload[0] != 0x00) return; // only data frames handled for now (0xFF reserved for future control frames)

    uint32_t totalLen = 0;
    memcpy(&totalLen, payload + 1, sizeof(uint32_t));
    uint16_t chunkIdx = 0;
    memcpy(&chunkIdx, payload + 5, sizeof(uint16_t));
    const unsigned char* chunkData = payload + 7;
    int chunkLen = payloadLen - 7;
    if (chunkLen <= 0 || totalLen == 0 || totalLen > (16 * 1024 * 1024)) return; // sanity cap 16MB

    StreamReassembly* reasm = nullptr;
    StreamBlock* inBlock = nullptr;
    if (streamType == "video") { reasm = &g_videoReasm; inBlock = &g_videoIn; }
    else if (streamType == "audio") { reasm = &g_audioReasm; inBlock = &g_audioIn; }
    else if (streamType == "clip") { reasm = &g_clipReasm; inBlock = &g_clipIn; }
    else if (streamType == "vd") { reasm = &g_vdReasm; inBlock = &g_vdIn; }
    else if (streamType == "notification") { reasm = &g_notifReasm; inBlock = &g_notifIn; }
    else return;

    // chunk 0 always starts a fresh frame, clearing any stale partial 🆕
    if (chunkIdx == 0) {
        reasm->buf.clear();
        reasm->expectedLen = totalLen;
        reasm->expectedChunkIdx = 0;
        reasm->active = true;
    }

    // not active — we're not mid-frame, wait for a chunk 0 ❌
    if (!reasm->active) return;

    // geometry changed mid-frame — drop and wait for next chunk 0 ❌
    if (reasm->expectedLen != totalLen) {
        reasm->buf.clear();
        reasm->active = false;
        return;
    }

    // chunk index mismatch — a chunk was lost, drop entire frame, wait for next 0 ❌
    if (chunkIdx != reasm->expectedChunkIdx) {
        reasm->buf.clear();
        reasm->active = false;
        return;
    }

    reasm->buf.insert(reasm->buf.end(), chunkData, chunkData + chunkLen);
    reasm->expectedChunkIdx++;

    if (reasm->buf.size() >= reasm->expectedLen) {
        if (inBlock->ptr) {
            if (reasm->expectedLen >= 4) {
                uint32_t frameId = 0;
                memcpy(&frameId, reasm->buf.data(), sizeof(uint32_t));
                // enqueue completed frame — writer thread drains into ring, capture thread never blocks 🚀
                {
                    std::lock_guard<std::mutex> wl(g_writeJobMutex);
                    if (g_writeJobs.size() < 64) {
                        StreamWriteJob wj;
                        wj.block = inBlock;
                        wj.data = std::move(reasm->buf);
                        wj.streamType = streamType;
                        g_writeJobs.push_back(std::move(wj));
                        g_writeJobCv.notify_one();
                    }
                }
                // only build + send FRAME_ARRIVED when a command client is actually listening — skip vd entirely 🎯
                if (streamType != "vd") {
                    bool anyCmd = false;
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) { if (c.isCommand) { anyCmd = true; break; } }
                    }
                    if (anyCmd) {
                        send_stream_debug_msg("FRAME_ARRIVED: " + streamType + " " + std::to_string(frameId));
                    }
                }
            } else {
                send_stream_debug_msg("STREAM_WARN: " + streamType + " frame too short to have a frame ID, dropped");
            }
        }
        reasm->buf.clear();
        reasm->active = false;
    }
}

// function:stream_writer_thread — background worker. pops completed frames
// from g_writeJobs, calls ring_write_frame with the correct per-stream mutex,
// so the capture thread never blocks on ring writes. exits on
// g_writeJobRunning=false after draining. calls: ring_write_frame.
static void stream_writer_thread() {
    while (true) {
        StreamWriteJob job;
        {
            std::unique_lock<std::mutex> lk(g_writeJobMutex);
            g_writeJobCv.wait(lk, []{ return !g_writeJobs.empty() || !g_writeJobRunning; });
            if (!g_writeJobRunning && g_writeJobs.empty()) return;
            job = std::move(g_writeJobs.front());
            g_writeJobs.erase(g_writeJobs.begin());
        }
        std::mutex* m = nullptr;
        if (job.streamType == "video") m = &g_videoMutex;
        else if (job.streamType == "audio") m = &g_audioMutex;
        else if (job.streamType == "clip") m = &g_clipMutex;
        else if (job.streamType == "vd") m = &g_vdMutex;
        else if (job.streamType == "notification") m = &g_notifMutex;
        else continue;
        if (job.block && job.block->ptr) {
            ring_write_frame(job.block, job.data.data(), (uint32_t)job.data.size(), *m);
        }
    }
}

// function:make_socket_dir — creates /data/admin and /data/admin/LocalBlaster
// if they don't exist yet, one level at a time since mkdir() can't create
// parent dirs on its own. Ignores EEXIST (folder already there is fine).
// chmods both folders to 0777 so any process can freely reach the sockets.
int make_socket_dir() {
    if (mkdir("/data/admin", 0700) == -1 && errno != EEXIST) {
        return -1;
    }
    chmod("/data/admin", 0777);
    if (mkdir(SOCKET_DIR, 0700) == -1 && errno != EEXIST) {
        return -1;
    }
    chmod(SOCKET_DIR, 0777);
    return 0;
}

// function:create_listen_socket — creates, binds, and listens on a unix
// domain socket at the given path. Removes any stale socket file left over
// from a previous run first.
// calls: socket, unlink, bind, listen
int create_listen_socket(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd == -1) {
        return -1;
    }

    unlink(path); // clear stale socket file from a previous run, ignore errors

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        close(fd);
        return -1;
    }

    chmod(path, 0777); // open access so any process can reach the socket file

    if (listen(fd, 16) == -1) {
        close(fd);
        return -1;
    }

    return fd;
}

// function:send_all — writes len bytes to fd in a loop, handling partial writes and EINTR.
// returns true when every byte is delivered, false on any unrecoverable error. calls: send.
static bool send_all(int fd, const void* data, size_t len, int flags) {
    const char* p = (const char*)data;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

// function:send_to_client — writes a string reply to one client fd. calls: send_all.
void send_to_client(int fd, const std::string& msg) {
    send_all(fd, msg.c_str(), msg.size(), MSG_NOSIGNAL);
}

// Optional diagnostic/progress output must NEVER stall the transport.
// If a client stops reading, the unsent diagnostic data is simply dropped.
static void send_best_effort(int fd, const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(
            fd,
            p + sent,
            len - sent,
            MSG_NOSIGNAL | MSG_DONTWAIT
        );

        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }

        if (n < 0 && errno == EINTR) continue;

        // EAGAIN/EWOULDBLOCK, closed socket, etc.
        // Drop the remaining diagnostic bytes instead of blocking.
        break;
    }
}

// function:is_valid_number — checks whether a string is a plain non-negative
// integer (digits only, at least one digit).
bool is_valid_number(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// function:parse_mac — parses a string like AA:BB:CC:DD:EE:FF into 6 raw
// bytes. Returns true on success.
bool parse_mac(const std::string& s, unsigned char* out) {
    unsigned int b[6];
    int parsed = sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x",
                        &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
    if (parsed != 6) return false;
    for (int i = 0; i < 6; i++) out[i] = (unsigned char)b[i];
    return true;
}

// function:pack_uint24 — writes a 32-bit value into 3 bytes, big endian, for
// the packet counter/total fields.
void pack_uint24(unsigned char* out, uint32_t val) {
    out[0] = (val >> 16) & 0xFF;
    out[1] = (val >> 8) & 0xFF;
    out[2] = val & 0xFF;
}

// function:unpack_uint24 — reads 3 big-endian bytes back into a 32-bit value.
uint32_t unpack_uint24(const unsigned char* in) {
    return ((uint32_t)in[0] << 16) | ((uint32_t)in[1] << 8) | (uint32_t)in[2];
}

// function:blast_file_packet — sends a raw file-transfer frame as-is, no
// size cap, no IP_MODE logic, strictly 0x9999 ethertype only.
// calls: pcap_sendpacket
int blast_file_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_NORMAL, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_file_data_packet — sends a raw file-transfer DATA frame on its own wire lane (0x9997 ethertype / USB type 0x03), keeping handshake traffic on 0x9999 / USB 0x01. calls: pcap_sendpacket.
int blast_file_data_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_FILE, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE_FILE >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE_FILE & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_speedtest_packet — sends one speed-test payload on its own lane (0x9996 ethertype / USB type 0x04). calls: pcap_sendpacket.
int blast_speedtest_packet(const unsigned char* payload, size_t payloadLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_SPEEDTEST, payload, payloadLen) < 0 ? -1 : 0;
    }
    std::vector<unsigned char> frame(14 + payloadLen);
    memcpy(frame.data(), dstMac, 6);
    memcpy(frame.data() + 6, srcMac, 6);
    frame[12] = (OUR_ETHERTYPE_SPEEDTEST >> 8) & 0xFF;
    frame[13] = OUR_ETHERTYPE_SPEEDTEST & 0xFF;
    memcpy(frame.data() + 14, payload, payloadLen);

    if (pcap_sendpacket_safe(frame.data(), (int)frame.size()) != 0) {
        return -1;
    }
    return 0;
}

// function:run_speedtest_sender — detached thread. floods 1399-byte filler (1 header + 1399 = 1400 total) on the speed-test lane for 5s, then sends the END marker for its own phase. calls: blast_speedtest_packet.
static void run_speedtest_sender(int phase) {
    unsigned char filler[1400];
    memset(filler, 0xAA, sizeof(filler));
    filler[0] = 0x05; // FILLER

    auto start = std::chrono::steady_clock::now();
    uint64_t sentBytes = 0;
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) {
        if (blast_speedtest_packet(filler, sizeof(filler)) == 0) {
            sentBytes += sizeof(filler);
        }
    }
    g_speedTestSentBytes.store(sentBytes);

    unsigned char endPkt[1];
    endPkt[0] = (phase == 1) ? 0x02 : 0x04; // END_FORWARD : END_BACKWARD
    blast_speedtest_packet(endPkt, 1);

    if (phase == 1) {
        // forward done — next expect START_BACKWARD on the wire
    } else {
        // backward done — mirror side; download = forward inbound, upload = backward outbound
        uint64_t downloadBytes = g_speedTestForwardBytes.load();
        uint64_t uploadBytes   = g_speedTestSentBytes.load();
        double downloadMBs = (downloadBytes / 1024.0 / 1024.0) / 5.0;
        double uploadMBs   = (uploadBytes   / 1024.0 / 1024.0) / 5.0;

        char result[256];
        snprintf(result, sizeof(result),
                 "Download Speed = %.2fMB/s\nUpload Speed = %.2fMB/s\n",
                 downloadMBs, uploadMBs);

        {
            std::lock_guard<std::mutex> clock(clientsMutex);
            for (auto& c : clients) {
                if (c.isCommand) send_best_effort(c.fd, result, strlen(result));
            }
        }

        g_speedTestActive.store(false);
        g_speedTestPhase.store(0);
        g_speedTestBytes.store(0);
        g_speedTestForwardBytes.store(0);
        g_speedTestForwardMs.store(0);
        g_speedTestSentBytes.store(0);
    }
}

// function:handle_speedtest_packet — one incoming 0x9996 payload. first byte = type. calls: blast_speedtest_packet, std::thread, maybe reply result on command clients.
static void handle_speedtest_packet(const unsigned char* payload, int payloadLen) {
    if (payloadLen < 1) return;
    unsigned char type = payload[0];

    if (type == 0x01) { // START_FORWARD
        std::lock_guard<std::mutex> lock(g_speedTestMutex);
        g_speedTestActive.store(true);
        g_speedTestPhase.store(1);
        g_speedTestBytes.store(0);
        g_speedTestStart = std::chrono::steady_clock::now();
        return;
    }
    if (type == 0x05) { // FILLER
        if (!g_speedTestActive.load()) return;
        g_speedTestBytes.fetch_add((uint64_t)payloadLen);
        return;
    }
    if (type == 0x02) { // END_FORWARD
        if (!g_speedTestActive.load() || g_speedTestPhase.load() != 1) return;
        uint64_t fwdBytes = g_speedTestBytes.load();
        auto now = std::chrono::steady_clock::now();
        uint64_t fwdMs = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(now - g_speedTestStart).count();
        g_speedTestForwardBytes.store(fwdBytes);
        g_speedTestForwardMs.store(fwdMs);
        // tell other side our turn (backward)
        unsigned char sb[1];
        sb[0] = 0x03; // START_BACKWARD
        blast_speedtest_packet(sb, 1);
        // spawn our own backward sender
        std::thread(run_speedtest_sender, 2).detach();
        return;
    }
    if (type == 0x03) { // START_BACKWARD
        std::lock_guard<std::mutex> lock(g_speedTestMutex);
        g_speedTestPhase.store(2);
        g_speedTestBytes.store(0);
        g_speedTestStart = std::chrono::steady_clock::now();
        return;
    }
    if (type == 0x04) { // END_BACKWARD
        if (!g_speedTestActive.load() || g_speedTestPhase.load() != 2) return;
        uint64_t bwdBytes = g_speedTestBytes.load();
        auto now = std::chrono::steady_clock::now();
        uint64_t bwdMs = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(now - g_speedTestStart).count();

        // initiator side; download = backward inbound, upload = forward outbound
        uint64_t downloadBytes = bwdBytes;
        uint64_t uploadBytes   = g_speedTestSentBytes.load();
        double downloadMBs = (downloadBytes / 1024.0 / 1024.0) / 5.0;
        double uploadMBs   = (uploadBytes   / 1024.0 / 1024.0) / 5.0;

        char result[256];
        snprintf(result, sizeof(result),
                 "Download Speed = %.2fMB/s\nUpload Speed = %.2fMB/s\n",
                 downloadMBs, uploadMBs);

        {
            std::lock_guard<std::mutex> clock(clientsMutex);
            for (auto& c : clients) {
                if (c.isCommand) send_best_effort(c.fd, result, strlen(result));
            }
        }

        // reset
        g_speedTestActive.store(false);
        g_speedTestPhase.store(0);
        g_speedTestBytes.store(0);
        g_speedTestForwardBytes.store(0);
        g_speedTestForwardMs.store(0);
        g_speedTestSentBytes.store(0);
        return;
    }
}

// function:send_progress — sends a "PROGRESS:current/total" line to every
// connected message-socket client, used every 10 packets during transfer.
void send_progress(uint32_t current, uint32_t total) {
    std::string msg;
    if (ftBigMode.load()) {
        // big mode: current/total are whole-file BYTES for end-to-end progress 🧩
        uint64_t fileSize = ftBigFileSize.load();
        uint64_t chunkOffset = (uint64_t)ftBigCurrentChunk.load() * FT_BIG_CHUNK_SIZE;
        uint64_t bytesInChunk = (uint64_t)current * FT_DATA_SIZE;
        uint64_t bytesDone = chunkOffset + bytesInChunk;
        if (bytesDone > fileSize) bytesDone = fileSize;
        msg = "PROGRESS:" + std::to_string(bytesDone) + "/" + std::to_string(fileSize) + " bytes\n";
    } else {
        msg = "PROGRESS:" + std::to_string(current) + "/" + std::to_string(total) + "\n";
    }
    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (!c.isCommand) {
            send_best_effort(c.fd, msg.data(), msg.size());
        }
    }
}

// function:send_stream_debug_msg — broadcasts a debug line to every
// connected COMMAND-socket client (not message clients), used for
// per-frame stream send/arrive debugging. calls: nothing.
void send_stream_debug_msg(const std::string& msg) {
    std::string line = msg + "\n";
    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (c.isCommand) {
            send_best_effort(c.fd, line.data(), line.size());
        }
    }
}

static std::atomic<uint32_t> ftPacketLogCounter{0};

// function:maybe_log_packet_event — call once per packet-level event (data
// packet sent, data packet received, PR batch sent). Only every 10th call
// actually sends a line, over the message socket (not command socket).
void maybe_log_packet_event(const std::string& msg) {
    const uint32_t count =
        ftPacketLogCounter.fetch_add(1, std::memory_order_relaxed) + 1;

    if (count % 1000 != 0) return;

    std::string line = "LOG:" + msg + "\n";

    std::lock_guard<std::mutex> lock(clientsMutex);

    for (auto& c : clients) {
        if (!c.isCommand) {
            send_best_effort(c.fd, line.data(), line.size());
        }
    }
}

// function:reset_file_transfer_state — clears every ft* global back to a
// clean slate, called whenever we fall back to BLASTING after a transfer
// finishes, fails, or aborts.
void reset_file_transfer_state() {
    ftSessionGeneration++; // invalidate any in-flight stale async actions (e.g. detached PC-resume threads)
    ftPcResumeScheduled = false;
    ftLocalPath.clear();
    ftRemotePath.clear();
    if (ftFd != -1) {
        close(ftFd);
        ftFd = -1;
    }
    ftTotalPackets = 0;
    ftPacketsWritten = 0;
    ftPacketGot.clear();
    if (ftFileBuffer != nullptr && ftFileBuffer != MAP_FAILED) {
        munmap(ftFileBuffer, ftMapSize);
        ftFileBuffer = nullptr;
    }
    ftMapSize = 0;
    ftExactFileSize = 0;
    if (ftRecvBuffer != nullptr && ftRecvBuffer != MAP_FAILED) {
        munmap(ftRecvBuffer, ftRecvMapSize);
        ftRecvBuffer = nullptr;
    }
    ftRecvMapSize = 0;
    ftRecvExactSize = 0;
    ftCurrentBatchEnd = UINT32_MAX;
    // reset big mode state too 🧩
    ftBigMode.store(false);
    ftBigTotalChunks.store(0);
    ftBigCurrentChunk.store(0);
    ftBigFileSize.store(0);
    
    // Empty the hash queue safely 🗑️
    {
        std::lock_guard<std::mutex> lock(ftHashMutex);
        while (!ftHashQueue.empty()) ftHashQueue.pop();
    }

    // Empty out the disk queue safely 🗑️
    {
        std::lock_guard<std::mutex> lock(ftDiskMutex);
        while(!ftDiskQueue.empty()) ftDiskQueue.pop();
    }
}

// function:join_ft_threads_if_needed — safely joins any still-joinable
// ftTimerThread/ftSendThread before we're about to spawn new ones or reset
// state, preventing the std::terminate() crash from assigning a new
// std::thread over an unjoined old one.
void join_ft_threads_if_needed() {
    ftTimerThreadShouldRun = false;
    if (ftTimerThread.joinable()) ftTimerThread.join();
    ftSendThreadShouldRun = false;
    if (ftSendThread.joinable()) ftSendThread.join();
    
    // Kill the hash verifier safely 🛑
    ftHashThreadShouldRun = false;
    ftHashCV.notify_all();
    if (ftHashThread.joinable()) ftHashThread.join();

    // Kill the disk writer safely 🛑
    ftDiskThreadShouldRun = false;
    ftDiskCV.notify_all();
    if (ftDiskThread.joinable()) ftDiskThread.join();
}

// struct:UnfinishedState — fields stored in unfinishedN.txt for resume support.
struct UnfinishedState {
    std::string sender_path;
    std::string receiver_path;
    uint32_t last_packet = 0;
    uint32_t total_packets = 0;
    uint64_t file_size = 0;
    int big = 0;
    uint32_t big_chunk = 0;
    uint32_t big_chunk_total = 0;
    uint32_t big_chunk_last = 0;
};

// function:unfinished_next_n — scans TRANSFER_DIR, returns highest existing N + 1 (1 if none). calls: popen, fgets, strcmp, sscanf, pclose.
__attribute__((unused)) static int unfinished_next_n() {
    int highest = 0;
    FILE* pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
    if (!pipe) return 1;
    char name[256];
    while (fgets(name, sizeof(name), pipe)) {
        size_t len = strlen(name);
        while (len > 0 && (name[len-1] == '\n' || name[len-1] == '\r')) name[--len] = '\0';
        if (len < 15 || strcmp(name + len - 4, ".txt") != 0) continue;
        int n = 0;
        if (sscanf(name, UNFINISHED_PREFIX "%d", &n) == 1 && n > highest) highest = n;
    }
    pclose(pipe);
    return highest + 1;
}

// function:unfinished_write — writes all UnfinishedState fields to unfinishedN.txt. calls: fopen, fprintf, fclose.
__attribute__((unused)) static void unfinished_write(int n, const UnfinishedState& s) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    fprintf(f, "sender_path=%s\n", s.sender_path.c_str());
    fprintf(f, "receiver_path=%s\n", s.receiver_path.c_str());
    fprintf(f, "last_packet=%u\n", s.last_packet);
    fprintf(f, "total_packets=%u\n", s.total_packets);
    fprintf(f, "file_size=%llu\n", (unsigned long long)s.file_size);
    fprintf(f, "big=%d\n", s.big);
    fprintf(f, "big_chunk=%u\n", s.big_chunk);
    fprintf(f, "big_chunk_total=%u\n", s.big_chunk_total);
    fprintf(f, "big_chunk_last=%u\n", s.big_chunk_last);
    fclose(f);
}

// function:unfinished_read — reads unfinishedN.txt into *out, true on success. calls: fopen, fgets, sscanf, fclose.
__attribute__((unused)) static bool unfinished_read(int n, UnfinishedState* out) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned long long tmpSize = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        char val[1900];
        if (sscanf(line, "sender_path=%1899[^\n]", val) == 1) out->sender_path = val;
        else if (sscanf(line, "receiver_path=%1899[^\n]", val) == 1) out->receiver_path = val;
        else if (sscanf(line, "last_packet=%u", &out->last_packet) == 1) {}
        else if (sscanf(line, "total_packets=%u", &out->total_packets) == 1) {}
        else if (sscanf(line, "file_size=%llu", &tmpSize) == 1) out->file_size = (uint64_t)tmpSize;
        else if (sscanf(line, "big=%d", &out->big) == 1) {}
        else if (sscanf(line, "big_chunk=%u", &out->big_chunk) == 1) {}
        else if (sscanf(line, "big_chunk_total=%u", &out->big_chunk_total) == 1) {}
        else if (sscanf(line, "big_chunk_last=%u", &out->big_chunk_last) == 1) {}
    }
    fclose(f);
    return true;
}

// function:unfinished_delete — unlinks unfinishedN.txt. calls: unlink.
__attribute__((unused)) static void unfinished_delete(int n) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    unlink(path.c_str());
}

// function:unfinished_read_by_name — reads a specific unfinished<N>.txt file from TRANSFER_DIR by exact filename.
// refuses filenames with '/', '..', non-.txt suffix, or missing unfinished prefix. true on success.
// calls: fopen, fgets, sscanf, fclose.
__attribute__((unused)) static bool unfinished_read_by_name(const std::string& filename, UnfinishedState* out) {
    if (filename.empty()) return false;
    if (filename.find('/') != std::string::npos) return false;
    if (filename.find("..") != std::string::npos) return false;
    if (filename.rfind(UNFINISHED_PREFIX, 0) != 0) return false;
    if (filename.size() < 5 || filename.substr(filename.size() - 4) != ".txt") return false;
    std::string path = std::string(TRANSFER_DIR) + "/" + filename;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned long long tmpSize = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        char val[1900];
        if (sscanf(line, "sender_path=%1899[^\n]", val) == 1) out->sender_path = val;
        else if (sscanf(line, "receiver_path=%1899[^\n]", val) == 1) out->receiver_path = val;
        else if (sscanf(line, "last_packet=%u", &out->last_packet) == 1) {}
        else if (sscanf(line, "total_packets=%u", &out->total_packets) == 1) {}
        else if (sscanf(line, "file_size=%llu", &tmpSize) == 1) out->file_size = (uint64_t)tmpSize;
        else if (sscanf(line, "big=%d", &out->big) == 1) {}
        else if (sscanf(line, "big_chunk=%u", &out->big_chunk) == 1) {}
        else if (sscanf(line, "big_chunk_total=%u", &out->big_chunk_total) == 1) {}
        else if (sscanf(line, "big_chunk_last=%u", &out->big_chunk_last) == 1) {}
    }
    fclose(f);
    return true;
}

// function:unfinished_delete_by_name — unlinks a specific unfinished<N>.txt file by exact filename. calls: unlink.
__attribute__((unused)) static void unfinished_delete_by_name(const std::string& filename) {
    std::string path = std::string(TRANSFER_DIR) + "/" + filename;
    unlink(path.c_str());
}

// function:do_resume_from_state — runs the resume pipeline for a given UnfinishedState.
// checks receiver_path exists, sets all ft* globals, maps buffers, spawns workers, sends RESUME_REQ wire packet.
// filename is used for cleanup; displayName is echoed in the reply.
// calls: unfinished_delete_by_name, join_ft_threads_if_needed, mmap, open, pread, read, close, blast_file_packet, send_to_client.
static void do_resume_from_state(const UnfinishedState& _s, const std::string& filename, const std::string& displayName, int fd) {
    struct stat _st;
    if (stat(_s.receiver_path.c_str(), &_st) != 0) {
        unfinished_delete_by_name(filename);
        send_to_client(fd, "file missing on receiver, unfinished entry erased\n");
        return;
    }
    int _n = 0;
    if (filename.rfind(UNFINISHED_PREFIX, 0) == 0) {
        size_t dot = filename.find(".txt");
        if (dot != std::string::npos && dot > strlen(UNFINISHED_PREFIX)) {
            _n = atoi(filename.substr(strlen(UNFINISHED_PREFIX), dot - strlen(UNFINISHED_PREFIX)).c_str());
        }
    }
    join_ft_threads_if_needed();
    ftLocalPath = _s.receiver_path;
    ftRemotePath = _s.sender_path;
    ftTotalPackets = _s.total_packets;
    ftPacketsWritten = _s.last_packet + 1;
    ftBigMode.store(_s.big != 0);
    ftBigFileSize.store(_s.file_size);
    ftBigTotalChunks.store(_s.big_chunk_total);
    ftBigCurrentChunk.store(_s.big_chunk);
    ftExactFileSize = (size_t)_s.file_size;
    g_unfinishedN.store(_n);

    if (_s.big) {
        uint64_t _chunkOff = (uint64_t)_s.big_chunk * FT_BIG_CHUNK_SIZE;
        uint64_t _chunkSize = _s.file_size - _chunkOff;
        if (_chunkSize > FT_BIG_CHUNK_SIZE) _chunkSize = FT_BIG_CHUNK_SIZE;
        ftRecvExactSize = (size_t)_chunkSize;
        ftRecvMapSize = FT_BIG_BUFFER_SIZE;
        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ftRecvBuffer == MAP_FAILED) {
            ftRecvBuffer = nullptr;
            send_to_client(fd, "resume failed mmap\n");
            reset_file_transfer_state();
            return;
        }
        int _ffd = open(ftLocalPath.c_str(), O_RDONLY);
        if (_ffd >= 0) {
            size_t _toRead = (size_t)(_s.last_packet + 1) * FT_DATA_SIZE;
            if (_toRead > ftRecvExactSize) _toRead = ftRecvExactSize;
            size_t _got = 0;
            while (_got < _toRead) {
                ssize_t _rn = pread(_ffd, ftRecvBuffer + _got, _toRead - _got, (off_t)(_chunkOff + _got));
                if (_rn <= 0) break;
                _got += (size_t)_rn;
            }
            close(_ffd);
        }
    } else {
        ftRecvExactSize = (size_t)_s.file_size;
        ftRecvMapSize = ftRecvExactSize + (5ULL * 1024 * 1024);
        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ftRecvBuffer == MAP_FAILED) {
            ftRecvBuffer = nullptr;
            send_to_client(fd, "resume failed mmap\n");
            reset_file_transfer_state();
            return;
        }
        int _ffd = open(ftLocalPath.c_str(), O_RDONLY);
        if (_ffd >= 0) {
            size_t _toRead = (size_t)(_s.last_packet + 1) * FT_DATA_SIZE;
            if (_toRead > ftRecvExactSize) _toRead = ftRecvExactSize;
            size_t _got = 0;
            while (_got < _toRead) {
                ssize_t _rn = read(_ffd, ftRecvBuffer + _got, _toRead - _got);
                if (_rn <= 0) break;
                _got += (size_t)_rn;
            }
            close(_ffd);
        }
    }

    {
        std::lock_guard<std::mutex> lock(ftMutex);
        ftPacketGot.assign(_s.total_packets, false);
        for (uint32_t _i = 0; _i <= _s.last_packet && _i < _s.total_packets; _i++) {
            ftPacketGot[_i] = true;
        }
        ftCurrentBatchEnd = UINT32_MAX;
        ftLastDataRecvAt = std::chrono::steady_clock::now();
        ftLastPrReqAt = std::chrono::steady_clock::now();
        ftLastActivityAt = std::chrono::steady_clock::now();
        mode = FILE_RECEIVING;
    }

    ftHashThreadShouldRun = true;
    ftHashThread = std::thread(ft_hash_verifier_thread_func);
    ftDiskThreadShouldRun = true;
    ftDiskThread = std::thread(ft_disk_writer_thread_func);
    ftTimerThreadShouldRun = true;
    ftTimerThread = std::thread(ft_timer_thread_func);

    std::string _req = "RESUME_REQ:[" + _s.sender_path + "]:" + std::to_string(_s.last_packet) + ":" + std::to_string(_s.total_packets) + ":" + std::to_string(_s.file_size) + ":" + std::to_string(_s.big) + ":" + std::to_string(_s.big_chunk) + ":" + std::to_string(_s.big_chunk_total) + ":" + std::to_string(_s.big_chunk_last);
    blast_file_packet((const unsigned char*)_req.c_str(), _req.size());
    send_to_client(fd, "resume requested for " + displayName + "\n");
}

// function:unfinished_find_by_receiver_path — scans all files, returns N where receiver_path matches, 0 if none. calls: popen, fgets, unfinished_read, pclose.
__attribute__((unused)) static int unfinished_find_by_receiver_path(const std::string& receiver_path) {
    FILE* pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
    if (!pipe) return 0;
    char name[256];
    int found = 0;
    while (fgets(name, sizeof(name), pipe)) {
        size_t len = strlen(name);
        while (len > 0 && (name[len-1] == '\n' || name[len-1] == '\r')) name[--len] = '\0';
        if (len < 15 || strcmp(name + len - 4, ".txt") != 0) continue;
        int n = 0;
        if (sscanf(name, UNFINISHED_PREFIX "%d", &n) != 1 || n <= 0) continue;
        UnfinishedState s;
        if (unfinished_read(n, &s) && s.receiver_path == receiver_path) { found = n; break; }
    }
    pclose(pipe);
    return found;
}

// g_ftAbortMutex — serializes abort save+reset between watchdog + listener.
static std::mutex g_ftAbortMutex;

// function:ft_save_unfinished_state — saves contiguous received packets to disk + writes unfinishedN.txt. No-op if buffer empty. calls: open, pwrite, write, close, unfinished_next_n, unfinished_write, unfinished_delete.
static void ft_save_unfinished_state() {
    if (ftRecvBuffer == nullptr || ftRecvBuffer == MAP_FAILED) return;
    uint32_t _X = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lock(ftMutex);
        for (uint32_t _i = 0; _i < ftPacketGot.size(); _i++) {
            if (!ftPacketGot[_i]) break;
            _X = _i;
        }
    }
    if (_X == UINT32_MAX) return;
    size_t _bytesToSave = (size_t)(_X + 1) * FT_DATA_SIZE;
    if (_bytesToSave > ftRecvExactSize) _bytesToSave = ftRecvExactSize;
    if (ftBigMode.load()) {
        int _ofd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT, 0644);
        if (_ofd != -1) {
            uint64_t _chunkOff = (uint64_t)ftBigCurrentChunk.load() * FT_BIG_CHUNK_SIZE;
            size_t _written = 0;
            while (_written < _bytesToSave) {
                ssize_t _n = pwrite(_ofd, ftRecvBuffer + _written, _bytesToSave - _written, (off_t)(_chunkOff + _written));
                if (_n <= 0) { if (_n < 0 && errno == EINTR) continue; break; }
                _written += (size_t)_n;
            }
            close(_ofd);
        }
    } else {
        int _ofd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (_ofd != -1) {
            size_t _written = 0;
            while (_written < _bytesToSave) {
                ssize_t _n = write(_ofd, ftRecvBuffer + _written, _bytesToSave - _written);
                if (_n <= 0) break;
                _written += (size_t)_n;
            }
            close(_ofd);
        }
    }
    UnfinishedState _s;
    _s.sender_path = ftRemotePath;
    _s.receiver_path = ftLocalPath;
    _s.last_packet = _X;
    _s.total_packets = ftTotalPackets;
    _s.file_size = ftBigMode.load() ? ftBigFileSize.load() : (uint64_t)ftRecvExactSize;
    _s.big = ftBigMode.load() ? 1 : 0;
    _s.big_chunk = ftBigCurrentChunk.load();
    _s.big_chunk_total = ftBigTotalChunks.load();
    _s.big_chunk_last = _X;
    int _oldN = g_unfinishedN.load();
    int _newN = unfinished_next_n();
    unfinished_write(_newN, _s);
    if (_oldN > 0 && _oldN != _newN) unfinished_delete(_oldN);
    g_unfinishedN.store(_newN);
}

// function:ft_watchdog_thread_func — background thread. runs forever, checks every 500ms
// whether the current transfer mode (PATH_WAITING / DAEMON_WAITING / FILE_SENDING /
// FILE_RECEIVING / CONFIRMATION_WAIT) has been idle for more than FT_IDLE_TIMEOUT_SEC (10s).
// if yes, stops all transfer workers, closes fd, notifies command clients, returns to
// BLASTING. calls: join threads inline, reset_file_transfer_state, send_to_client.
static void ft_watchdog_thread_func() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        Mode curMode = mode;
        if (curMode != PATH_WAITING && curMode != DAEMON_WAITING &&
            curMode != FILE_SENDING && curMode != FILE_RECEIVING &&
            curMode != CONFIRMATION_WAIT) continue;

        auto now = std::chrono::steady_clock::now();
        if (now - ftLastActivityAt <= std::chrono::seconds(FT_IDLE_TIMEOUT_SEC)) continue;

        // idle too long — abort and go back to BLASTING
        if (ftBigMode.load()) {
            // let other side know to free its chunk RAM ASAP 🔔
            for (int _ab = 0; _ab < 3; _ab++) {
                blast_file_packet((const unsigned char*)"BIG_ABORT", 9);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        ftHashThreadShouldRun = false;
        ftHashCV.notify_all();
        if (ftHashThread.joinable()) ftHashThread.join();

        ftDiskThreadShouldRun = false;
        ftDiskCV.notify_all();
        if (ftDiskThread.joinable()) ftDiskThread.join();

        ftTimerThreadShouldRun = false;
        if (ftTimerThread.joinable()) ftTimerThread.join();

        ftSendThreadShouldRun = false;
        if (ftSendThread.joinable()) ftSendThread.join();

        if (ftFd != -1) { close(ftFd); ftFd = -1; }

        {
            std::lock_guard<std::mutex> abortLock(g_ftAbortMutex);
            if (mode != curMode) continue;
            if (curMode == FILE_RECEIVING) ft_save_unfinished_state();
            {
                std::lock_guard<std::mutex> clock(clientsMutex);
                for (auto& c : clients) {
                    if (c.isCommand) {
        const char* msg = "transfer aborted — 10s idle timeout\n";
        send_best_effort(c.fd, msg, strlen(msg));
    }
                }
            }
            mode = BLASTING;
            reset_file_transfer_state();
        }
    }
}

// function:restart_send_thread — safely joins any old ftSendThread and starts
// a fresh one at startPacket, guarded by ftSendThreadMutex so two callers
// (BOK handler, PC-resume thread, ACCEPTED handler) can never race to
// construct into ftSendThread at the same time. calls: join_ft_threads_if_needed.
void restart_send_thread(uint32_t startPacket) {
    std::lock_guard<std::mutex> lock(ftSendThreadMutex);
    join_ft_threads_if_needed();
    ftSendEpoch++; // this is a fresh batch — any zombie PC-resume thread from an older batch is now stale
    ftSendThreadShouldRun = true;
    ftSendThread = std::thread(file_send_thread_func, startPacket);
}

// function:build_and_send_data_packet — packs one 16-byte file-transfer
// header (counter, total, zeroed hash, data length) plus the given data
// slice, then sends it via blast_file_packet.
// calls: pack_uint24, blast_file_packet
int build_and_send_data_packet(uint32_t counter, uint32_t total, uint32_t offset, size_t dataLen) {
    unsigned char pkt[FT_HEADER_SIZE + FT_DATA_SIZE];
    if (offset + dataLen > ftExactFileSize || dataLen > FT_DATA_SIZE) {
        return -1;
    }

    memcpy(pkt + FT_HEADER_SIZE, ftFileBuffer + offset, dataLen);
    pack_uint24(pkt, counter);
    pack_uint24(pkt + 3, total);

    // Hash the payload only. The hash is stored in canonical big-endian form so
    // the on-wire representation is independent of CPU endianness.
    const XXH64_hash_t hash = XXH64(pkt + FT_HEADER_SIZE, dataLen, 0);
    XXH64_canonical_t canonical;
    XXH64_canonicalFromHash(&canonical, hash);
    memcpy(pkt + 6, canonical.digest, sizeof(canonical.digest));

    pkt[14] = (dataLen >> 8) & 0xFF;
    pkt[15] = dataLen & 0xFF;
    // chunk byte — lets receiver drop late packets from a previous chunk 🧩
    pkt[16] = (unsigned char)ftBigCurrentChunk.load();
    return blast_file_data_packet(pkt, FT_HEADER_SIZE + dataLen);
}

// Returns the exact payload size for a packet index, including the final short packet.
static size_t ft_packet_data_len(uint32_t packetIndex) {
    if (packetIndex >= ftTotalPackets || ftFileBuffer == nullptr) return 0;
    const size_t offset = (size_t)packetIndex * FT_DATA_SIZE;
    if (offset >= ftExactFileSize) return 0;
    const size_t remaining = ftExactFileSize - offset;
    return remaining < FT_DATA_SIZE ? remaining : FT_DATA_SIZE;
}

// function:ft_hash_verifier_thread_func — verifies incoming file packets with
// XXH64 off the pcap listener's hot path, then forwards only valid packets to disk.
void ft_hash_verifier_thread_func() {
    while (ftHashThreadShouldRun) {
        HashTask task;
        {
            std::unique_lock<std::mutex> lock(ftHashMutex);
            ftHashCV.wait(lock, [] {
                return !ftHashQueue.empty() || !ftHashThreadShouldRun;
            });
            if (!ftHashThreadShouldRun && ftHashQueue.empty()) break;
            task = std::move(ftHashQueue.front());
            ftHashQueue.pop();
        }

        const XXH64_hash_t actualHash = XXH64(task.data.data(), task.dataLen, 0);
        if (actualHash != task.expectedHash) {
            // Corrupt packet: deliberately do not mark ftPacketGot and do not write it.
            // The existing PR/recovery mechanism will see this packet as missing.
            continue;
        }

        DiskTask diskTask{};
        diskTask.counter = task.counter;
        diskTask.total = task.total;
        diskTask.offset = task.offset;
        diskTask.dataLen = task.dataLen;
        memcpy(diskTask.data.data(), task.data.data(), task.dataLen);

        {
            std::lock_guard<std::mutex> dLock(ftDiskMutex);
            if (ftDiskQueue.size() < 4096) {
                ftDiskQueue.push(std::move(diskTask));
                ftDiskCV.notify_one();
            }
        }
    }

    // Drain any tasks already queued before shutdown if the worker was asked to stop
    // but the queue still contains work. This keeps thread shutdown deterministic.
    while (true) {
        HashTask task;
        {
            std::lock_guard<std::mutex> lock(ftHashMutex);
            if (ftHashQueue.empty()) break;
            task = std::move(ftHashQueue.front());
            ftHashQueue.pop();
        }

        const XXH64_hash_t actualHash = XXH64(task.data.data(), task.dataLen, 0);
        if (actualHash != task.expectedHash) continue;

        DiskTask diskTask{};
        diskTask.counter = task.counter;
        diskTask.total = task.total;
        diskTask.offset = task.offset;
        diskTask.dataLen = task.dataLen;
        memcpy(diskTask.data.data(), task.data.data(), task.dataLen);
        {
            std::lock_guard<std::mutex> dLock(ftDiskMutex);
            ftDiskQueue.push(std::move(diskTask));
            ftDiskCV.notify_one();
        }
    }
}

// function:ft_disk_writer_thread_func — groups up to 256 packets, merges contiguous blocks, and writes together 💾
void ft_disk_writer_thread_func() {
    while (ftDiskThreadShouldRun) {
        std::vector<DiskTask> batch;
        {
            std::unique_lock<std::mutex> lock(ftDiskMutex);
            ftDiskCV.wait(lock, []{ return !ftDiskQueue.empty() || !ftDiskThreadShouldRun; });
            if (!ftDiskThreadShouldRun && ftDiskQueue.empty()) break;
            
            // Grab a bunch of packets at once! (up to 256)
            while (!ftDiskQueue.empty() && batch.size() < 256) {
                batch.push_back(std::move(ftDiskQueue.front()));
                ftDiskQueue.pop();
            }
        }
        
        if (batch.empty() || ftRecvBuffer == nullptr) continue;

        // Sort by offset so contiguous packets sit next to each other
        std::sort(batch.begin(), batch.end(), [](const DiskTask& a, const DiskTask& b) {
            return a.offset < b.offset;
        });

        uint32_t totalTotal = batch.front().total; // For progress reporting
        uint32_t newlyWrittenCount = 0;
        uint32_t currentGotCount = 0;

        // Merge contiguous chunks and pwrite!
        size_t i = 0;
        while (i < batch.size()) {
            size_t start_i = i;
            size_t current_offset = batch[i].offset;
            size_t total_len = batch[i].dataLen;
            i++;
            
            // Find how many packets stick together
            while (i < batch.size() && batch[i].offset == current_offset + total_len) {
                total_len += batch[i].dataLen;
                current_offset = batch[i].offset;
                i++;
            }
            
            ssize_t wrote = -1;
            if (i - start_i == 1) {
                // Just one packet standing alone
                memcpy(ftRecvBuffer + batch[start_i].offset, batch[start_i].data.data(), total_len);
                wrote = (ssize_t)total_len;
            } else {
                // Group of packets! Merge them into one buffer
                std::vector<uint8_t> merged(total_len);
                size_t pos = 0;
                for (size_t j = start_i; j < i; j++) {
                    memcpy(merged.data() + pos, batch[j].data.data(), batch[j].dataLen);
                    pos += batch[j].dataLen;
                }
                memcpy(ftRecvBuffer + batch[start_i].offset, merged.data(), total_len);
                wrote = (ssize_t)total_len;
            }

            if (wrote == (ssize_t)total_len) {
                std::lock_guard<std::mutex> lock(ftMutex);
                for (size_t j = start_i; j < i; j++) {
                    if (batch[j].counter < ftPacketGot.size() && !ftPacketGot[batch[j].counter]) {
                        ftPacketGot[batch[j].counter] = true;
                        newlyWrittenCount++;
                        currentGotCount = ++ftPacketsWritten;
                    }
                }
            }
        }

        if (newlyWrittenCount > 0) {
            // If we crossed a 1000-packet milestone in this batch, send progress
            if (currentGotCount / 1000 > (currentGotCount - newlyWrittenCount) / 1000) {
                send_progress(currentGotCount, totalTotal);
            }
            maybe_log_packet_event("wrote batch of " + std::to_string(batch.size()) + " packets");
        }
    }
}

// function:ft_timer_thread_func — background tick (every 50ms). During
// FILE_RECEIVING it only checks the CURRENT 10k batch (not the whole file):
// sends BOK once that batch is fully in (or DN if it was the last batch),
// asks for gap-repair (PR) if the batch's last packet landed but pieces are
// still missing, and pings PC if data goes silent mid-batch. CONFIRMATION_WAIT
// on the uploader side has no timer-driven action here — the receiver drives it.
// calls: build_and_send_data_packet, blast_file_packet, send_to_client
void ft_timer_thread_func() {
    while (ftTimerThreadShouldRun) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        if (mode == FILE_RECEIVING) {
            auto now = std::chrono::steady_clock::now();

            // how many packets should be in by now for the CURRENT 10k batch
            // only (not the whole file) — UINT32_MAX means no batch boundary known yet
            uint32_t batchLimit = 0;
            if (ftCurrentBatchEnd != UINT32_MAX) {
                batchLimit = (ftCurrentBatchEnd + 1 < ftTotalPackets) ? (ftCurrentBatchEnd + 1) : ftTotalPackets;
            }

            // figure out if we've received the whole current batch
bool allGot = false;
bool lastGot = false;
int missingIdx = -1;

if (batchLimit > 0) {
    std::lock_guard<std::mutex> lock(ftMutex);

    allGot = true;
    lastGot = ftPacketGot[batchLimit - 1];

    for (uint32_t i = 0; i < batchLimit; i++) {
        if (!ftPacketGot[i]) {
            allGot = false;
            missingIdx = (int)i;
            break;
        }
    }
}
            if (batchLimit > 0 && allGot) {
                if (ftCurrentBatchEnd == ftTotalPackets - 1) {
                    // LAST BATCH: ftPacketGot is updated only after a successful pwrite(),
                    // so every packet in the batch has already been verified and written.
                    // Stop the verifier and disk writer before closing the file descriptor. 💾
                    ftHashThreadShouldRun = false;
                    ftHashCV.notify_all();
                    if (ftHashThread.joinable()) ftHashThread.join();

                    ftDiskThreadShouldRun = false;
                    ftDiskCV.notify_all();
                    if (ftDiskThread.joinable()) ftDiskThread.join();

                    // ===== BIG MODE: 500MB chunk finished, flush at offset + ask for next ===== 🧩
                    if (ftBigMode.load()) {
                        ftLastActivityAt = std::chrono::steady_clock::now();
                        // pwrite current chunk at its file offset, loop until every byte lands 💾
                        if (ftRecvBuffer != nullptr) {
                            int outFd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT, 0644);
                            if (outFd != -1) {
                                uint64_t chunkOffset = (uint64_t)ftBigCurrentChunk.load() * FT_BIG_CHUNK_SIZE;
                                size_t totalWritten = 0;
                                while (totalWritten < ftRecvExactSize) {
                                    ssize_t n = pwrite(outFd, ftRecvBuffer + totalWritten,
                                                       ftRecvExactSize - totalWritten,
                                                       (off_t)(chunkOffset + totalWritten));
                                    if (n <= 0) {
                                        if (n < 0 && errno == EINTR) continue;
                                        break;
                                    }
                                    totalWritten += (size_t)n;
                                }
                                close(outFd);
                            }
                        }

                        uint32_t curChunk = ftBigCurrentChunk.load();
                        uint32_t totChunks = ftBigTotalChunks.load();
                        if (curChunk + 1 >= totChunks) {
                            // last chunk of file → DN path
                            for (int _dn = 0; _dn < 20; _dn++) {
                                blast_file_packet((const unsigned char*)"DN", 2);
                                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            }
                            {
                                std::lock_guard<std::mutex> clock(clientsMutex);
                                for (auto& c : clients) {
                                    if (c.isCommand) {
                                        send_to_client(c.fd, "file recieved successfully\n");
                                        send_to_client(c.fd, "FILETRANSUC\n");
                                    }
                                }
                            }
                            {
                                int _n = g_unfinishedN.load();
                                if (_n > 0) {
                                    unfinished_delete(_n);
                                    g_unfinishedN.store(0);
                                }
                            }
                            mode = BLASTING;
                            ftTimerThreadShouldRun = false;
                            reset_file_transfer_state();
                            continue;
                        } else {
                            // more chunks → advance, reset per-chunk state, restart threads, say READY
                            uint32_t nextChunk = curChunk + 1;
                            ftBigCurrentChunk.store(nextChunk);
                            uint64_t fileSize = ftBigFileSize.load();
                            uint64_t chunkOffset = (uint64_t)nextChunk * FT_BIG_CHUNK_SIZE;
                            uint64_t chunkSize = fileSize - chunkOffset;
                            if (chunkSize > FT_BIG_CHUNK_SIZE) chunkSize = FT_BIG_CHUNK_SIZE;
                            ftRecvExactSize = (size_t)chunkSize;
                            {
                                std::lock_guard<std::mutex> lock(ftMutex);
                                ftPacketGot.clear();
                                ftTotalPackets = 0;
                                ftCurrentBatchEnd = UINT32_MAX;
                                ftPacketsWritten = 0;
                                ftLastDataRecvAt = std::chrono::steady_clock::now();
                                ftLastPrReqAt = std::chrono::steady_clock::now();
                            }
                            ftHashThreadShouldRun = true;
                            ftHashThread = std::thread(ft_hash_verifier_thread_func);
                            ftDiskThreadShouldRun = true;
                            ftDiskThread = std::thread(ft_disk_writer_thread_func);
                            std::string ready = "BIG_READY:" + std::to_string(nextChunk);
                            blast_file_packet((const unsigned char*)ready.c_str(), ready.size());
                            ftLastActivityAt = std::chrono::steady_clock::now();
                            continue;
                        }
                    }

                    // flush receiver-side RAM buffer to disk 💾
                    if (ftRecvBuffer != nullptr) {
                        int outFd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
                        if (outFd != -1) {
                            size_t totalWritten = 0;
                            while (totalWritten < ftRecvExactSize) {
                                ssize_t n = write(outFd, ftRecvBuffer + totalWritten, ftRecvExactSize - totalWritten);
                                if (n <= 0) break;
                                totalWritten += (size_t)n;
                            }
                            close(outFd);
                        }
                    }
                    for (int _dn = 0; _dn < 20; _dn++) {
                        blast_file_packet((const unsigned char*)"DN", 2);
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) {
                                send_to_client(c.fd, "file recieved successfully\n");
                                send_to_client(c.fd, "FILETRANSUC\n");
                            }
                        }
                    }
                    {
                        int _n = g_unfinishedN.load();
                        if (_n > 0) {
                            unfinished_delete(_n);
                            g_unfinishedN.store(0);
                        }
                    }
                    mode = BLASTING;
                    ftTimerThreadShouldRun = false;
                    reset_file_transfer_state();
                    continue;
                } else {
                    // this 10k batch is fully in — greenlight the sender for the next one
                    std::string bok = "BOK:" + std::to_string(ftCurrentBatchEnd);
                    blast_file_packet((const unsigned char*)bok.c_str(), bok.size());
                    ftCurrentBatchEnd = UINT32_MAX; // wait for the next BEND before checking again
                }
            } else if (batchLimit > 0 &&
           lastGot &&
           missingIdx != -1 &&
           now - ftLastDataRecvAt >= std::chrono::milliseconds(20)) {
                // last packet of THIS batch has landed but there are gaps before it — safe to ask, sender should be free by now
                if (now - ftLastPrReqAt >= std::chrono::milliseconds(20)) {
                    std::vector<unsigned char> prBuf;
                    prBuf.push_back('P');
                    prBuf.push_back('R');
                    int requestedCount = 0;

                    {
                        std::lock_guard<std::mutex> lock(ftMutex);
                        uint32_t i = 0;
                        while (i < batchLimit && prBuf.size() < 1400) { // Keep under MTU limit!
                            if (ftPacketGot[i]) { i++; continue; }

                            // Count how many consecutive packets are missing
                            uint32_t c = 1;
                            while (i + c < batchLimit && !ftPacketGot[i + c]) c++;

                            if (c >= 5) {
                                // 🏎️ RANGE TRICK: 5 or more missing -> use Range Block (7 bytes)
                                if (prBuf.size() + 7 > 1400) break; // Buffer full, send what we have
                                prBuf.push_back('R');
                                unsigned char tmp[3];
                                pack_uint24(tmp, i); // Start packet
                                prBuf.insert(prBuf.end(), tmp, tmp + 3);
                                pack_uint24(tmp, i + c - 1); // End packet
                                prBuf.insert(prBuf.end(), tmp, tmp + 3);
                                
                                requestedCount += c;
                                i += c; // Jump ahead
                            } else {
                                // 🧠 BITMAP TRICK: Scattered losses -> pack up to 256 bits
                                uint32_t base = i;
                                uint32_t scanLen = batchLimit - base;
                                if (scanLen > 256) scanLen = 256; // Max 32 bytes of bitmap
                                
                                uint8_t numBytes = (scanLen + 7) / 8;
                                if (prBuf.size() + 5 + numBytes > 1400) break; // Buffer full
                                
                                prBuf.push_back('B');
                                unsigned char tmp[3];
                                pack_uint24(tmp, base); // Base packet
                                prBuf.insert(prBuf.end(), tmp, tmp + 3);
                                prBuf.push_back(numBytes);
                                
                                for (uint8_t b = 0; b < numBytes; b++) {
                                    uint8_t bits = 0;
                                    for (uint8_t bit = 0; bit < 8; bit++) {
                                        uint32_t pktIdx = base + b * 8 + bit;
                                        if (pktIdx < batchLimit && !ftPacketGot[pktIdx]) {
                                            bits |= (1 << bit); // Flip the bit to 1!
                                            requestedCount++;
                                        }
                                    }
                                    prBuf.push_back(bits);
                                }
                                i += scanLen; // Jump ahead by bitmap coverage
                            }
                        }
                    }

                    if (prBuf.size() > 2) { // Only blast if we added actual blocks
                        blast_file_packet(prBuf.data(), prBuf.size());
                        ftLastPrReqAt = now;
                        ftPcLooping = false;
                        maybe_log_packet_event("sent hybrid PR requesting " + std::to_string(requestedCount) + " packets");
                    }
                }
            } else if (now - ftLastDataRecvAt >= std::chrono::seconds(2)) {
                // total silence mid-stream (sender not done, but stopped sending) — ask it to resume
                ftPcLooping = true;
                if (now - ftLastPcSentAt >= std::chrono::seconds(2)) {
                    uint32_t lastGood = 0;
                    {
                        std::lock_guard<std::mutex> lock(ftMutex);
                        // walk from 0, stop at first hole, so sender resumes from the real gap
                        uint32_t i = 0;
                        while (i < ftPacketGot.size() && ftPacketGot[i]) i++;
                        lastGood = (i == 0) ? UINT32_MAX : (i - 1);
                    }
                    std::string pc = "PC:" + std::to_string(lastGood);
                    blast_file_packet((const unsigned char*)pc.c_str(), pc.size());
                    ftLastPcSentAt = now;
                }
            }
        } else if (mode == CONFIRMATION_WAIT) {
            // no timer-driven fallback here anymore — receiver's own 50ms scan
            // loop already re-sends a fresh PR batch on its own if packets
            // never arrive, so a sender-side timeout would just duplicate that.
        } else if (mode != FILE_RECEIVING && mode != CONFIRMATION_WAIT) {
            ftTimerThreadShouldRun = false;
        }
    }
}

// function:load_big_chunk — reads chunk K from ftLocalPath into a fresh 505MB buffer.
// frees the previous chunk buffer first so peak RAM stays at 505MB. sets ftFileBuffer,
// ftMapSize, ftExactFileSize, ftTotalPackets to CHUNK-LOCAL dimensions. 🧩
static void load_big_chunk(uint32_t chunkIdx) {
    // free old buffer first so we never hold two chunks at once 🧹
    {
        std::lock_guard<std::mutex> lock(ftMutex);
        if (ftFileBuffer != nullptr && ftFileBuffer != MAP_FAILED) {
            munmap(ftFileBuffer, ftMapSize);
            ftFileBuffer = nullptr;
        }
        ftMapSize = 0;
        ftExactFileSize = 0;
        ftTotalPackets = 0;
    }

    uint64_t fileSize = ftBigFileSize.load();
    uint64_t chunkOffset = (uint64_t)chunkIdx * FT_BIG_CHUNK_SIZE;
    if (chunkOffset >= fileSize) return;
    uint64_t chunkSize = fileSize - chunkOffset;
    if (chunkSize > FT_BIG_CHUNK_SIZE) chunkSize = FT_BIG_CHUNK_SIZE;

    int fd = open(ftLocalPath.c_str(), O_RDONLY);
    if (fd == -1) return;

    uint8_t* buf = (uint8_t*)mmap(nullptr, FT_BIG_BUFFER_SIZE, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) { close(fd); return; }

    size_t totalRead = 0;
    while (totalRead < chunkSize) {
        ssize_t n = pread(fd, buf + totalRead, chunkSize - totalRead, (off_t)(chunkOffset + totalRead));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        totalRead += (size_t)n;
    }
    close(fd);

    if (totalRead < chunkSize) {
        munmap(buf, FT_BIG_BUFFER_SIZE);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(ftMutex);
        ftFileBuffer = buf;
        ftMapSize = FT_BIG_BUFFER_SIZE;
        ftExactFileSize = (size_t)chunkSize;
        ftTotalPackets = (uint32_t)((chunkSize + FT_DATA_SIZE - 1) / FT_DATA_SIZE);
        if (ftTotalPackets == 0) ftTotalPackets = 1;
    }
    ftBigCurrentChunk.store(chunkIdx);
}

// function:file_send_thread_func — FILE_SENDING worker: sends only ONE
// 10k-packet batch starting at startPacket (opening the file + computing
// totals first if this is a fresh start), blasts a BEND marker with that
// batch's last packet index, then switches to CONFIRMATION_WAIT so the
// receiver can confirm the batch (or ask for repairs) before the next
// batch is kicked off via a BOK message.
// calls: build_and_send_data_packet, blast_file_packet, send_progress
void file_send_thread_func(uint32_t startPacket) {
    // open file when buffer is empty OR when starting a new chunk (startPacket == 0);
    // on BOK/PC resume the buffer is already loaded, skip re-open
    if (!ftFileBuffer || startPacket == 0) {
        if (ftBigMode.load()) {
            // big mode — load chunk current first, then send its batches 🧩
            ftLastActivityAt = std::chrono::steady_clock::now();
            load_big_chunk(ftBigCurrentChunk.load());
            if (ftFileBuffer == nullptr || ftExactFileSize == 0) {
                blast_file_packet((const unsigned char*)"BIG_ABORT", 9);
                {
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_to_client(c.fd, "big chunk load failed, aborting\n");
                    }
                }
                mode = BLASTING;
                reset_file_transfer_state();
                return;
            }
        } else {
        int fd = open(ftLocalPath.c_str(), O_RDONLY);
        if (fd == -1) {
            mode = BLASTING;
            reset_file_transfer_state();
            return;
        }
        struct stat st;
        fstat(fd, &st);
        ftExactFileSize = (size_t)st.st_size;

        // anonymous mmap sized file + 5MB slack, then load whole file into it 🚀
        ftMapSize = ftExactFileSize + (5ULL * 1024 * 1024);
        ftFileBuffer = (uint8_t*)mmap(nullptr, ftMapSize, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ftFileBuffer == MAP_FAILED) {
            ftFileBuffer = nullptr;
            close(fd);
            mode = BLASTING;
            reset_file_transfer_state();
            return;
        }

        // load file bytes into the anonymous buffer before blasting 🚀
        size_t got = 0;
        while (got < ftExactFileSize) {
            ssize_t n = read(fd, ftFileBuffer + got, ftExactFileSize - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        close(fd);

        if (got < ftExactFileSize) {
            mode = BLASTING;
            reset_file_transfer_state();
            return;
        }

        ftTotalPackets = (uint32_t)((ftExactFileSize + FT_DATA_SIZE - 1) / FT_DATA_SIZE);
        if (ftTotalPackets == 0) ftTotalPackets = 1;
        }
    }

    size_t fileSize = ftExactFileSize;

    // only this ONE 10k batch gets sent per call — the rest waits for a BOK
    uint32_t batchEnd = startPacket + FT_BATCH_SIZE;
    if (batchEnd > ftTotalPackets) batchEnd = ftTotalPackets;

    for (uint32_t i = startPacket; i < batchEnd && ftSendThreadShouldRun; i++) {
        size_t offset = (size_t)i * FT_DATA_SIZE;
        size_t remaining = fileSize - offset;
        size_t chunkLen = remaining < FT_DATA_SIZE ? remaining : FT_DATA_SIZE;
        build_and_send_data_packet(i, ftTotalPackets, (uint32_t)offset, chunkLen);
        if ((i & 0x3F) == 0) ftLastActivityAt = std::chrono::steady_clock::now();
        // No artificial delay. Receiver-side backpressure/recovery handles overload.
        maybe_log_packet_event("sent packet " + std::to_string(i) + "/" + std::to_string(ftTotalPackets));
        if ((i + 1) % 1000 == 0) send_progress(i + 1, ftTotalPackets);
    }
    send_progress(batchEnd, ftTotalPackets);

    // tell the receiver exactly where this batch ends so it checks the
    // right range instead of waiting on the whole file
    std::string bend = "BEND:" + std::to_string(batchEnd - 1);
    blast_file_packet((const unsigned char*)bend.c_str(), bend.size());

    mode = CONFIRMATION_WAIT;
    // NOTE: can't call join_ft_threads_if_needed() here — this function IS
    // running as ftSendThread's body, so joining ftSendThread would be a
    // self-join (thread::join throws "Resource deadlock would occur").
    // Only the old timer thread is safe/needed to join here.
    if (ftTimerThread.joinable()) ftTimerThread.join();
    ftTimerThreadShouldRun = true;
    ftTimerThread = std::thread(ft_timer_thread_func);
}

// function:get_interface_list_string — enumerates interfaces via
// pcap_findalldevs and builds a numbered list string to send to a client.
// calls: pcap_findalldevs, pcap_freealldevs
std::string get_interface_list_string(std::vector<std::string>& outNames) {
    pcap_if_t* alldevs;
    char errbuf[PCAP_ERRBUF_SIZE];
    outNames.clear();

    if (pcap_findalldevs(&alldevs, errbuf) == -1) {
        return std::string("error listing interfaces: ") + errbuf;
    }

    std::string listStr;
    pcap_if_t* d;
    int i = 0;
    for (d = alldevs; d != nullptr; d = d->next, i++) {
        outNames.push_back(d->name);
        listStr += "[" + std::to_string(i) + "] " + d->name;
        if (d->description) {
            listStr += " - ";
            listStr += d->description;
        }
        listStr += "\n";
    }

    pcap_freealldevs(alldevs);
    return listStr;
}

// stored interface list from the last time we asked, so we can resolve the
// number the client picks back into an interface name.
static std::vector<std::string> lastIfaceList;

// function:open_chosen_interface — opens the interface the client picked
// with pcap_open_live, ready for sending.
// calls: pcap_open_live
bool open_chosen_interface(const std::string& ifaceName) {
    char errbuf[PCAP_ERRBUF_SIZE];

    // Capture handle.
    pcapHandle = pcap_create(ifaceName.c_str(), errbuf);
    if (!pcapHandle) {
        return false;
    }

    if (pcap_set_snaplen(pcapHandle, 65535) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    if (pcap_set_promisc(pcapHandle, 1) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    // Keep the original fast 1ms capture timeout.
    if (pcap_set_timeout(pcapHandle, 1) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    int bufferResult = pcap_set_buffer_size(
        pcapHandle, 16 * 1024 * 1024
    );
    (void)bufferResult;

    if (pcap_activate(pcapHandle) != 0) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    // Separate handle ONLY for transmission.
    // This prevents packet injection from contending with capture.
    pcapSendHandle = pcap_open_live(
        ifaceName.c_str(),
        65535,
        0,
        1,
        errbuf
    );

    if (!pcapSendHandle) {
        pcap_close(pcapHandle);
        pcapHandle = nullptr;
        return false;
    }

    return true;
}

// function:find_iface_by_prefix — walks all interfaces via pcap_findalldevs,
// returns the first name starting with the given prefix (e.g "wl" or "ap")
// into outFirst, and counts total matches into outCount.
// calls: pcap_findalldevs, pcap_freealldevs
void find_iface_by_prefix(const std::string& prefix, std::string& outFirst, int& outCount) {
    pcap_if_t* alldevs;
    char errbuf[PCAP_ERRBUF_SIZE];
    outFirst = "";
    outCount = 0;

    if (pcap_findalldevs(&alldevs, errbuf) == -1) {
        return;
    }

    for (pcap_if_t* d = alldevs; d != nullptr; d = d->next) {
        std::string name = d->name;
        if (name.compare(0, prefix.size(), prefix) == 0) {
            if (outCount == 0) outFirst = name;
            outCount++;
        }
    }

    pcap_freealldevs(alldevs);
}

// function:get_mac_of_interface — asks the kernel for the MAC address of a
// named interface using SIOCGIFHWADDR, fills 6 raw bytes into out. Returns
// true on success.
// calls: ioctl
bool get_mac_of_interface(const std::string& ifaceName, unsigned char* out) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == -1) return false;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifaceName.c_str(), IFNAMSIZ - 1);

    if (ioctl(fd, SIOCGIFHWADDR, &ifr) == -1) {
        close(fd);
        return false;
    }

    memcpy(out, ifr.ifr_hwaddr.sa_data, 6);
    close(fd);
    return true;
}

// function:read_receiver_mac_from_file — reads receiver.txt from the socket
// dir, tries to parse its content as a MAC. Returns 0 = file missing,
// 1 = invalid content, 2 = valid MAC (written into out).
// calls: parse_mac
int read_receiver_mac_from_file(unsigned char* out) {
    std::string path = std::string(SOCKET_DIR) + "/receiver.txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return 0;

    char buf[64];
    if (!fgets(buf, sizeof(buf), f)) {
        fclose(f);
        return 1;
    }
    fclose(f);

    std::string content(buf);
    while (!content.empty() && (content.back() == '\n' || content.back() == '\r')) {
        content.pop_back();
    }

    if (!parse_mac(content, out)) return 1;
    return 2;
}

// function:handle_auto_start — shared logic for START_D_WLAN and
// START_D_AP. Finds first iface matching prefix, grabs its MAC as sender,
// reads receiver.txt for receiver MAC, jumps straight to BLASTING on
// success. Only runs from NAPPING, same as START. Warns if multiple
// matching interfaces exist.
// calls: find_iface_by_prefix, get_mac_of_interface, read_receiver_mac_from_file, open_chosen_interface
void handle_auto_start(int fd, const std::string& prefix) {
    if (mode != NAPPING) {
        send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
        return;
    }

    std::string ifaceName;
    int matchCount = 0;
    find_iface_by_prefix(prefix, ifaceName, matchCount);
    if (matchCount == 0) {
        send_to_client(fd, "no match found\n");
        return;
    }

    if (!get_mac_of_interface(ifaceName, srcMac)) {
        send_to_client(fd, "failed to read sender mac\n");
        return;
    }

    int recvState = read_receiver_mac_from_file(dstMac);
    if (recvState == 0) {
        send_to_client(fd, "receiver unknown\n");
        return;
    }
    if (recvState == 1) {
        send_to_client(fd, "receiver invalid\n");
        return;
    }

    chosenIfaceName = ifaceName;
    if (!open_chosen_interface(chosenIfaceName)) {
        send_to_client(fd, "failed to open interface, back to nap\n");
        return;
    }

    mode = BLASTING;
    sniffThreadShouldRun = true;
    sniffThread = std::thread(blast_listener_thread);

    char macbufSrc[18], macbufDst[18];
    snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
             srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
    snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
             dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);

    std::string reply;
    if (matchCount > 1) {
        reply += "multiple matches found, using first\n";
    }
    reply += "blasting started on interface " + chosenIfaceName +
    " with sender mac " + macbufSrc +
    " and receiver mac " + macbufDst + "\n";
    send_to_client(fd, reply);
}

// function:blast_message — sends next message via 0x0800 + 0xFFFF (if IP_MODE active), then auto-resets to 0x9999
int blast_message(const char* message, size_t msgLen) {
    if (g_linkMode == LINK_USB) {
        if (!g_usbc_send_fn) return -1;
        return g_usbc_send_fn(USBC_TYPE_NORMAL, message, msgLen) < 0 ? -1 : 0;
    }
    unsigned char frame[16 + 1024];
    if (msgLen > 1024) msgLen = 1024; // simple safety cap

    memcpy(frame, dstMac, 6);
    memcpy(frame + 6, srcMac, 6);

    size_t headerLen = 14;
    if (useIpMode) {
        frame[12] = 0x08;
        frame[13] = 0x00;
        frame[14] = 0xFF; // Full 11111111 byte 1
        frame[15] = 0xFF; // Full 11111111 byte 2
        headerLen = 16;
        useIpMode = false; // ONE-SHOT RESET: reverts straight back to 0x9999 after sending!
    } else {
        frame[12] = (OUR_ETHERTYPE >> 8) & 0xFF;
        frame[13] = OUR_ETHERTYPE & 0xFF;
    }

    memcpy(frame + headerLen, message, msgLen);

    size_t totalLen = headerLen + msgLen;
    if (pcap_sendpacket_safe(frame, (int)totalLen) != 0) {
        return -1;
    }
    return 0;
}

// function:blast_listener_thread — runs while in BLASTING mode, loops
// pcap_next_ex just like the original standalone tool did, prints any
// matching 0x9999 frame like before, and additionally forwards the payload
// to every connected message-socket client.
// calls: pcap_next_ex
void blast_listener_thread() {
    struct pcap_pkthdr* header;
    const unsigned char* packet;
    std::vector<unsigned char> usbBuf(65536);

    while (sniffThreadShouldRun) {
        unsigned short ethertype = 0;
        const unsigned char* payload = nullptr;
        int payloadLen = 0;

        if (g_linkMode == LINK_USB) {
            if (!g_usbc_recv_fn) { usleep(10000); continue; }
            uint8_t type = 0;
            int n = g_usbc_recv_fn(&type, usbBuf.data(), (int)usbBuf.size());
            if (n <= 0) { usleep(10000); continue; }
            if (type == USBC_TYPE_STREAM) ethertype = OUR_ETHERTYPE_STREAM;
            else if (type == USBC_TYPE_FILE) ethertype = OUR_ETHERTYPE_FILE;
            else if (type == USBC_TYPE_SPEEDTEST) ethertype = OUR_ETHERTYPE_SPEEDTEST;
            else ethertype = OUR_ETHERTYPE;
            payload = usbBuf.data();
            payloadLen = n;
        } else {
            if (!pcapHandle) break;
            int res = pcap_next_ex(pcapHandle, &header, &packet);
            if (res == 0) continue;
            if (res == -1) break;
            if (res != 1) continue;
            if (header->caplen < 14) continue;
            unsigned short eth = (packet[12] << 8) | packet[13];
            if (eth == OUR_ETHERTYPE) {
                ethertype = OUR_ETHERTYPE;
                payload = packet + 14;
                payloadLen = (int)header->caplen - 14;
            } else if (eth == 0x0800) {
                if (header->caplen < 16) continue;
                if (packet[14] != 0xFF || packet[15] != 0xFF) continue;
                ethertype = OUR_ETHERTYPE;
                payload = packet + 16;
                payloadLen = (int)header->caplen - 16;
            } else if (eth == OUR_ETHERTYPE_STREAM) {
                ethertype = OUR_ETHERTYPE_STREAM;
                payload = packet + 14;
                payloadLen = (int)header->caplen - 14;
            } else if (eth == OUR_ETHERTYPE_FILE) {
                ethertype = OUR_ETHERTYPE_FILE;
                payload = packet + 14;
                payloadLen = (int)header->caplen - 14;
            } else if (eth == OUR_ETHERTYPE_SPEEDTEST) {
                ethertype = OUR_ETHERTYPE_SPEEDTEST;
                payload = packet + 14;
                payloadLen = (int)header->caplen - 14;
            } else {
                continue;
            }
        }

        if (payloadLen <= 0) continue;

            if (payloadLen > 11 && memcmp(payload, "RESUME_REQ:", 11) == 0) {
                if (mode == FILE_RECEIVING) continue;
                std::string _msg((const char*)payload, payloadLen);
                size_t _lb = _msg.find('[');
                size_t _rb = (_lb == std::string::npos) ? std::string::npos : _msg.find("]:", _lb);
                if (_lb != std::string::npos && _rb != std::string::npos) {
                    std::string _senderPath = _msg.substr(_lb + 1, _rb - _lb - 1);
                    std::string _rest = _msg.substr(_rb + 2);
                    std::vector<uint64_t> _vals;
                    std::string _tmp = _rest;
                    size_t _pp;
                    while ((_pp = _tmp.find(':')) != std::string::npos) {
                        _vals.push_back(strtoull(_tmp.substr(0, _pp).c_str(), nullptr, 10));
                        _tmp = _tmp.substr(_pp + 1);
                    }
                    _vals.push_back(strtoull(_tmp.c_str(), nullptr, 10));
                    if (_vals.size() == 7) {
                        uint32_t _X = (uint32_t)_vals[0];
                        uint64_t _fsize = _vals[2];
                        int _big = (int)_vals[3];
                        uint32_t _chunk = (uint32_t)_vals[4];
                        uint32_t _chunkTotal = (uint32_t)_vals[5];

                        ftHashThreadShouldRun = false;
                        ftHashCV.notify_all();
                        if (ftHashThread.joinable()) ftHashThread.join();
                        ftDiskThreadShouldRun = false;
                        ftDiskCV.notify_all();
                        if (ftDiskThread.joinable()) ftDiskThread.join();
                        ftTimerThreadShouldRun = false;
                        if (ftTimerThread.joinable()) ftTimerThread.join();
                        ftSendThreadShouldRun = false;
                        if (ftSendThread.joinable()) ftSendThread.join();

                        if (ftFd != -1) { close(ftFd); ftFd = -1; }
                        if (ftFileBuffer != nullptr && ftFileBuffer != MAP_FAILED) {
                            munmap(ftFileBuffer, ftMapSize);
                            ftFileBuffer = nullptr;
                        }
                        ftMapSize = 0;
                        ftExactFileSize = 0;

                    struct stat _st;
                    bool _fileOk = false;
                    for (int _i = 0; _i < 10; _i++) {
                        if (stat(_senderPath.c_str(), &_st) == 0) {
                            _fileOk = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    if (!_fileOk) {
                        blast_file_packet((const unsigned char*)"RESUME_ERR:file_missing", 26);
                        mode = BLASTING;
                        reset_file_transfer_state();
                        continue;
                    }                        if ((uint64_t)_st.st_size != _fsize) {
                            blast_file_packet((const unsigned char*)"RESUME_ERR:file_size_changed", 30);
                            mode = BLASTING;
                            reset_file_transfer_state();
                            continue;
                        }

                        ftLocalPath = _senderPath;
                        ftBigMode.store(_big != 0);
                        ftBigFileSize.store(_fsize);
                        ftBigTotalChunks.store(_chunkTotal);
                        ftBigCurrentChunk.store(_chunk);
                        ftExactFileSize = (size_t)_fsize;

                        blast_file_packet((const unsigned char*)"RESUME_ACK", 10);
                        ftLastActivityAt = std::chrono::steady_clock::now();
                        mode = FILE_SENDING;
                        restart_send_thread(_X + 1);
                    }
                }
                continue;
            }

            // ===== STREAMING (0x9998) early branch — fully isolated, never
            // touches mode or any file-transfer variable below =====
            if (ethertype == OUR_ETHERTYPE_STREAM) {
                if (payloadLen >= 7) {
                    // control byte tells us data-vs-command, but we still
                    // need to know WHICH stream type this belongs to — for
                    // now we broadcast the raw payload to all 3 reassembly
                    // checks is wasteful, so we tag stream type in the
                    // control byte's upper bits instead: 0x00=video,0x01=audio,0x02=clip data
                    unsigned char ctrl = payload[0];
                    std::string streamType;
                    if (ctrl == 0x00) streamType = "video";
                    else if (ctrl == 0x01) streamType = "audio";
                    else if (ctrl == 0x02) streamType = "clip";
                    else if (ctrl == 0x03) streamType = "vd";
                    else if (ctrl == 0x04) streamType = "notification";
                    if (!streamType.empty()) {
                        unsigned char adjustedPayload[STREAM_CHUNK_SIZE + 7];
                        int adjLen = payloadLen;
                        if (adjLen > (int)sizeof(adjustedPayload)) adjLen = sizeof(adjustedPayload);
                        memcpy(adjustedPayload, payload, adjLen);
                        adjustedPayload[0] = 0x00; // normalize to data-frame marker for handle_stream_packet
                        handle_stream_packet(adjustedPayload, adjLen, streamType);
                    }
                }
                continue;
            }

            // ===== FILE DATA (0x9997) early branch — file-transfer DATA only,
            // handshake/junk stays on 0x9999 above. routes through the same
            // hash verifier + disk writer pipeline as before, only the wire
            // ethertype changed. calls: none (queues to ftHashQueue).
            if (ethertype == OUR_ETHERTYPE_FILE) {
                if (mode == FILE_RECEIVING && payloadLen >= FT_HEADER_SIZE) {
                    // drop stale packet from a previous chunk before it poisons this chunk's state 🧩
                    if (payload[16] != (unsigned char)ftBigCurrentChunk.load()) continue;
                    uint32_t counter = unpack_uint24(payload);
                    uint32_t total = unpack_uint24(payload + 3);
                    uint16_t dataLen = ((uint16_t)payload[14] << 8) | payload[15];
                    ftPcLooping = false; // any real data packet means sender is alive again
                    if (dataLen > FT_DATA_SIZE) continue;
                    if (dataLen == 0) continue;
                    if (payloadLen < FT_HEADER_SIZE + (int)dataLen) continue;

                    {
                        std::lock_guard<std::mutex> lock(ftMutex);
                        if (total == 0 || counter >= total) continue;

                        if (ftTotalPackets == 0) {
                            // Check max allowed total packets to prevent OOM crash 🛡️
                            uint64_t _ftMaxLimit = ftBigMode.load() ? (uint64_t)FT_BIG_BUFFER_SIZE : (uint64_t)FT_MAX_FILE_SIZE;
                            if ((uint64_t)total * FT_DATA_SIZE > _ftMaxLimit) {
                                ftHashThreadShouldRun = false;
                                ftHashCV.notify_all();
                                if (ftHashThread.joinable()) ftHashThread.join();
                                ftDiskThreadShouldRun = false;
                                ftDiskCV.notify_all();
                                if (ftDiskThread.joinable()) ftDiskThread.join();
                                if (ftFd != -1) { close(ftFd); ftFd = -1; }
                                {
                                    std::lock_guard<std::mutex> clock(clientsMutex);
                                    for (auto& c : clients) {
                                        if (c.isCommand) send_to_client(c.fd, "file too large, aborting\n");
                                    }
                                }
                                mode = BLASTING;
                                ftTimerThreadShouldRun = false;
                                reset_file_transfer_state();
                                continue;
                            }
                            ftTotalPackets = total;
                            ftPacketGot.assign(total, false);
                        }

                        // Ignore packets belonging to a different transfer geometry.
                        if (total != ftTotalPackets || counter >= ftPacketGot.size()) continue;

                        ftLastDataRecvAt = std::chrono::steady_clock::now(); // update active timer ⏱️
                        ftLastActivityAt = ftLastDataRecvAt;
                        size_t offset = (size_t)counter * FT_DATA_SIZE;

                        // Fixed-size packet storage: avoids a heap allocation per packet.
                        // Queue for XXH64 verification first; the pcap listener stays on
                        // the hot path and does not perform the hash calculation itself.
                        HashTask task{};
                        task.counter = counter;
                        task.total = total;
                        task.offset = offset;
                        task.dataLen = dataLen;
                        XXH64_canonical_t canonical;
                        memcpy(canonical.digest, payload + 6, sizeof(canonical.digest));
                        task.expectedHash = XXH64_hashFromCanonical(&canonical);
                        memcpy(task.data.data(),
                               payload + FT_HEADER_SIZE,
                               dataLen);

                        {
                            std::lock_guard<std::mutex> hLock(ftHashMutex);
                            if (ftHashQueue.size() < 4096) {
                                ftHashQueue.push(std::move(task));
                                ftHashCV.notify_one();
                            }
                        }
                    }
                }
                continue;
            }

            // ===== SPEED TEST (0x9996) early branch — first byte is type,
            // remainder is filler. never touches mode or file-transfer state.
            // calls: handle_speedtest_packet.
            if (ethertype == OUR_ETHERTYPE_SPEEDTEST) {
                handle_speedtest_packet(payload, payloadLen);
                continue;
            }

            if (mode == PATH_WAITING && !ftIsUploader) {
                std::string pathMsg((const char*)payload, payloadLen);
                size_t lastColon = pathMsg.rfind(':');
                bool parseOk = false;
                if (pathMsg.size() > 2 && pathMsg.front() == '[' && lastColon != std::string::npos) {
                    std::string sizeStr = pathMsg.substr(lastColon + 1);
                    std::string twoPart = pathMsg.substr(0, lastColon);
                    size_t sep = twoPart.find("]:[");
                    if (sep != std::string::npos) {
                        ftRemotePath = twoPart.substr(1, sep - 1);
                        ftLocalPath = twoPart.substr(sep + 3, twoPart.size() - sep - 3 - 1);
                        ftRecvExactSize = (size_t)strtoull(sizeStr.c_str(), nullptr, 10);
                        parseOk = true;
                    }
                }

                std::string parent = ftLocalPath.substr(0, ftLocalPath.find_last_of('/'));
                struct stat st;
                bool sizeBad = !parseOk || ftRecvExactSize == 0 || ftRecvExactSize > 100ULL * 1024 * 1024 * 1024;
                if (sizeBad || stat(parent.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    blast_file_packet((const unsigned char*)"ABORTED", 7);
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_to_client(c.fd, "file parent doesnt exist\n");
                    }
                    mode = BLASTING;
                    reset_file_transfer_state();
                } else {
                    // Stop any previous transfer workers BEFORE touching new state.
                    join_ft_threads_if_needed();

                    // big vs small by file size — >500MB uses 500MB chunk sliding window 🧩
                    bool useBig = ftRecvExactSize > FT_BIG_THRESHOLD;
                    if (useBig) {
                        ftBigMode.store(true);
                        ftBigFileSize.store((uint64_t)ftRecvExactSize);
                        uint64_t totalChunks64 = (ftRecvExactSize + FT_BIG_CHUNK_SIZE - 1) / FT_BIG_CHUNK_SIZE;
                        ftBigTotalChunks.store((uint32_t)totalChunks64);
                        ftBigCurrentChunk.store(0);
                        // chunk 0's exact byte count (last chunk may be shorter)
                        size_t chunk0Size = ftRecvExactSize;
                        if (chunk0Size > FT_BIG_CHUNK_SIZE) chunk0Size = FT_BIG_CHUNK_SIZE;
                        ftRecvExactSize = chunk0Size;
                        // 505MB sliding chunk buffer (whole buffer used per chunk)
                        ftRecvMapSize = FT_BIG_BUFFER_SIZE;
                        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE,
                                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        if (ftRecvBuffer == MAP_FAILED) {
                            ftRecvBuffer = nullptr;
                            ftBigMode.store(false);
                            mode = BLASTING;
                            reset_file_transfer_state();
                            continue;
                        }
                    } else {
                        // anonymous mmap sized exact file + 5MB slack 📥
                        ftRecvMapSize = ftRecvExactSize + (5ULL * 1024 * 1024);
                        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE,
                                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        if (ftRecvBuffer == MAP_FAILED) {
                            ftRecvBuffer = nullptr;
                            mode = BLASTING;
                            reset_file_transfer_state();
                            continue;
                        }
                    }

                    {
                        std::lock_guard<std::mutex> lock(ftMutex);
                        ftPacketGot.clear();
                        ftTotalPackets = 0;
                        ftCurrentBatchEnd = UINT32_MAX;
                        ftPacketsWritten = 0;
                        ftLastDataRecvAt = std::chrono::steady_clock::now();
                        ftLastPrReqAt = std::chrono::steady_clock::now();
                        mode = FILE_RECEIVING;
                    }
                    
                    // Fire up the background pipeline: hash verifier -> memory writer -> timer. 🔥
                    ftHashThreadShouldRun = true;
                    ftHashThread = std::thread(ft_hash_verifier_thread_func);

                    ftDiskThreadShouldRun = true;
                    ftDiskThread = std::thread(ft_disk_writer_thread_func);
                    
                    ftTimerThreadShouldRun = true;
                    ftTimerThread = std::thread(ft_timer_thread_func);

                    // ONLY now tell sender to start — receiver is fully armed 🎯
                    if (useBig) {
                        blast_file_packet((const unsigned char*)"BIG_ACK", 7);
                        {
                            std::lock_guard<std::mutex> clock(clientsMutex);
                            for (auto& c : clients) {
                                if (c.isCommand) {
                                    send_best_effort(c.fd, "big file recieving...\n", 23);
                                }
                            }
                        }
                    } else {
                        blast_file_packet((const unsigned char*)"ACCEPTED", 8);
                        {
                            std::lock_guard<std::mutex> clock(clientsMutex);
                            for (auto& c : clients) {
                                if (c.isCommand) {
                                    send_best_effort(c.fd, "file recieving...\n", 18);
                                }
                            }
                        }
                    }
                }
            }
            else if (mode == DAEMON_WAITING) {
                std::string msg((const char*)payload, payloadLen);
                ftLastActivityAt = std::chrono::steady_clock::now();
                    if (msg == "ACCEPTED") {
                    mode = FILE_SENDING;
                    restart_send_thread(0);
                } else if (msg == "BIG_ACK") {
                    // receiver accepted big mode → start sending chunk 0
                    ftBigCurrentChunk.store(0);
                    mode = FILE_SENDING;
                    restart_send_thread(0);
                } else if (msg == "ABORTED") {
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_to_client(c.fd, "proccess aborted\n");
                    }
                    mode = BLASTING;
                    reset_file_transfer_state();
                } else if (msg == "BIG_ABORT") {
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_to_client(c.fd, "big transfer aborted by receiver\n");
                    }
                    mode = BLASTING;
                    reset_file_transfer_state();
                }
            }
            else if (mode == FILE_RECEIVING) {
                // file DATA now arrives on 0x9997 — only SN/BEND handshake
                // stays on 0x9999 here.
                std::string sig((const char*)payload, payloadLen);
                if (sig == "SN") {
                    ftPcLooping = false;
                } else if (sig.rfind("BEND:", 0) == 0) {
                    // sender just finished blasting a 10k batch — remember
                    // where it ends so the timer thread checks the right range
                    ftCurrentBatchEnd = (uint32_t)atoi(sig.substr(5).c_str());
                    ftLastDataRecvAt = std::chrono::steady_clock::now();
                } else if (sig == "BIG_ABORT") {
                    std::lock_guard<std::mutex> abortLock(g_ftAbortMutex);
                    if (mode != FILE_RECEIVING) continue;
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) send_to_client(c.fd, "big transfer aborted by sender\n");
                        }
                    }
                    ftHashThreadShouldRun = false;
                    ftHashCV.notify_all();
                    if (ftHashThread.joinable()) ftHashThread.join();
                    ftDiskThreadShouldRun = false;
                    ftDiskCV.notify_all();
                    if (ftDiskThread.joinable()) ftDiskThread.join();
                    ftTimerThreadShouldRun = false;
                    if (ftTimerThread.joinable()) ftTimerThread.join();
                    ft_save_unfinished_state();
                    mode = BLASTING;
                    reset_file_transfer_state();
                } else if (sig == "RESUME_ACK") {
                    ftLastActivityAt = std::chrono::steady_clock::now();
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_to_client(c.fd, "resume confirmed by sender\n");
                    }
                } else if (sig.rfind("RESUME_ERR:file_missing", 0) == 0) {
                    int _n = g_unfinishedN.load();
                    if (_n > 0) {
                        unfinished_delete(_n);
                        g_unfinishedN.store(0);
                    }
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) send_to_client(c.fd, "resume failed: file missing on sender, unfinished erased\n");
                        }
                    }
                    ftHashThreadShouldRun = false;
                    ftHashCV.notify_all();
                    if (ftHashThread.joinable()) ftHashThread.join();
                    ftDiskThreadShouldRun = false;
                    ftDiskCV.notify_all();
                    if (ftDiskThread.joinable()) ftDiskThread.join();
                    ftTimerThreadShouldRun = false;
                    if (ftTimerThread.joinable()) ftTimerThread.join();
                    mode = BLASTING;
                    reset_file_transfer_state();
                } else if (sig.rfind("RESUME_ERR", 0) == 0) {
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) send_to_client(c.fd, "resume failed: " + sig + "\n");
                        }
                    }
                    ftHashThreadShouldRun = false;
                    ftHashCV.notify_all();
                    if (ftHashThread.joinable()) ftHashThread.join();
                    ftDiskThreadShouldRun = false;
                    ftDiskCV.notify_all();
                    if (ftDiskThread.joinable()) ftDiskThread.join();
                    ftTimerThreadShouldRun = false;
                    if (ftTimerThread.joinable()) ftTimerThread.join();
                    mode = BLASTING;
                    reset_file_transfer_state();
                }
            }
            else if (mode == CONFIRMATION_WAIT) {
                std::string msg((const char*)payload, payloadLen);
                ftLastActivityAt = std::chrono::steady_clock::now();
                if (payloadLen >= 2 && payload[0] == 'P' && payload[1] == 'R') {
                    std::lock_guard<std::mutex> lock(ftMutex);
                    int resentCount = 0;
                    size_t pos = 2; // Skip 'P' and 'R'
                    
                    while (pos < (size_t)payloadLen) {
                        char blockType = payload[pos++];
                        
                        if (blockType == 'R' && pos + 6 <= (size_t)payloadLen) { 
                            // 🏎️ RANGE DECODE
                            uint32_t start = unpack_uint24(payload + pos);
                            uint32_t end = unpack_uint24(payload + pos + 3);
                            pos += 6;
                            
                            for (uint32_t i = start; i <= end; i++) {
                                size_t offset = (size_t)i * FT_DATA_SIZE;
                                size_t resendLen = ft_packet_data_len(i);
                                if (resendLen == 0) break;
                                build_and_send_data_packet(i, ftTotalPackets, (uint32_t)offset, resendLen);
                                resentCount++;
                            }
                        } else if (blockType == 'B' && pos + 4 <= (size_t)payloadLen) { 
                            // 🧠 BITMAP DECODE
                            uint32_t base = unpack_uint24(payload + pos);
                            uint8_t numBytes = payload[pos + 3];
                            pos += 4;
                            
                            if (pos + numBytes > (size_t)payloadLen) break; // Safety check
                            
                            for (uint8_t b = 0; b < numBytes; b++) {
                                uint8_t bits = payload[pos++];
                                for (uint8_t bit = 0; bit < 8; bit++) {
                                    if (bits & (1 << bit)) { // If bit is 1, packet is missing!
                                        uint32_t pktIdx = base + b * 8 + bit;
                                        size_t offset = (size_t)pktIdx * FT_DATA_SIZE;
                                        size_t resendLen = ft_packet_data_len(pktIdx);
                                        if (resendLen == 0) continue;
                                        build_and_send_data_packet(pktIdx, ftTotalPackets, (uint32_t)offset, resendLen);
                                        resentCount++;
                                    }
                                }
                            }
                        } else {
                            break; // Malformed block or padding, stop parsing safely
                        }
                    }
                    maybe_log_packet_event("resent " + std::to_string(resentCount) + " requested packets from hybrid PR");
                } else if (msg.rfind("BOK:", 0) == 0) {
                    // this 10k batch is fully confirmed by the receiver — send the next one
                    uint32_t batchEndConfirmed = (uint32_t)atoi(msg.substr(4).c_str());
                    mode = FILE_SENDING;
                    restart_send_thread(batchEndConfirmed + 1);
                } else if (msg.rfind("PC:", 0) == 0) {
                    // Dedup guard: ignore a duplicate PC while one resume is already
                    // scheduled, so we never race two detached threads against each
                    // other. The generation check catches the case where the transfer
                    // finished/stopped/aborted while this thread was asleep. The epoch
                    // check catches the case where the CURRENT batch already finished
                    // and a NEW batch already started while this thread was asleep —
                    // without it, this zombie thread could hijack mode back into
                    // FILE_SENDING for a batch that's already done. 🧟
                    if (!ftPcResumeScheduled.exchange(true)) {
                        uint32_t lastGood = (uint32_t)strtoul(msg.substr(3).c_str(), nullptr, 10);
                        uint64_t generation = ftSessionGeneration.load();
                        uint64_t epoch = ftSendEpoch.load();
                        blast_file_packet((const unsigned char*)"SN", 2);
                        std::thread([lastGood, generation, epoch]() {
                            std::this_thread::sleep_for(std::chrono::milliseconds(500));
                            if (ftSessionGeneration.load() == generation && ftSendEpoch.load() == epoch && mode == CONFIRMATION_WAIT) {
                                mode = FILE_SENDING;
                                restart_send_thread(lastGood + 1);
                            }
                            ftPcResumeScheduled = false;
                        }).detach();
                    }
                } else if (msg.rfind("BIG_READY:", 0) == 0) {
                    // receiver flushed chunk, ready for next one 🧩
                    if (ftBigMode.load()) {
                        uint32_t nextChunk = (uint32_t)atoi(msg.substr(10).c_str());
                        if (nextChunk < ftBigTotalChunks.load()) {
                            ftBigCurrentChunk.store(nextChunk);
                            ftLastActivityAt = std::chrono::steady_clock::now();
                            mode = FILE_SENDING;
                            restart_send_thread(0);
                        }
                    }
                } else if (msg == "BIG_ABORT") {
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) send_to_client(c.fd, "big transfer aborted by receiver\n");
                        }
                    }
                    mode = BLASTING;
                    ftTimerThreadShouldRun = false;
                    if (ftTimerThread.joinable()) ftTimerThread.join();
                    ftSendThreadShouldRun = false;
                    if (ftSendThread.joinable()) ftSendThread.join();
                    reset_file_transfer_state();
                } else if (msg == "DN") {
                    {
                        std::lock_guard<std::mutex> clock(clientsMutex);
                        for (auto& c : clients) {
                            if (c.isCommand) {
                                send_to_client(c.fd, "file sent succcessfully\n");
                                send_to_client(c.fd, "FILETRANSUC\n");
                            }
                        }
                    }
                    mode = BLASTING;
                    ftTimerThreadShouldRun = false;
                    if (ftTimerThread.joinable()) ftTimerThread.join();
                    if (ftSendThread.joinable()) ftSendThread.join();
                    reset_file_transfer_state();
                }
            }
            else if (mode == BLASTING) {
std::string blastOut((const char*)payload, payloadLen);
blastOut += "\n";
std::lock_guard<std::mutex> lock(clientsMutex);
for (auto& c : clients) {
    if (!c.isCommand) {
        send_best_effort(c.fd, blastOut.data(), blastOut.size());
    }
}            }
    }
}

// function:handle_command_data — runs one incoming command-socket message
// through the mode state machine, replies to the sending client, and
// transitions mode as needed.
void handle_command_data(int fd, const std::string& data) {
    // function:handle_usbc_error — broadcasts a USBC error message to all command clients. calls: send_stream_debug_msg.
    if (data.rfind("USBC ERROR:", 0) == 0) {
        send_stream_debug_msg(data);
        send_to_client(fd, "logged\n");
        return;
    }

    // function:handle_error_query — sends back the saved auto-start error, or a
    // "no error" message if none was ever saved.
    if (data == "ERROR") {
        if (lastAutoError.empty()) {
            send_to_client(fd, "no error\n");
        } else {
            send_to_client(fd, lastAutoError);
        }
        return;
    }

    // function:handle_stream_send_cmd — parses "STREAM_SEND <video|audio|clip>"
    // and routes to handle_stream_send. checked early, outside the mode
    // switch, so it never interferes with file-transfer command routing.
    if (data.rfind("STREAM_SEND ", 0) == 0) {
        std::string streamType = data.substr(12);
        handle_stream_send(fd, streamType);
        return;
    }

    if (data == "LIST_UNFINISHED") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        FILE* _pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
        if (!_pipe) { send_to_client(fd, "UNFINISHED 0\n"); return; }
        std::vector<std::pair<int, UnfinishedState>> _entries;
        char _nm[256];
        while (fgets(_nm, sizeof(_nm), _pipe)) {
            size_t _nl = strlen(_nm);
            while (_nl > 0 && (_nm[_nl-1] == '\n' || _nm[_nl-1] == '\r')) _nm[--_nl] = '\0';
            if (_nl < 15 || strcmp(_nm + _nl - 4, ".txt") != 0) continue;
            int _n = 0;
            if (sscanf(_nm, UNFINISHED_PREFIX "%d", &_n) != 1 || _n <= 0) continue;
            UnfinishedState _s;
            if (unfinished_read(_n, &_s)) _entries.push_back({_n, _s});
        }
        pclose(_pipe);
        std::sort(_entries.begin(), _entries.end(), [](const std::pair<int, UnfinishedState>& _a, const std::pair<int, UnfinishedState>& _b){ return _a.first < _b.first; });
        std::string _reply = "UNFINISHED " + std::to_string(_entries.size()) + "\n";
        for (auto& _e : _entries) {
            _reply += std::to_string(_e.first) + "|" + _e.second.sender_path + "|" + _e.second.receiver_path + "|" + std::to_string(_e.second.last_packet) + "/" + std::to_string(_e.second.total_packets) + "\n";
        }
        send_to_client(fd, _reply);
        return;
    }

    // function:handle_cont_unfinished — one-shot resume with explicit filename.
    // expects "CONT_UNFINISHED_<filename>" — jumps straight to resume, no picking.
    // calls: unfinished_read_by_name, do_resume_from_state.
    if (data.rfind("CONT_UNFINISHED_", 0) == 0) {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        std::string filename = data.substr(16);
        UnfinishedState _s;
        if (!unfinished_read_by_name(filename, &_s)) {
            send_to_client(fd, "unfinished file not found or invalid\n");
            return;
        }
        do_resume_from_state(_s, filename, filename, fd);
        return;
    }

    // function:handle_stop — STOP only does something if currently BLASTING:
    // stops the sniff thread cleanly (join), closes the pcap handle, wipes
    // sender+receiver mac completely, and returns to NAPPING. if not
    // blasting, just replies with the current state, changes nothing.
    if (data == "STOP") {
        if (mode == BLASTING) {
            sniffThreadShouldRun = false;
            sniffThread.join();
if (pcapHandle) {
    pcap_close(pcapHandle);
    pcapHandle = nullptr;
}

if (pcapSendHandle) {
    pcap_close(pcapSendHandle);
    pcapSendHandle = nullptr;
}            memset(srcMac, 0, sizeof(srcMac));
            memset(dstMac, 0, sizeof(dstMac));
            useIpMode = false;
            mode = NAPPING;
            send_to_client(fd, "stopped, back to napping\n");
        } else {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
        }
        return;
    }

    // function:RESUME handler — receiver-abort: stop threads, dump partial to disk + unfinishedN.txt, broadcast RESUMED + go BLASTING. any other mode → broadcast ER01 to command clients. calls: thread joins, ft_save_unfinished_state, reset_file_transfer_state.
    if (data == "RESUME") {
        if (mode == FILE_RECEIVING || (mode == PATH_WAITING && !ftIsUploader)) {
            std::lock_guard<std::mutex> abortLock(g_ftAbortMutex);
            if (mode == FILE_RECEIVING || (mode == PATH_WAITING && !ftIsUploader)) {
                ftHashThreadShouldRun = false;
                ftHashCV.notify_all();
                if (ftHashThread.joinable()) ftHashThread.join();

                ftDiskThreadShouldRun = false;
                ftDiskCV.notify_all();
                if (ftDiskThread.joinable()) ftDiskThread.join();

                ftTimerThreadShouldRun = false;
                if (ftTimerThread.joinable()) ftTimerThread.join();

                if (mode == FILE_RECEIVING) ft_save_unfinished_state();

                {
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_best_effort(c.fd, "RESUMED\n", 8);
                    }
                }

                mode = BLASTING;
                reset_file_transfer_state();
            } else {
                std::lock_guard<std::mutex> clock(clientsMutex);
                for (auto& c : clients) {
                    if (c.isCommand) send_best_effort(c.fd, "ER01\n", 5);
                }
            }
        } else {
            std::lock_guard<std::mutex> clock(clientsMutex);
            for (auto& c : clients) {
                if (c.isCommand) send_best_effort(c.fd, "ER01\n", 5);
            }
        }
        return;
    }

    if (data == "IP_MODE") {
        if (mode == BLASTING) {
            useIpMode = true;
            send_to_client(fd, "accepted\n");
        } else {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
        }
        return;
    }

    // START_D_WLAN / START_D_AP — auto-pick interface by prefix, skip
    // straight to blasting. Handled before plain START.
    if (data == "START_D_WLAN") {
        handle_auto_start(fd, "wl");
        return;
    }
    if (data == "START_D_AP") {
        handle_auto_start(fd, "ap");
        return;
    }

    if (data == "SWITCH USB") {
        if (g_linkMode == LINK_USB) {
            send_to_client(fd, "SWITCHR USB\n");
            return;
        }
        void* h = dlopen("/data/admin/lib64/usbc.so", RTLD_NOW);
        if (!h && false) {}
        if (!h) {
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        int (*init_fn)(void) = (int(*)(void))dlsym(h, "usbc_init");
        int (*send_fn)(uint8_t, const void*, size_t) = (int(*)(uint8_t, const void*, size_t))dlsym(h, "usbc_send");
        int (*recv_fn)(uint8_t*, void*, size_t) = (int(*)(uint8_t*, void*, size_t))dlsym(h, "usbc_recv");
        int (*deinit_fn)(void) = (int(*)(void))dlsym(h, "usbc_deinit");
        if (!init_fn || !send_fn || !recv_fn || !deinit_fn) {
            dlclose(h);
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        if (init_fn() < 0) {
            dlclose(h);
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        sniffThreadShouldRun = false;
        if (sniffThread.joinable()) sniffThread.join();
        g_usbc_handle = h;
        g_usbc_init = init_fn;
        g_usbc_send_fn = send_fn;
        g_usbc_recv_fn = recv_fn;
        g_usbc_deinit = deinit_fn;
        g_linkMode = LINK_USB;
        mode = BLASTING;
        sniffThreadShouldRun = true;
        sniffThread = std::thread(blast_listener_thread);
        send_to_client(fd, "SWITCHR USB\n");
        return;
    }

    if (data == "SWITCH LOCAL") {
        if (g_linkMode == LINK_LOCAL) {
            send_to_client(fd, "SWITCHR LOCAL\n");
            return;
        }
        sniffThreadShouldRun = false;
        int deinit_rc = 0;
        if (g_usbc_deinit) deinit_rc = g_usbc_deinit();
        if (sniffThread.joinable()) sniffThread.join();
        if (g_usbc_handle) dlclose(g_usbc_handle);
        g_usbc_handle = nullptr;
        g_usbc_init = nullptr;
        g_usbc_send_fn = nullptr;
        g_usbc_recv_fn = nullptr;
        g_usbc_deinit = nullptr;
        g_linkMode = LINK_LOCAL;
        if (pcapHandle) {
            mode = BLASTING;
            sniffThreadShouldRun = true;
            sniffThread = std::thread(blast_listener_thread);
        } else {
            mode = NAPPING;
        }
        send_to_client(fd, deinit_rc == 0 ? "SWITCHR LOCAL\n" : "SWITCHR FAIL\n");
        return;
    }

    if (data == "FILE_U" || data == "FILE_D") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            return;
        }
        ftIsUploader = (data == "FILE_U");
        mode = PATH_WAITING;
        ftLastActivityAt = std::chrono::steady_clock::now();
        send_to_client(fd, "enter path\n");
        return;
    }

    if (data == "SPEED_TEST") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            return;
        }
        bool expected = false;
        if (!g_speedTestActive.compare_exchange_strong(expected, true)) {
            send_to_client(fd, "speed test already running\n");
            return;
        }
        // arm local state as forward-sender
        g_speedTestPhase.store(1);
        g_speedTestBytes.store(0);
        g_speedTestForwardBytes.store(0);
        g_speedTestForwardMs.store(0);
        g_speedTestSentBytes.store(0);
        g_speedTestStart = std::chrono::steady_clock::now();
        // send START_FORWARD to other side, then spawn the 5s flood
        unsigned char sf[1];
        sf[0] = 0x01;
        blast_speedtest_packet(sf, 1);
        std::thread(run_speedtest_sender, 1).detach();
        send_to_client(fd, "speed test started\n");
        return;
    }

    // START is handled specially regardless of state, except it only does
    // something new when we're napping.
    if (data == "START") {
        if (mode != NAPPING) {
            send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        std::string listStr = get_interface_list_string(lastIfaceList);
        mode = WAITING_IFACE;
        send_to_client(fd, listStr);
        return;
    }

    switch (mode) {
        case NAPPING:
            // anything other than START while napping is unknown
            send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
            break;

        case WAITING_IFACE:
            if (!is_valid_number(data)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            {
                int idx = atoi(data.c_str());
                if (idx < 0 || (size_t)idx >= lastIfaceList.size()) {
                    send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                    break;
                }
                chosenIfaceName = lastIfaceList[idx];
            }
            mode = WAITING_SRC_MAC;
            send_to_client(fd, "enter sender mac\n");
            break;

        case WAITING_SRC_MAC:
            if (!parse_mac(data, srcMac)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            mode = WAITING_DST_MAC;
            send_to_client(fd, "enter receiver mac\n");
            break;

        case WAITING_DST_MAC:
            if (!parse_mac(data, dstMac)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            mode = CONFIRM;
            {
                char macbufSrc[18], macbufDst[18];
                snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
                         srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
                snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
                         dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);
                std::string confirmMsg = "iface=" + chosenIfaceName +
                " sender=" + macbufSrc +
                " receiver=" + macbufDst +
                " start?\n";
                send_to_client(fd, confirmMsg);
            }
            break;

        case CONFIRM:
            if (data == "y") {
                if (!open_chosen_interface(chosenIfaceName)) {
                    send_to_client(fd, "failed to open interface, back to nap\n");
                    mode = NAPPING;
                    break;
                }
                mode = BLASTING;
                sniffThreadShouldRun = true;
                sniffThread = std::thread(blast_listener_thread);
                send_to_client(fd, "started\n");
            } else if (data == "n") {
                mode = NAPPING;
                send_to_client(fd, "ok\n");
            } else {
                send_to_client(fd, "wrong letter, current state: " + std::string(mode_name()) + "\n");
                // stay in CONFIRM, ask again
                char macbufSrc[18], macbufDst[18];
                snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
                         srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
                snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
                         dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);
                std::string confirmMsg = "iface=" + chosenIfaceName +
                " sender=" + macbufSrc +
                " receiver=" + macbufDst +
                " start?\n";
                send_to_client(fd, confirmMsg);
            }
            break;

        case BLASTING:
            {
                if (is_valid_number(data)) {
                    int _n = atoi(data.c_str());
                    UnfinishedState _s;
                    if (_n > 0 && unfinished_read(_n, &_s)) {
                        std::string _filename = std::string(UNFINISHED_PREFIX) + std::to_string(_n) + ".txt";
                        do_resume_from_state(_s, _filename, "N=" + std::to_string(_n), fd);
                        break;
                    }
                }
                send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
            }
            break;

        case PATH_WAITING:
            if (!ftIsUploader) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            {
                size_t sep = data.find("]:[");
                if (data.size() < 3 || data.front() != '[' || sep == std::string::npos) {
                    send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                    break;
                }
                ftLocalPath = data.substr(1, sep - 1);
                ftRemotePath = data.substr(sep + 3, data.size() - sep - 3 - 1);
                ftLastActivityAt = std::chrono::steady_clock::now();
            }
            {
                struct stat st;
                if (stat(ftLocalPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                    send_to_client(fd, "file doesnt exist\n");
                    mode = BLASTING;
                    reset_file_transfer_state();
                    break;
                }
                if ((unsigned long long)st.st_size > 100ULL * 1024 * 1024 * 1024) {
                    send_to_client(fd, "file too large (>100GB)\n");
                    mode = BLASTING;
                    reset_file_transfer_state();
                    break;
                }
                ftExactFileSize = (size_t)st.st_size;
                // big vs small by file size — >500MB uses 500MB chunk sliding window 🧩
                if ((unsigned long long)st.st_size > FT_BIG_THRESHOLD) {
                    ftBigMode.store(true);
                    ftBigFileSize.store((uint64_t)st.st_size);
                    uint64_t totalChunks64 = ((uint64_t)st.st_size + FT_BIG_CHUNK_SIZE - 1) / FT_BIG_CHUNK_SIZE;
                    ftBigTotalChunks.store((uint32_t)totalChunks64);
                    ftBigCurrentChunk.store(0);
                    send_to_client(fd, "big mode: " + std::to_string(totalChunks64) + " chunk(s) of 500MB\n");
                }
            }
            {
                std::string pathMsg = "[" + ftLocalPath + "]:[" + ftRemotePath + "]:" + std::to_string(ftExactFileSize);
                blast_file_packet((const unsigned char*)pathMsg.c_str(), pathMsg.size());
            }
            mode = DAEMON_WAITING;
            break;

        case DAEMON_WAITING:
        case FILE_SENDING:
        case FILE_RECEIVING:
        case CONFIRMATION_WAIT:
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            break;
    }
}

// function:handle_message_data — handles one incoming message-socket
// payload: replies "not started" if we're not blasting yet, otherwise
// blasts the payload out immediately.
void handle_message_data(int fd, const char* data, size_t len) {
    if (mode == PATH_WAITING || mode == DAEMON_WAITING || mode == FILE_SENDING ||
        mode == FILE_RECEIVING || mode == CONFIRMATION_WAIT) {
        send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
        return;
    }
    if (mode != BLASTING) {
        send_to_client(fd, "not started, current state: " + std::string(mode_name()) + "\n");
        return;
    }
    if (blast_message(data, len) == 0) {
        send_to_client(fd, "sent\n");
    } else {
        send_to_client(fd, "send failed\n");
    }
}

// function:check_auto_file — reads /data/admin/LocalBlaster/auto at startup if present,
// parses mode/sender_mac/receiver_mac, jumps straight to BLASTING if all valid, else
// reports what's missing to any connected command client and falls back to napping.
// calls: find_iface_by_prefix, parse_mac, open_chosen_interface, send_to_client.
void check_auto_file() {
    std::string path = std::string(SOCKET_DIR) + "/auto";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;

    std::string modeStr, senderStr, receiverStr;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
        if (l.rfind("mode=", 0) == 0) modeStr = l.substr(5);
        else if (l.rfind("sender_mac=", 0) == 0) senderStr = l.substr(11);
        else if (l.rfind("receiver_mac=", 0) == 0) receiverStr = l.substr(13);
    }
    fclose(f);

    std::vector<std::string> problems;
    bool modeValid = (modeStr == "ap" || modeStr == "wl");
    if (!modeValid) problems.push_back("mode is missing or invalid");
    if (senderStr.empty()) problems.push_back("sender_mac is missing");
    if (receiverStr.empty()) problems.push_back("receiver_mac is missing");

    std::string ifaceName;
    if (modeValid) {
        int matchCount = 0;
        find_iface_by_prefix(modeStr, ifaceName, matchCount);
        if (matchCount == 0) problems.push_back("no interface starting with '" + modeStr + "' found in interface list");
    }

    unsigned char parsedSrc[6], parsedDst[6];
    if (!senderStr.empty() && !parse_mac(senderStr, parsedSrc)) problems.push_back("sender_mac is invalid");
    if (!receiverStr.empty() && !parse_mac(receiverStr, parsedDst)) problems.push_back("receiver_mac is invalid");

    if (!problems.empty()) {
        std::string msg = "auto start failed: ";
        for (size_t i = 0; i < problems.size(); i++) {
            msg += problems[i];
            if (i + 1 < problems.size()) msg += ", ";
        }
        msg += "\n";
        lastAutoError = msg;
        return;
    }

    memcpy(srcMac, parsedSrc, 6);
    memcpy(dstMac, parsedDst, 6);
    chosenIfaceName = ifaceName;
    if (!open_chosen_interface(chosenIfaceName)) return;

    mode = BLASTING;
    sniffThreadShouldRun = true;
    sniffThread = std::thread(blast_listener_thread);
}

// function:main — creates the socket dir + both listening sockets, then
// runs the main select() loop watching both listen sockets and every
// connected client fd,
int main() {
    if (make_socket_dir() != 0) return 1;

    mkdir(TRANSFER_DIR, 0777);
    chmod(TRANSFER_DIR, 0777);

    int commandListenFd = create_listen_socket(COMMAND_SOCKET_PATH);
    if (commandListenFd == -1) return 1;

    int messageListenFd = create_listen_socket(MESSAGE_SOCKET_PATH);
    if (messageListenFd == -1) {
        close(commandListenFd);
        return 1;
    }

    check_auto_file();
    std::thread(cashmem_keeper_loop).detach(); // persistent CASHMEM map + remap-on-death thread 🗺️
    std::thread(ft_watchdog_thread_func).detach(); // 10s idle watchdog, runs forever ⏱️

    // start async sender + receiver workers 🚀
    g_sendJobRunning = true;
    g_sendWorkerThread = std::thread(handle_stream_send_worker_thread);
    g_writeJobRunning = true;
    g_writeWorkerThread = std::thread(stream_writer_thread);

    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(commandListenFd, &readfds);
        FD_SET(messageListenFd, &readfds);
        int maxFd = commandListenFd > messageListenFd ? commandListenFd : messageListenFd;

        {
            std::lock_guard<std::mutex> lock(clientsMutex);
            for (auto& c : clients) {
                FD_SET(c.fd, &readfds);
                if (c.fd > maxFd) maxFd = c.fd;
            }
        }

        int ready = select(maxFd + 1, &readfds, nullptr, nullptr, nullptr);
        if (ready == -1) {
            if (errno == EINTR) continue;
            break;
        }

        // new connection on command listen socket
        if (FD_ISSET(commandListenFd, &readfds)) {
            int newFd = accept(commandListenFd, nullptr, nullptr);
            if (newFd != -1) {
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.push_back({newFd, true});
            }
        }

        // new connection on message listen socket
        if (FD_ISSET(messageListenFd, &readfds)) {
            int newFd = accept(messageListenFd, nullptr, nullptr);
            if (newFd != -1) {
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.push_back({newFd, false});
            }
        }

        // walk existing clients, handle data or disconnect
        for (size_t i = 0; i < clients.size(); ) {
            int fd = clients[i].fd;
            if (!FD_ISSET(fd, &readfds)) { i++; continue; }

            char buf[1100];
            ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);

            if (n <= 0) {
                // 0 = clean disconnect, <0 = error — either way, kernel is
                // telling us this client is gone. Close and drop it.
                close(fd);
                std::lock_guard<std::mutex> lock(clientsMutex);
                clients.erase(clients.begin() + i);
                continue;
            }

            buf[n] = '\0';

            if (clients[i].isCommand) {
                // command socket: accumulate into per-client buffer, split on newlines so
                // multiple STREAM_SEND commands arriving in one recv() are all handled 🔥
                clients[i].pendingBuf.append(buf, n);
                if (clients[i].pendingBuf.size() > 65536) {
                    clients[i].pendingBuf.clear();
                } else {
                    size_t linePos;
                    while ((linePos = clients[i].pendingBuf.find('\n')) != std::string::npos) {
                        std::string line = clients[i].pendingBuf.substr(0, linePos);
                        clients[i].pendingBuf.erase(0, linePos + 1);
                        while (!line.empty() && line.back() == '\r') line.pop_back();
                        if (!line.empty()) {
                            handle_command_data(fd, line);
                        }
                    }
                }
            } else {
                // message socket: single payload per recv, trim newline as before
                while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
                    buf[--n] = '\0';
                }
                handle_message_data(fd, buf, (size_t)n);
            }
            i++;
        }
    }

    if (pcapHandle) pcap_close(pcapHandle);
    for (auto& c : clients) close(c.fd);
    close(commandListenFd);
    close(messageListenFd);

    // stop async workers cleanly 🛑
    {
        std::lock_guard<std::mutex> lk(g_sendJobMutex);
        g_sendJobRunning = false;
        g_sendJobCv.notify_all();
    }
    if (g_sendWorkerThread.joinable()) g_sendWorkerThread.join();
    {
        std::lock_guard<std::mutex> lk(g_writeJobMutex);
        g_writeJobRunning = false;
        g_writeJobCv.notify_all();
    }
    if (g_writeWorkerThread.joinable()) g_writeWorkerThread.join();
    return 0;
}
