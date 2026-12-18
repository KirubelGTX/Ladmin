// StreamSend.h — outgoing stream side: async sender job queue (owned here, started by Main) and its functions.
#pragma once
#include <mutex>
#include <condition_variable>
#include <thread>
#include <string>
#include <vector>
#include <cstdint>
#include "CashMem.h"

extern std::mutex g_sendJobMutex;
extern std::condition_variable g_sendJobCv;
extern bool g_sendJobRunning;
extern std::thread g_sendWorkerThread;

void ring_read_new_frames(StreamBlock* block, uint32_t* lastPos, std::vector<std::vector<uint8_t>>* outFrames, std::mutex& mtx);
void handle_stream_send(int fd, const std::string& streamType);
void handle_stream_send_worker_thread();
