// Globals.cc — defines the shared state variables declared in Globals.h and resets the file-transfer ones.
#include <sys/mman.h>
#include <unistd.h>
#include <queue>
#include "Globals.h"
#include "HashDisk.h"

std::string chosenIfaceName;
unsigned char srcMac[6];
unsigned char dstMac[6];
std::string lastAutoError; // holds the last auto_file error, empty if none
bool useIpMode = false; // tracks if IP_MODE (0x0800 + 0xFFFF) is active for outgoing blasts

bool ftIsUploader = false; // true if this side ran FILE_U, false if FILE_D
std::string ftLocalPath;   // path on THIS device
std::string ftRemotePath;  // path on THE OTHER device
int ftFd = -1; // open file descriptor for current transfer (read side on uploader, write side on downloader)
uint32_t ftTotalPackets = 0; // total packet count for current transfer
uint8_t* ftFileBuffer = nullptr; // sender-side mmap buffer 🚀
size_t ftExactFileSize = 0; // sender-side exact file size
size_t ftMapSize = 0; // sender-side mmap length (file size + slack)
uint8_t* ftRecvBuffer = nullptr; // receiver-side anonymous mmap buffer 📥
size_t ftRecvMapSize = 0; // receiver-side mmap length (file size + slack)
size_t ftRecvExactSize = 0; // receiver-side exact file size (from payload)
std::vector<bool> ftPacketGot; // downloader: which packet numbers arrived
uint32_t ftCurrentBatchEnd = UINT32_MAX; // downloader: last packet index of the batch we're waiting to confirm (UINT32_MAX = none pending)
std::thread ftSendThread; // FILE_SENDING worker thread
std::atomic<bool> ftSendThreadShouldRun(false);
std::thread ftTimerThread; // ticks during FILE_RECEIVING + CONFIRMATION_WAIT
std::atomic<bool> ftTimerThreadShouldRun(false);
std::atomic<bool> ftPcLooping(false); // true when receiver is stuck sending PC on silence
std::atomic<bool> ftPcResumeScheduled(false); // true while a PC-triggered resume thread is in flight, blocks duplicate spawns
std::atomic<uint64_t> ftSessionGeneration(0); // bumped on every full reset, invalidates stale detached PC-resume threads
std::atomic<uint64_t> ftSendEpoch(0); // bumped every time a new batch send starts, invalidates stale detached PC-resume threads from an OLDER batch
std::chrono::steady_clock::time_point ftLastDataRecvAt; // tracks last data packet time ⏱️
std::chrono::steady_clock::time_point ftLastPrReqAt;   // rate-limits NACK PR requests 🛑
std::chrono::steady_clock::time_point ftLastActivityAt; // 10s idle watchdog — resets on any transfer-mode activity ⏱️
std::mutex ftMutex; // protects ftPacketGot between listener thread + timer thread
std::atomic<uint32_t> ftPacketsWritten(0);
std::atomic<int> g_unfinishedN(0);
std::mutex g_ftAbortMutex; // serializes abort save+reset between watchdog + listener.

std::atomic<bool>     ftBigMode(false);         // true while transfer is big-chunked
std::atomic<uint32_t> ftBigTotalChunks(0);      // how many chunks in total
std::atomic<uint32_t> ftBigCurrentChunk(0);     // 0-based chunk index currently being transferred
std::atomic<uint64_t> ftBigFileSize(0);         // whole file size across all chunks

std::vector<ClientConn> clients;
std::mutex clientsMutex; // protects clients vector, touched by main loop + sniff thread

std::thread sniffThread;
std::atomic<bool> sniffThreadShouldRun(false);

// function:reset_file_transfer_state — clears every ft* global back to a clean slate after a transfer finishes, fails or aborts. calls: close, munmap.
void reset_file_transfer_state() {
    ftSessionGeneration++; // invalidate any in-flight stale async actions (e.g. detached PC-resume threads)
    ftPcResumeScheduled = false;
    ftLocalPath.clear();
    ftRemotePath.clear();
    if (ftFd != -1) {
        close(ftFd);
        ftFd = -1;
    }
    ftTotalPackets = 0;
    ftPacketsWritten = 0;
    ftPacketGot.clear();
    if (ftFileBuffer != nullptr && ftFileBuffer != MAP_FAILED) {
        munmap(ftFileBuffer, ftMapSize);
        ftFileBuffer = nullptr;
    }
    ftMapSize = 0;
    ftExactFileSize = 0;
    if (ftRecvBuffer != nullptr && ftRecvBuffer != MAP_FAILED) {
        munmap(ftRecvBuffer, ftRecvMapSize);
        ftRecvBuffer = nullptr;
    }
    ftRecvMapSize = 0;
    ftRecvExactSize = 0;
    ftCurrentBatchEnd = UINT32_MAX;
    // reset big mode state too 🧩
    ftBigMode.store(false);
    ftBigTotalChunks.store(0);
    ftBigCurrentChunk.store(0);
    ftBigFileSize.store(0);
    
    // Empty the hash queue safely 🗑️
    {
        std::lock_guard<std::mutex> lock(ftHashMutex);
        while (!ftHashQueue.empty()) ftHashQueue.pop();
    }

    // Empty out the disk queue safely 🗑️
    {
        std::lock_guard<std::mutex> lock(ftDiskMutex);
        while(!ftDiskQueue.empty()) ftDiskQueue.pop();
    }
}
