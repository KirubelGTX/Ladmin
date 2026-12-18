// StreamRecv.cc — receives stream frames: reassembles chunks per stream type, then a writer thread drops each
// finished frame into the matching incoming ring so the capture thread never blocks.
#include <string.h>
#include <vector>
#include <string>
#include <mutex>
#include <condition_variable>
#include <thread>
#include "StreamRecv.h"
#include "CashMem.h"
#include "Globals.h"
#include "SendAll.h"

// async receiver writer queue — capture thread enqueues completed frames, writer drains
struct StreamWriteJob { StreamBlock* block; std::vector<uint8_t> data; std::string streamType; };
std::mutex g_writeJobMutex;
std::condition_variable g_writeJobCv;
static std::vector<StreamWriteJob> g_writeJobs;
bool g_writeJobRunning = false;
std::thread g_writeWorkerThread;

// per-stream-type partial-frame reassembly state (incoming side)
struct StreamReassembly {
    std::vector<uint8_t> buf;
    uint32_t expectedLen = 0;
    uint16_t expectedChunkIdx = 0;
    bool active = false;
};
static StreamReassembly g_videoReasm, g_audioReasm, g_clipReasm, g_vdReasm, g_notifReasm;

// function:ring_write_frame — writes one [4-byte len][frame] entry into an INCOMING block (wrapping) and publishes the new write pointer. calls: memcpy.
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

    if (block == &g_videoIn || block == &g_notifIn) {
        uint32_t seq = 0;
        memcpy(&seq, block->ptr + 4, sizeof(uint32_t));
        seq++; // odd = write in progress
        memcpy(block->ptr + 4, &seq, sizeof(uint32_t));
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
    if (block == &g_videoIn || block == &g_notifIn) {
        uint32_t seq = 0;
        memcpy(&seq, block->ptr + 4, sizeof(uint32_t));
        seq++; // even again = write done
        memcpy(block->ptr + 4, &seq, sizeof(uint32_t));
    }
}

// function:handle_stream_packet — handles one incoming 0x9998 payload: reassembles chunks per stream type and queues finished frames for the writer. calls: send_stream_debug_msg.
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

// function:stream_writer_thread — background worker: pops finished frames and writes them into the right ring with its per-stream mutex, exits on g_writeJobRunning=false after draining. calls: ring_write_frame.
void stream_writer_thread() {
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
