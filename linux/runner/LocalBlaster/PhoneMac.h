// PhoneMac.h — finds the phone's MAC when the phone is the hotspot (gateway).
#pragma once
#include <string>

bool find_gateway_mac(const std::string& ifaceName, unsigned char* out);