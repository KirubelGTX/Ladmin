// SpeedTest.cc — two-phase link speed test (forward then backward, 5s flood each) on its own wire lane.
// phase values: 0=NONE, 1=FORWARD_RECEIVE, 2=BACKWARD_RECEIVE
#include <stdio.h>
#include <string.h>
#include <mutex>
#include <thread>
#include "SpeedTest.h"
#include "BlastSend.h"
#include "SendAll.h"
#include "Globals.h"

std::atomic<bool> g_speedTestActive(false);
std::atomic<int> g_speedTestPhase(0);
std::atomic<uint64_t> g_speedTestBytes(0);
std::chrono::steady_clock::time_point g_speedTestStart;
std::atomic<uint64_t> g_speedTestForwardBytes(0);
std::atomic<uint64_t> g_speedTestForwardMs(0);
std::atomic<uint64_t> g_speedTestSentBytes(0);
static std::mutex g_speedTestMutex;

// function:run_speedtest_sender — detached thread, floods 1400-byte filler for 5s then sends its END marker and reports. calls: blast_speedtest_packet, send_best_effort.
void run_speedtest_sender(int phase) {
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

// function:handle_speedtest_packet — handles one incoming 0x9996 payload (first byte = type) and drives the phases. calls: blast_speedtest_packet, std::thread, send_best_effort.
void handle_speedtest_packet(const unsigned char* payload, int payloadLen) {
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
