// HashDisk.cc — receiver workers: one thread verifies XXH64 of each packet, the next batches verified packets
// into the receive buffer and marks them as got.
#include <string.h>
#include <algorithm>
#include <vector>
#include <string>
#include "HashDisk.h"
#include "Globals.h"
#include "SendAll.h"

// xxHash is vendored in the cc root folder. XXH_INLINE_ALL keeps the
// implementation in this translation unit, so no separate xxhash library is needed.
#define XXH_INLINE_ALL
#include "xxhash.h"
#undef XXH_INLINE_ALL

std::queue<HashTask> ftHashQueue;
std::mutex ftHashMutex;
std::condition_variable ftHashCV;
std::thread ftHashThread;
std::atomic<bool> ftHashThreadShouldRun(false);

std::queue<DiskTask> ftDiskQueue;
std::mutex ftDiskMutex;
std::condition_variable ftDiskCV;
std::thread ftDiskThread;
std::atomic<bool> ftDiskThreadShouldRun(false);

// function:ft_hash_verifier_thread_func — verifies incoming file packets with XXH64 off the pcap hot path and forwards only valid ones to the disk queue. calls: XXH64.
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

// function:ft_disk_writer_thread_func — groups up to 256 packets, merges contiguous blocks, copies them into the receive buffer and marks them got. calls: send_progress, maybe_log_packet_event.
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
