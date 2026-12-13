// H265Decoder.cc — ffmpeg H.265/HEVC decoder wrapper for VideoManager.
// create() opens decoder with AV_CODEC_FLAG_LOW_DELAY (no frame buffering).
// feed() pushes one Annex-B access unit, drains all ready frames, converts YUV→RGBA via sws_scale.
// destroy() frees context + sws + frame + packet. Idempotent.
#include "H265Decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <stdio.h>
#include <string.h>
#include <vector>

// struct:H265Decoder — live codec context + frame/packet scratch + sws ctx with cached geometry.
struct H265Decoder {
    AVCodecContext* ctx = nullptr;
    AVFrame*        frame = nullptr;
    AVPacket*       pkt = nullptr;
    SwsContext*     sws = nullptr;
    int             swsW = 0;
    int             swsH = 0;
    int             swsFmt = -1;
    std::vector<uint8_t> scratch; // reused BGRA output buffer, resized on demand
};

// function:h265_decoder_create — opens ffmpeg HEVC decoder, low-delay flag, single-thread. NULL on fail. calls: avcodec_find_decoder/alloc_context3/open2, av_frame_alloc, av_packet_alloc.
H265Decoder* h265_decoder_create() {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!codec) {
        fprintf(stderr, "[H265Decoder] HEVC codec not found in ffmpeg build\n");
        return nullptr;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return nullptr;
    ctx->flags  |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    ctx->thread_count = 1;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        fprintf(stderr, "[H265Decoder] avcodec_open2 failed\n");
        avcodec_free_context(&ctx);
        return nullptr;
    }
    H265Decoder* dec = new H265Decoder();
    dec->ctx   = ctx;
    dec->frame = av_frame_alloc();
    dec->pkt   = av_packet_alloc();
    if (!dec->frame || !dec->pkt) { h265_decoder_destroy(dec); return nullptr; }
    fprintf(stderr, "[H265Decoder] ready\n");
    return dec;
}

// function:h265_decoder_feed — copies NAL into packet, send_packet, drain all frames, YUV→RGBA via sws, fire cb per frame. calls: av_new_packet, avcodec_send_packet/receive_frame, sws_getContext/sws_scale, av_frame_unref.
bool h265_decoder_feed(H265Decoder* dec, const uint8_t* nal, size_t len, uint64_t pts,
                       H265DecoderOutputCb cb, void* user) {
    if (!dec || !dec->ctx || !nal || len == 0) return false;
    av_packet_unref(dec->pkt);
    if (av_new_packet(dec->pkt, (int)len) < 0) return false;
    memcpy(dec->pkt->data, nal, len);
    dec->pkt->pts = (int64_t)pts;
    int ret = avcodec_send_packet(dec->ctx, dec->pkt);
    if (ret < 0) {
        fprintf(stderr, "[H265Decoder] send_packet failed %d\n", ret);
        return false;
    }
    while (true) {
        ret = avcodec_receive_frame(dec->ctx, dec->frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) { fprintf(stderr, "[H265Decoder] receive_frame failed %d\n", ret); break; }
        int w = dec->frame->width;
        int h = dec->frame->height;
        int fmt = dec->frame->format;
        if (w <= 0 || h <= 0) { av_frame_unref(dec->frame); continue; }
        if (!dec->sws || dec->swsW != w || dec->swsH != h || dec->swsFmt != fmt) {
            if (dec->sws) { sws_freeContext(dec->sws); dec->sws = nullptr; }
            dec->sws = sws_getContext(w, h, (AVPixelFormat)fmt, w, h, AV_PIX_FMT_BGRA,
                                      SWS_BILINEAR, nullptr, nullptr, nullptr);
            dec->swsW = w; dec->swsH = h; dec->swsFmt = fmt;
        }
        if (dec->sws) {
            size_t need = (size_t)w * h * 4;
            if (dec->scratch.size() < need) dec->scratch.resize(need);
            uint8_t* dstSlice[1] = { dec->scratch.data() };
            int      dstStride[1] = { w * 4 };
            sws_scale(dec->sws, dec->frame->data, dec->frame->linesize, 0, h, dstSlice, dstStride);
            if (cb) cb(dec->scratch.data(), w, h, (uint64_t)dec->frame->pts, user);
        }
        av_frame_unref(dec->frame);
    }
    return true;
}

// function:h265_decoder_destroy — frees sws + frame + packet + ctx + struct. NULL-safe, idempotent. calls: sws_freeContext, av_frame_free, av_packet_free, avcodec_free_context.
void h265_decoder_destroy(H265Decoder* dec) {
    if (!dec) return;
    if (dec->sws)   { sws_freeContext(dec->sws); dec->sws = nullptr; }
    if (dec->frame) { av_frame_free(&dec->frame); }
    if (dec->pkt)   { av_packet_free(&dec->pkt); }
    if (dec->ctx)   { avcodec_free_context(&dec->ctx); }
    delete dec;
}