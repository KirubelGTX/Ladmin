// Watchdog.cc — background thread that aborts a file transfer idle for more than 10s, saves partial state
// on the receiver and drops back to BLASTING.
#include <unistd.h>
#include <string.h>
#include <mutex>
#include <chrono>
#include <thread>
#include "Watchdog.h"
#include "Unfinished.h"
#include "HashDisk.h"
#include "BlastSend.h"
#include "SendAll.h"
#include "ModeState.h"
#include "Globals.h"

static const int FT_IDLE_TIMEOUT_SEC = 10; // abort transfer if no activity for this long

// function:ft_watchdog_thread_func — runs forever, every 500ms aborts any transfer mode idle over 10s: stops workers, saves state, notifies command clients, returns to BLASTING. calls: blast_file_packet, ft_save_unfinished_state, reset_file_transfer_state, send_best_effort.
void ft_watchdog_thread_func() {
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        Mode curMode = mode;
        if (curMode != PATH_WAITING && curMode != DAEMON_WAITING &&
            curMode != FILE_SENDING && curMode != FILE_RECEIVING &&
            curMode != CONFIRMATION_WAIT) continue;

        auto now = std::chrono::steady_clock::now();
        if (now - ftLastActivityAt <= std::chrono::seconds(FT_IDLE_TIMEOUT_SEC)) continue;

        // idle too long — abort and go back to BLASTING
        if (ftBigMode.load()) {
            // let other side know to free its chunk RAM ASAP 🔔
            for (int _ab = 0; _ab < 3; _ab++) {
                blast_file_packet((const unsigned char*)"BIG_ABORT", 9);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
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

        ftSendThreadShouldRun = false;
        if (ftSendThread.joinable()) ftSendThread.join();

        if (ftFd != -1) { close(ftFd); ftFd = -1; }

        {
            std::lock_guard<std::mutex> abortLock(g_ftAbortMutex);
            if (mode != curMode) continue;
            if (curMode == FILE_RECEIVING) ft_save_unfinished_state();
            {
                std::lock_guard<std::mutex> clock(clientsMutex);
                for (auto& c : clients) {
                    if (c.isCommand) {
        const char* msg = "transfer aborted — 10s idle timeout\n";
        send_best_effort(c.fd, msg, strlen(msg));
    }
                }
            }
            mode = BLASTING;
            reset_file_transfer_state();
        }
    }
}
