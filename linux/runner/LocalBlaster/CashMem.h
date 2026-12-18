// CashMem.h — StreamBlock struct, the shared streaming blocks (video/audio/clip/vd/notif in+out), their locks,
// last-read positions, and the CASHMEM map/keeper functions.
#pragma once
#include <cstdint>
#include <cstddef>
#include <mutex>

// one mmap'd shared block: pointer, total size, and our own write position
struct StreamBlock {
    uint8_t* ptr = nullptr;
    size_t size = 0;
    uint32_t writePos = 0; // only meaningful for outgoing blocks we write into (none right now, apps write those)
};

extern StreamBlock g_videoOut, g_videoIn, g_audioOut, g_audioIn, g_clipOut, g_clipIn;
extern StreamBlock g_vdOut, g_vdIn;
extern StreamBlock g_notifOut, g_notifIn;
extern uint32_t g_videoLastReadPos;
extern uint32_t g_audioLastReadPos;
extern uint32_t g_clipLastReadPos;
extern uint32_t g_vdLastReadPos;
extern uint32_t g_notifLastReadPos;
extern std::mutex g_videoMutex;
extern std::mutex g_audioMutex;
extern std::mutex g_clipMutex;
extern std::mutex g_vdMutex;
extern std::mutex g_notifMutex;

int cashmem_get_fd(const char* name);
bool cashmem_mmap_block(const char* name, StreamBlock* outBlock);
bool cashmem_mmap_all();
void cashmem_unmap_all();
void cashmem_keeper_loop();
