// Commands.cc — runs every incoming socket message: command lines go through the mode state machine
// (START, STOP, STATUS, FILE_U/D, SWITCH WAN/USB/LOCAL, SPEED_TEST, resume...), message payloads get blasted out,
// or get "in transition" back while a SWITCH is running.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <string>
#include <vector>
#include <algorithm>
#include <thread>
#include <chrono>
#include <pcap.h>
#include "Commands.h"
#include "Config.h"
#include "Globals.h"
#include "ModeState.h"
#include "UsbLink.h"
#include "PcapLink.h"
#include "MacParse.h"
#include "PhoneMac.h"
#include "BlastSend.h"
#include "SendAll.h"
#include "AutoStart.h"
#include "Listener.h"
#include "Unfinished.h"
#include "HashDisk.h"
#include "StreamSend.h"
#include "SpeedTest.h"
#include "PipeLink.h"
#include <atomic>

static std::atomic<bool> g_inTransition(false); // true while a SWITCH runs, message socket gets "in transition"

// function:handle_command_data — runs one incoming command-socket line through the mode state machine, replies to the client and transitions mode. calls: handle_stream_send, do_resume_from_state, handle_auto_start, open_chosen_interface, blast_file_packet, blast_speedtest_packet.
void handle_command_data(int fd, const std::string& data) {
    // function:handle_usbc_error — broadcasts a USBC error message to all command clients. calls: send_stream_debug_msg.
    if (data.rfind("USBC ERROR:", 0) == 0) {
        send_stream_debug_msg(data);
        send_to_client(fd, "logged\n");
        return;
    }

    // function:handle_error_query — sends back the saved auto-start error, or a
    // "no error" message if none was ever saved.
    if (data == "ERROR") {
        if (lastAutoError.empty()) {
            send_to_client(fd, "no error\n");
        } else {
            send_to_client(fd, lastAutoError);
        }
        return;
    }

    // function:handle_stream_send_cmd — parses "STREAM_SEND <video|audio|clip>"
    // and routes to handle_stream_send. checked early, outside the mode
    // switch, so it never interferes with file-transfer command routing.
    if (data.rfind("STREAM_SEND ", 0) == 0) {
        std::string streamType = data.substr(12);
        handle_stream_send(fd, streamType);
        return;
    }

    if (data == "LIST_UNFINISHED") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        FILE* _pipe = popen("ls " TRANSFER_DIR " 2>/dev/null", "r");
        if (!_pipe) { send_to_client(fd, "UNFINISHED 0\n"); return; }
        std::vector<std::pair<int, UnfinishedState>> _entries;
        char _nm[256];
        while (fgets(_nm, sizeof(_nm), _pipe)) {
            size_t _nl = strlen(_nm);
            while (_nl > 0 && (_nm[_nl-1] == '\n' || _nm[_nl-1] == '\r')) _nm[--_nl] = '\0';
            if (_nl < 15 || strcmp(_nm + _nl - 4, ".txt") != 0) continue;
            int _n = 0;
            if (sscanf(_nm, UNFINISHED_PREFIX "%d", &_n) != 1 || _n <= 0) continue;
            UnfinishedState _s;
            if (unfinished_read(_n, &_s)) _entries.push_back({_n, _s});
        }
        pclose(_pipe);
        std::sort(_entries.begin(), _entries.end(), [](const std::pair<int, UnfinishedState>& _a, const std::pair<int, UnfinishedState>& _b){ return _a.first < _b.first; });
        std::string _reply = "UNFINISHED " + std::to_string(_entries.size()) + "\n";
        for (auto& _e : _entries) {
            _reply += std::to_string(_e.first) + "|" + _e.second.sender_path + "|" + _e.second.receiver_path + "|" + std::to_string(_e.second.last_packet) + "/" + std::to_string(_e.second.total_packets) + "\n";
        }
        send_to_client(fd, _reply);
        return;
    }

    // function:handle_cont_unfinished — one-shot resume with explicit filename.
    // expects "CONT_UNFINISHED_<filename>" — jumps straight to resume, no picking.
    // calls: unfinished_read_by_name, do_resume_from_state.
    if (data.rfind("CONT_UNFINISHED_", 0) == 0) {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        std::string filename = data.substr(16);
        UnfinishedState _s;
        if (!unfinished_read_by_name(filename, &_s)) {
            send_to_client(fd, "unfinished file not found or invalid\n");
            return;
        }
        do_resume_from_state(_s, filename, filename, fd);
        return;
    }

    // function:handle_stop — STOP only does something if currently BLASTING:
    // stops the sniff thread cleanly (join), closes the pcap handle, wipes
    // sender+receiver mac completely, and returns to NAPPING. if not
    // blasting, just replies with the current state, changes nothing.
    if (data == "STOP") {
        if (mode == BLASTING) {
            sniffThreadShouldRun = false;
            sniffThread.join();
if (pcapHandle) {
    pcap_close(pcapHandle);
    pcapHandle = nullptr;
}

if (pcapSendHandle) {
    pcap_close(pcapSendHandle);
    pcapSendHandle = nullptr;
}            memset(srcMac, 0, sizeof(srcMac));
            memset(dstMac, 0, sizeof(dstMac));
            useIpMode = false;
            mode = NAPPING;
            send_to_client(fd, "stopped, back to napping\n");
        } else {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
        }
        return;
    }

    // function:RESUME handler — receiver-abort: stop threads, dump partial to disk + unfinishedN.txt, broadcast RESUMED + go BLASTING. any other mode → broadcast ER01 to command clients. calls: thread joins, ft_save_unfinished_state, reset_file_transfer_state.
    if (data == "RESUME") {
        if (mode == FILE_RECEIVING || (mode == PATH_WAITING && !ftIsUploader)) {
            std::lock_guard<std::mutex> abortLock(g_ftAbortMutex);
            if (mode == FILE_RECEIVING || (mode == PATH_WAITING && !ftIsUploader)) {
                ftHashThreadShouldRun = false;
                ftHashCV.notify_all();
                if (ftHashThread.joinable()) ftHashThread.join();

                ftDiskThreadShouldRun = false;
                ftDiskCV.notify_all();
                if (ftDiskThread.joinable()) ftDiskThread.join();

                ftTimerThreadShouldRun = false;
                if (ftTimerThread.joinable()) ftTimerThread.join();

                if (mode == FILE_RECEIVING) ft_save_unfinished_state();

                {
                    std::lock_guard<std::mutex> clock(clientsMutex);
                    for (auto& c : clients) {
                        if (c.isCommand) send_best_effort(c.fd, "RESUMED\n", 8);
                    }
                }

                mode = BLASTING;
                reset_file_transfer_state();
            } else {
                std::lock_guard<std::mutex> clock(clientsMutex);
                for (auto& c : clients) {
                    if (c.isCommand) send_best_effort(c.fd, "ER01\n", 5);
                }
            }
        } else {
            std::lock_guard<std::mutex> clock(clientsMutex);
            for (auto& c : clients) {
                if (c.isCommand) send_best_effort(c.fd, "ER01\n", 5);
            }
        }
        return;
    }

    if (data == "IP_MODE") {
        if (mode == BLASTING) {
            useIpMode = true;
            send_to_client(fd, "accepted\n");
        } else {
            send_to_client(fd, "not in blasting mode, current state: " + std::string(mode_name()) + "\n");
        }
        return;
    }

    // START_D_WLAN / START_D_AP — auto-pick interface by prefix, skip
    // straight to blasting. Handled before plain START.
    if (data == "START_D_WLAN") {
        handle_auto_start(fd, "wl");
        return;
    }
    if (data == "START_D_AP") {
        handle_auto_start(fd, "ap");
        return;
    }

    if (data == "IFACES") {
        // reply "IFACES:a,b" = interfaces that have a real MAC, so the app only draws buttons
        std::vector<std::string> names;
        get_interface_list_string(names);
        std::string reply = "IFACES:";
        for (const auto& n : names) {
            unsigned char m[6] = {0};
            if (n == "lo" || n == "any" || !get_mac_of_interface(n, m)) continue;
            if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5])) continue;
            if (reply.back() != ':') reply += ",";
            reply += n;
        }
        send_to_client(fd, reply + "\n");
        return;
    }

    if (data == "STATUS") {
        if (mode == NAPPING) send_to_client(fd, "NAPPING\n");
        else if (g_linkMode == LINK_LOCAL) send_to_client(fd, "LAN\n");
        else if (g_usbc_handle) send_to_client(fd, "USB\n");
        else send_to_client(fd, "WAN\n");
        return;
    }

    if (data == "SWITCH WAN") {
        if (g_linkMode == LINK_USB && !g_usbc_handle && mode != NAPPING) {
            send_to_client(fd, "SWITCHR WAN\n");
            return;
        }
        g_inTransition = true;
        sniffThreadShouldRun = false;
        if (g_usbc_deinit) g_usbc_deinit();
        if (sniffThread.joinable()) sniffThread.join();
        if (g_usbc_handle) dlclose(g_usbc_handle);
        g_usbc_handle = nullptr;
        g_usbc_init = nullptr;
        g_usbc_send_fn = nullptr;
        g_usbc_recv_fn = nullptr;
        g_usbc_deinit = nullptr;
        if (pcapHandle) { pcap_close(pcapHandle); pcapHandle = nullptr; }
        if (pcapSendHandle) { pcap_close(pcapSendHandle); pcapSendHandle = nullptr; }
        pipe_link_start();
        std::thread([fd]() {
            while (!pipe_link_connected()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            g_inTransition = false;
            send_to_client(fd, "SWITCHR WAN\n");
        }).detach();
        return;
    }

    if (data == "SWITCH USB") {
        if (g_linkMode == LINK_USB && g_usbc_handle && mode != NAPPING) {
            send_to_client(fd, "SWITCHR USB\n");
            return;
        }
        g_inTransition = true;
        sniffThreadShouldRun = false;
        if (sniffThread.joinable()) sniffThread.join();
        if (g_linkMode == LINK_USB) pipe_link_stop();
        if (pcapHandle) { pcap_close(pcapHandle); pcapHandle = nullptr; }
        if (pcapSendHandle) { pcap_close(pcapSendHandle); pcapSendHandle = nullptr; }
        void* h = dlopen("/data/admin/lib64/usbc.so", RTLD_NOW);
        int (*init_fn)(void) = nullptr;
        int (*send_fn)(uint8_t, const void*, size_t) = nullptr;
        int (*recv_fn)(uint8_t*, void*, size_t) = nullptr;
        int (*deinit_fn)(void) = nullptr;
        if (h) {
            init_fn = (int(*)(void))dlsym(h, "usbc_init");
            send_fn = (int(*)(uint8_t, const void*, size_t))dlsym(h, "usbc_send");
            recv_fn = (int(*)(uint8_t*, void*, size_t))dlsym(h, "usbc_recv");
            deinit_fn = (int(*)(void))dlsym(h, "usbc_deinit");
        }
        if (!h || !init_fn || !send_fn || !recv_fn || !deinit_fn || init_fn() < 0) {
            if (h) dlclose(h);
            mode = NAPPING;
            g_inTransition = false;
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        g_usbc_handle = h;
        g_usbc_init = init_fn;
        g_usbc_send_fn = send_fn;
        g_usbc_recv_fn = recv_fn;
        g_usbc_deinit = deinit_fn;
        g_linkMode = LINK_USB;
        mode = BLASTING;
        sniffThreadShouldRun = true;
        sniffThread = std::thread(blast_listener_thread);
        g_inTransition = false;
        send_to_client(fd, "SWITCHR USB\n");
        return;
    }

    if (data.rfind("SWITCH LOCAL", 0) == 0) {
        // parse: SWITCH LOCAL "iface" [<sender mac> <receiver mac>], no macs = find them here
        std::string _ifc;
        unsigned char _src[6], _dst[6];
        bool _ok = false;
        size_t _q1 = data.find('"');
        size_t _q2 = (_q1 == std::string::npos) ? std::string::npos : data.find('"', _q1 + 1);
        if (_q2 != std::string::npos && _q2 > _q1 + 1) {
            _ifc = data.substr(_q1 + 1, _q2 - _q1 - 1);
            std::string _rest = data.substr(_q2 + 1);
            size_t _a = _rest.find_first_not_of(' ');
            size_t _b = (_a == std::string::npos) ? std::string::npos : _rest.find(' ', _a);
            size_t _c = (_b == std::string::npos) ? std::string::npos : _rest.find_first_not_of(' ', _b);
            size_t _e = _rest.find_last_not_of(' ');
            if (_a == std::string::npos) {
                _ok = get_mac_of_interface(_ifc, _src) && find_gateway_mac(_ifc, _dst);
            } else if (_c != std::string::npos) {
                _ok = parse_mac(_rest.substr(_a, _b - _a), _src) && parse_mac(_rest.substr(_c, _e - _c + 1), _dst);
            }
        }
        if (!_ok) {
            mode = NAPPING;
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        g_inTransition = true;
        sniffThreadShouldRun = false;
        if (g_usbc_deinit) g_usbc_deinit();
        if (sniffThread.joinable()) sniffThread.join();
        if (g_usbc_handle) dlclose(g_usbc_handle);
        else if (g_linkMode == LINK_USB) pipe_link_stop();
        g_usbc_handle = nullptr;
        g_usbc_init = nullptr;
        g_usbc_send_fn = nullptr;
        g_usbc_recv_fn = nullptr;
        g_usbc_deinit = nullptr;
        if (pcapHandle) { pcap_close(pcapHandle); pcapHandle = nullptr; }
        if (pcapSendHandle) { pcap_close(pcapSendHandle); pcapSendHandle = nullptr; }
        memcpy(srcMac, _src, 6);
        memcpy(dstMac, _dst, 6);
        chosenIfaceName = _ifc;
        g_linkMode = LINK_LOCAL;
        if (!open_chosen_interface(chosenIfaceName)) {
            mode = NAPPING;
            g_inTransition = false;
            send_to_client(fd, "SWITCHR FAIL\n");
            return;
        }
        mode = BLASTING;
        sniffThreadShouldRun = true;
        sniffThread = std::thread(blast_listener_thread);
        g_inTransition = false;
        send_to_client(fd, "SWITCHR LOCAL\n");
        return;
    }

    if (data == "FILE_U" || data == "FILE_D") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            return;
        }
        ftIsUploader = (data == "FILE_U");
        mode = PATH_WAITING;
        ftLastActivityAt = std::chrono::steady_clock::now();
        send_to_client(fd, "enter path\n");
        return;
    }

    if (data == "SPEED_TEST") {
        if (mode != BLASTING) {
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            return;
        }
        bool expected = false;
        if (!g_speedTestActive.compare_exchange_strong(expected, true)) {
            send_to_client(fd, "speed test already running\n");
            return;
        }
        // arm local state as forward-sender
        g_speedTestPhase.store(1);
        g_speedTestBytes.store(0);
        g_speedTestForwardBytes.store(0);
        g_speedTestForwardMs.store(0);
        g_speedTestSentBytes.store(0);
        g_speedTestStart = std::chrono::steady_clock::now();
        // send START_FORWARD to other side, then spawn the 5s flood
        unsigned char sf[1];
        sf[0] = 0x01;
        blast_speedtest_packet(sf, 1);
        std::thread(run_speedtest_sender, 1).detach();
        send_to_client(fd, "speed test started\n");
        return;
    }

    // START is handled specially regardless of state, except it only does
    // something new when we're napping.
    if (data == "START") {
        if (mode != NAPPING) {
            send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
            return;
        }
        std::string listStr = get_interface_list_string(lastIfaceList);
        mode = WAITING_IFACE;
        send_to_client(fd, listStr);
        return;
    }

    switch (mode) {
        case NAPPING:
            // anything other than START while napping is unknown
            send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
            break;

        case WAITING_IFACE:
            if (!is_valid_number(data)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            {
                int idx = atoi(data.c_str());
                if (idx < 0 || (size_t)idx >= lastIfaceList.size()) {
                    send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                    break;
                }
                chosenIfaceName = lastIfaceList[idx];
            }
            mode = WAITING_SRC_MAC;
            send_to_client(fd, "enter sender mac\n");
            break;

        case WAITING_SRC_MAC:
            if (!parse_mac(data, srcMac)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            mode = WAITING_DST_MAC;
            send_to_client(fd, "enter receiver mac\n");
            break;

        case WAITING_DST_MAC:
            if (!parse_mac(data, dstMac)) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            mode = CONFIRM;
            {
                char macbufSrc[18], macbufDst[18];
                snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
                         srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
                snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
                         dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);
                std::string confirmMsg = "iface=" + chosenIfaceName +
                " sender=" + macbufSrc +
                " receiver=" + macbufDst +
                " start?\n";
                send_to_client(fd, confirmMsg);
            }
            break;

        case CONFIRM:
            if (data == "y") {
                if (!open_chosen_interface(chosenIfaceName)) {
                    send_to_client(fd, "failed to open interface, back to nap\n");
                    mode = NAPPING;
                    break;
                }
                mode = BLASTING;
                sniffThreadShouldRun = true;
                sniffThread = std::thread(blast_listener_thread);
                send_to_client(fd, "started\n");
            } else if (data == "n") {
                mode = NAPPING;
                send_to_client(fd, "ok\n");
            } else {
                send_to_client(fd, "wrong letter, current state: " + std::string(mode_name()) + "\n");
                // stay in CONFIRM, ask again
                char macbufSrc[18], macbufDst[18];
                snprintf(macbufSrc, sizeof(macbufSrc), "%02X:%02X:%02X:%02X:%02X:%02X",
                         srcMac[0], srcMac[1], srcMac[2], srcMac[3], srcMac[4], srcMac[5]);
                snprintf(macbufDst, sizeof(macbufDst), "%02X:%02X:%02X:%02X:%02X:%02X",
                         dstMac[0], dstMac[1], dstMac[2], dstMac[3], dstMac[4], dstMac[5]);
                std::string confirmMsg = "iface=" + chosenIfaceName +
                " sender=" + macbufSrc +
                " receiver=" + macbufDst +
                " start?\n";
                send_to_client(fd, confirmMsg);
            }
            break;

        case BLASTING:
            {
                if (is_valid_number(data)) {
                    int _n = atoi(data.c_str());
                    UnfinishedState _s;
                    if (_n > 0 && unfinished_read(_n, &_s)) {
                        std::string _filename = std::string(UNFINISHED_PREFIX) + std::to_string(_n) + ".txt";
                        do_resume_from_state(_s, _filename, "N=" + std::to_string(_n), fd);
                        break;
                    }
                }
                send_to_client(fd, "already started, current state: " + std::string(mode_name()) + "\n");
            }
            break;

        case PATH_WAITING:
            if (!ftIsUploader) {
                send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                break;
            }
            {
                size_t sep = data.find("]:[");
                if (data.size() < 3 || data.front() != '[' || sep == std::string::npos) {
                    send_to_client(fd, "unknown command, current state: " + std::string(mode_name()) + "\n");
                    break;
                }
                ftLocalPath = data.substr(1, sep - 1);
                ftRemotePath = data.substr(sep + 3, data.size() - sep - 3 - 1);
                ftLastActivityAt = std::chrono::steady_clock::now();
            }
            {
                struct stat st;
                if (stat(ftLocalPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                    send_to_client(fd, "file doesnt exist\n");
                    mode = BLASTING;
                    reset_file_transfer_state();
                    break;
                }
                if ((unsigned long long)st.st_size > 100ULL * 1024 * 1024 * 1024) {
                    send_to_client(fd, "file too large (>100GB)\n");
                    mode = BLASTING;
                    reset_file_transfer_state();
                    break;
                }
                ftExactFileSize = (size_t)st.st_size;
                // big vs small by file size — >500MB uses 500MB chunk sliding window 🧩
                if ((unsigned long long)st.st_size > FT_BIG_THRESHOLD) {
                    ftBigMode.store(true);
                    ftBigFileSize.store((uint64_t)st.st_size);
                    uint64_t totalChunks64 = ((uint64_t)st.st_size + FT_BIG_CHUNK_SIZE - 1) / FT_BIG_CHUNK_SIZE;
                    ftBigTotalChunks.store((uint32_t)totalChunks64);
                    ftBigCurrentChunk.store(0);
                    send_to_client(fd, "big mode: " + std::to_string(totalChunks64) + " chunk(s) of 500MB\n");
                }
            }
            {
                std::string pathMsg = "[" + ftLocalPath + "]:[" + ftRemotePath + "]:" + std::to_string(ftExactFileSize);
                blast_file_packet((const unsigned char*)pathMsg.c_str(), pathMsg.size());
            }
            mode = DAEMON_WAITING;
            break;

        case DAEMON_WAITING:
        case FILE_SENDING:
        case FILE_RECEIVING:
        case CONFIRMATION_WAIT:
            send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
            break;
    }
}

// function:handle_message_data — handles one message-socket payload: "in transition" during a SWITCH, "not started" unless blasting, else blasts it out. calls: blast_message, send_to_client.
void handle_message_data(int fd, const char* data, size_t len) {
    if (g_inTransition) {
        send_to_client(fd, "in transition\n");
        return;
    }
    if (mode == PATH_WAITING || mode == DAEMON_WAITING || mode == FILE_SENDING ||
        mode == FILE_RECEIVING || mode == CONFIRMATION_WAIT) {
        send_to_client(fd, "not in blasting mode current state:" + std::string(mode_name()) + "\n");
        return;
    }
    if (mode != BLASTING) {
        send_to_client(fd, "not started, current state: " + std::string(mode_name()) + "\n");
        return;
    }
    if (blast_message(data, len) == 0) {
        send_to_client(fd, "sent\n");
    } else {
        send_to_client(fd, "send failed\n");
    }
}