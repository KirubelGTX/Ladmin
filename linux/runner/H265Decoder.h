// H265Decoder.h — ffmpeg H.265/HEVC decoder wrapper for VideoManager.
// Feed Annex-B NAL bytes, get RGBA frames back via callback. Reconfigures
// swscale automatically when resolution or pixel format changes mid-stream.
// No routing, no sockets, no threads — pure decode box.
#pragma once

#include <stdint.h>
#include <stddef.h>

struct H265Decoder;

// function:H265DecoderOutputCb — fires once per decoded frame. bgra=tight w*h*4 BGRA (Cairo ARGB32 LE), pts=us.
typedef void (*H265DecoderOutputCb)(const uint8_t* bgra, int w, int h, uint64_t pts, void* user);

// function:h265_decoder_create — opens ffmpeg HEVC decoder with low-delay flag. NULL on fail. calls: avcodec_find_decoder/alloc_context3/open2.
H265Decoder* h265_decoder_create();

// function:h265_decoder_feed — feeds one Annex-B access unit, drains all decoded frames to cb. false on send error. calls: avcodec_send_packet/receive_frame, sws_scale.
bool h265_decoder_feed(H265Decoder* dec, const uint8_t* nal, size_t len, uint64_t pts, H265DecoderOutputCb cb, void* user);

// function:h265_decoder_destroy — free codec ctx + sws + frames. NULL-safe, idempotent. calls: avcodec_free_context, sws_freeContext, av_frame_free, av_packet_free.
void h265_decoder_destroy(H265Decoder* dec);