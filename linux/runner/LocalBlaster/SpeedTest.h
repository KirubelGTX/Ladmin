// SpeedTest.h — speed test state (0x9996 / USB 0x04 lane) + the sender and packet handler.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>

extern std::atomic<bool> g_speedTestActive;
extern std::atomic<int> g_speedTestPhase;
extern std::atomic<uint64_t> g_speedTestBytes;
extern std::chrono::steady_clock::time_point g_speedTestStart;
extern std::atomic<uint64_t> g_speedTestForwardBytes;
extern std::atomic<uint64_t> g_speedTestForwardMs;
extern std::atomic<uint64_t> g_speedTestSentBytes;

void run_speedtest_sender(int phase);
void handle_speedtest_packet(const unsigned char* payload, int payloadLen);
