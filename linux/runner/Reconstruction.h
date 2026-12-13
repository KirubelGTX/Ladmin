// Reconstruction.h — prototype only, so any file can call construct()
// from Reconstruction.cc without redeclaring it by hand. Zero deps. 🧠
#pragma once
#include <string>

// function:construct — rebuilds hotspot password from masterPasswordHash + full ssid.
std::string construct(std::string hash, std::string ssid);