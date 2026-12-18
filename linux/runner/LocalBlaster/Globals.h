// Globals.h — extern declarations of the shared state used by many LocalBlaster files
// (mac/iface, file-transfer state, big mode, client list, sniff thread) + reset_file_transfer_state().
#pragma once
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include "Config.h"

extern std::string chosenIfaceName;
extern unsigned char srcMac[6];
extern unsigned char dstMac[6];
extern std::string lastAutoError; // holds the last auto_file error, empty if none
extern bool useIpMode; // tracks if IP_MODE (0x0800 + 0xFFFF) is active for outgoing blasts

// --- file transfer globals ---
extern bool ftIsUploader;
extern std::string ftLocalPath;
extern std::string ftRemotePath;
extern int ftFd;
extern uint32_t ftTotalPackets;
extern uint8_t* ftFileBuffer;
extern size_t ftExactFileSize;
extern size_t ftMapSize;
extern uint8_t* ftRecvBuffer;
extern size_t ftRecvMapSize;
extern size_t ftRecvExactSize;
extern std::vector<bool> ftPacketGot;
extern uint32_t ftCurrentBatchEnd;
extern std::thread ftSendThread;
extern std::atomic<bool> ftSendThreadShouldRun;
extern std::thread ftTimerThread;
extern std::atomic<bool> ftTimerThreadShouldRun;
extern std::atomic<bool> ftPcLooping;
extern std::atomic<bool> ftPcResumeScheduled;
extern std::atomic<uint64_t> ftSessionGeneration;
extern std::atomic<uint64_t> ftSendEpoch;
extern std::chrono::steady_clock::time_point ftLastDataRecvAt;
extern std::chrono::steady_clock::time_point ftLastPrReqAt;
extern std::chrono::steady_clock::time_point ftLastActivityAt;
extern std::mutex ftMutex;
extern std::atomic<uint32_t> ftPacketsWritten;
extern std::atomic<int> g_unfinishedN;
extern std::mutex g_ftAbortMutex;

// --- big mode globals ---
extern std::atomic<bool>     ftBigMode;
extern std::atomic<uint32_t> ftBigTotalChunks;
extern std::atomic<uint32_t> ftBigCurrentChunk;
extern std::atomic<uint64_t> ftBigFileSize;

// ClientConn — tracks one connected client fd and which socket it belongs to.
struct ClientConn {
    int fd;
    bool isCommand; // true = connected to command socket, false = message socket
    std::string pendingBuf; // accumulates command-socket bytes until full newline-terminated lines arrive
};

extern std::vector<ClientConn> clients;
extern std::mutex clientsMutex;

extern std::thread sniffThread;
extern std::atomic<bool> sniffThreadShouldRun;

void reset_file_transfer_state();
