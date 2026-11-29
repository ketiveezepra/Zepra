// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Matroska / WebM: EBML header, Segment Info and Tracks, then every
// SimpleBlock/BlockGroup of every Cluster is indexed on open (Xiph, EBML
// and fixed lacing expanded). Handles unknown-size Segments and Clusters
// (live-recorded WebM).

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace nxmedia {
namespace {

enum : uint32_t {
    kEBML = 0x1A45DFA3, kSegment = 0x18538067, kSeekHead = 0x114D9B74, kInfo = 0x1549A966,
    kTimecodeScale = 0x2AD7B1, kDuration = 0x4489, kTracks = 0x1654AE6B, kTrackEntry = 0xAE,
    kTrackNumber = 0xD7, kTrackType = 0x83, kCodecID = 0x86, kCodecPrivate = 0x63A2,
    kCodecDelay = 0x56AA, kDefaultDuration = 0x23E383, kVideo = 0xE0, kPixelWidth = 0xB0,
    kPixelHeight = 0xBA, kAudio = 0xE1, kSamplingFrequency = 0xB5, kChannels = 0x9F,
    kBitDepth = 0x6264, kCluster = 0x1F43B675, kTimecode = 0xE7, kSimpleBlock = 0xA3,
    kBlockGroup = 0xA0, kBlock = 0xA1, kReferenceBlock = 0xFB, kCues = 0x1C53BB6B,
    kChapters = 0x1043A770, kTags = 0x1254C367, kAttachments = 0x1941A469,
    kContentEncodings = 0x6D80,
};

constexpr uint64_t kUnknownSize = ~0ull;

bool isLevel1(uint32_t id) {
    return id == kSeekHead || id == kInfo || id == kTracks || id == kCluster || id == kCues ||
           id == kChapters || id == kTags || id == kAttachments;
}

// EBML element ID: keeps the length marker bits.
bool readId(ByteReader& r, uint32_t& id) {
    if (!r.has(1)) return false;
    uint8_t b = r.cur()[0];
    int len = b & 0x80 ? 1 : b & 0x40 ? 2 : b & 0x20 ? 3 : b & 0x10 ? 4 : 0;
    if (!len || !r.has(size_t(len))) return false;
    id = 0;
    for (int i = 0; i < len; ++i) id = (id << 8) | r.u8();
    return true;
}

// EBML variable-size integer: marker removed; all-ones means unknown.
bool readVint(ByteReader& r, uint64_t& v) {
    if (!r.has(1)) return false;
    uint8_t b = r.cur()[0];
    int len = 1;
    while (len <= 8 && !(b & (0x80 >> (len - 1)))) ++len;
    if (len > 8 || !r.has(size_t(len))) return false;
    v = b & (0xFF >> len);
    bool allOnes = v == uint64_t(0xFF >> len);
    r.skip(1);
    for (int i = 1; i < len; ++i) {
        uint8_t x = r.u8();
        allOnes = allOnes && x == 0xFF;
        v = (v << 8) | x;
    }
    if (allOnes) v = kUnknownSize;
    return true;
}

uint64_t readUint(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

double readFloat(const uint8_t* p, size_t n) {
    if (n == 4) { uint32_t b = rd32be(p); float f; memcpy(&f, &b, 4); return f; }
    if (n == 8) { uint64_t b = rd64be(p); double f; memcpy(&f, &b, 8); return f; }
    return 0;
}

struct MkvTrack {
    uint64_t number = 0;
    int type = 0;
    std::string codecId;
    std::vector<uint8_t> priv;
    uint64_t codecDelayNs = 0;
    uint64_t defaultDurationNs = 0;
    uint32_t width = 0, height = 0;
    double rate = 0;
    uint32_t channels = 0, bitDepth = 0;
    bool encoded = false;
};

struct Frame {
    int track;
    size_t offset;
    uint32_t size;
    int64_t timeNs;
    bool key;
};

class MatroskaDemuxer : public Demuxer {
public:
    explicit MatroskaDemuxer(Bytes d) : bytes_(std::move(d)) {}
    Container container() const override { return Container::Matroska; }

    bool open() override {
        ByteReader r(bytes_->data(), bytes_->size());
        uint32_t id;
        uint64_t size;
        if (!readId(r, id) || id != kEBML || !readVint(r, size) || size == kUnknownSize) {
            error_ = "not an EBML file";
            return false;
        }
        r.skip(size_t(size));
        while (readId(r, id) && readVint(r, size)) {
            if (id == kSegment) {
                size_t end = size == kUnknownSize ? r.size : std::min(r.size, r.pos + size_t(size));
                parseSegment(r.pos, end);
                break;
            }
            if (size == kUnknownSize) break;
            r.skip(size_t(size));
        }
        if (mkvTracks_.empty()) { error_ = "no Tracks in Matroska segment"; return false; }

        std::string unsupported;
        for (auto& mt : mkvTracks_) {
            TrackInfo t;
            if (!toTrackInfo(mt, t)) { if (unsupported.empty()) unsupported = mt.codecId; continue; }
            t.id = int(tracks_.size());
            numberToTrack_[mt.number] = t.id;
            tracks_.push_back(t);
        }
        if (tracks_.empty()) { error_ = "unsupported codec: " + unsupported; return false; }
        // Remap frames to tracks_ indices, drop frames of skipped tracks.
        std::vector<Frame> kept;
        kept.reserve(rawFrames_.size());
        for (auto& f : rawFrames_) {
            auto it = numberToTrack_.find(uint64_t(f.track));
            if (it == numberToTrack_.end()) continue;
            f.track = it->second;
            kept.push_back(f);
        }
        frames_ = std::move(kept);
        rawFrames_.clear();
        double dur = durationTicks_ * double(timecodeScale_) / 1e9;
        if (dur <= 0 && !frames_.empty()) {
            int64_t last = 0;
            for (auto& f : frames_) last = std::max(last, f.timeNs);
            dur = last / 1e9;
        }
        for (auto& t : tracks_) t.duration = dur;
        return true;
    }

    bool readPacket(Packet& out) override {
        if (next_ >= frames_.size()) return false;
        const Frame& f = frames_[next_++];
        out.track = f.track;
        out.pts = out.dts = std::max<int64_t>(0, f.timeNs) / 1e9;
        out.duration = 0;
        out.keyframe = f.key;
        out.data.assign(bytes_->data() + f.offset, bytes_->data() + f.offset + f.size);
        return true;
    }

    bool seek(double seconds) override {
        int64_t target = int64_t(std::max(0.0, seconds) * 1e9);
        int videoTrack = -1;
        for (auto& t : tracks_) if (t.type == TrackType::Video) { videoTrack = t.id; break; }
        size_t best = 0;
        for (size_t i = 0; i < frames_.size(); ++i) {
            const Frame& f = frames_[i];
            if (f.timeNs > target) break;
            if (videoTrack < 0 ? true : (f.track == videoTrack && f.key)) best = i;
        }
        // back up one more audio packet for the decoder's overlap
        if (videoTrack < 0 && best > 0) --best;
        next_ = best;
        return true;
    }

private:
    void parseSegment(size_t start, size_t end) {
        ByteReader r(bytes_->data(), end);
        r.pos = start;
        uint32_t id;
        uint64_t size;
        while (r.pos < end && readId(r, id) && readVint(r, size)) {
            size_t bodyEnd = size == kUnknownSize ? end : std::min(end, r.pos + size_t(size));
            if (id == kInfo) parseInfo(r.pos, bodyEnd);
            else if (id == kTracks) parseTracks(r.pos, bodyEnd);
            else if (id == kCluster) bodyEnd = parseCluster(r.pos, bodyEnd, size == kUnknownSize);
            else if (size == kUnknownSize) break;
            r.pos = bodyEnd;
        }
    }

    template <typename F>
    void forEachChild(size_t start, size_t end, F&& fn) {
        ByteReader r(bytes_->data(), end);
        r.pos = start;
        uint32_t id;
        uint64_t size;
        while (r.pos < end && readId(r, id) && readVint(r, size)) {
            if (size == kUnknownSize) break;
            size_t bodyEnd = std::min(end, r.pos + size_t(size));
            fn(id, bytes_->data() + r.pos, bodyEnd - r.pos, r.pos, bodyEnd);
            r.pos = bodyEnd;
        }
    }

    void parseInfo(size_t start, size_t end) {
        forEachChild(start, end, [&](uint32_t id, const uint8_t* p, size_t n, size_t, size_t) {
            if (id == kTimecodeScale) timecodeScale_ = readUint(p, n);
            else if (id == kDuration) durationTicks_ = readFloat(p, n);
        });
        if (timecodeScale_ == 0) timecodeScale_ = 1000000;
    }

    void parseTracks(size_t start, size_t end) {
        forEachChild(start, end, [&](uint32_t id, const uint8_t*, size_t, size_t s, size_t e) {
            if (id != kTrackEntry) return;
            MkvTrack t;
            forEachChild(s, e, [&](uint32_t cid, const uint8_t* p, size_t n, size_t cs, size_t ce) {
                switch (cid) {
                case kTrackNumber: t.number = readUint(p, n); break;
                case kTrackType: t.type = int(readUint(p, n)); break;
                case kCodecID: t.codecId.assign(reinterpret_cast<const char*>(p), n); break;
                case kCodecPrivate: t.priv.assign(p, p + n); break;
                case kCodecDelay: t.codecDelayNs = readUint(p, n); break;
                case kDefaultDuration: t.defaultDurationNs = readUint(p, n); break;
                case kContentEncodings: t.encoded = true; break;
                case kVideo:
                    forEachChild(cs, ce, [&](uint32_t vid, const uint8_t* vp, size_t vn, size_t, size_t) {
                        if (vid == kPixelWidth) t.width = uint32_t(readUint(vp, vn));
                        else if (vid == kPixelHeight) t.height = uint32_t(readUint(vp, vn));
                    });
                    break;
                case kAudio:
                    forEachChild(cs, ce, [&](uint32_t aid, const uint8_t* ap, size_t an, size_t, size_t) {
                        if (aid == kSamplingFrequency) t.rate = readFloat(ap, an);
                        else if (aid == kChannels) t.channels = uint32_t(readUint(ap, an));
                        else if (aid == kBitDepth) t.bitDepth = uint32_t(readUint(ap, an));
                    });
                    break;
                }
            });
            while (t.codecId.size() && t.codecId.back() == '\0') t.codecId.pop_back();
            mkvTracks_.push_back(std::move(t));
        });
    }

    // Returns where parsing stopped (for unknown-size clusters, the start of
    // the next level-1 element).
    size_t parseCluster(size_t start, size_t end, bool unknown) {
        ByteReader r(bytes_->data(), end);
        r.pos = start;
        uint64_t clusterTime = 0;
        uint32_t id;
        uint64_t size;
        while (r.pos < end) {
            size_t elemStart = r.pos;
            if (!readId(r, id) || !readVint(r, size)) break;
            if (unknown && (isLevel1(id) || id == kSegment)) return elemStart;
            if (size == kUnknownSize) break;
            size_t bodyEnd = std::min(end, r.pos + size_t(size));
            const uint8_t* p = bytes_->data() + r.pos;
            size_t n = bodyEnd - r.pos;
            if (id == kTimecode) clusterTime = readUint(p, n);
            else if (id == kSimpleBlock) parseBlock(r.pos, bodyEnd, clusterTime, true, false);
            else if (id == kBlockGroup) {
                size_t bs = 0, be = 0;
                bool hasRef = false;
                forEachChild(r.pos, bodyEnd, [&](uint32_t cid, const uint8_t*, size_t, size_t cs, size_t ce) {
                    if (cid == kBlock) { bs = cs; be = ce; }
                    else if (cid == kReferenceBlock) hasRef = true;
                });
                if (be > bs) parseBlock(bs, be, clusterTime, false, !hasRef);
            }
            r.pos = bodyEnd;
        }
        return unknown ? r.pos : end;
    }

    void parseBlock(size_t start, size_t end, uint64_t clusterTime, bool simple, bool groupKey) {
        ByteReader r(bytes_->data(), end);
        r.pos = start;
        uint64_t trackNo;
        if (!readVint(r, trackNo) || !r.has(3)) return;
        int16_t rel = int16_t(r.u16());
        uint8_t flags = r.u8();
        bool key = simple ? (flags & 0x80) : groupKey;
        int lacing = (flags >> 1) & 3;
        int64_t timeNs = (int64_t(clusterTime) + rel) * int64_t(timecodeScale_);
        uint64_t defDur = 0;
        for (auto& t : mkvTracks_) if (t.number == trackNo) defDur = t.defaultDurationNs;

        std::vector<size_t> sizes;
        if (lacing == 0) {
            sizes.push_back(end - r.pos);
        } else {
            if (!r.has(1)) return;
            int count = r.u8() + 1;
            if (lacing == 1) {   // Xiph
                size_t total = 0;
                for (int i = 0; i < count - 1; ++i) {
                    size_t s = 0;
                    uint8_t b;
                    do { b = r.u8(); s += b; } while (b == 255 && !r.overrun);
                    sizes.push_back(s);
                    total += s;
                }
                if (r.overrun || total > end - r.pos) return;
                sizes.push_back(end - r.pos - total);
            } else if (lacing == 3) {   // EBML
                uint64_t first;
                if (!readVint(r, first)) return;
                sizes.push_back(size_t(first));
                int64_t prev = int64_t(first);
                size_t total = size_t(first);
                for (int i = 1; i < count - 1; ++i) {
                    size_t before = r.pos;
                    uint64_t raw;
                    if (!readVint(r, raw)) return;
                    int len = int(r.pos - before);
                    int64_t bias = (int64_t(1) << (7 * len - 1)) - 1;
                    prev += int64_t(raw) - bias;
                    if (prev < 0) return;
                    sizes.push_back(size_t(prev));
                    total += size_t(prev);
                }
                if (total > end - r.pos) return;
                sizes.push_back(end - r.pos - total);
            } else {   // fixed
                size_t each = (end - r.pos) / size_t(count);
                sizes.assign(size_t(count), each);
            }
        }
        size_t off = r.pos;
        for (size_t i = 0; i < sizes.size(); ++i) {
            if (off + sizes[i] > end) return;
            rawFrames_.push_back({int(trackNo), off, uint32_t(sizes[i]), timeNs + int64_t(defDur * i), key});
            off += sizes[i];
        }
    }

    bool toTrackInfo(const MkvTrack& m, TrackInfo& t) {
        if (m.encoded) return false;   // header stripping/compression: rare, unsupported
        const std::string& c = m.codecId;
        if (m.type == 1) {
            t.type = TrackType::Video;
            t.width = m.width;
            t.height = m.height;
            if (m.defaultDurationNs) t.frameRate = std::round(1e12 / double(m.defaultDurationNs)) / 1000;
            if (c == "V_MPEG4/ISO/AVC") {
                t.codec = Codec::H264;
                t.extradata = m.priv;
                char buf[32];
                if (m.priv.size() >= 4) snprintf(buf, sizeof buf, "avc1.%02x%02x%02x", m.priv[1], m.priv[2], m.priv[3]);
                else snprintf(buf, sizeof buf, "avc1");
                t.codecString = buf;
            } else if (c == "V_MPEGH/ISO/HEVC") { t.codec = Codec::H265; t.extradata = m.priv; t.codecString = "hev1"; }
            else if (c == "V_VP8") { t.codec = Codec::VP8; t.codecString = "vp8"; }
            else if (c == "V_VP9") { t.codec = Codec::VP9; t.codecString = "vp9"; }
            else if (c == "V_AV1") { t.codec = Codec::AV1; t.extradata = m.priv; t.codecString = "av01"; }
            else return false;
            return true;
        }
        if (m.type == 2) {
            t.type = TrackType::Audio;
            t.sampleRate = uint32_t(m.rate ? m.rate : 8000);
            t.channels = uint16_t(m.channels ? m.channels : 1);
            t.bitsPerSample = uint16_t(m.bitDepth);
            if (c == "A_OPUS") {
                t.codec = Codec::Opus;
                t.codecString = "opus";
                t.extradata = m.priv;
                t.sampleRate = 48000;
                if (m.priv.size() >= 12) t.codecDelay = rd16le(m.priv.data() + 10);
            } else if (c == "A_VORBIS") { t.codec = Codec::Vorbis; t.codecString = "vorbis"; t.extradata = m.priv; }
            else if (c.rfind("A_AAC", 0) == 0) {
                t.codec = Codec::AAC;
                t.extradata = m.priv;
                int aot = m.priv.empty() ? 2 : m.priv[0] >> 3;
                t.codecString = "mp4a.40." + std::to_string(aot);
            } else if (c == "A_MPEG/L3" || c == "A_MPEG/L2") { t.codec = Codec::MP3; t.codecString = "mp3"; }
            else if (c == "A_FLAC") {
                t.codec = Codec::FLAC;
                t.codecString = "flac";
                // "fLaC" + block header + STREAMINFO
                if (m.priv.size() >= 42) t.extradata.assign(m.priv.begin() + 8, m.priv.begin() + 42);
            } else if (c == "A_PCM/INT/LIT") {
                t.codec = m.bitDepth == 8 ? Codec::PCM_U8 : m.bitDepth == 24 ? Codec::PCM_S24LE
                        : m.bitDepth == 32 ? Codec::PCM_S32LE : Codec::PCM_S16LE;
                t.codecString = "pcm";
            } else if (c == "A_PCM/FLOAT/IEEE" && m.bitDepth == 32) { t.codec = Codec::PCM_F32LE; t.codecString = "pcm"; }
            else return false;
            return true;
        }
        return false;
    }

    Bytes bytes_;
    uint64_t timecodeScale_ = 1000000;
    double durationTicks_ = 0;
    std::vector<MkvTrack> mkvTracks_;
    std::vector<Frame> rawFrames_;
    std::vector<Frame> frames_;
    std::map<uint64_t, int> numberToTrack_;
    size_t next_ = 0;
};

} // namespace

std::unique_ptr<Demuxer> createMatroskaDemuxer(Bytes data) { return std::make_unique<MatroskaDemuxer>(std::move(data)); }

} // namespace nxmedia
