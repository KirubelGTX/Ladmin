// StreamSend.cc — sends stream frames: reads new frames from an outgoing ring, chops them into chunks and blasts
// them over pcap/USB. A queue + worker thread keeps the main select() loop from ever blocking.
#include <string.h>
#include <vector>
#include <string>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <pcap.h>
#include "StreamSend.h"
#include "CashMem.h"
#include "Config.h"
#include "Globals.h"
#include "ModeState.h"
#include "UsbLink.h"
#include "PcapLink.h"
#include "SendAll.h"

// async sender queue — main loop enqueues STREAM_SEND, worker drains it
struct StreamSendJob { int fd; std::string streamType; };
std::mutex g_sendJobMutex;
std::condition_variable g_sendJobCv;
static std::vector<StreamSendJob> g_sendJobs;
bool g_sendJobRunning = false;
std::thread g_sendWorkerThread;

// sampled log counter — log STREAM_SENT only 1 in every 60 frames
static std::atomic<uint32_t> g_streamSentCounter{0};

// forward declaration — handle_stream_send_worker is defined further down
static void handle_stream_send_worker(int fd, const std::string& streamType);

// function:ring_read_new_frames — reads every whole [4-byte len][frame] entry written since *lastPos (wrapping), collects them into outFrames and advances *lastPos. calls: memcpy.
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

// function:handle_stream_send — non-blocking public door: enqueues a job for the sender worker and returns instantly. calls: g_sendJobCv.notify_one.
void handle_stream_send(int fd, const std::string& streamType) {
    std::lock_guard<std::mutex> lk(g_sendJobMutex);
    g_sendJobs.push_back({fd, streamType});
    g_sendJobCv.notify_one();
}

// function:handle_stream_send_worker_thread — background drain loop: pops jobs and runs handle_stream_send_worker, exits on g_sendJobRunning=false after draining. calls: handle_stream_send_worker.
void handle_stream_send_worker_thread() {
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

// function:handle_stream_send_worker — actual sender, only while mode==BLASTING: reads new frames, chops into chunks with chunkIdx, sends via pcap/usb. calls: ring_read_new_frames, pcap_sendpacket_safe, g_usbc_send_fn.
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
