// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// Ogg (RFC 3533) with Vorbis, Opus or FLAC inside. Pages are indexed on
// open; packets are reassembled from lacing values. Codec headers become the
// track's extradata (Vorbis: the three headers in Xiph lacing; Opus:
// OpusHead; FLAC: STREAMINFO), so packets handed out are audio only.

#include "nxmedia/demuxer.h"
#include "byte_reader.h"

#include <algorithm>
#include <map>

namespace nxmedia {
namespace {

struct Page {
    size_t offset;
    size_t bodyOffset;
    size_t bodySize;
    uint8_t flags;
    int64_t granule;
    uint32_t serial;
    std::vector<uint8_t> lacing;
};

class OggDemuxer : public Demuxer {
public:
    explicit OggDemuxer(Bytes d) : bytes_(std::move(d)) {}
    Container container() const override { return Container::Ogg; }

    bool open() override {
        indexPages();
        if (pages_.empty()) { error_ = "no Ogg pages"; return false; }

        // Collect each stream's header packets from the first pages.
        std::map<uint32_t, Stream> streams;
        std::map<uint32_t, std::vector<uint8_t>> partial;
        for (size_t pi = 0; pi < pages_.size(); ++pi) {
            const Page& pg = pages_[pi];
            auto& s = streams[pg.serial];
            if (s.headersDone) continue;
            forEachPacket(pg, partial[pg.serial], [&](std::vector<uint8_t>&& pkt) {
                if (s.headersDone) return;
                s.headers.push_back(std::move(pkt));
                classify(s);
            });
            if (s.headersDone) s.firstAudioPage = pi + 1;
            bool allDone = std::all_of(streams.begin(), streams.end(), [](auto& kv) { return kv.second.headersDone; });
            if (allDone && pi > 4) break;
        }
        for (auto& [serial, s] : streams) {
            if (!s.headersDone || s.track.codec == Codec::Unknown) continue;
            s.track.id = int(tracks_.size());
            serialToTrack_[serial] = s.track.id;
            // duration from the last granule of this stream
            int64_t last = -1;
            for (auto it = pages_.rbegin(); it != pages_.rend(); ++it)
                if (it->serial == serial && it->granule >= 0) { last = it->granule; break; }
            if (last > 0 && s.track.sampleRate)
                s.track.duration = double(std::max<int64_t>(0, last - s.track.codecDelay)) / s.track.sampleRate;
            tracks_.push_back(s.track);
            firstAudioPage_ = std::max(firstAudioPage_, s.firstAudioPage);
        }
        if (tracks_.empty()) { error_ = "no supported stream (Vorbis, Opus or FLAC) in Ogg"; return false; }
        resetTo(firstAudioPage_, true);
        return true;
    }

    bool readPacket(Packet& out) override {
        while (true) {
            if (!queue_.empty()) {
                out = std::move(queue_.front());
                queue_.erase(queue_.begin());
                return true;
            }
            if (page_ >= pages_.size()) return false;
            const Page& pg = pages_[page_++];
            auto it = serialToTrack_.find(pg.serial);
            if (it == serialToTrack_.end()) continue;
            int track = it->second;
            const TrackInfo& t = tracks_[track];
            auto& part = partial_[pg.serial];
            // the first page after a seek may continue a packet we don't have
            bool drop = dropContinuation_ && (pg.flags & 1);
            dropContinuation_ = false;
            // Packets on a page start at the previous page's granule; the
            // decoder's sample count gives exact times after that.
            double start = startGranule_.count(pg.serial) ? double(startGranule_[pg.serial]) : 0;
            forEachPacket(pg, part, [&](std::vector<uint8_t>&& pkt) {
                Packet p;
                p.track = track;
                p.pts = p.dts = std::max(0.0, (start - double(t.codecDelay)) / t.sampleRate);
                p.keyframe = true;
                p.data = std::move(pkt);
                queue_.push_back(std::move(p));
            }, drop);
            if (pg.granule >= 0) startGranule_[pg.serial] = pg.granule;
        }
    }

    bool seek(double seconds) override {
        // last page of the first track that ends before the target
        int track = 0;
        uint32_t serial = 0;
        for (auto& [s, t] : serialToTrack_) if (t == track) serial = s;
        const TrackInfo& t = tracks_[track];
        int64_t target = int64_t(std::max(0.0, seconds) * t.sampleRate) + t.codecDelay;
        size_t best = firstAudioPage_;
        for (size_t i = firstAudioPage_; i < pages_.size(); ++i) {
            if (pages_[i].serial != serial || pages_[i].granule < 0) continue;
            if (pages_[i].granule < target) best = i + 1; else break;
        }
        // Back up one page: Vorbis needs the previous block for its overlap.
        if (best > firstAudioPage_) --best;
        resetTo(best, best == firstAudioPage_);
        return true;
    }

private:
    struct Stream {
        std::vector<std::vector<uint8_t>> headers;
        TrackInfo track;
        bool headersDone = false;
        size_t firstAudioPage = 0;
    };

    void indexPages() {
        const uint8_t* d = bytes_->data();
        size_t n = bytes_->size();
        size_t p = 0;
        while (p + 27 <= n) {
            if (memcmp(d + p, "OggS", 4) || d[p + 4] != 0) { ++p; continue; }
            uint8_t segs = d[p + 26];
            if (p + 27 + segs > n) break;
            size_t body = 0;
            for (int i = 0; i < segs; ++i) body += d[p + 27 + i];
            if (p + 27 + segs + body > n) break;
            Page pg;
            pg.offset = p;
            pg.flags = d[p + 5];
            pg.granule = int64_t(rd64le(d + p + 6));
            pg.serial = rd32le(d + p + 14);
            pg.lacing.assign(d + p + 27, d + p + 27 + segs);
            pg.bodyOffset = p + 27 + segs;
            pg.bodySize = body;
            pages_.push_back(std::move(pg));
            p += 27 + segs + body;
        }
    }

    // Calls fn for each packet completed on the page; `part` carries a packet
    // spanning pages. With dropFirstPartial, bytes continuing a packet from
    // an earlier page are discarded.
    template <typename F>
    void forEachPacket(const Page& pg, std::vector<uint8_t>& part, F&& fn, bool dropFirstPartial = false) {
        const uint8_t* body = bytes_->data() + pg.bodyOffset;
        size_t off = 0;
        bool dropping = dropFirstPartial && (pg.flags & 1);
        for (uint8_t lace : pg.lacing) {
            if (!dropping) part.insert(part.end(), body + off, body + off + lace);
            off += lace;
            if (lace < 255) {
                if (dropping) { dropping = false; part.clear(); continue; }
                fn(std::move(part));
                part.clear();
            }
        }
    }

    void classify(Stream& s) {
        const auto& h0 = s.headers[0];
        TrackInfo& t = s.track;
        t.type = TrackType::Audio;
        if (h0.size() >= 30 && h0[0] == 1 && !memcmp(h0.data() + 1, "vorbis", 6)) {
            t.codec = Codec::Vorbis;
            t.codecString = "vorbis";
            t.channels = h0[11];
            t.sampleRate = rd32le(h0.data() + 12);
            if (s.headers.size() == 3) {
                // Xiph lacing: count-1, then sizes of all but the last
                std::vector<uint8_t> x{2};
                for (int i = 0; i < 2; ++i) {
                    size_t len = s.headers[i].size();
                    while (len >= 255) { x.push_back(255); len -= 255; }
                    x.push_back(uint8_t(len));
                }
                for (auto& h : s.headers) x.insert(x.end(), h.begin(), h.end());
                t.extradata = std::move(x);
                s.headersDone = true;
            }
        } else if (h0.size() >= 19 && !memcmp(h0.data(), "OpusHead", 8)) {
            t.codec = Codec::Opus;
            t.codecString = "opus";
            t.channels = h0[9];
            t.codecDelay = rd16le(h0.data() + 10);
            t.sampleRate = 48000;   // Opus granules always count 48 kHz samples
            t.extradata = h0;
            if (s.headers.size() == 2) s.headersDone = true;   // OpusHead + OpusTags
        } else if (h0.size() >= 51 && h0[0] == 0x7F && !memcmp(h0.data() + 1, "FLAC", 4)) {
            t.codec = Codec::FLAC;
            t.codecString = "flac";
            const uint8_t* si = h0.data() + 13 + 4;   // after "fLaC" + block header
            t.sampleRate = (uint32_t(si[10]) << 12) | (uint32_t(si[11]) << 4) | (si[12] >> 4);
            t.channels = uint16_t(((si[12] >> 1) & 7) + 1);
            t.bitsPerSample = uint16_t((((si[12] & 1u) << 4) | (si[13] >> 4)) + 1);
            t.extradata.assign(si, si + 34);
            size_t numHeaders = rd16be(h0.data() + 7);   // header packets after this one
            if (s.headers.size() >= 1 + numHeaders) s.headersDone = true;
        } else {
            // Theora, Speex, skeleton...: not supported, skip the stream
            t.codec = Codec::Unknown;
            s.headersDone = true;
        }
    }

    void resetTo(size_t page, bool fromStart) {
        page_ = page;
        queue_.clear();
        partial_.clear();
        startGranule_.clear();
        dropContinuation_ = !fromStart;
        if (fromStart) {
            for (auto& [serial, track] : serialToTrack_) startGranule_[serial] = 0;
        } else {
            // start time of `page` is the granule of the stream's page before it
            for (size_t i = page; i-- > 0;) {
                if (startGranule_.count(pages_[i].serial) || pages_[i].granule < 0) continue;
                startGranule_[pages_[i].serial] = pages_[i].granule;
                if (startGranule_.size() >= serialToTrack_.size()) break;
            }
        }
    }

    Bytes bytes_;
    std::vector<Page> pages_;
    std::map<uint32_t, int> serialToTrack_;
    std::map<uint32_t, std::vector<uint8_t>> partial_;
    std::map<uint32_t, int64_t> startGranule_;
    std::vector<Packet> queue_;
    size_t page_ = 0;
    size_t firstAudioPage_ = 0;
    bool dropContinuation_ = false;
};

} // namespace

std::unique_ptr<Demuxer> createOggDemuxer(Bytes data) { return std::make_unique<OggDemuxer>(std::move(data)); }

} // namespace nxmedia
