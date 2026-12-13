// FileManager.h — declares the fo protocol handler so protocol.cpp can call it.
// rq → parse android./windows. prefixed paths, run adb pull to grab the file.

// function:file_receiver_handle_rq — parses android.src:windows.dst payload, strips prefixes, adds C: drive letter, runs adb pull via PowerShell.

#pragma once
#include <string>

void file_receiver_handle_rq(const std::string& payload);