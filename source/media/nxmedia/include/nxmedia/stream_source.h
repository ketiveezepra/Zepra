// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
//
// StreamSource: media a page appends piece by piece (Media Source
// Extensions). Each source buffer splits its bytes into initialization and
// media segments (fragmented MP4 or WebM), and keeps the coded frames by
// time; the player reads them through demuxer() as it reads a file, and
// waits where nothing has been appended yet.
#pragma once

#include "nxmedia/demuxer.h"
#include "nxmedia/types.h"

#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace nxmedia {

using TimeRangeList = std::vector<std::pair<double, double>>;

/// Whether a source buffer takes this type: "video/mp4; codecs=\"avc1...\"".
/// Parameters that ask for more than Zepra shows (HDR, huge sizes) are refused.
bool streamTypeSupported(const std::string& type);

class StreamSource : public std::enable_shared_from_this<StreamSource> {
public:
    enum class State { Closed, Open, Ended };
    enum class Append { Ok, Quota, BadData };

    // ---- the page's side (main thread)
    State state() const;
    void open();                      // attached to an element
    void close();                     // detached: drops all data
    void end();                       // no more data: the duration becomes what is buffered
    void reopen();                    // data after the end

    int addBuffer(bool webm);
    void removeBuffer(int id);
    /// Coded frames of `data` replace what they overlap
    Append append(int id, const uint8_t* data, size_t size);
    void remove(int id, double start, double end);
    void resetParser(int id);         // abort(): an unfinished segment is dropped

    struct Settings {
        double timestampOffset = 0;
        double windowStart = 0, windowEnd = std::numeric_limits<double>::infinity();
        bool sequence = false;        // segments follow each other whatever their timestamps
    };
    Settings settings(int id) const;
    void setSettings(int id, const Settings& s);

    double duration() const;          // NaN until known, may be infinite
    void setDuration(double d);
    TimeRangeList buffered(int id) const;
    TimeRangeList buffered() const;   // what every buffer has

    // ---- the element's side
    /// Every buffer has had an initialization segment
    bool ready() const;
    std::unique_ptr<Demuxer> demuxer();
    /// Where playback is: what lies well before may be dropped for room
    void setPlayhead(double t);
    uint64_t appends() const;         // counts, for 'progress'

    /// "sourceopen", "sourceended", "sourceclose" since the last call
    std::vector<std::string> takeEvents();

    static constexpr size_t kMaxBytes = 160u << 20;   // of one buffer

private:
    friend class StreamDemuxer;
    using Frame = std::shared_ptr<const Packet>;
    struct Track {
        std::shared_ptr<const TrackInfo> config;
        std::vector<Frame> frames;    // by decode time
        double lastDts = 0;           // of the last frame appended
        bool needKey = true;          // drop frames until one stands alone
        mutable TimeRangeList ranges; // of the frames, unless they changed since
        mutable bool rangesStale = false;
    };
    struct Buffer {
        bool webm = false;
        Settings settings;
        std::vector<uint8_t> pending; // not yet a whole box or element
        std::vector<uint8_t> init;    // the initialization segment
        std::vector<uint8_t> segment; // MP4: the moof waiting for its mdat
        std::vector<uint8_t> clusterTime, blocks;   // WebM: of the open cluster
        bool inCluster = false;
        bool groupStart = true;       // sequence mode: the next frame starts at groupEnd
        double groupEnd = 0;
        std::map<TrackType, Track> tracks;
        size_t bytes = 0;
    };

    bool parseMp4(Buffer& b);
    bool parseWebm(Buffer& b);
    bool takeInit(Buffer& b);
    bool takeMedia(Buffer& b, const std::vector<uint8_t>& media);
    static void insert(Buffer& b, Track& t, std::vector<Packet>& frames);
    static void removeFrames(Buffer& b, Track& t, double start, double end);
    static const TimeRangeList& rangesOf(const Track& t);
    TimeRangeList bufferedLocked(const Buffer& b) const;
    double bufferedEndLocked() const;

    mutable std::mutex m_;
    State state_ = State::Closed;
    std::map<int, Buffer> buffers_;
    int nextId_ = 1;
    double duration_ = std::numeric_limits<double>::quiet_NaN();
    double playhead_ = 0;
    uint64_t appends_ = 0;
    std::vector<std::string> events_;
};

} // namespace nxmedia
