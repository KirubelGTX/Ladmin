// StreamRecv.h — incoming stream side: async ring-writer queue (owned here, started by Main) and its functions.
#pragma once
#include <mutex>
#include <condition_variable>
#include <thread>
#include <string>
#include <cstdint>
#include "CashMem.h"

extern std::mutex g_writeJobMutex;
extern std::condition_variable g_writeJobCv;
extern bool g_writeJobRunning;
extern std::thread g_writeWorkerThread;

void ring_write_frame(StreamBlock* block, const uint8_t* data, uint32_t len, std::mutex& mtx);
void handle_stream_packet(const unsigned char* payload, int payloadLen, const std::string& streamType);
void stream_writer_thread();
