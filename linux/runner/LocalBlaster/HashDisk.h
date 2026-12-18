// HashDisk.h — receiver pipeline: HashTask/DiskTask structs, their queues + worker thread state, and the two worker functions.
#pragma once
#include <queue>
#include <array>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include "Config.h"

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

extern std::queue<HashTask> ftHashQueue;
extern std::mutex ftHashMutex;
extern std::condition_variable ftHashCV;
extern std::thread ftHashThread;
extern std::atomic<bool> ftHashThreadShouldRun;

// --- disk writer thread globals 🚀 ---
struct DiskTask {
    uint32_t counter;
    uint32_t total;
    size_t offset;
    uint16_t dataLen;
    std::array<uint8_t, FT_DATA_SIZE> data;
};

extern std::queue<DiskTask> ftDiskQueue;
extern std::mutex ftDiskMutex;
extern std::condition_variable ftDiskCV;
extern std::thread ftDiskThread;
extern std::atomic<bool> ftDiskThreadShouldRun;

void ft_hash_verifier_thread_func();
void ft_disk_writer_thread_func();
