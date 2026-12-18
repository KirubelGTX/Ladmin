// FileSend.cc — file-transfer sender: loads the file, blasts one batch of packets per call, controls the send thread
// and joins all transfer worker threads.
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <string>
#include <mutex>
#include <thread>
#include "FileSend.h"
#include "FileRecv.h"
#include "BigChunk.h"
#include "HashDisk.h"
#include "BlastSend.h"
#include "Pack24.h"
#include "SendAll.h"
#include "ModeState.h"
#include "Globals.h"

// xxHash is vendored in the cc root folder. XXH_INLINE_ALL keeps the
// implementation in this translation unit, so no separate xxhash library is needed.
#define XXH_INLINE_ALL
#include "xxhash.h"
#undef XXH_INLINE_ALL

static std::mutex ftSendThreadMutex; // protects join+reassign of ftSendThread, prevents two threads racing to construct into it at once

// function:join_ft_threads_if_needed — safely joins any still-joinable timer/send/hash/disk thread before spawning new ones or resetting state. calls: thread join, condition notify.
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

// function:restart_send_thread — safely joins any old ftSendThread and starts a fresh one at startPacket under ftSendThreadMutex. calls: join_ft_threads_if_needed, file_send_thread_func.
void restart_send_thread(uint32_t startPacket) {
    std::lock_guard<std::mutex> lock(ftSendThreadMutex);
    join_ft_threads_if_needed();
    ftSendEpoch++; // this is a fresh batch — any zombie PC-resume thread from an older batch is now stale
    ftSendThreadShouldRun = true;
    ftSendThread = std::thread(file_send_thread_func, startPacket);
}

// function:build_and_send_data_packet — packs the 17-byte header (counter, total, XXH64, length, chunk) plus the data slice and sends it. calls: pack_uint24, XXH64, blast_file_data_packet.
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

// function:ft_packet_data_len — returns the exact payload size for a packet index, including the final short packet. calls: nothing.
size_t ft_packet_data_len(uint32_t packetIndex) {
    if (packetIndex >= ftTotalPackets || ftFileBuffer == nullptr) return 0;
    const size_t offset = (size_t)packetIndex * FT_DATA_SIZE;
    if (offset >= ftExactFileSize) return 0;
    const size_t remaining = ftExactFileSize - offset;
    return remaining < FT_DATA_SIZE ? remaining : FT_DATA_SIZE;
}

// function:file_send_thread_func — FILE_SENDING worker: sends ONE batch from startPacket (loading the file first on a fresh start), blasts BEND, then goes to CONFIRMATION_WAIT. calls: build_and_send_data_packet, blast_file_packet, send_progress, load_big_chunk.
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
