// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Decoders backed by the system's FFmpeg libavcodec, loaded at run time.
//
// No FFmpeg headers or libraries are needed to build Zepra. On first use we
// look for libavcodec/libavutil of FFmpeg 6, 7 or 8 (Linux .so, macOS
// .dylib, Windows .dll) and resolve the functions we call. We only touch
// the parts of FFmpeg's structs that have kept their layout since FFmpeg 4
// (the start of AVFrame, AVPacket, AVCodec and AVCodecParameters); everything
// else goes through functions and AVOptions. Decoders are found by name,
// pixel and sample formats are compared by name. Presentation times come
// from our own packets (a decoder outputs frames in presentation order, so
// each frame takes the smallest pending packet time). YUV to RGBA and the
// sample-format conversion are our own code.
//
// Without FFmpeg, these codecs report unsupported and the player says the
// format needs FFmpeg.

#include "nxmedia/decoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <queue>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace nxmedia {
namespace {

// ---- the stable beginnings of FFmpeg's structs (FFmpeg 4 through 8)

struct AVFramePrefix {
    uint8_t* data[8];
    int linesize[8];
    uint8_t** extended_data;
    int width, height;
    int nb_samples;
    int format;
};

struct AVPacketPrefix {
    void* buf;
    int64_t pts;
    int64_t dts;
    uint8_t* data;
    int size;
    int stream_index;
    int flags;
};

struct AVCodecPrefix {
    const char* name;
    const char* long_name;
    int type;   // AVMediaType
    int id;     // AVCodecID
};

struct AVCodecParametersPrefix {
    int codec_type;
    int codec_id;
    uint32_t codec_tag;
    uint8_t* extradata;
    int extradata_size;
};

struct AVChannelLayoutPrefix {   // FFmpeg 5.1+
    int order;
    int nb_channels;
    uint64_t mask;
    void* opaque;
};

constexpr int kAvPktFlagKey = 1;
constexpr int kAvInputBufferPadding = 64;
constexpr int kAvOptSearchChildren = 1;
constexpr int kAvMediaVideo = 0, kAvMediaAudio = 1;
constexpr int kAvColRangeJpeg = 2;
constexpr int kAvColSpcBt709 = 1, kAvColSpcUnspecified = 2;

using Ctx = void;   // AVCodecContext
using Pkt = AVPacketPrefix;
using Frm = AVFramePrefix;

struct Api {
    bool ok = false;
    unsigned version = 0;
    std::string libraryName;
    unsigned (*avcodec_version)() = nullptr;
    const AVCodecPrefix* (*avcodec_find_decoder_by_name)(const char*) = nullptr;
    Ctx* (*avcodec_alloc_context3)(const AVCodecPrefix*) = nullptr;
    AVCodecParametersPrefix* (*avcodec_parameters_alloc)() = nullptr;
    void (*avcodec_parameters_free)(AVCodecParametersPrefix**) = nullptr;
    int (*avcodec_parameters_to_context)(Ctx*, const AVCodecParametersPrefix*) = nullptr;
    int (*avcodec_open2)(Ctx*, const AVCodecPrefix*, void**) = nullptr;
    void (*avcodec_free_context)(Ctx**) = nullptr;
    int (*avcodec_send_packet)(Ctx*, const Pkt*) = nullptr;
    int (*avcodec_receive_frame)(Ctx*, Frm*) = nullptr;
    void (*avcodec_flush_buffers)(Ctx*) = nullptr;
    Pkt* (*av_packet_alloc)() = nullptr;
    void (*av_packet_free)(Pkt**) = nullptr;
    int (*av_new_packet)(Pkt*, int) = nullptr;
    void (*av_packet_unref)(Pkt*) = nullptr;
    Frm* (*av_frame_alloc)() = nullptr;
    void (*av_frame_free)(Frm**) = nullptr;
    void (*av_frame_unref)(Frm*) = nullptr;
    void* (*av_mallocz)(size_t) = nullptr;
    int (*av_opt_set)(void*, const char*, const char*, int) = nullptr;
    int (*av_opt_get_int)(void*, const char*, int, int64_t*) = nullptr;
    int (*av_opt_get_chlayout)(void*, const char*, int, AVChannelLayoutPrefix*) = nullptr;
    void (*av_channel_layout_uninit)(AVChannelLayoutPrefix*) = nullptr;
    const char* (*av_get_pix_fmt_name)(int) = nullptr;
    const char* (*av_get_sample_fmt_name)(int) = nullptr;
};

void* openLibrary(const std::string& name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(LoadLibraryA(name.c_str()));
#else
    return dlopen(name.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

void* symbol(void* lib, const char* name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}

std::string codecLibName(int major) {
#if defined(_WIN32)
    return "avcodec-" + std::to_string(major) + ".dll";
#elif defined(__APPLE__)
    return "libavcodec." + std::to_string(major) + ".dylib";
#else
    return "libavcodec.so." + std::to_string(major);
#endif
}

std::string utilLibName(int major) {
#if defined(_WIN32)
    return "avutil-" + std::to_string(major) + ".dll";
#elif defined(__APPLE__)
    return "libavutil." + std::to_string(major) + ".dylib";
#else
    return "libavutil.so." + std::to_string(major);
#endif
}

Api& api() {
    static Api a;
    static std::once_flag once;
    std::call_once(once, [] {
        const char* off = getenv("NXMEDIA_NO_AVCODEC");   // tests and users: no FFmpeg
        if (off && *off && *off != '0') return;
        // libavcodec major -> the libavutil it ships with
        const int pairs[][2] = {{62, 60}, {61, 59}, {60, 58}};
        for (auto& pr : pairs) {
            void* util = openLibrary(utilLibName(pr[1]));
            if (!util) continue;
            void* codec = openLibrary(codecLibName(pr[0]));
            if (!codec) continue;
            bool all = true;
            auto load = [&](auto& fn, void* lib, const char* name) {
                void* s = symbol(lib, name);
                if (!s) all = false;
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(s);
            };
#define C(name) load(a.name, codec, #name)
#define U(name) load(a.name, util, #name)
            C(avcodec_version); C(avcodec_find_decoder_by_name); C(avcodec_alloc_context3);
            C(avcodec_parameters_alloc); C(avcodec_parameters_free); C(avcodec_parameters_to_context);
            C(avcodec_open2); C(avcodec_free_context); C(avcodec_send_packet); C(avcodec_receive_frame);
            C(avcodec_flush_buffers); C(av_packet_alloc); C(av_packet_free); C(av_new_packet); C(av_packet_unref);
            U(av_frame_alloc); U(av_frame_free); U(av_frame_unref); U(av_mallocz); U(av_opt_set);
            U(av_opt_get_int); U(av_opt_get_chlayout); U(av_channel_layout_uninit);
            U(av_get_pix_fmt_name); U(av_get_sample_fmt_name);
#undef C
#undef U
            if (!all) continue;
            a.version = a.avcodec_version();
            if (int(a.version >> 16) != pr[0]) continue;
            a.ok = true;
            a.libraryName = codecLibName(pr[0]);
            return;
        }
    });
    return a;
}

// Decoder names to try for each codec, best first.
std::vector<const char*> decoderNames(Codec c) {
    switch (c) {
    case Codec::MP3: return {"mp3float", "mp3"};
    case Codec::AAC: return {"aac", "aac_fixed"};
    case Codec::FLAC: return {"flac"};
    case Codec::Vorbis: return {"vorbis", "libvorbis"};
    case Codec::Opus: return {"opus", "libopus"};
    case Codec::H264: return {"h264"};
    case Codec::H265: return {"hevc"};
    case Codec::VP8: return {"vp8", "libvpx"};
    case Codec::VP9: return {"vp9", "libvpx-vp9"};
    case Codec::AV1: return {"libdav1d", "av1", "libaom-av1"};
    default: return {};
    }
}

const AVCodecPrefix* findDecoder(Codec c) {
    Api& a = api();
    if (!a.ok) return nullptr;
    for (const char* n : decoderNames(c))
        if (const AVCodecPrefix* d = a.avcodec_find_decoder_by_name(n)) return d;
    return nullptr;
}

// One libavcodec decoding context, and the packet times waiting for frames.
struct Session {
    Ctx* ctx = nullptr;
    Pkt* pkt = nullptr;
    Frm* frame = nullptr;
    std::priority_queue<double, std::vector<double>, std::greater<double>> pending;   // packet times
    double lastPts = 0;

    ~Session() {
        Api& a = api();
        if (frame) a.av_frame_free(&frame);
        if (pkt) a.av_packet_free(&pkt);
        if (ctx) a.avcodec_free_context(&ctx);
    }

    bool open(const TrackInfo& t, std::string& error) {
        Api& a = api();
        if (!a.ok) { error = std::string(codecName(t.codec)) + " needs FFmpeg (libavcodec), which isn't installed"; return false; }
        const AVCodecPrefix* codec = findDecoder(t.codec);
        if (!codec) { error = std::string("this FFmpeg has no ") + codecName(t.codec) + " decoder"; return false; }
        ctx = a.avcodec_alloc_context3(codec);
        pkt = a.av_packet_alloc();
        frame = a.av_frame_alloc();
        if (!ctx || !pkt || !frame) { error = "out of memory"; return false; }
        AVCodecParametersPrefix* par = a.avcodec_parameters_alloc();
        if (!par) { error = "out of memory"; return false; }
        par->codec_type = t.type == TrackType::Video ? kAvMediaVideo : kAvMediaAudio;
        par->codec_id = codec->id;
        if (!t.extradata.empty()) {
            par->extradata = static_cast<uint8_t*>(a.av_mallocz(t.extradata.size() + kAvInputBufferPadding));
            if (par->extradata) {
                memcpy(par->extradata, t.extradata.data(), t.extradata.size());
                par->extradata_size = int(t.extradata.size());
            }
        }
        int r = a.avcodec_parameters_to_context(ctx, par);
        a.avcodec_parameters_free(&par);
        if (r < 0) { error = "libavcodec rejected the stream parameters"; return false; }
        if (t.type == TrackType::Audio) {
            if (t.sampleRate) a.av_opt_set(ctx, "ar", std::to_string(t.sampleRate).c_str(), kAvOptSearchChildren);
            if (t.channels) {
                std::string layout = t.channels == 1 ? "mono" : t.channels == 2 ? "stereo" : std::to_string(t.channels) + "c";
                a.av_opt_set(ctx, "ch_layout", layout.c_str(), kAvOptSearchChildren);
            }
        } else {
            a.av_opt_set(ctx, "threads", "auto", kAvOptSearchChildren);
            a.av_opt_set(ctx, "thread_type", "frame+slice", kAvOptSearchChildren);
        }
        if (a.avcodec_open2(ctx, codec, nullptr) < 0) { error = std::string("libavcodec could not open ") + codecName(t.codec); return false; }
        return true;
    }

    // Send a packet (nullptr = end of stream). Damaged packets are skipped.
    bool send(const Packet* p) {
        Api& a = api();
        if (!p) { a.avcodec_send_packet(ctx, nullptr); return true; }
        if (a.av_new_packet(pkt, int(p->data.size())) < 0) return false;
        memcpy(pkt->data, p->data.data(), p->data.size());
        pkt->pts = int64_t(p->pts * 1e6 + 0.5);
        pkt->dts = int64_t(p->dts * 1e6 + 0.5);
        if (p->keyframe) pkt->flags |= kAvPktFlagKey;
        a.avcodec_send_packet(ctx, pkt);
        a.av_packet_unref(pkt);
        pending.push(p->pts);
        return true;
    }

    // The time of the next frame out.
    double takeTime() {
        if (pending.empty()) return lastPts;
        lastPts = pending.top();
        pending.pop();
        return lastPts;
    }

    void flush() {
        api().avcodec_flush_buffers(ctx);
        while (!pending.empty()) pending.pop();
    }
};

float sampleAt(const Frm* f, const std::string& fmt, int ch, int channels, int i) {
    bool planar = !fmt.empty() && fmt.back() == 'p';
    const uint8_t* base = planar ? f->extended_data[ch] : f->extended_data[0];
    int idx = planar ? i : i * channels + ch;
    if (fmt.rfind("flt", 0) == 0) return reinterpret_cast<const float*>(base)[idx];
    if (fmt.rfind("s16", 0) == 0) return reinterpret_cast<const int16_t*>(base)[idx] / 32768.0f;
    if (fmt.rfind("s32", 0) == 0) return float(reinterpret_cast<const int32_t*>(base)[idx] / 2147483648.0);
    if (fmt.rfind("dbl", 0) == 0) return float(reinterpret_cast<const double*>(base)[idx]);
    if (fmt.rfind("u8", 0) == 0) return (int(base[idx]) - 128) / 128.0f;
    return 0;
}

class AvAudioDecoder : public AudioDecoder {
public:
    const char* implementation() const override { return "libavcodec"; }
    bool open(const TrackInfo& t) override { track_ = t; return s_.open(t, error_); }

    bool decode(const Packet& p, std::vector<AudioFrame>& out) override {
        if (!s_.send(&p)) { error_ = "libavcodec rejected a packet"; return false; }
        Api& a = api();
        while (a.avcodec_receive_frame(s_.ctx, s_.frame) >= 0) {
            Frm* f = s_.frame;
            AVChannelLayoutPrefix layout{};
            int ch = 0;
            if (a.av_opt_get_chlayout(s_.ctx, "ch_layout", kAvOptSearchChildren, &layout) >= 0) {
                ch = layout.nb_channels;
                a.av_channel_layout_uninit(&layout);
            }
            int64_t rate = 0;
            a.av_opt_get_int(s_.ctx, "ar", kAvOptSearchChildren, &rate);
            const char* fmtName = a.av_get_sample_fmt_name(f->format);
            std::string fmt = fmtName ? fmtName : "";
            double pts = s_.takeTime();
            if (ch <= 0 || f->nb_samples <= 0 || fmt.empty()) { a.av_frame_unref(f); continue; }
            AudioFrame af;
            af.pts = pts;
            af.sampleRate = uint32_t(rate > 0 ? rate : track_.sampleRate);
            af.channels = uint16_t(ch);
            af.samples.resize(size_t(f->nb_samples) * ch);
            for (int i = 0; i < f->nb_samples; ++i)
                for (int c = 0; c < ch; ++c)
                    af.samples[size_t(i) * ch + c] = sampleAt(f, fmt, c, ch, i);
            a.av_frame_unref(f);
            // a packet can carry several frames (or none): keep times moving
            if (!out.empty() && af.pts <= out.back().pts && out.back().sampleRate)
                af.pts = out.back().pts + double(out.back().frames()) / out.back().sampleRate;
            out.push_back(std::move(af));
        }
        // audio packets map one to one to frames most of the time; don't let
        // the queue of times grow if they don't
        while (s_.pending.size() > 4) s_.pending.pop();
        return true;
    }

    void flush() override { s_.flush(); }

private:
    TrackInfo track_;
    Session s_;
};

// ---- YUV to RGBA (BT.601 / BT.709, limited or full range)

struct YuvCoef { int ry, rv, gu, gv, bu; int yOff; };

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

bool convertToRgba(const Frm* f, const std::string& fmt, bool full, bool bt709, VideoFrame& vf) {
    int w = f->width, h = f->height;
    int shiftX = 1, shiftY = 1, depth = 8;
    bool nv12 = false;
    if (fmt == "yuv420p" || fmt == "yuvj420p") {}
    else if (fmt == "yuv422p" || fmt == "yuvj422p") shiftY = 0;
    else if (fmt == "yuv444p" || fmt == "yuvj444p") shiftX = shiftY = 0;
    else if (fmt == "yuv420p10le") depth = 10;
    else if (fmt == "yuv422p10le") { depth = 10; shiftY = 0; }
    else if (fmt == "yuv444p10le") { depth = 10; shiftX = shiftY = 0; }
    else if (fmt == "nv12") nv12 = true;
    else return false;
    if (fmt.rfind("yuvj", 0) == 0) full = true;
    YuvCoef k = bt709 ? (full ? YuvCoef{65536, 103206, 12277, 30679, 121609, 0} : YuvCoef{76309, 117489, 13975, 34925, 138438, 16})
                      : (full ? YuvCoef{65536, 91881, 22554, 46802, 116130, 0} : YuvCoef{76309, 104597, 25675, 53279, 132201, 16});
    vf.width = uint32_t(w);
    vf.height = uint32_t(h);
    vf.rgba.resize(size_t(w) * h * 4);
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
    bool open(const TrackInfo& t) override { return s_.open(t, error_); }

    bool decode(const Packet& p, std::vector<VideoFrame>& out) override {
        if (!s_.send(&p)) { error_ = "libavcodec rejected a packet"; return false; }
        receive(out);
        return true;
    }

    void drain(std::vector<VideoFrame>& out) override {
        s_.send(nullptr);
        receive(out);
        s_.flush();
    }

    void flush() override { s_.flush(); }

private:
    void receive(std::vector<VideoFrame>& out) {
        Api& a = api();
        while (a.avcodec_receive_frame(s_.ctx, s_.frame) >= 0) {
            Frm* f = s_.frame;
            VideoFrame vf;
            vf.pts = s_.takeTime();
            const char* name = a.av_get_pix_fmt_name(f->format);
            int64_t range = 0, space = kAvColSpcUnspecified;
            a.av_opt_get_int(s_.ctx, "color_range", kAvOptSearchChildren, &range);
            a.av_opt_get_int(s_.ctx, "colorspace", kAvOptSearchChildren, &space);
            bool bt709 = space == kAvColSpcBt709 || (space == kAvColSpcUnspecified && f->height >= 720);
            if (name && convertToRgba(f, name, range == kAvColRangeJpeg, bt709, vf)) out.push_back(std::move(vf));
            else if (error_.empty()) error_ = std::string("unsupported pixel format ") + (name ? name : "?");
            a.av_frame_unref(f);
        }
    }

    Session s_;
};

} // namespace

bool avcodecAvailable() { return api().ok; }

std::string avcodecVersion() {
    if (!api().ok) return {};
    unsigned v = api().version;
    return std::to_string(v >> 16) + "." + std::to_string((v >> 8) & 0xFF) + "." + std::to_string(v & 0xFF);
}

bool avcodecSupports(Codec c) { return findDecoder(c) != nullptr; }

std::unique_ptr<AudioDecoder> createAvcodecAudioDecoder() {
    if (!api().ok) return nullptr;
    return std::make_unique<AvAudioDecoder>();
}

std::unique_ptr<VideoDecoder> createAvcodecVideoDecoder() {
    if (!api().ok) return nullptr;
    return std::make_unique<AvVideoDecoder>();
}

} // namespace nxmedia
