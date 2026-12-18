// Unfinished.h — resume support: UnfinishedState struct and the unfinishedN.txt read/write/delete + resume + save functions.
#pragma once
#include <string>
#include <cstdint>

// struct:UnfinishedState — fields stored in unfinishedN.txt for resume support.
struct UnfinishedState {
    std::string sender_path;
    std::string receiver_path;
    uint32_t last_packet = 0;
    uint32_t total_packets = 0;
    uint64_t file_size = 0;
    int big = 0;
    uint32_t big_chunk = 0;
    uint32_t big_chunk_total = 0;
    uint32_t big_chunk_last = 0;
};

int unfinished_next_n();
void unfinished_write(int n, const UnfinishedState& s);
bool unfinished_read(int n, UnfinishedState* out);
void unfinished_delete(int n);
bool unfinished_read_by_name(const std::string& filename, UnfinishedState* out);
void unfinished_delete_by_name(const std::string& filename);
void do_resume_from_state(const UnfinishedState& _s, const std::string& filename, const std::string& displayName, int fd);
int unfinished_find_by_receiver_path(const std::string& receiver_path);
void ft_save_unfinished_state();
