// FileRecv.cc — receiver timer: checks the current batch every 5ms, sends BOK/DN when it is complete,
// asks for repairs (PR) on gaps, pings PC on silence, and flushes finished (big) chunks to disk.
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <string>
#include <vector>
#include <mutex>
#include <chrono>
#include <thread>
#include "FileRecv.h"
#include "Unfinished.h"
#include "HashDisk.h"
#include "BlastSend.h"
#include "Pack24.h"
#include "SendAll.h"
#include "ModeState.h"
#include "Globals.h"

static std::chrono::steady_clock::time_point ftLastPcSentAt; // rate-limits the PC loop to every 2s

// function:ft_timer_thread_func — background tick (every 5ms): while FILE_RECEIVING checks the current batch and sends BOK/DN/PR/PC, flushes chunks to disk. calls: blast_file_packet, pack_uint24, unfinished_delete, reset_file_transfer_state, send_to_client.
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
