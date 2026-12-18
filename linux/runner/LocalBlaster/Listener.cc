// Listener.cc — the receive loop: reads packets from pcap or USB, sorts them by lane (message, stream, file data,
// speed test, resume) and runs the matching mode handler (PATH_WAITING, DAEMON_WAITING, FILE_RECEIVING, CONFIRMATION_WAIT, BLASTING).
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pcap.h>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <chrono>
#include "Listener.h"
#include "Config.h"
#include "Globals.h"
#include "ModeState.h"
#include "UsbLink.h"
#include "PcapLink.h"
#include "HashDisk.h"
#include "FileSend.h"
#include "FileRecv.h"
#include "Unfinished.h"
#include "StreamRecv.h"
#include "SpeedTest.h"
#include "BlastSend.h"
#include "Pack24.h"
#include "SendAll.h"

// xxHash is vendored in the cc root folder. XXH_INLINE_ALL keeps the
// implementation in this translation unit, so no separate xxhash library is needed.
#define XXH_INLINE_ALL
#include "xxhash.h"
#undef XXH_INLINE_ALL

// function:blast_listener_thread — runs while sniffThreadShouldRun: reads pcap/USB packets, routes by ethertype and mode, forwards BLASTING payloads to message clients. calls: pcap_next_ex, g_usbc_recv_fn, handle_stream_packet, handle_speedtest_packet, restart_send_thread, blast_file_packet.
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
