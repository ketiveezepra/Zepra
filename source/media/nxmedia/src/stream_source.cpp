// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "nxmedia/stream_source.h"

#include "demux/byte_reader.h"
#include "nxmedia/decoder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>

namespace nxmedia {

namespace {

// Two frames further apart than this are not one range; appended segments
// rarely meet exactly
constexpr double kGap = 0.12;
// Playback may start this much before the first frame: audio and video of
// one segment do not begin at the same instant
constexpr double kStartSlack = 0.3;

enum : uint32_t {
    kEBML = 0x1A45DFA3, kSegment = 0x18538067, kInfo = 0x1549A966, kTracks = 0x1654AE6B, kCluster = 0x1F43B675,
    kTimecode = 0xE7, kSimpleBlock = 0xA3, kBlockGroup = 0xA0,
};

bool sameConfig(const TrackInfo& a, const TrackInfo& b) {
    return a.codec == b.codec && a.extradata == b.extradata && a.width == b.width && a.height == b.height &&
           a.sampleRate == b.sampleRate && a.channels == b.channels;
}

/// An EBML element's header at p: false when it is not all there
bool elementHeader(const uint8_t* p, size_t n, uint32_t& id, uint64_t& size, size_t& header, bool& unknownSize, bool& bad) {
    if (n < 2) return false;
    int idLen = p[0] & 0x80 ? 1 : p[0] & 0x40 ? 2 : p[0] & 0x20 ? 3 : p[0] & 0x10 ? 4 : 0;
    if (!idLen) { bad = true; return false; }
    if (n < size_t(idLen) + 1) return false;
    id = 0;
    for (int i = 0; i < idLen; ++i) id = (id << 8) | p[i];
    uint8_t first = p[idLen];
    int len = 1;
    while (len <= 8 && !(first & (0x80 >> (len - 1)))) ++len;
    if (len > 8) { bad = true; return false; }
    if (n < size_t(idLen + len)) return false;
    size = first & (0xFF >> len);
    unknownSize = size == uint64_t(0xFF >> len);
    for (int i = 1; i < len; ++i) {
        unknownSize = unknownSize && p[idLen + i] == 0xFF;
        size = (size << 8) | p[idLen + i];
    }
    header = size_t(idLen + len);
    return true;
}

void append(std::vector<uint8_t>& to, const uint8_t* p, size_t n) { to.insert(to.end(), p, p + n); }

} // namespace

bool streamTypeSupported(const std::string& type) {
    std::string lower;
    for (char c : type) lower += char(std::tolower(static_cast<unsigned char>(c)));
    std::string container = lower.substr(0, lower.find(';'));
    while (!container.empty() && container.back() == ' ') container.pop_back();
    if (container != "video/mp4" && container != "audio/mp4" && container != "video/webm" && container != "audio/webm") return false;
    std::stringstream params(lower);
    std::string item;
    std::getline(params, item, ';');
    while (std::getline(params, item, ';')) {
        auto eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string name = item.substr(0, eq), value = item.substr(eq + 1);
        name.erase(std::remove(name.begin(), name.end(), ' '), name.end());
        value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '"' || c == '\'' || c == ' '; }), value.end());
        const double number = std::atof(value.c_str());
        if (name == "width" && !(number > 0 && number <= 4096)) return false;
        if (name == "height" && !(number > 0 && number <= 2304)) return false;
        if (name == "framerate" && !(number > 0 && number <= 120)) return false;
        if (name == "bitrate" && !(number > 0 && number <= 2e8)) return false;
        if (name == "channels" && !(number > 0 && number <= 8)) return false;
        if (name == "eotf" && value != "bt709") return false;   // no HDR output
        if (name == "cryptoblockformat") return false;          // no encrypted media
    }
    return !canPlayType(type).empty();
}

// ------------------------------------------------------------------ state

StreamSource::State StreamSource::state() const { std::lock_guard<std::mutex> g(m_); return state_; }
double StreamSource::duration() const { std::lock_guard<std::mutex> g(m_); return duration_; }
void StreamSource::setDuration(double d) { std::lock_guard<std::mutex> g(m_); duration_ = d; }
void StreamSource::setPlayhead(double t) { std::lock_guard<std::mutex> g(m_); playhead_ = t; }
uint64_t StreamSource::appends() const { std::lock_guard<std::mutex> g(m_); return appends_; }

void StreamSource::open() {
    std::lock_guard<std::mutex> g(m_);
    if (state_ != State::Closed) return;
    state_ = State::Open;
    events_.push_back("sourceopen");
}

void StreamSource::close() {
    std::lock_guard<std::mutex> g(m_);
    if (state_ == State::Closed) return;
    state_ = State::Closed;
    buffers_.clear();
    duration_ = std::numeric_limits<double>::quiet_NaN();
    events_.push_back("sourceclose");
}

double StreamSource::bufferedEndLocked() const {
    double end = 0;
    for (const auto& [id, b] : buffers_) {
        for (const auto& [type, t] : b.tracks) {
            const TimeRangeList& r = rangesOf(t);
            if (!r.empty()) end = std::max(end, r.back().second);
        }
    }
    return end;
}

void StreamSource::end() {
    std::lock_guard<std::mutex> g(m_);
    if (state_ != State::Open) return;
    state_ = State::Ended;
    double buffered = bufferedEndLocked();
    if (buffered > 0) duration_ = buffered;
    events_.push_back("sourceended");
}

void StreamSource::reopen() {
    std::lock_guard<std::mutex> g(m_);
    if (state_ != State::Ended) return;
    state_ = State::Open;
    events_.push_back("sourceopen");
}

std::vector<std::string> StreamSource::takeEvents() {
    std::lock_guard<std::mutex> g(m_);
    return std::exchange(events_, {});
}

int StreamSource::addBuffer(bool webm) {
    std::lock_guard<std::mutex> g(m_);
    int id = nextId_++;
    buffers_[id].webm = webm;
    return id;
}

void StreamSource::removeBuffer(int id) { std::lock_guard<std::mutex> g(m_); buffers_.erase(id); }

StreamSource::Settings StreamSource::settings(int id) const {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    return it == buffers_.end() ? Settings() : it->second.settings;
}

void StreamSource::setSettings(int id, const Settings& s) {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    if (it == buffers_.end()) return;
    Buffer& b = it->second;
    if (s.timestampOffset != b.settings.timestampOffset) {
        for (auto& [type, t] : b.tracks) t.needKey = true;
        if (s.sequence) {   // the next segment starts at the offset
            b.groupEnd = s.timestampOffset;
            b.groupStart = true;
        }
    }
    if (s.sequence && !b.settings.sequence) b.groupStart = true;
    b.settings = s;
}

void StreamSource::resetParser(int id) {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    if (it == buffers_.end()) return;
    Buffer& b = it->second;
    b.pending.clear();
    b.segment.clear();
    b.blocks.clear();
    b.inCluster = false;
    b.groupStart = b.settings.sequence;
    for (auto& [type, t] : b.tracks) t.needKey = true;
}

bool StreamSource::ready() const {
    std::lock_guard<std::mutex> g(m_);
    if (buffers_.empty()) return false;
    return std::all_of(buffers_.begin(), buffers_.end(), [](const auto& b) { return !b.second.tracks.empty(); });
}

// ------------------------------------------------------------------ buffered

const TimeRangeList& StreamSource::rangesOf(const Track& t) {
    if (!t.rangesStale) return t.ranges;   // asked for every frame
    t.rangesStale = false;
    // Frames are in decode order; their times are not, where frames were reordered
    TimeRangeList spans;
    spans.reserve(t.frames.size());
    for (const Frame& f : t.frames) spans.push_back({f->pts, f->pts + f->duration});
    std::sort(spans.begin(), spans.end());
    TimeRangeList& out = t.ranges;
    out.clear();
    for (const auto& s : spans) {
        if (!out.empty() && s.first <= out.back().second + kGap) out.back().second = std::max(out.back().second, s.second);
        else out.push_back(s);
    }
    return out;
}

static TimeRangeList intersect(const TimeRangeList& a, const TimeRangeList& b) {
    TimeRangeList out;
    for (size_t i = 0, k = 0; i < a.size() && k < b.size();) {
        double from = std::max(a[i].first, b[k].first), to = std::min(a[i].second, b[k].second);
        if (from < to) out.push_back({from, to});
        if (a[i].second < b[k].second) ++i;
        else ++k;
    }
    return out;
}

TimeRangeList StreamSource::bufferedLocked(const Buffer& b) const {
    // At the end of the stream the shorter track counts as reaching the end
    double end = 0;
    if (state_ == State::Ended) end = bufferedEndLocked();
    TimeRangeList out;
    bool first = true;
    for (const auto& [type, t] : b.tracks) {
        TimeRangeList r = rangesOf(t);
        if (!r.empty() && state_ == State::Ended) r.back().second = std::max(r.back().second, end);
        out = first ? r : intersect(out, r);
        first = false;
    }
    return out;
}

TimeRangeList StreamSource::buffered(int id) const {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    return it == buffers_.end() ? TimeRangeList() : bufferedLocked(it->second);
}

TimeRangeList StreamSource::buffered() const {
    std::lock_guard<std::mutex> g(m_);
    TimeRangeList out;
    bool first = true;
    for (const auto& [id, b] : buffers_) {
        out = first ? bufferedLocked(b) : intersect(out, bufferedLocked(b));
        first = false;
    }
    return out;
}

// ------------------------------------------------------------------ frames

void StreamSource::removeFrames(Buffer& b, Track& t, double start, double end) {
    std::vector<Frame> kept;
    kept.reserve(t.frames.size());
    bool broken = false;   // the frames after a removed one need it, up to the next key frame
    for (Frame& f : t.frames) {
        const bool inside = f->pts >= start && f->pts < end;
        if (inside || (broken && !f->keyframe)) {
            b.bytes -= f->data.size();
            broken = true;
        } else {
            broken = false;
            kept.push_back(std::move(f));
        }
    }
    t.frames = std::move(kept);
    t.rangesStale = true;
}

void StreamSource::insert(Buffer& b, Track& t, std::vector<Packet>& frames) {
    if (frames.empty()) return;
    double from = frames.front().pts, to = from;
    for (const Packet& f : frames) {
        from = std::min(from, f.pts);
        to = std::max(to, f.pts + f.duration);
    }
    if (!t.frames.empty() && t.frames.back()->pts >= from - 0.5) removeFrames(b, t, from - 0.001, to - 0.001);
    std::vector<Frame> added;
    for (Packet& f : frames) {
        b.bytes += f.data.size();
        added.push_back(std::make_shared<const Packet>(std::move(f)));
    }
    auto earlier = [](const Frame& x, const Frame& y) { return x->dts < y->dts; };
    std::stable_sort(added.begin(), added.end(), earlier);
    t.rangesStale = true;
    const size_t middle = t.frames.size();
    t.frames.insert(t.frames.end(), added.begin(), added.end());
    std::inplace_merge(t.frames.begin(), t.frames.begin() + ptrdiff_t(middle), t.frames.end(), earlier);
}

void StreamSource::remove(int id, double start, double end) {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    if (it == buffers_.end()) return;
    for (auto& [type, t] : it->second.tracks) removeFrames(it->second, t, start, end);
}

StreamSource::Append StreamSource::append(int id, const uint8_t* data, size_t size) {
    std::lock_guard<std::mutex> g(m_);
    auto it = buffers_.find(id);
    if (it == buffers_.end()) return Append::BadData;
    Buffer& b = it->second;
    if (b.bytes + size > kMaxBytes) {
        for (auto& [type, t] : b.tracks) removeFrames(b, t, -1e9, playhead_ - 10);
        if (b.bytes + size > kMaxBytes) return Append::Quota;
    }
    nxmedia::append(b.pending, data, size);
    ++appends_;
    return (b.webm ? parseWebm(b) : parseMp4(b)) ? Append::Ok : Append::BadData;
}

// ------------------------------------------------------------------ segments

bool StreamSource::parseMp4(Buffer& b) {
    size_t at = 0;
    bool ok = true;
    while (ok && b.pending.size() - at >= 8) {
        const uint8_t* p = b.pending.data() + at;
        const size_t left = b.pending.size() - at;
        uint64_t size = rd32be(p);
        const std::string type(reinterpret_cast<const char*>(p + 4), 4);
        if (!std::all_of(type.begin(), type.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7F; })) { ok = false; break; }
        if (size == 1) {
            if (left < 16) break;
            size = rd64be(p + 8);
        }
        if (size < 8 || size > kMaxBytes) { ok = false; break; }
        if (left < size) break;
        if (type == "ftyp") {
            b.init.assign(p, p + size);
        } else if (type == "moov") {
            nxmedia::append(b.init, p, size_t(size));
            ok = takeInit(b);
        } else if (type == "moof") {
            b.segment.assign(p, p + size);
        } else if (type == "mdat" && !b.segment.empty()) {
            nxmedia::append(b.segment, p, size_t(size));
            ok = takeMedia(b, b.segment);
            b.segment.clear();
        }
        at += size_t(size);
    }
    b.pending.erase(b.pending.begin(), b.pending.begin() + ptrdiff_t(at));
    return ok;
}

bool StreamSource::parseWebm(Buffer& b) {
    size_t at = 0;
    bool ok = true, bad = false;
    // The blocks read so far, as a cluster of their own
    auto flush = [&] {
        if (b.blocks.empty()) return;
        std::vector<uint8_t> cluster = {0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        nxmedia::append(cluster, b.clusterTime.data(), b.clusterTime.size());
        nxmedia::append(cluster, b.blocks.data(), b.blocks.size());
        b.blocks.clear();
        ok = takeMedia(b, cluster) && ok;
    };
    while (ok) {
        const uint8_t* p = b.pending.data() + at;
        const size_t left = b.pending.size() - at;
        uint32_t id = 0;
        uint64_t size = 0;
        size_t header = 0;
        bool unknown = false;
        if (!elementHeader(p, left, id, size, header, unknown, bad)) break;
        if (id == kSegment) {
            // Its size is the whole file's: as an init segment it has none
            static const uint8_t open[] = {0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
            nxmedia::append(b.init, open, sizeof open);
            at += header;
            continue;
        }
        if (id == kCluster) {
            flush();
            b.inCluster = true;
            b.clusterTime.clear();
            at += header;
            continue;
        }
        if (unknown || size > kMaxBytes) { ok = false; break; }
        if (left < header + size) break;
        const size_t whole = header + size_t(size);
        if (id == kEBML) {
            flush();
            b.inCluster = false;
            b.init.assign(p, p + whole);
        } else if (id == kInfo || id == kTracks) {
            flush();
            b.inCluster = false;
            nxmedia::append(b.init, p, whole);
            if (id == kTracks) ok = takeInit(b);
        } else if (b.inCluster && id == kTimecode) {
            b.clusterTime.assign(p, p + whole);
        } else if (b.inCluster && (id == kSimpleBlock || id == kBlockGroup)) {
            nxmedia::append(b.blocks, p, whole);
        }
        at += whole;
    }
    if (ok) flush();
    b.pending.erase(b.pending.begin(), b.pending.begin() + ptrdiff_t(at));
    return ok && !bad;
}

bool StreamSource::takeInit(Buffer& b) {
    auto bytes = std::make_shared<const std::vector<uint8_t>>(b.init);
    auto demux = b.webm ? createMatroskaDemuxer(bytes) : createMp4SegmentDemuxer(bytes);
    if (!demux->open()) return false;
    std::map<TrackType, bool> seen;
    for (const TrackInfo& info : demux->tracks()) {
        if (seen[info.type]) continue;   // one track of each kind plays
        seen[info.type] = true;
        Track& t = b.tracks[info.type];
        if (!t.config || !sameConfig(*t.config, info)) t.config = std::make_shared<const TrackInfo>(info);
        t.needKey = true;
    }
    if (std::isnan(duration_)) {
        double d = demux->duration();
        duration_ = d > 0 ? d : std::numeric_limits<double>::infinity();
    }
    return !b.tracks.empty();
}

bool StreamSource::takeMedia(Buffer& b, const std::vector<uint8_t>& media) {
    if (b.tracks.empty()) return false;   // media before its initialization segment
    auto bytes = std::make_shared<std::vector<uint8_t>>(b.init);
    nxmedia::append(*bytes, media.data(), media.size());
    auto demux = b.webm ? createMatroskaDemuxer(bytes) : createMp4SegmentDemuxer(bytes);
    if (!demux->open()) return false;

    std::map<TrackType, int> chosen;
    for (const TrackInfo& info : demux->tracks()) chosen.emplace(info.type, info.id);
    std::map<TrackType, std::vector<Packet>> batches;
    Packet packet;
    while (demux->readPacket(packet)) {
        for (const auto& [type, track] : chosen) {
            if (packet.track == track && b.tracks.count(type)) batches[type].push_back(std::move(packet));
        }
        packet = Packet();
    }
    // WebM has no durations: a frame lasts until the next one
    for (auto& [type, frames] : batches) {
        const TrackInfo& info = *b.tracks[type].config;
        double usual = type == TrackType::Audio ? 0.02 : info.frameRate > 0 ? 1 / info.frameRate : 0.033;
        for (size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].duration > 0) { usual = frames[i].duration; continue; }
            if (i + 1 < frames.size() && frames[i + 1].dts > frames[i].dts) usual = std::min(frames[i + 1].dts - frames[i].dts, 1.0);
            frames[i].duration = usual;
        }
    }
    Settings& s = b.settings;
    if (s.sequence && b.groupStart && !batches.empty()) {
        double first = std::numeric_limits<double>::infinity();
        for (auto& [type, frames] : batches) for (const Packet& f : frames) first = std::min(first, f.pts);
        if (std::isfinite(first)) {
            s.timestampOffset = b.groupEnd - first;
            b.groupStart = false;
        }
    }
    for (auto& [type, frames] : batches) {
        Track& t = b.tracks[type];
        std::vector<Packet> accepted;
        for (Packet& f : frames) {
            f.pts += s.timestampOffset;
            f.dts += s.timestampOffset;
            if (f.pts < s.windowStart || f.pts + f.duration > s.windowEnd + 1e-3) { t.needKey = true; continue; }
            if (f.dts < t.lastDts - 1e-6 || f.dts > t.lastDts + 2) t.needKey = t.needKey || !f.keyframe;
            if (t.needKey && !f.keyframe) continue;
            t.needKey = false;
            t.lastDts = f.dts;
            f.config = t.config;
            b.groupEnd = std::max(b.groupEnd, f.pts + f.duration);
            accepted.push_back(std::move(f));
        }
        insert(b, t, accepted);
    }
    return true;
}

// ------------------------------------------------------------------ reading

/// The player's view: one audio and one video track over all buffers
class StreamDemuxer : public Demuxer {
public:
    explicit StreamDemuxer(std::shared_ptr<StreamSource> source) : source_(std::move(source)) {}
    Container container() const override { return webm_ ? Container::Matroska : Container::MP4; }

    bool open() override {
        std::lock_guard<std::mutex> g(source_->m_);
        for (const auto& [id, b] : source_->buffers_) {
            for (const auto& [type, t] : b.tracks) {
                if (std::any_of(tracks_.begin(), tracks_.end(), [&](const TrackInfo& x) { return x.type == type; })) continue;
                TrackInfo info = *t.config;
                info.id = int(tracks_.size());
                info.duration = std::isfinite(source_->duration_) ? source_->duration_ : 0;
                tracks_.push_back(info);
                cursors_.push_back(Cursor{id, type});
                webm_ = b.webm;
            }
        }
        if (tracks_.empty()) error_ = "nothing was appended";
        return !tracks_.empty();
    }

    bool readPacket(Packet& out) override {
        std::lock_guard<std::mutex> g(source_->m_);
        waiting_ = false;
        const bool ended = source_->state_ == StreamSource::State::Ended;
        int best = -1;
        double bestTime = 0;
        StreamSource::Frame bestFrame;
        for (size_t i = 0; i < cursors_.size(); ++i) {
            Cursor& c = cursors_[i];
            StreamSource::Frame f = next(c);
            if (!f && ended) continue;
            // Nothing there yet: this track is next once its data comes
            double time = f ? f->dts : c.end;
            if (best < 0 || time < bestTime || (time == bestTime && !f)) {
                best = int(i);
                bestTime = time;
                bestFrame = f;
            }
        }
        if (best < 0) return false;
        if (!bestFrame) {
            waiting_ = true;
            return false;
        }
        Cursor& c = cursors_[size_t(best)];
        c.dts = bestFrame->dts;
        c.end = std::max(c.end, bestFrame->dts + bestFrame->duration);
        c.seeking = c.fresh = false;
        out = *bestFrame;
        out.track = best;
        return true;
    }

    bool waiting() const override { return waiting_; }

    bool seek(double seconds) override {
        std::lock_guard<std::mutex> g(source_->m_);
        for (Cursor& c : cursors_) {
            c.seeking = true;
            c.end = std::max(0.0, seconds);
        }
        return true;
    }

private:
    struct Cursor {
        int buffer;
        TrackType type;
        double dts = -1e9;       // of the last frame read
        double end = 0;          // where that frame ended, or the seek target
        bool seeking = true;     // position at `end` first, once it has data
        bool fresh = true;       // nothing read since the seek
    };

    StreamSource::Frame next(Cursor& c) {
        auto b = source_->buffers_.find(c.buffer);
        if (b == source_->buffers_.end()) return nullptr;
        auto t = b->second.tracks.find(c.type);
        if (t == b->second.tracks.end()) return nullptr;
        const auto& frames = t->second.frames;
        if (c.seeking) {
            // The key frame at or before the target, when what follows it reaches the target
            const double target = c.end;
            int start = -1;
            for (size_t i = 0; i < frames.size(); ++i) {
                if (!frames[i]->keyframe) continue;
                if (frames[i]->pts > target + (start < 0 ? kStartSlack : 0.0)) break;
                start = int(i);
            }
            if (start < 0) return nullptr;
            double reach = frames[size_t(start)]->pts;
            for (size_t i = size_t(start); i < frames.size() && reach <= target; ++i) {
                if (frames[i]->pts > reach + kGap) break;
                reach = std::max(reach, frames[i]->pts + frames[i]->duration);
            }
            if (reach <= target && source_->state_ != StreamSource::State::Ended) return nullptr;
            // one more audio frame for the decoder's overlap
            if (c.type == TrackType::Audio && start > 0) --start;
            return frames[size_t(start)];
        }
        auto it = std::upper_bound(frames.begin(), frames.end(), c.dts,
                                   [](double d, const StreamSource::Frame& f) { return d < f->dts; });
        if (it == frames.end()) return nullptr;
        if ((*it)->dts > c.end + kGap + 0.1) return nullptr;   // a gap: wait for what belongs there
        return *it;
    }

    std::shared_ptr<StreamSource> source_;
    std::vector<Cursor> cursors_;
    bool waiting_ = false;
    bool webm_ = false;
};

std::unique_ptr<Demuxer> StreamSource::demuxer() { return std::make_unique<StreamDemuxer>(shared_from_this()); }

} // namespace nxmedia
