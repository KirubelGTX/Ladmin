// Unfinished.cc — resume support: saves/reads/deletes unfinishedN.txt files, saves partial downloads to disk
// and restarts a transfer from a saved state (RESUME_REQ).
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include "Unfinished.h"
#include "FileSend.h"
#include "FileRecv.h"
#include "HashDisk.h"
#include "BlastSend.h"
#include "SendAll.h"
#include "ModeState.h"
#include "Globals.h"

// function:unfinished_next_n — scans TRANSFER_DIR, returns highest existing N + 1 (1 if none). calls: popen, fgets, strcmp, sscanf, pclose.
int unfinished_next_n() {
    int highest = 0;
    FILE* pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
    if (!pipe) return 1;
    char name[256];
    while (fgets(name, sizeof(name), pipe)) {
        size_t len = strlen(name);
        while (len > 0 && (name[len-1] == '\n' || name[len-1] == '\r')) name[--len] = '\0';
        if (len < 15 || strcmp(name + len - 4, ".txt") != 0) continue;
        int n = 0;
        if (sscanf(name, UNFINISHED_PREFIX "%d", &n) == 1 && n > highest) highest = n;
    }
    pclose(pipe);
    return highest + 1;
}

// function:unfinished_write — writes all UnfinishedState fields to unfinishedN.txt. calls: fopen, fprintf, fclose.
void unfinished_write(int n, const UnfinishedState& s) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    fprintf(f, "sender_path=%s\n", s.sender_path.c_str());
    fprintf(f, "receiver_path=%s\n", s.receiver_path.c_str());
    fprintf(f, "last_packet=%u\n", s.last_packet);
    fprintf(f, "total_packets=%u\n", s.total_packets);
    fprintf(f, "file_size=%llu\n", (unsigned long long)s.file_size);
    fprintf(f, "big=%d\n", s.big);
    fprintf(f, "big_chunk=%u\n", s.big_chunk);
    fprintf(f, "big_chunk_total=%u\n", s.big_chunk_total);
    fprintf(f, "big_chunk_last=%u\n", s.big_chunk_last);
    fclose(f);
}

// function:unfinished_read — reads unfinishedN.txt into *out, true on success. calls: fopen, fgets, sscanf, fclose.
bool unfinished_read(int n, UnfinishedState* out) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned long long tmpSize = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        char val[1900];
        if (sscanf(line, "sender_path=%1899[^\n]", val) == 1) out->sender_path = val;
        else if (sscanf(line, "receiver_path=%1899[^\n]", val) == 1) out->receiver_path = val;
        else if (sscanf(line, "last_packet=%u", &out->last_packet) == 1) {}
        else if (sscanf(line, "total_packets=%u", &out->total_packets) == 1) {}
        else if (sscanf(line, "file_size=%llu", &tmpSize) == 1) out->file_size = (uint64_t)tmpSize;
        else if (sscanf(line, "big=%d", &out->big) == 1) {}
        else if (sscanf(line, "big_chunk=%u", &out->big_chunk) == 1) {}
        else if (sscanf(line, "big_chunk_total=%u", &out->big_chunk_total) == 1) {}
        else if (sscanf(line, "big_chunk_last=%u", &out->big_chunk_last) == 1) {}
    }
    fclose(f);
    return true;
}

// function:unfinished_delete — unlinks unfinishedN.txt. calls: unlink.
void unfinished_delete(int n) {
    std::string path = std::string(TRANSFER_DIR) + "/" UNFINISHED_PREFIX + std::to_string(n) + ".txt";
    unlink(path.c_str());
}

// function:unfinished_read_by_name — reads one unfinished<N>.txt by exact filename (refuses '/', '..', bad prefix/suffix), true on success. calls: fopen, fgets, sscanf, fclose.
bool unfinished_read_by_name(const std::string& filename, UnfinishedState* out) {
    if (filename.empty()) return false;
    if (filename.find('/') != std::string::npos) return false;
    if (filename.find("..") != std::string::npos) return false;
    if (filename.rfind(UNFINISHED_PREFIX, 0) != 0) return false;
    if (filename.size() < 5 || filename.substr(filename.size() - 4) != ".txt") return false;
    std::string path = std::string(TRANSFER_DIR) + "/" + filename;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned long long tmpSize = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        char val[1900];
        if (sscanf(line, "sender_path=%1899[^\n]", val) == 1) out->sender_path = val;
        else if (sscanf(line, "receiver_path=%1899[^\n]", val) == 1) out->receiver_path = val;
        else if (sscanf(line, "last_packet=%u", &out->last_packet) == 1) {}
        else if (sscanf(line, "total_packets=%u", &out->total_packets) == 1) {}
        else if (sscanf(line, "file_size=%llu", &tmpSize) == 1) out->file_size = (uint64_t)tmpSize;
        else if (sscanf(line, "big=%d", &out->big) == 1) {}
        else if (sscanf(line, "big_chunk=%u", &out->big_chunk) == 1) {}
        else if (sscanf(line, "big_chunk_total=%u", &out->big_chunk_total) == 1) {}
        else if (sscanf(line, "big_chunk_last=%u", &out->big_chunk_last) == 1) {}
    }
    fclose(f);
    return true;
}

// function:unfinished_delete_by_name — unlinks a specific unfinished<N>.txt file by exact filename. calls: unlink.
void unfinished_delete_by_name(const std::string& filename) {
    std::string path = std::string(TRANSFER_DIR) + "/" + filename;
    unlink(path.c_str());
}

// function:do_resume_from_state — runs the resume pipeline: checks receiver_path, sets ft* globals, maps buffers, spawns workers, sends RESUME_REQ. calls: unfinished_delete_by_name, join_ft_threads_if_needed, mmap, open, pread, read, blast_file_packet, send_to_client.
void do_resume_from_state(const UnfinishedState& _s, const std::string& filename, const std::string& displayName, int fd) {
    struct stat _st;
    if (stat(_s.receiver_path.c_str(), &_st) != 0) {
        unfinished_delete_by_name(filename);
        send_to_client(fd, "file missing on receiver, unfinished entry erased\n");
        return;
    }
    int _n = 0;
    if (filename.rfind(UNFINISHED_PREFIX, 0) == 0) {
        size_t dot = filename.find(".txt");
        if (dot != std::string::npos && dot > strlen(UNFINISHED_PREFIX)) {
            _n = atoi(filename.substr(strlen(UNFINISHED_PREFIX), dot - strlen(UNFINISHED_PREFIX)).c_str());
        }
    }
    join_ft_threads_if_needed();
    ftLocalPath = _s.receiver_path;
    ftRemotePath = _s.sender_path;
    ftTotalPackets = _s.total_packets;
    ftPacketsWritten = _s.last_packet + 1;
    ftBigMode.store(_s.big != 0);
    ftBigFileSize.store(_s.file_size);
    ftBigTotalChunks.store(_s.big_chunk_total);
    ftBigCurrentChunk.store(_s.big_chunk);
    ftExactFileSize = (size_t)_s.file_size;
    g_unfinishedN.store(_n);

    if (_s.big) {
        uint64_t _chunkOff = (uint64_t)_s.big_chunk * FT_BIG_CHUNK_SIZE;
        uint64_t _chunkSize = _s.file_size - _chunkOff;
        if (_chunkSize > FT_BIG_CHUNK_SIZE) _chunkSize = FT_BIG_CHUNK_SIZE;
        ftRecvExactSize = (size_t)_chunkSize;
        ftRecvMapSize = FT_BIG_BUFFER_SIZE;
        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ftRecvBuffer == MAP_FAILED) {
            ftRecvBuffer = nullptr;
            send_to_client(fd, "resume failed mmap\n");
            reset_file_transfer_state();
            return;
        }
        int _ffd = open(ftLocalPath.c_str(), O_RDONLY);
        if (_ffd >= 0) {
            size_t _toRead = (size_t)(_s.last_packet + 1) * FT_DATA_SIZE;
            if (_toRead > ftRecvExactSize) _toRead = ftRecvExactSize;
            size_t _got = 0;
            while (_got < _toRead) {
                ssize_t _rn = pread(_ffd, ftRecvBuffer + _got, _toRead - _got, (off_t)(_chunkOff + _got));
                if (_rn <= 0) break;
                _got += (size_t)_rn;
            }
            close(_ffd);
        }
    } else {
        ftRecvExactSize = (size_t)_s.file_size;
        ftRecvMapSize = ftRecvExactSize + (5ULL * 1024 * 1024);
        ftRecvBuffer = (uint8_t*)mmap(nullptr, ftRecvMapSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ftRecvBuffer == MAP_FAILED) {
            ftRecvBuffer = nullptr;
            send_to_client(fd, "resume failed mmap\n");
            reset_file_transfer_state();
            return;
        }
        int _ffd = open(ftLocalPath.c_str(), O_RDONLY);
        if (_ffd >= 0) {
            size_t _toRead = (size_t)(_s.last_packet + 1) * FT_DATA_SIZE;
            if (_toRead > ftRecvExactSize) _toRead = ftRecvExactSize;
            size_t _got = 0;
            while (_got < _toRead) {
                ssize_t _rn = read(_ffd, ftRecvBuffer + _got, _toRead - _got);
                if (_rn <= 0) break;
                _got += (size_t)_rn;
            }
            close(_ffd);
        }
    }

    {
        std::lock_guard<std::mutex> lock(ftMutex);
        ftPacketGot.assign(_s.total_packets, false);
        for (uint32_t _i = 0; _i <= _s.last_packet && _i < _s.total_packets; _i++) {
            ftPacketGot[_i] = true;
        }
        ftCurrentBatchEnd = UINT32_MAX;
        ftLastDataRecvAt = std::chrono::steady_clock::now();
        ftLastPrReqAt = std::chrono::steady_clock::now();
        ftLastActivityAt = std::chrono::steady_clock::now();
        mode = FILE_RECEIVING;
    }

    ftHashThreadShouldRun = true;
    ftHashThread = std::thread(ft_hash_verifier_thread_func);
    ftDiskThreadShouldRun = true;
    ftDiskThread = std::thread(ft_disk_writer_thread_func);
    ftTimerThreadShouldRun = true;
    ftTimerThread = std::thread(ft_timer_thread_func);

    std::string _req = "RESUME_REQ:[" + _s.sender_path + "]:" + std::to_string(_s.last_packet) + ":" + std::to_string(_s.total_packets) + ":" + std::to_string(_s.file_size) + ":" + std::to_string(_s.big) + ":" + std::to_string(_s.big_chunk) + ":" + std::to_string(_s.big_chunk_total) + ":" + std::to_string(_s.big_chunk_last);
    blast_file_packet((const unsigned char*)_req.c_str(), _req.size());
    send_to_client(fd, "resume requested for " + displayName + "\n");
}

// function:unfinished_find_by_receiver_path — scans all unfinished files, returns N whose receiver_path matches, 0 if none. calls: popen, fgets, unfinished_read, pclose.
int unfinished_find_by_receiver_path(const std::string& receiver_path) {
    FILE* pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
    if (!pipe) return 0;
    char name[256];
    int found = 0;
    while (fgets(name, sizeof(name), pipe)) {
        size_t len = strlen(name);
        while (len > 0 && (name[len-1] == '\n' || name[len-1] == '\r')) name[--len] = '\0';
        if (len < 15 || strcmp(name + len - 4, ".txt") != 0) continue;
        int n = 0;
        if (sscanf(name, UNFINISHED_PREFIX "%d", &n) != 1 || n <= 0) continue;
        UnfinishedState s;
        if (unfinished_read(n, &s) && s.receiver_path == receiver_path) { found = n; break; }
    }
    pclose(pipe);
    return found;
}

// function:ft_save_unfinished_state — saves contiguous received packets to disk + writes unfinishedN.txt, no-op if buffer empty. calls: open, pwrite, write, unfinished_next_n, unfinished_write, unfinished_delete.
void ft_save_unfinished_state() {
    if (ftRecvBuffer == nullptr || ftRecvBuffer == MAP_FAILED) return;
    uint32_t _X = UINT32_MAX;
    {
        std::lock_guard<std::mutex> lock(ftMutex);
        for (uint32_t _i = 0; _i < ftPacketGot.size(); _i++) {
            if (!ftPacketGot[_i]) break;
            _X = _i;
        }
    }
    if (_X == UINT32_MAX) return;
    size_t _bytesToSave = (size_t)(_X + 1) * FT_DATA_SIZE;
    if (_bytesToSave > ftRecvExactSize) _bytesToSave = ftRecvExactSize;
    if (ftBigMode.load()) {
        int _ofd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT, 0644);
        if (_ofd != -1) {
            uint64_t _chunkOff = (uint64_t)ftBigCurrentChunk.load() * FT_BIG_CHUNK_SIZE;
            size_t _written = 0;
            while (_written < _bytesToSave) {
                ssize_t _n = pwrite(_ofd, ftRecvBuffer + _written, _bytesToSave - _written, (off_t)(_chunkOff + _written));
                if (_n <= 0) { if (_n < 0 && errno == EINTR) continue; break; }
                _written += (size_t)_n;
            }
            close(_ofd);
        }
    } else {
        int _ofd = open(ftLocalPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (_ofd != -1) {
            size_t _written = 0;
            while (_written < _bytesToSave) {
                ssize_t _n = write(_ofd, ftRecvBuffer + _written, _bytesToSave - _written);
                if (_n <= 0) break;
                _written += (size_t)_n;
            }
            close(_ofd);
        }
    }
    UnfinishedState _s;
    _s.sender_path = ftRemotePath;
    _s.receiver_path = ftLocalPath;
    _s.last_packet = _X;
    _s.total_packets = ftTotalPackets;
    _s.file_size = ftBigMode.load() ? ftBigFileSize.load() : (uint64_t)ftRecvExactSize;
    _s.big = ftBigMode.load() ? 1 : 0;
    _s.big_chunk = ftBigCurrentChunk.load();
    _s.big_chunk_total = ftBigTotalChunks.load();
    _s.big_chunk_last = _X;
    int _oldN = g_unfinishedN.load();
    int _newN = unfinished_next_n();
    unfinished_write(_newN, _s);
    if (_oldN > 0 && _oldN != _newN) unfinished_delete(_oldN);
    g_unfinishedN.store(_newN);
}
