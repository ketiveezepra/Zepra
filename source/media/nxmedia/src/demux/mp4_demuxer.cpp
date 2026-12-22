// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// MP4 / ISO-BMFF (ISO/IEC 14496-12) and QuickTime .mov: sample tables from
// moov (stts, ctts, stsc, stsz/stz2, stco/co64, stss, elst) and fragments
// (moof/traf/tfhd/tfdt/trun with mvex/trex defaults). Every sample of every
// track is indexed on open; packets come out interleaved by decode time.
//
// Sample entries: avc1/avc3 (avcC), hvc1/hev1 (hvcC), vp08/vp09 (vpcC),
// av01 (av1C), mp4a (esds: AAC or MP3), .mp3, Opus (dOps), fLaC (dfLa).

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>

namespace nxmedia {
namespace {

struct Sample {
    uint64_t offset;
    uint32_t size;
    int64_t dts;        // in track timescale
    int32_t ctsOffset;  // pts = dts + ctsOffset
    bool key;
    uint32_t duration = 0;   // in fragments
};

struct Track {
    uint32_t trackId = 0;
    uint32_t timescale = 0;
    uint64_t mediaDuration = 0;
    int64_t editOffset = 0;     // media time where presentation starts
    bool isVideo = false, isAudio = false;
    TrackInfo info;
    std::vector<Sample> samples;
    size_t next = 0;
    // fragment defaults (trex)
    uint32_t defDescIdx = 1, defDuration = 0, defSize = 0, defFlags = 0;
    int64_t fragDts = 0;        // running decode time across fragments
};

struct Box {
    std::string type;
    size_t start;   // of payload
    size_t end;
};

class Mp4Demuxer : public Demuxer {
public:
    explicit Mp4Demuxer(Bytes d, bool segment = false) : bytes_(std::move(d)), segment_(segment) {}
    Container container() const override { return Container::MP4; }

    bool open() override {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        bool haveMoov = false;
        forEachBox(0, n, [&](const Box& b) {
            if (b.type == "moov") { parseMoov(b); haveMoov = true; }
            else if (b.type == "moof") parseMoof(b);
        });
        (void)d;
        if (!haveMoov) { error_ = "no moov box (not a complete MP4 file)"; return false; }
        for (auto& t : tracks) {
            if ((!t.isVideo && !t.isAudio) || t.info.codec == Codec::Unknown || (t.samples.empty() && !segment_)) continue;
            if (t.timescale == 0) continue;
            // duration from the samples (covers fragmented files) or mdhd
            const Sample last = t.samples.empty() ? Sample{} : t.samples.back();
            int64_t lastDur = t.samples.size() > 1 ? last.dts - t.samples[t.samples.size() - 2].dts : 0;
            double fromSamples = double(last.dts + lastDur - t.editOffset) / t.timescale;
            double fromHeader = double(int64_t(t.mediaDuration) - t.editOffset) / t.timescale;
            t.info.duration = std::max(fromSamples, fromHeader > 0 ? fromHeader : 0.0);
            if (t.isVideo && t.samples.size() > 1) {
                int64_t span = 0;
                for (const auto& s : t.samples) span = std::max(span, s.dts - t.samples.front().dts);
                if (span > 0)
                    t.info.frameRate = std::round(double(t.samples.size() - 1) * t.timescale / span * 1000) / 1000;
            }
            t.info.id = int(tracks_.size());
            tracks_.push_back(t.info);
            used_.push_back(&t);
        }
        if (tracks_.empty()) {
            error_ = sawUnsupported_.empty() ? "no playable tracks" : "unsupported codec: " + sawUnsupported_;
            return false;
        }
        return true;
    }

    bool readPacket(Packet& out) override {
        // track whose next sample has the earliest decode time
        int best = -1;
        double bestT = 0;
        for (size_t i = 0; i < used_.size(); ++i) {
            Track* t = used_[i];
            if (t->next >= t->samples.size()) continue;
            double tt = double(t->samples[t->next].dts) / t->timescale;
            if (best < 0 || tt < bestT) { best = int(i); bestT = tt; }
        }
        if (best < 0) return false;
        Track* t = used_[best];
        const Sample& s = t->samples[t->next];
        if (s.offset + s.size > bytes_->size()) { t->next = t->samples.size(); return readPacket(out); }
        out.track = best;
        out.dts = double(s.dts - t->editOffset) / t->timescale;
        out.pts = double(s.dts + s.ctsOffset - t->editOffset) / t->timescale;
        int64_t dur = t->next + 1 < t->samples.size() ? t->samples[t->next + 1].dts - s.dts : s.duration;
        out.duration = double(dur) / t->timescale;
        out.keyframe = s.key;
        out.data.assign(bytes_->data() + s.offset, bytes_->data() + s.offset + s.size);
        ++t->next;
        return true;
    }

    bool seek(double seconds) override {
        double target = std::max(0.0, seconds);
        // Video decides: start at its keyframe at or before the target, and
        // start the other tracks at that keyframe's time.
        for (Track* t : used_) {
            if (!t->isVideo) continue;
            int64_t want = int64_t(target * t->timescale) + t->editOffset;
            size_t k = 0;
            for (size_t i = 0; i < t->samples.size(); ++i) {
                if (t->samples[i].dts + t->samples[i].ctsOffset > want) break;
                if (t->samples[i].key) k = i;
            }
            target = std::min(target, double(t->samples.empty() ? 0 : t->samples[k].dts - t->editOffset) / t->timescale);
            break;
        }
        for (Track* t : used_) {
            int64_t want = int64_t(std::floor(target * t->timescale)) + t->editOffset;
            size_t k = 0;
            for (size_t i = 0; i < t->samples.size(); ++i) {
                if (t->samples[i].dts > want) break;
                if (t->samples[i].key) k = i;
            }
            // one packet of pre-roll for audio (AAC/MP3 overlap)
            if (t->isAudio && k > 0) --k;
            t->next = k;
        }
        return true;
    }

private:
    template <typename F>
    void forEachBox(size_t start, size_t end, F&& fn) {
        const uint8_t* d = bytes_->data();
        size_t p = start;
        while (p + 8 <= end) {
            uint64_t size = rd32be(d + p);
            std::string type(reinterpret_cast<const char*>(d + p + 4), 4);
            size_t hdr = 8;
            if (size == 1) {
                if (p + 16 > end) break;
                size = rd64be(d + p + 8);
                hdr = 16;
            } else if (size == 0) {
                size = end - p;
            }
            if (size < hdr || p + size > end) {
                // truncated box: use what's there (common for an mdat at the end)
                size = end - p;
                if (size < hdr) break;
            }
            fn(Box{type, p + hdr, size_t(p + size)});
            p += size_t(size);
        }
    }

    Track* trackById(uint32_t id) {
        for (auto& t : tracks) if (t.trackId == id) return &t;
        return nullptr;
    }

    void parseMoov(const Box& moov) {
        forEachBox(moov.start, moov.end, [&](const Box& b) {
            if (b.type == "trak") {
                tracks.emplace_back();
                parseTrak(b, tracks.back());
            } else if (b.type == "mvex") {
                forEachBox(b.start, b.end, [&](const Box& x) {
                    if (x.type != "trex" || x.end - x.start < 24) return;
                    ByteReader r(bytes_->data() + x.start, x.end - x.start);
                    r.skip(4);
                    Track* t = trackById(r.u32());
                    if (!t) return;
                    t->defDescIdx = r.u32();
                    t->defDuration = r.u32();
                    t->defSize = r.u32();
                    t->defFlags = r.u32();
                });
            }
        });
    }

    void parseTrak(const Box& trak, Track& t) {
        const uint8_t* d = bytes_->data();
        forEachBox(trak.start, trak.end, [&](const Box& b) {
            if (b.type == "tkhd") {
                ByteReader r(d + b.start, b.end - b.start);
                uint8_t ver = r.u8();
                r.skip(3);
                r.skip(ver == 1 ? 16 : 8);
                t.trackId = r.u32();
            } else if (b.type == "edts") {
                forEachBox(b.start, b.end, [&](const Box& e) {
                    if (e.type != "elst") return;
                    ByteReader r(d + e.start, e.end - e.start);
                    uint8_t ver = r.u8();
                    r.skip(3);
                    uint32_t count = r.u32();
                    // Skip a leading empty edit (media_time -1); take the
                    // first real edit's media time as the start offset.
                    for (uint32_t i = 0; i < count && !r.overrun; ++i) {
                        if (ver == 1) { r.u64(); int64_t mt = int64_t(r.u64()); r.skip(4); if (mt >= 0) { pendingEdit_ = mt; break; } }
                        else { r.u32(); int32_t mt = int32_t(r.u32()); r.skip(4); if (mt >= 0) { pendingEdit_ = mt; break; } }
                    }
                });
            } else if (b.type == "mdia") {
                parseMdia(b, t);
            }
        });
        t.editOffset = pendingEdit_;
        pendingEdit_ = 0;
    }

    void parseMdia(const Box& mdia, Track& t) {
        const uint8_t* d = bytes_->data();
        forEachBox(mdia.start, mdia.end, [&](const Box& b) {
            if (b.type == "mdhd") {
                ByteReader r(d + b.start, b.end - b.start);
                uint8_t ver = r.u8();
                r.skip(3);
                if (ver == 1) { r.skip(16); t.timescale = r.u32(); t.mediaDuration = r.u64(); }
                else { r.skip(8); t.timescale = r.u32(); t.mediaDuration = r.u32(); }
            } else if (b.type == "hdlr") {
                ByteReader r(d + b.start, b.end - b.start);
                r.skip(8);
                std::string h = r.fourcc();
                t.isVideo = h == "vide";
                t.isAudio = h == "soun";
            } else if (b.type == "minf") {
                forEachBox(b.start, b.end, [&](const Box& m) {
                    if (m.type == "stbl") parseStbl(m, t);
                });
            }
        });
    }

    void parseStbl(const Box& stbl, Track& t) {
        const uint8_t* d = bytes_->data();
        std::vector<std::pair<uint32_t, uint32_t>> stts;           // count, delta
        std::vector<std::pair<uint32_t, int32_t>> ctts;            // count, offset
        std::vector<std::array<uint32_t, 3>> stsc;                 // firstChunk, samplesPerChunk, descIdx
        std::vector<uint32_t> sizes;
        uint32_t constSize = 0, sampleCount = 0;
        std::vector<uint64_t> chunks;
        std::vector<uint32_t> sync;
        bool haveSync = false;
        forEachBox(stbl.start, stbl.end, [&](const Box& b) {
            ByteReader r(d + b.start, b.end - b.start);
            if (b.type == "stsd") {
                r.skip(4);
                uint32_t count = r.u32();
                if (count > 0) parseSampleEntry(b.start + 8, b.end, t);
            } else if (b.type == "stts") {
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(8); ++i) { uint32_t c = r.u32(); stts.push_back({c, r.u32()}); }
            } else if (b.type == "ctts") {
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(8); ++i) { uint32_t c = r.u32(); ctts.push_back({c, int32_t(r.u32())}); }
            } else if (b.type == "stsc") {
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(12); ++i) {
                    uint32_t a = r.u32(), s = r.u32(), c = r.u32();
                    stsc.push_back({a, s, c});
                }
            } else if (b.type == "stsz") {
                r.skip(4);
                constSize = r.u32();
                sampleCount = r.u32();
                if (constSize == 0)
                    for (uint32_t i = 0; i < sampleCount && r.has(4); ++i) sizes.push_back(r.u32());
            } else if (b.type == "stz2") {
                r.skip(7);
                uint8_t field = r.u8();
                sampleCount = r.u32();
                for (uint32_t i = 0; i < sampleCount; ++i) {
                    if (field == 16) sizes.push_back(r.u16());
                    else if (field == 8) sizes.push_back(r.u8());
                    else { uint8_t v = r.u8(); sizes.push_back(v >> 4); if (++i < sampleCount) sizes.push_back(v & 15); }
                    if (r.overrun) break;
                }
            } else if (b.type == "stco") {
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(4); ++i) chunks.push_back(r.u32());
            } else if (b.type == "co64") {
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(8); ++i) chunks.push_back(r.u64());
            } else if (b.type == "stss") {
                haveSync = true;
                r.skip(4);
                uint32_t n = r.u32();
                for (uint32_t i = 0; i < n && r.has(4); ++i) sync.push_back(r.u32());
            }
        });
        if (constSize) sizes.assign(sampleCount, constSize);
        size_t total = sizes.size();
        if (total == 0 || chunks.empty() || stsc.empty()) return;   // fragmented: samples come from moof
        t.samples.reserve(total);
        // offsets from chunks + stsc
        size_t si = 0;
        for (size_t c = 0; c < chunks.size() && si < total; ++c) {
            uint32_t chunkNo = uint32_t(c + 1);
            uint32_t per = 0;
            for (auto& e : stsc) { if (e[0] <= chunkNo) per = e[1]; else break; }
            uint64_t off = chunks[c];
            for (uint32_t k = 0; k < per && si < total; ++k, ++si) {
                t.samples.push_back({off, sizes[si], 0, 0, !haveSync});
                off += sizes[si];
            }
        }
        // decode times
        int64_t dts = 0;
        size_t idx = 0;
        for (auto& [count, delta] : stts)
            for (uint32_t k = 0; k < count && idx < t.samples.size(); ++k) { t.samples[idx++].dts = dts; dts += delta; }
        for (; idx < t.samples.size(); ++idx) t.samples[idx].dts = dts;
        idx = 0;
        for (auto& [count, off] : ctts)
            for (uint32_t k = 0; k < count && idx < t.samples.size(); ++k) t.samples[idx++].ctsOffset = off;
        for (uint32_t s : sync) if (s >= 1 && s <= t.samples.size()) t.samples[s - 1].key = true;
        t.fragDts = dts;
    }

    // Size of an MPEG-4 descriptor length (1-4 bytes of 7 bits).
    static uint32_t descLen(ByteReader& r) {
        uint32_t len = 0;
        for (int i = 0; i < 4; ++i) {
            uint8_t b = r.u8();
            len = (len << 7) | (b & 0x7F);
            if (!(b & 0x80)) break;
        }
        return len;
    }

    void parseEsds(ByteReader r, Track& t) {
        r.skip(4);   // version/flags
        if (r.u8() != 3) return;
        descLen(r);
        r.skip(2);
        uint8_t flags = r.u8();
        if (flags & 0x80) r.skip(2);
        if (flags & 0x40) r.skip(r.u8());
        if (flags & 0x20) r.skip(2);
        if (r.u8() != 4) return;
        descLen(r);
        uint8_t oti = r.u8();
        r.skip(12);
        if (oti == 0x69 || oti == 0x6B) { t.info.codec = Codec::MP3; t.info.codecString = "mp4a.6B"; return; }
        if (oti != 0x40 && oti != 0x66 && oti != 0x67 && oti != 0x68) {
            char buf[16];
            snprintf(buf, sizeof buf, "mp4a.%02X", oti);
            sawUnsupported_ = buf;
            return;
        }
        t.info.codec = Codec::AAC;
        if (r.u8() == 5) {
            uint32_t len = descLen(r);
            if (r.has(len)) {
                t.info.extradata.assign(r.cur(), r.cur() + len);
                int aot = len ? (r.cur()[0] >> 3) : 2;
                if (aot == 31 && len >= 2) aot = 32 + (((r.cur()[0] & 7) << 3) | (r.cur()[1] >> 5));
                t.info.codecString = "mp4a.40." + std::to_string(aot);
            }
        }
        if (t.info.codecString.empty()) t.info.codecString = "mp4a.40.2";
    }

    void parseSampleEntry(size_t start, size_t end, Track& t) {
        const uint8_t* d = bytes_->data();
        if (start + 8 > end) return;
        uint32_t size = rd32be(d + start);
        std::string fmt(reinterpret_cast<const char*>(d + start + 4), 4);
        size_t eEnd = std::min(end, start + size);
        size_t body = start + 8;
        if (t.isVideo) {
            if (body + 78 > eEnd) return;
            t.info.type = TrackType::Video;
            t.info.width = rd16be(d + body + 24);
            t.info.height = rd16be(d + body + 26);
            if (fmt == "avc1" || fmt == "avc3") t.info.codec = Codec::H264;
            else if (fmt == "hvc1" || fmt == "hev1") t.info.codec = Codec::H265;
            else if (fmt == "vp08") t.info.codec = Codec::VP8;
            else if (fmt == "vp09") t.info.codec = Codec::VP9;
            else if (fmt == "av01") t.info.codec = Codec::AV1;
            else { sawUnsupported_ = fmt; return; }
            forEachBox(body + 78, eEnd, [&](const Box& c) {
                if (c.type == "avcC" || c.type == "hvcC" || c.type == "av1C" || c.type == "vpcC")
                    t.info.extradata.assign(d + c.start, d + c.end);
            });
            char buf[32];
            const auto& x = t.info.extradata;
            if (t.info.codec == Codec::H264 && x.size() >= 4) {
                snprintf(buf, sizeof buf, "%s.%02x%02x%02x", fmt.c_str(), x[1], x[2], x[3]);
                t.info.codecString = buf;
            } else if (t.info.codec == Codec::VP9 && x.size() >= 7) {
                snprintf(buf, sizeof buf, "vp09.%02d.%02d.%02d", x[4], x[5], x[6] >> 4);
                t.info.codecString = buf;
                t.info.extradata.clear();   // libavcodec's VP9 decoder takes no extradata
            } else {
                t.info.codecString = fmt;
            }
        } else if (t.isAudio) {
            if (body + 28 > eEnd) return;
            t.info.type = TrackType::Audio;
            uint16_t ver = rd16be(d + body + 8);
            t.info.channels = rd16be(d + body + 16);
            t.info.bitsPerSample = rd16be(d + body + 18);
            t.info.sampleRate = rd32be(d + body + 24) >> 16;
            size_t kids = body + 28 + (ver == 1 ? 16 : ver == 2 ? 36 : 0);
            if (ver == 2 && body + 64 <= eEnd) {
                uint64_t bits = rd64be(d + body + 32);
                double rate;
                memcpy(&rate, &bits, 8);
                t.info.sampleRate = uint32_t(rate);
                t.info.channels = uint16_t(rd32be(d + body + 40));
            }
            if (t.info.sampleRate == 0) t.info.sampleRate = t.timescale;
            if (fmt == "mp4a") {
                forEachBox(kids, eEnd, [&](const Box& c) {
                    if (c.type == "esds") parseEsds(ByteReader(d + c.start, c.end - c.start), t);
                    else if (c.type == "wave")   // QuickTime wraps esds in 'wave'
                        forEachBox(c.start, c.end, [&](const Box& w) {
                            if (w.type == "esds") parseEsds(ByteReader(d + w.start, w.end - w.start), t);
                        });
                });
            } else if (fmt == ".mp3") {
                t.info.codec = Codec::MP3;
                t.info.codecString = "mp3";
            } else if (fmt == "Opus") {
                t.info.codec = Codec::Opus;
                t.info.codecString = "opus";
                forEachBox(kids, eEnd, [&](const Box& c) {
                    if (c.type != "dOps" || c.end - c.start < 11) return;
                    const uint8_t* o = d + c.start;
                    // dOps (big-endian) -> OpusHead (little-endian)
                    std::vector<uint8_t> h = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, o[1]};
                    uint16_t pre = rd16be(o + 2);
                    uint32_t rate = rd32be(o + 4);
                    uint16_t gain = rd16be(o + 8);
                    h.insert(h.end(), {uint8_t(pre), uint8_t(pre >> 8), uint8_t(rate), uint8_t(rate >> 8),
                                       uint8_t(rate >> 16), uint8_t(rate >> 24), uint8_t(gain), uint8_t(gain >> 8), o[10]});
                    if (o[10] != 0) h.insert(h.end(), o + 11, d + c.end);
                    t.info.extradata = h;
                    t.info.codecDelay = pre;
                    t.info.channels = o[1];
                    t.info.sampleRate = 48000;
                });
            } else if (fmt == "fLaC") {
                t.info.codec = Codec::FLAC;
                t.info.codecString = "flac";
                forEachBox(kids, eEnd, [&](const Box& c) {
                    if (c.type == "dfLa" && c.end - c.start >= 4 + 4 + 34)
                        t.info.extradata.assign(d + c.start + 8, d + c.start + 8 + 34);
                });
            } else if (fmt == "ipcm" || fmt == "sowt" || fmt == "twos" || fmt == "lpcm") {
                sawUnsupported_ = fmt;
            } else {
                sawUnsupported_ = fmt;
            }
        }
    }

    void parseMoof(const Box& moof) {
        const uint8_t* d = bytes_->data();
        forEachBox(moof.start, moof.end, [&](const Box& traf) {
            if (traf.type != "traf") return;
            Track* t = nullptr;
            uint64_t base = moof.start - 8;   // default-base-is-moof
            uint32_t dur = 0, size = 0, flags = 0;
            bool haveTfdt = false;
            int64_t tfdt = 0;
            forEachBox(traf.start, traf.end, [&](const Box& b) {
                ByteReader r(d + b.start, b.end - b.start);
                if (b.type == "tfhd") {
                    uint32_t vf = r.u32();
                    t = trackById(r.u32());
                    if (!t) return;
                    dur = t->defDuration; size = t->defSize; flags = t->defFlags;
                    if (vf & 0x01) {
                        uint64_t inFile = r.u64();
                        if (!segment_) base = inFile;   // a segment only knows its own moof
                    }
                    if (vf & 0x02) r.u32();
                    if (vf & 0x08) dur = r.u32();
                    if (vf & 0x10) size = r.u32();
                    if (vf & 0x20) flags = r.u32();
                } else if (b.type == "tfdt" && t) {
                    uint8_t ver = r.u8();
                    r.skip(3);
                    tfdt = ver == 1 ? int64_t(r.u64()) : int64_t(r.u32());
                    haveTfdt = true;
                } else if (b.type == "trun" && t) {
                    if (haveTfdt) { t->fragDts = tfdt; haveTfdt = false; }
                    uint32_t vf = r.u32();
                    uint8_t ver = uint8_t(vf >> 24);
                    uint32_t count = r.u32();
                    uint64_t off = base;
                    if (vf & 0x01) off = base + int64_t(int32_t(r.u32()));
                    uint32_t firstFlags = flags;
                    if (vf & 0x04) firstFlags = r.u32();
                    for (uint32_t i = 0; i < count && !r.overrun; ++i) {
                        uint32_t sd = (vf & 0x100) ? r.u32() : dur;
                        uint32_t ss = (vf & 0x200) ? r.u32() : size;
                        uint32_t sf = (vf & 0x400) ? r.u32() : (i == 0 ? firstFlags : flags);
                        int32_t co = 0;
                        if (vf & 0x800) co = ver ? int32_t(r.u32()) : int32_t(r.u32());
                        bool key = !(sf & 0x00010000);   // sample_is_non_sync_sample
                        t->samples.push_back({off, ss, t->fragDts, co, key, sd});
                        t->fragDts += sd;
                        off += ss;
                    }
                }
            });
        });
    }

    Bytes bytes_;
    bool segment_ = false;         // an MSE segment: tracks count without samples
    std::vector<Track> tracks;     // all traks, in file order
    std::vector<Track*> used_;     // tracks_ index -> Track
    int64_t pendingEdit_ = 0;
    std::string sawUnsupported_;
};

} // namespace

std::unique_ptr<Demuxer> createMp4Demuxer(Bytes data) { return std::make_unique<Mp4Demuxer>(std::move(data)); }

std::unique_ptr<Demuxer> createMp4SegmentDemuxer(Bytes data) { return std::make_unique<Mp4Demuxer>(std::move(data), true); }

} // namespace nxmedia
