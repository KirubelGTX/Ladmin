// Config.h — every #define constant shared by the LocalBlaster files (ethertypes, paths, stream sizes, USB types, file-transfer sizes).
// Header only, no code.
#pragma once

#define OUR_ETHERTYPE 0x9999
#define OUR_ETHERTYPE_FILE 0x9997
#define OUR_ETHERTYPE_STREAM 0x9998
#define OUR_ETHERTYPE_SPEEDTEST 0x9996
#define SOCKET_DIR "/data/admin/LocalBlaster"
#define COMMAND_SOCKET_PATH SOCKET_DIR "/command"
#define MESSAGE_SOCKET_PATH SOCKET_DIR "/message"
#define CASHMEM_SOCK_PATH "/data/admin/SMD/command"
#define NETCON_PIPE_PATH "/data/admin/NetCon/pipe"
#define PIPE_RETRY_SECONDS 3
#define STREAM_HEADER_SIZE 8
#define STREAM_CHUNK_SIZE 1400
#define TRANSFER_DIR "/data/admin/LocalBlaster/Transfer"
#define UNFINISHED_PREFIX "unfinished"

#define USBC_TYPE_NORMAL 0x01
#define USBC_TYPE_STREAM 0x02
#define USBC_TYPE_FILE 0x03
#define USBC_TYPE_SPEEDTEST 0x04

#define FT_MAX_FILE_SIZE (500ULL * 1024 * 1024)
#define FT_DATA_SIZE 1460
#define FT_HEADER_SIZE 17
#define FT_BATCH_SIZE 2048
// big mode — files >500MB get split into 500MB chunks, 505MB sliding RAM window each side 🧩
#define FT_BIG_CHUNK_SIZE  (500ULL * 1024 * 1024)
#define FT_BIG_BUFFER_SIZE (505ULL * 1024 * 1024)
#define FT_BIG_THRESHOLD   (500ULL * 1024 * 1024)
