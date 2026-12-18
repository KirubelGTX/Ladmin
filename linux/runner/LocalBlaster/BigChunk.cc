// BigChunk.cc — big mode (>500MB) sender helper: loads one 500MB chunk of the file into a fresh 505MB buffer.
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <mutex>
#include "BigChunk.h"
#include "Globals.h"

// function:load_big_chunk — reads chunk K of ftLocalPath into a fresh 505MB buffer and sets the chunk-local ft* sizes. calls: munmap, open, mmap, pread.
void load_big_chunk(uint32_t chunkIdx) {
    // free old buffer first so we never hold two chunks at once 🧹
    {
        std::lock_guard<std::mutex> lock(ftMutex);
        if (ftFileBuffer != nullptr && ftFileBuffer != MAP_FAILED) {
            munmap(ftFileBuffer, ftMapSize);
            ftFileBuffer = nullptr;
        }
        ftMapSize = 0;
        ftExactFileSize = 0;
        ftTotalPackets = 0;
    }

    uint64_t fileSize = ftBigFileSize.load();
    uint64_t chunkOffset = (uint64_t)chunkIdx * FT_BIG_CHUNK_SIZE;
    if (chunkOffset >= fileSize) return;
    uint64_t chunkSize = fileSize - chunkOffset;
    if (chunkSize > FT_BIG_CHUNK_SIZE) chunkSize = FT_BIG_CHUNK_SIZE;

    int fd = open(ftLocalPath.c_str(), O_RDONLY);
    if (fd == -1) return;

    uint8_t* buf = (uint8_t*)mmap(nullptr, FT_BIG_BUFFER_SIZE, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) { close(fd); return; }

    size_t totalRead = 0;
    while (totalRead < chunkSize) {
        ssize_t n = pread(fd, buf + totalRead, chunkSize - totalRead, (off_t)(chunkOffset + totalRead));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        totalRead += (size_t)n;
    }
    close(fd);

    if (totalRead < chunkSize) {
        munmap(buf, FT_BIG_BUFFER_SIZE);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(ftMutex);
        ftFileBuffer = buf;
        ftMapSize = FT_BIG_BUFFER_SIZE;
        ftExactFileSize = (size_t)chunkSize;
        ftTotalPackets = (uint32_t)((chunkSize + FT_DATA_SIZE - 1) / FT_DATA_SIZE);
        if (ftTotalPackets == 0) ftTotalPackets = 1;
    }
    ftBigCurrentChunk.store(chunkIdx);
}
