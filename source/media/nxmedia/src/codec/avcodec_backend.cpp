// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Decoders backed by the system's FFmpeg libavcodec, loaded at run time.
//
// Nothing links against FFmpeg. When its headers are present at build time
// we compile against them (for the struct layouts) and, on first use, dlopen
// the libavcodec/libavutil with the same major version. Without the headers,
// or without the libraries at run time, the backend reports unavailable and
// those codecs are simply unsupported. Colour conversion (YUV to RGBA) and
// sample-format conversion are our own code, so libswscale/libswresample
// are not needed.

#include "nxmedia/decoder.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#if defined(NXMEDIA_HAVE_AVCODEC_HEADERS) && !defined(_WIN32)
#define NXMEDIA_AVCODEC 1
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libavutil/samplefmt.h>
}
#include <dlfcn.h>
#endif

namespace nxmedia {

#ifdef NXMEDIA_AVCODEC
namespace {

struct Api {
    bool ok = false;
    void* hCodec = nullptr;
    void* hUtil = nullptr;
    unsigned version = 0;
    decltype(&::avcodec_version) avcodec_version = nullptr;
    decltype(&::avcodec_find_decoder) avcodec_find_decoder = nullptr;
    decltype(&::avcodec_alloc_context3) avcodec_alloc_context3 = nullptr;
    decltype(&::avcodec_open2) avcodec_open2 = nullptr;
    decltype(&::avcodec_free_context) avcodec_free_context = nullptr;
    decltype(&::avcodec_send_packet) avcodec_send_packet = nullptr;
    decltype(&::avcodec_receive_frame) avcodec_receive_frame = nullptr;
    decltype(&::avcodec_flush_buffers) avcodec_flush_buffers = nullptr;
    decltype(&::av_packet_alloc) av_packet_alloc = nullptr;
    decltype(&::av_packet_free) av_packet_free = nullptr;
    decltype(&::av_new_packet) av_new_packet = nullptr;
    decltype(&::av_packet_unref) av_packet_unref = nullptr;
    decltype(&::av_frame_alloc) av_frame_alloc = nullptr;
    decltype(&::av_frame_free) av_frame_free = nullptr;
    decltype(&::av_frame_unref) av_frame_unref = nullptr;
    decltype(&::av_mallocz) av_mallocz = nullptr;
    decltype(&::av_channel_layout_default) av_channel_layout_default = nullptr;
};

#define NXM_STR2(x) #x
#define NXM_STR(x) NXM_STR2(x)

Api& api() {
    static Api a;
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef __APPLE__
        const char* codecLib = "libavcodec." NXM_STR(LIBAVCODEC_VERSION_MAJOR) ".dylib";
        const char* utilLib = "libavutil." NXM_STR(LIBAVUTIL_VERSION_MAJOR) ".dylib";
#else
        const char* codecLib = "libavcodec.so." NXM_STR(LIBAVCODEC_VERSION_MAJOR);
        const char* utilLib = "libavutil.so." NXM_STR(LIBAVUTIL_VERSION_MAJOR);
#endif
        if (getenv("NXMEDIA_NO_AVCODEC")) return;   // tests: our own decoders only
        a.hUtil = dlopen(utilLib, RTLD_NOW | RTLD_LOCAL);
        a.hCodec = a.hUtil ? dlopen(codecLib, RTLD_NOW | RTLD_LOCAL) : nullptr;
        if (!a.hCodec) return;
        bool all = true;
        auto sym = [&](void* h, const char* name) {
            void* s = dlsym(h, name);
            if (!s) all = false;
            return s;
        };
#define LOAD(h, name) a.name = reinterpret_cast<decltype(a.name)>(sym(h, #name))
        LOAD(a.hCodec, avcodec_version);
        LOAD(a.hCodec, avcodec_find_decoder);
        LOAD(a.hCodec, avcodec_alloc_context3);
        LOAD(a.hCodec, avcodec_open2);
        LOAD(a.hCodec, avcodec_free_context);
        LOAD(a.hCodec, avcodec_send_packet);
        LOAD(a.hCodec, avcodec_receive_frame);
        LOAD(a.hCodec, avcodec_flush_buffers);
        LOAD(a.hCodec, av_packet_alloc);
        LOAD(a.hCodec, av_packet_free);
        LOAD(a.hCodec, av_new_packet);
        LOAD(a.hCodec, av_packet_unref);
        LOAD(a.hUtil, av_frame_alloc);
        LOAD(a.hUtil, av_frame_free);
        LOAD(a.hUtil, av_frame_unref);
        LOAD(a.hUtil, av_mallocz);
        LOAD(a.hUtil, av_channel_layout_default);
#undef LOAD
        if (!all) return;
        a.version = a.avcodec_version();
        // the run-time library must be the major version we compiled for
        a.ok = (a.version >> 16) == LIBAVCODEC_VERSION_MAJOR;
    });
    return a;
}

AVCodecID toAv(Codec c) {
    switch (c) {
    case Codec::MP3: return AV_CODEC_ID_MP3;
    case Codec::AAC: return AV_CODEC_ID_AAC;
    case Codec::FLAC: return AV_CODEC_ID_FLAC;
    case Codec::Vorbis: return AV_CODEC_ID_VORBIS;
    case Codec::Opus: return AV_CODEC_ID_OPUS;
    case Codec::H264: return AV_CODEC_ID_H264;
    case Codec::H265: return AV_CODEC_ID_HEVC;
    case Codec::VP8: return AV_CODEC_ID_VP8;
    case Codec::VP9: return AV_CODEC_ID_VP9;
    case Codec::AV1: return AV_CODEC_ID_AV1;
    default: return AV_CODEC_ID_NONE;
    }
}

constexpr AVRational kMicro{1, 1000000};

// Shared context setup for audio and video.
struct Ctx {
    AVCodecContext* ctx = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* frame = nullptr;

    ~Ctx() {
        Api& a = api();
        if (frame) a.av_frame_free(&frame);
        if (pkt) a.av_packet_free(&pkt);
        if (ctx) a.avcodec_free_context(&ctx);
    }

    bool open(const TrackInfo& t, std::string& error) {
        Api& a = api();
        if (!a.ok) { error = "libavcodec is not available"; return false; }
        const AVCodec* codec = a.avcodec_find_decoder(toAv(t.codec));
        if (!codec) { error = std::string("libavcodec has no decoder for ") + codecName(t.codec); return false; }
        ctx = a.avcodec_alloc_context3(codec);
        pkt = a.av_packet_alloc();
        frame = a.av_frame_alloc();
        if (!ctx || !pkt || !frame) { error = "out of memory"; return false; }
        if (!t.extradata.empty()) {
            ctx->extradata = static_cast<uint8_t*>(a.av_mallocz(t.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!ctx->extradata) { error = "out of memory"; return false; }
            memcpy(ctx->extradata, t.extradata.data(), t.extradata.size());
            ctx->extradata_size = int(t.extradata.size());
        }
        ctx->pkt_timebase = kMicro;
        if (t.type == TrackType::Audio) {
            ctx->sample_rate = int(t.sampleRate);
            if (t.channels) a.av_channel_layout_default(&ctx->ch_layout, t.channels);
        } else {
            ctx->width = int(t.width);
            ctx->height = int(t.height);
            ctx->thread_count = 0;   // as many as there are cores
            ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        if (a.avcodec_open2(ctx, codec, nullptr) < 0) { error = std::string("libavcodec could not open ") + codecName(t.codec); return false; }
        return true;
    }

    // Send one packet (nullptr = end of stream). False on a hard error.
    bool send(const Packet* p) {
        Api& a = api();
        if (!p) return a.avcodec_send_packet(ctx, nullptr) >= 0;
        if (a.av_new_packet(pkt, int(p->data.size())) < 0) return false;
        memcpy(pkt->data, p->data.data(), p->data.size());
        pkt->pts = int64_t(p->pts * 1e6 + (p->pts >= 0 ? 0.5 : -0.5));
        pkt->dts = int64_t(p->dts * 1e6 + (p->dts >= 0 ? 0.5 : -0.5));
        pkt->duration = int64_t(p->duration * 1e6);
        if (p->keyframe) pkt->flags |= AV_PKT_FLAG_KEY;
        int r = a.avcodec_send_packet(ctx, pkt);
        a.av_packet_unref(pkt);
        // Damaged packets are skipped, not fatal: keep playing.
        return r >= 0 || r == AVERROR_INVALIDDATA || r == AVERROR(EAGAIN);
    }
};

float sampleAt(const AVFrame* f, int fmt, int ch, int channels, int i) {
    bool planar = fmt == AV_SAMPLE_FMT_U8P || fmt == AV_SAMPLE_FMT_S16P || fmt == AV_SAMPLE_FMT_S32P ||
                  fmt == AV_SAMPLE_FMT_FLTP || fmt == AV_SAMPLE_FMT_DBLP;
    const uint8_t* base = planar ? f->extended_data[ch] : f->extended_data[0];
    int idx = planar ? i : i * channels + ch;
    switch (fmt) {
    case AV_SAMPLE_FMT_U8: case AV_SAMPLE_FMT_U8P: return (int(base[idx]) - 128) / 128.0f;
    case AV_SAMPLE_FMT_S16: case AV_SAMPLE_FMT_S16P: return reinterpret_cast<const int16_t*>(base)[idx] / 32768.0f;
    case AV_SAMPLE_FMT_S32: case AV_SAMPLE_FMT_S32P: return float(reinterpret_cast<const int32_t*>(base)[idx] / 2147483648.0);
    case AV_SAMPLE_FMT_FLT: case AV_SAMPLE_FMT_FLTP: return reinterpret_cast<const float*>(base)[idx];
    case AV_SAMPLE_FMT_DBL: case AV_SAMPLE_FMT_DBLP: return float(reinterpret_cast<const double*>(base)[idx]);
    default: return 0;
    }
}

class AvAudioDecoder : public AudioDecoder {
public:
    const char* implementation() const override { return "libavcodec"; }
    bool open(const TrackInfo& t) override { track_ = t; return c_.open(t, error_); }

    bool decode(const Packet& p, std::vector<AudioFrame>& out) override {
        if (!c_.send(&p)) { error_ = "libavcodec rejected a packet"; return false; }
        Api& a = api();
        while (a.avcodec_receive_frame(c_.ctx, c_.frame) >= 0) {
            AVFrame* f = c_.frame;
            int ch = f->ch_layout.nb_channels;
            if (ch <= 0 || f->nb_samples <= 0) { a.av_frame_unref(f); continue; }
            AudioFrame af;
            af.pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp / 1e6 : p.pts;
            af.sampleRate = uint32_t(f->sample_rate ? f->sample_rate : int(track_.sampleRate));
            af.channels = uint16_t(ch);
            af.samples.resize(size_t(f->nb_samples) * ch);
            for (int i = 0; i < f->nb_samples; ++i)
                for (int c = 0; c < ch; ++c)
                    af.samples[size_t(i) * ch + c] = sampleAt(f, f->format, c, ch, i);
            a.av_frame_unref(f);
            out.push_back(std::move(af));
        }
        return true;
    }

    void flush() override { api().avcodec_flush_buffers(c_.ctx); }

private:
    TrackInfo track_;
    Ctx c_;
};

// ---- YUV to RGBA (BT.601 / BT.709, limited or full range), our own code.

struct YuvCoef { int ry, rv, gu, gv, bu; int yOff; bool full; };

YuvCoef coefFor(const AVFrame* f) {
    bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P ||
                f->format == AV_PIX_FMT_YUVJ422P || f->format == AV_PIX_FMT_YUVJ444P;
    bool bt709 = f->colorspace == AVCOL_SPC_BT709 ||
                 (f->colorspace == AVCOL_SPC_UNSPECIFIED && f->height >= 720);
    // 16.16 fixed point
    if (bt709) {
        return full ? YuvCoef{65536, 103206, 12277, 30679, 121609, 0, true}
                    : YuvCoef{76309, 117489, 13975, 34925, 138438, 16, false};
    }
    return full ? YuvCoef{65536, 91881, 22554, 46802, 116130, 0, true}
                : YuvCoef{76309, 104597, 25675, 53279, 132201, 16, false};
}

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

bool convertToRgba(const AVFrame* f, VideoFrame& vf) {
    int w = f->width, h = f->height;
    int fmt = f->format;
    int shiftX = 1, shiftY = 1;
    int depth = 8;
    bool nv12 = false;
    switch (fmt) {
    case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: break;
    case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P: shiftY = 0; break;
    case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P: shiftX = shiftY = 0; break;
    case AV_PIX_FMT_YUV420P10LE: depth = 10; break;
    case AV_PIX_FMT_YUV422P10LE: depth = 10; shiftY = 0; break;
    case AV_PIX_FMT_YUV444P10LE: depth = 10; shiftX = shiftY = 0; break;
    case AV_PIX_FMT_NV12: nv12 = true; break;
    default: return false;
    }
    vf.width = uint32_t(w);
    vf.height = uint32_t(h);
    vf.rgba.resize(size_t(w) * h * 4);
    YuvCoef k = coefFor(f);
    int down = depth - 8;
    for (int y = 0; y < h; ++y) {
        uint8_t* dst = vf.rgba.data() + size_t(y) * w * 4;
        int cy = y >> shiftY;
        for (int x = 0; x < w; ++x) {
            int cx = x >> shiftX;
            int Y, U, V;
            if (depth == 8) {
                Y = f->data[0][y * f->linesize[0] + x];
                if (nv12) {
                    const uint8_t* uv = f->data[1] + cy * f->linesize[1] + cx * 2;
                    U = uv[0];
                    V = uv[1];
                } else {
                    U = f->data[1][cy * f->linesize[1] + cx];
                    V = f->data[2][cy * f->linesize[2] + cx];
                }
            } else {
                Y = reinterpret_cast<const uint16_t*>(f->data[0] + y * f->linesize[0])[x] >> down;
                U = reinterpret_cast<const uint16_t*>(f->data[1] + cy * f->linesize[1])[cx] >> down;
                V = reinterpret_cast<const uint16_t*>(f->data[2] + cy * f->linesize[2])[cx] >> down;
            }
            int yy = (Y - k.yOff) * k.ry;
            int u = U - 128, v = V - 128;
            dst[0] = clamp8((yy + k.rv * v + 32768) >> 16);
            dst[1] = clamp8((yy - k.gu * u - k.gv * v + 32768) >> 16);
            dst[2] = clamp8((yy + k.bu * u + 32768) >> 16);
            dst[3] = 255;
            dst += 4;
        }
    }
    return true;
}

class AvVideoDecoder : public VideoDecoder {
public:
    const char* implementation() const override { return "libavcodec"; }
    bool open(const TrackInfo& t) override { return c_.open(t, error_); }

    bool decode(const Packet& p, std::vector<VideoFrame>& out) override {
        if (!c_.send(&p)) { error_ = "libavcodec rejected a packet"; return false; }
        receive(out);
        return true;
    }

    void drain(std::vector<VideoFrame>& out) override {
        c_.send(nullptr);
        receive(out);
        api().avcodec_flush_buffers(c_.ctx);
    }

    void flush() override { api().avcodec_flush_buffers(c_.ctx); }

private:
    void receive(std::vector<VideoFrame>& out) {
        Api& a = api();
        while (a.avcodec_receive_frame(c_.ctx, c_.frame) >= 0) {
            AVFrame* f = c_.frame;
            VideoFrame vf;
            vf.pts = f->best_effort_timestamp != AV_NOPTS_VALUE ? f->best_effort_timestamp / 1e6 : 0;
            vf.duration = f->duration > 0 ? f->duration / 1e6 : 0;
            if (convertToRgba(f, vf)) out.push_back(std::move(vf));
            else if (error_.empty()) error_ = "unsupported pixel format";
            a.av_frame_unref(f);
        }
    }

    Ctx c_;
};

} // namespace

bool avcodecAvailable() { return api().ok; }

std::string avcodecVersion() {
    if (!api().ok) return {};
    unsigned v = api().version;
    return std::to_string(v >> 16) + "." + std::to_string((v >> 8) & 0xFF) + "." + std::to_string(v & 0xFF);
}

bool avcodecSupports(Codec c) {
    Api& a = api();
    if (!a.ok) return false;
    AVCodecID id = toAv(c);
    return id != AV_CODEC_ID_NONE && a.avcodec_find_decoder(id) != nullptr;
}

std::unique_ptr<AudioDecoder> createAvcodecAudioDecoder() {
    if (!api().ok) return nullptr;
    return std::make_unique<AvAudioDecoder>();
}

std::unique_ptr<VideoDecoder> createAvcodecVideoDecoder() {
    if (!api().ok) return nullptr;
    return std::make_unique<AvVideoDecoder>();
}

#else  // no FFmpeg headers at build time

bool avcodecAvailable() { return false; }
std::string avcodecVersion() { return {}; }
bool avcodecSupports(Codec) { return false; }
std::unique_ptr<AudioDecoder> createAvcodecAudioDecoder() { return nullptr; }
std::unique_ptr<VideoDecoder> createAvcodecVideoDecoder() { return nullptr; }

#endif

} // namespace nxmedia
