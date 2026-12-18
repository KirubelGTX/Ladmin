// MacParse.h — declarations for mac/number parsing helpers and interface mac lookup.
#pragma once
#include <string>

bool is_valid_number(const std::string& s);
bool parse_mac(const std::string& s, unsigned char* out);
bool get_mac_of_interface(const std::string& ifaceName, unsigned char* out);
int read_receiver_mac_from_file(unsigned char* out);
