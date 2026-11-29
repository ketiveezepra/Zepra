// Tests for the browser's own data: settings, search URLs, bookmarks,
// history and the download engine (with a fake network).
#include <gtest/gtest.h>

#include "downloads.hpp"
#include "updater.hpp"
#include "user_data.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <set>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace ZepraBrowser;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / ("zepra_ud_" + std::to_string(::getpid()) + "_" +
                                            std::to_string(counter()++));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    static std::atomic<int>& counter() {
        static std::atomic<int> c{0};
        return c;
    }
    std::string file(const std::string& name) const { return (path / name).string(); }
};

std::string readAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

}  // namespace

// ---------------------------------------------------------------------------
// Search engines
// ---------------------------------------------------------------------------

TEST(SearchEngines, BuildsEncodedQueryUrls) {
    const auto& google = UserData::searchEngineById("google");
    EXPECT_EQ(google.name, "Google");
    EXPECT_EQ(UserData::buildSearchUrl(google, "c++ & rust"),
              "https://www.google.com/search?q=c%2B%2B%20%26%20rust");
    EXPECT_EQ(UserData::buildSearchUrl(UserData::searchEngineById("yahoo"), "a"),
              "https://search.yahoo.com/search?p=a");
    EXPECT_EQ(UserData::buildSearchUrl(UserData::searchEngineById("bing"), "héllo"),
              "https://www.bing.com/search?q=h%C3%A9llo");
}

TEST(SearchEngines, UnknownIdFallsBackToDefault) {
    EXPECT_EQ(UserData::searchEngineById("nope").id, UserData::searchEngines().front().id);
    // Every engine has a {query} slot and a distinct id
    std::set<std::string> ids;
    for (const auto& e : UserData::searchEngines()) {
        EXPECT_NE(e.queryUrl.find("{query}"), std::string::npos) << e.id;
        EXPECT_TRUE(ids.insert(e.id).second) << e.id;
    }
    EXPECT_GE(UserData::searchEngines().size(), 5u);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

TEST(Settings, RoundTripsThroughFile) {
    TempDir dir;
    UserData::Settings s;
    s.searchEngine = "duckduckgo";
    s.homePage = "https://example.com/start?a=b";
    s.downloadDir = "/tmp/dl";
    s.showBookmarksBar = false;
    s.recordHistory = false;
    ASSERT_TRUE(s.save(dir.file("settings.ini")));
    UserData::Settings back = UserData::Settings::load(dir.file("settings.ini"));
    EXPECT_EQ(back.searchEngine, "duckduckgo");
    EXPECT_EQ(back.homePage, "https://example.com/start?a=b");
    EXPECT_EQ(back.downloadDir, "/tmp/dl");
    EXPECT_FALSE(back.showBookmarksBar);
    EXPECT_FALSE(back.recordHistory);
}

TEST(Settings, MissingFileAndBadValuesKeepDefaults) {
    UserData::Settings d = UserData::Settings::load("/nonexistent/zepra/settings.ini");
    EXPECT_EQ(d.searchEngine, "bing");
    EXPECT_EQ(UserData::searchEngines().front().id, d.searchEngine);
    EXPECT_EQ(UserData::searchEngineById("ketivee").name, "Ketivee");
    EXPECT_EQ(d.homePage, "zepra://start");
    EXPECT_TRUE(d.showBookmarksBar);
    UserData::Settings p = UserData::Settings::parse("search_engine=altavista\nshow_bookmarks_bar=maybe\njunk\n");
    EXPECT_EQ(p.searchEngine, UserData::searchEngines().front().id);
    EXPECT_TRUE(p.showBookmarksBar);
}

// ---------------------------------------------------------------------------
// Bookmarks
// ---------------------------------------------------------------------------

TEST(Bookmarks, AddRemoveToggleAndPersist) {
    TempDir dir;
    UserData::BookmarkStore store(dir.file("bookmarks.tsv"));
    EXPECT_TRUE(store.add("https://a.com/", "A site", 100));
    EXPECT_FALSE(store.add("https://a.com/", "Renamed", 200));  // no duplicate, title updated
    EXPECT_EQ(store.all().size(), 1u);
    EXPECT_EQ(store.all()[0].title, "Renamed");
    EXPECT_TRUE(store.toggle("https://b.com/x", "Tab\tand\nnewline"));
    EXPECT_TRUE(store.contains("https://b.com/x"));
    ASSERT_TRUE(store.save());

    UserData::BookmarkStore back(dir.file("bookmarks.tsv"));
    back.load();
    ASSERT_EQ(back.all().size(), 2u);
    EXPECT_EQ(back.all()[1].title, "Tab and newline");  // titles are kept on one line
    EXPECT_EQ(back.all()[0].added, 100);

    EXPECT_FALSE(back.toggle("https://b.com/x", ""));  // now removed
    EXPECT_FALSE(back.contains("https://b.com/x"));
    EXPECT_FALSE(back.remove("https://none/"));
}

// ---------------------------------------------------------------------------
// History
// ---------------------------------------------------------------------------

TEST(History, RecordsMostRecentFirstAndMergesRevisits) {
    UserData::HistoryStore h;
    h.recordVisit("https://a.com/", "A", 10);
    h.recordVisit("https://b.com/", "B", 20);
    h.recordVisit("https://a.com/", "", 30);
    ASSERT_EQ(h.all().size(), 2u);
    EXPECT_EQ(h.all()[0].url, "https://a.com/");
    EXPECT_EQ(h.all()[0].title, "A");       // empty title keeps the old one
    EXPECT_EQ(h.all()[0].visitCount, 2);
    EXPECT_EQ(h.all()[0].lastVisit, 30);
    h.recordVisit("zepra://start", "Start", 40);   // internal pages are not history
    h.recordVisit("data:text/html,x", "", 40);
    EXPECT_EQ(h.all().size(), 2u);
    h.recordVisit("https://c.com/", "\n   Spaced \t  Title\n", 50);
    EXPECT_EQ(h.all()[0].title, "Spaced Title");
    h.updateTitle("https://b.com/", "Bee");
    EXPECT_EQ(h.all()[2].title, "Bee");
}

TEST(History, SearchMatchesAllWordsInUrlOrTitle) {
    UserData::HistoryStore h;
    h.recordVisit("https://news.example.com/rust", "Rust News", 1);
    h.recordVisit("https://docs.example.com/cpp", "C++ Reference", 2);
    h.recordVisit("https://other.org/", "Something", 3);
    EXPECT_EQ(h.search("").size(), 3u);
    auto r = h.search("EXAMPLE rust");
    ASSERT_EQ(r.size(), 1u);
    EXPECT_EQ(r[0].title, "Rust News");
    EXPECT_EQ(h.search("reference").size(), 1u);
    EXPECT_TRUE(h.search("missing").empty());
}

TEST(History, PersistsRemovesClearsAndCaps) {
    TempDir dir;
    UserData::HistoryStore h(dir.file("history.tsv"));
    for (size_t i = 0; i < UserData::HistoryStore::kMaxEntries + 10; ++i) {
        h.recordVisit("https://s.com/" + std::to_string(i), "P" + std::to_string(i), (std::time_t)i);
    }
    EXPECT_EQ(h.all().size(), UserData::HistoryStore::kMaxEntries);
    EXPECT_TRUE(h.remove(h.all()[0].url));
    ASSERT_TRUE(h.save());
    UserData::HistoryStore back(dir.file("history.tsv"));
    back.load();
    EXPECT_EQ(back.all().size(), UserData::HistoryStore::kMaxEntries - 1);
    EXPECT_GT(back.all()[0].lastVisit, back.all()[1].lastVisit);
    back.clear();
    EXPECT_TRUE(back.all().empty());
}

TEST(History, DayLabels) {
    std::time_t now = std::time(nullptr);
    EXPECT_EQ(UserData::HistoryStore::dayLabel(now, now), "Today");
    EXPECT_EQ(UserData::HistoryStore::dayLabel(now - 86400, now), "Yesterday");
    std::string older = UserData::HistoryStore::dayLabel(now - 10 * 86400, now);
    EXPECT_NE(older, "Today");
    EXPECT_NE(older, "Yesterday");
}

TEST(UserDataHelpers, HostAndEscaping) {
    EXPECT_EQ(UserData::hostOf("https://user@www.example.com:8080/a?b"), "www.example.com");
    EXPECT_EQ(UserData::hostOf("file:///home/x"), "");
    std::string tricky = "a\\b\tc\nd\re";
    EXPECT_EQ(UserData::unescapeField(UserData::escapeField(tricky)), tricky);
    auto f = UserData::splitFields(UserData::escapeField("x\ty") + "\t" + "z");
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0], "x\ty");
}

// ---------------------------------------------------------------------------
// Download naming and detection
// ---------------------------------------------------------------------------

TEST(DownloadNames, ContentDisposition) {
    using namespace Downloads;
    EXPECT_EQ(filenameFromContentDisposition("attachment; filename=\"report 2026.pdf\""), "report 2026.pdf");
    EXPECT_EQ(filenameFromContentDisposition("attachment; filename=plain.txt"), "plain.txt");
    EXPECT_EQ(filenameFromContentDisposition("attachment; filename=\"a.txt\"; filename*=UTF-8''%E2%82%AC%20rates.csv"),
              "\xE2\x82\xAC rates.csv");
    EXPECT_EQ(filenameFromContentDisposition("inline"), "");
    EXPECT_TRUE(isAttachment("Attachment; filename=x"));
    EXPECT_FALSE(isAttachment("inline; filename=x"));
}

TEST(DownloadNames, FromUrlSanitizedAndSuggested) {
    using namespace Downloads;
    EXPECT_EQ(filenameFromUrl("https://h.com/dir/My%20File.zip?x=1#y"), "My File.zip");
    EXPECT_EQ(filenameFromUrl("https://h.com/"), "");
    EXPECT_EQ(filenameFromUrl("https://h.com"), "");
    EXPECT_EQ(sanitizeFilename("../../etc/passwd"), "_.._etc_passwd");
    EXPECT_EQ(sanitizeFilename("..."), "download");
    EXPECT_EQ(sanitizeFilename("a\x01:b"), "a__b");
    EXPECT_EQ(suggestedFilename("https://h.com/get?id=3", "", "application/pdf"), "get.pdf");
    EXPECT_EQ(suggestedFilename("https://h.com/", "", "application/octet-stream"), "download");
    EXPECT_EQ(suggestedFilename("https://h.com/x", "attachment; filename=\"/tmp/evil.sh\"", ""), "evil.sh");
}

TEST(DownloadNames, UniquePath) {
    TempDir dir;
    using Downloads::uniquePath;
    EXPECT_EQ(uniquePath(dir.path.string(), "a.tar.gz"), dir.file("a.tar.gz"));
    std::ofstream(dir.file("a.tar.gz")) << "x";
    EXPECT_EQ(uniquePath(dir.path.string(), "a.tar.gz"), dir.file("a (1).tar.gz"));
    std::ofstream(dir.file("a (1).tar.gz.part")) << "x";   // a download under way holds its name
    EXPECT_EQ(uniquePath(dir.path.string(), "a.tar.gz"), dir.file("a (2).tar.gz"));
    EXPECT_EQ(uniquePath(dir.path.string(), "noext"), dir.file("noext"));
}

TEST(DownloadDetection, MimeTypesAndExtensions) {
    using namespace Downloads;
    EXPECT_FALSE(isDownloadResponse("text/html; charset=utf-8", ""));
    EXPECT_FALSE(isDownloadResponse("image/png", ""));
    EXPECT_FALSE(isDownloadResponse("application/pdf", ""));
    EXPECT_FALSE(isDownloadResponse("", ""));
    EXPECT_TRUE(isDownloadResponse("text/html", "attachment"));
    EXPECT_TRUE(isDownloadResponse("application/octet-stream", ""));
    EXPECT_TRUE(isDownloadResponse("application/zip", ""));
    EXPECT_TRUE(isDownloadResponse("video/mp4", ""));
    EXPECT_TRUE(hasDownloadExtension("https://h.com/files/setup.EXE?v=2"));
    EXPECT_TRUE(hasDownloadExtension("https://h.com/a.tar.gz"));
    EXPECT_FALSE(hasDownloadExtension("https://h.com/page.html"));
    EXPECT_FALSE(hasDownloadExtension("https://h.com/doc.pdf"));
    EXPECT_FALSE(hasDownloadExtension("https://zip.com/"));
    EXPECT_EQ(formatBytes(512), "512 B");
    EXPECT_EQ(formatBytes(1536), "2 KB");
    EXPECT_EQ(formatBytes(5 * 1024 * 1024 + 1024 * 300), "5.3 MB");
}

TEST(DownloadDetection, ContentRange) {
    int64_t a, b, t;
    ASSERT_TRUE(Downloads::parseContentRange("bytes 0-99/1234", a, b, t));
    EXPECT_EQ(a, 0);
    EXPECT_EQ(b, 99);
    EXPECT_EQ(t, 1234);
    ASSERT_TRUE(Downloads::parseContentRange("bytes 100-199/*", a, b, t));
    EXPECT_EQ(t, -1);
    EXPECT_FALSE(Downloads::parseContentRange("items 0-1/2", a, b, t));
    EXPECT_FALSE(Downloads::parseContentRange("bytes x-1/2", a, b, t));
}

// ---------------------------------------------------------------------------
// The download engine with a fake server
// ---------------------------------------------------------------------------

namespace {

// A server holding one file; honours Range when ranges is true
struct FakeServer {
    std::string file;
    bool ranges = true;
    std::string disposition;
    std::string type = "application/octet-stream";
    int failAtRequest = -1;    // answers 500 to this request (0-based)
    std::atomic<int> requests{0};
    std::atomic<bool>* gate = nullptr;   // requests after the first wait while it is false

    Downloads::RangeResponse operator()(const std::string& url, int64_t from, int64_t to) {
        int n = requests++;
        if (gate && n > 0) {
            while (!gate->load()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        Downloads::RangeResponse r;
        r.finalUrl = url;
        r.contentType = type;
        r.contentDisposition = disposition;
        if (n == failAtRequest) {
            r.status = 500;
            return r;
        }
        if (!ranges || from < 0) {
            r.status = 200;
            r.body = file;
            return r;
        }
        if (from >= (int64_t)file.size()) {
            r.status = 416;
            return r;
        }
        int64_t last = std::min<int64_t>(to, (int64_t)file.size() - 1);
        r.status = 206;
        r.body = file.substr((size_t)from, (size_t)(last - from + 1));
        r.contentRange = "bytes " + std::to_string(from) + "-" + std::to_string(last) + "/" +
                         std::to_string(file.size());
        return r;
    }
};

std::string bigFile(size_t size) {
    std::string s(size, '\0');
    for (size_t i = 0; i < size; ++i) s[i] = (char)('a' + (i * 7 + i / 13) % 26);
    return s;
}

}  // namespace

TEST(DownloadEngine, DownloadsInRangesWithProgress) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)(Downloads::Manager::kChunkSize * 2 + 12345));
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    int id = m.start("https://files.example.com/pkg/data.bin");
    ASSERT_TRUE(m.waitIdle(10000));
    auto list = m.list();
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0].id, id);
    EXPECT_EQ(list[0].state, Downloads::State::Completed) << list[0].error;
    EXPECT_EQ(list[0].filename, "data.bin");
    EXPECT_EQ(list[0].total, (int64_t)server->file.size());
    EXPECT_DOUBLE_EQ(list[0].progress(), 1.0);
    EXPECT_EQ(server->requests.load(), 3);
    EXPECT_EQ(readAll(dir.file("data.bin")), server->file);
    EXPECT_FALSE(fs::exists(dir.file("data.bin.part")));
}

TEST(DownloadEngine, ServerWithoutRangesAndDispositionName) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = "hello world";
    server->ranges = false;
    server->disposition = "attachment; filename=\"greeting.txt\"";
    std::ofstream(dir.file("greeting.txt")) << "old";   // name taken: gets " (1)"
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    m.start("https://h.com/dl?id=9");
    ASSERT_TRUE(m.waitIdle(5000));
    auto info = m.list()[0];
    EXPECT_EQ(info.state, Downloads::State::Completed);
    EXPECT_EQ(info.filename, "greeting (1).txt");
    EXPECT_EQ(readAll(dir.file("greeting (1).txt")), "hello world");
    EXPECT_EQ(readAll(dir.file("greeting.txt")), "old");
}

TEST(DownloadEngine, FailureRemovesPartialFile) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)Downloads::Manager::kChunkSize + 10);
    server->failAtRequest = 1;
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    m.start("https://h.com/f.bin");
    ASSERT_TRUE(m.waitIdle(5000));
    auto info = m.list()[0];
    EXPECT_EQ(info.state, Downloads::State::Failed);
    EXPECT_NE(info.error.find("500"), std::string::npos);
    EXPECT_FALSE(fs::exists(dir.file("f.bin")));
    EXPECT_FALSE(fs::exists(dir.file("f.bin.part")));
}

TEST(DownloadEngine, CancelStopsBetweenRanges) {
    TempDir dir;
    std::atomic<bool> gate{false};
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)Downloads::Manager::kChunkSize * 3);
    server->gate = &gate;
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    int id = m.start("https://h.com/big.iso");
    // Wait for the first range to land, then cancel while the second is held
    for (int i = 0; i < 500 && m.list()[0].received == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(m.hasActive());
    auto mid = m.list()[0];
    EXPECT_EQ(mid.state, Downloads::State::InProgress);
    EXPECT_NEAR(mid.progress(), 1.0 / 3.0, 0.01);
    m.cancel(id);
    gate = true;
    ASSERT_TRUE(m.waitIdle(5000));
    EXPECT_EQ(m.list()[0].state, Downloads::State::Cancelled);
    EXPECT_FALSE(fs::exists(dir.file("big.iso")));
    EXPECT_FALSE(fs::exists(dir.file("big.iso.part")));
}

TEST(DownloadEngine, SaveResponseAndPersistedList) {
    TempDir dir;
    {
        Downloads::Manager m;
        m.setDownloadDir(dir.path.string());
        m.setHistoryPath(dir.file("downloads.tsv"));
        m.saveResponse("https://h.com/export", "text/csv", "attachment; filename=export.csv", "a,b\n1,2\n");
        ASSERT_TRUE(m.waitIdle(5000));
        auto info = m.list()[0];
        EXPECT_EQ(info.state, Downloads::State::Completed);
        EXPECT_EQ(readAll(dir.file("export.csv")), "a,b\n1,2\n");
    }
    Downloads::Manager again;
    again.setHistoryPath(dir.file("downloads.tsv"));
    auto list = again.list();
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0].filename, "export.csv");
    EXPECT_EQ(list[0].state, Downloads::State::Completed);
    EXPECT_EQ(list[0].received, 8);
    again.remove(list[0].id);
    EXPECT_TRUE(again.list().empty());
    Downloads::Manager third;
    third.setHistoryPath(dir.file("downloads.tsv"));
    EXPECT_TRUE(third.list().empty());
}

// ---------------------------------------------------------------------------
// Fast downloads (several connections)
// ---------------------------------------------------------------------------

TEST(UserDataSettings, FastDownloadSettings) {
    UserData::Settings d;
    EXPECT_FALSE(d.fastDownloads);   // off unless the user turns it on
    EXPECT_EQ(d.effectiveConnections(), 1);
    EXPECT_TRUE(d.autoUpdate);
    EXPECT_EQ(d.lastSeenVersion, "");

    auto s = UserData::Settings::parse(
        "fast_downloads=true\ndownload_connections=99\nauto_update=false\nlast_seen_version=0.1.0-beta\n");
    EXPECT_TRUE(s.fastDownloads);
    EXPECT_EQ(s.downloadConnections, UserData::Settings::kMaxConnections);   // clamped
    EXPECT_EQ(s.effectiveConnections(), 16);
    EXPECT_FALSE(s.autoUpdate);
    EXPECT_EQ(s.lastSeenVersion, "0.1.0-beta");
    auto back = UserData::Settings::parse(s.serialize());
    EXPECT_TRUE(back.fastDownloads);
    EXPECT_EQ(back.downloadConnections, 16);
    EXPECT_FALSE(back.autoUpdate);
    EXPECT_EQ(back.lastSeenVersion, "0.1.0-beta");
    EXPECT_EQ(UserData::Settings::parse("download_connections=junk\n").downloadConnections, 8);
}

TEST(DownloadEngine, FastDownloadUsesSeveralConnectionsAtOnce) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)(Downloads::Manager::kChunkSize * 9 + 777));
    std::atomic<int> inFlight{0}, maxInFlight{0};
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setConnections(4);
    m.setFetcher([&, server](const std::string& u, int64_t f, int64_t t) {
        int now = ++inFlight;
        int seen = maxInFlight.load();
        while (now > seen && !maxInFlight.compare_exchange_weak(seen, now)) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(20));   // a slow network
        auto r = (*server)(u, f, t);
        --inFlight;
        return r;
    });
    m.start("https://files.example.com/big.bin");
    ASSERT_TRUE(m.waitIdle(20000));
    auto info = m.list()[0];
    EXPECT_EQ(info.state, Downloads::State::Completed) << info.error;
    EXPECT_EQ(info.connections, 4);
    EXPECT_EQ(info.received, (int64_t)server->file.size());
    EXPECT_EQ(readAll(dir.file("big.bin")), server->file);   // every piece at its place
    EXPECT_GT(maxInFlight.load(), 1);
    EXPECT_LE(maxInFlight.load(), 4);
}

TEST(DownloadEngine, FastDownloadRetriesADroppedPiece) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)(Downloads::Manager::kChunkSize * 5 + 3));
    server->failAtRequest = 2;   // one 500 in the middle
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setConnections(3);
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    m.start("https://files.example.com/r.bin");
    ASSERT_TRUE(m.waitIdle(10000));
    auto info = m.list()[0];
    EXPECT_EQ(info.state, Downloads::State::Completed) << info.error;
    EXPECT_EQ(readAll(dir.file("r.bin")), server->file);
}

TEST(DownloadEngine, FastDownloadFallsBackToOneConnectionWithoutRanges) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)(Downloads::Manager::kChunkSize * 3));
    server->ranges = false;
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setConnections(8);
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    m.start("https://files.example.com/plain.bin");
    ASSERT_TRUE(m.waitIdle(10000));
    auto info = m.list()[0];
    EXPECT_EQ(info.state, Downloads::State::Completed) << info.error;
    EXPECT_EQ(info.connections, 1);
    EXPECT_EQ(server->requests.load(), 1);
    EXPECT_EQ(readAll(dir.file("plain.bin")), server->file);
}

TEST(DownloadEngine, FastDownloadCancelRemovesThePartFile) {
    TempDir dir;
    auto server = std::make_shared<FakeServer>();
    server->file = bigFile((size_t)(Downloads::Manager::kChunkSize * 6));
    std::atomic<bool> gate{false};
    server->gate = &gate;
    Downloads::Manager m;
    m.setDownloadDir(dir.path.string());
    m.setConnections(4);
    m.setFetcher([server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); });
    int id = m.start("https://files.example.com/c.bin");
    for (int i = 0; i < 500 && m.list()[0].state != Downloads::State::InProgress; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    m.cancel(id);
    gate = true;
    ASSERT_TRUE(m.waitIdle(10000));
    EXPECT_EQ(m.list()[0].state, Downloads::State::Cancelled);
    EXPECT_FALSE(fs::exists(dir.file("c.bin")));
    EXPECT_FALSE(fs::exists(dir.file("c.bin.part")));
}

// ---------------------------------------------------------------------------
// Updates
// ---------------------------------------------------------------------------

TEST(Updates, CompareVersions) {
    using Updates::compareVersions;
    EXPECT_EQ(compareVersions("0.1.0-beta", "0.1.0-beta"), 0);
    EXPECT_LT(compareVersions("0.1.0-beta", "0.2.0-beta"), 0);
    EXPECT_GT(compareVersions("0.10.0", "0.9.9"), 0);
    EXPECT_GT(compareVersions("0.2.0", "0.2.0-rc1"), 0);
    EXPECT_GT(compareVersions("0.2.0-rc1", "0.2.0-beta"), 0);
    EXPECT_GT(compareVersions("0.2.0-beta2", "0.2.0-beta1"), 0);
    EXPECT_GT(compareVersions("0.2.0-beta", "0.2.0-alpha"), 0);
    EXPECT_EQ(compareVersions("v1.2", "1.2.0"), 0);
}

static std::string manifestJson(const std::string& version, const std::string& sha, const std::string& url) {
    return "{\"version\":\"" + version + "\",\"channel\":\"beta\",\"summary\":\"Faster pages\","
           "\"notes_url\":\"https://zepra.ketivee.com/releases/" + version + "\",\"security\":true,"
           "\"packages\":{\"" + Updates::platformKey() + "\":{\"url\":\"" + url + "\",\"sha256\":\"" + sha +
           "\",\"size\":1234}}}";
}

TEST(Updates, ParseManifest) {
    std::string sha(64, 'a');
    Updates::Release r;
    std::string error;
    ASSERT_TRUE(Updates::parseManifest(manifestJson("0.2.0-beta", sha, "https://dl.example.com/z"),
                                       Updates::platformKey(), r, &error)) << error;
    EXPECT_EQ(r.version, "0.2.0-beta");
    EXPECT_EQ(r.summary, "Faster pages");
    EXPECT_EQ(r.sha256, sha);
    EXPECT_EQ(r.size, 1234);
    EXPECT_TRUE(r.security);
    EXPECT_FALSE(Updates::parseManifest(manifestJson("0.2.0", sha, "http://dl.example.com/z"),
                                        Updates::platformKey(), r, &error));   // must be https
    EXPECT_FALSE(Updates::parseManifest(manifestJson("0.2.0", "abc", "https://dl.example.com/z"),
                                        Updates::platformKey(), r, &error));   // bad checksum
    EXPECT_FALSE(Updates::parseManifest(manifestJson("0.2.0", sha, "https://dl.example.com/z"), "plan9-mips", r,
                                        &error));
    EXPECT_NE(error.find("No package"), std::string::npos);
    EXPECT_FALSE(Updates::parseManifest("not json", Updates::platformKey(), r, &error));
    EXPECT_EQ(Updates::manifestUrl("https://u.example.com/{channel}.json", "nightly"),
              "https://u.example.com/nightly.json");
}

namespace {
// Serves a manifest and a package; the package's checksum is computed from a file
struct UpdateServer {
    std::string manifest;
    std::string package;
    int manifestStatus = 200;
    Downloads::RangeResponse operator()(const std::string& url, int64_t from, int64_t to) {
        Downloads::RangeResponse r;
        r.finalUrl = url;
        if (url.find("manifest") != std::string::npos) {
            r.status = manifestStatus;
            r.body = manifest;
            return r;
        }
        FakeServer files;
        files.file = package;
        return files(url, from, to);
    }
};

std::string shaOf(const TempDir& dir, const std::string& data) {
    std::ofstream(dir.file("sha.tmp"), std::ios::binary) << data;
    return Updates::sha256File(dir.file("sha.tmp"));
}
}  // namespace

TEST(Updates, Sha256File) {
    TempDir dir;
    EXPECT_EQ(shaOf(dir, "abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(Updates::sha256File(dir.file("missing")), "");
}

TEST(Updates, DownloadsAndVerifiesANewerRelease) {
    unsetenv("ZEPRA_UPDATES");
    if (Updates::isNeolyxOS()) GTEST_SKIP() << "the App Store updates the browser here";
    TempDir dir;
    auto server = std::make_shared<UpdateServer>();
    server->package = bigFile(Downloads::Manager::kChunkSize * 2 + 99);
    server->manifest = manifestJson("0.2.0-beta", shaOf(dir, server->package), "https://dl.example.com/zepra-0.2.0");
    auto fetch = [server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); };
    std::string updates = dir.file("updates");
    {
        Updates::Updater u("0.1.0-beta", "beta", "https://u.example.com/manifest-{channel}.json", updates, fetch);
        u.checkAsync();
        ASSERT_TRUE(u.waitIdle(10000));
        auto s = u.state();
        ASSERT_EQ(s.status, Updates::Phase::Ready) << s.error;
        EXPECT_EQ(s.release.version, "0.2.0-beta");
        EXPECT_EQ(readAll(s.packagePath), server->package);
        EXPECT_NE(Updates::describe(s).find("restart"), std::string::npos);
    }
    std::string version;
    EXPECT_FALSE(Updates::Updater::pendingPackage(updates, &version).empty());
    EXPECT_EQ(version, "0.2.0-beta");

    // The same version is not downloaded twice
    server->package = "changed";   // would fail its checksum if fetched again
    Updates::Updater again("0.1.0-beta", "beta", "https://u.example.com/manifest-{channel}.json", updates, fetch);
    again.checkAsync();
    ASSERT_TRUE(again.waitIdle(10000));
    EXPECT_EQ(again.state().status, Updates::Phase::Ready);
}

TEST(Updates, UpToDateAndBadChecksum) {
    unsetenv("ZEPRA_UPDATES");
    if (Updates::isNeolyxOS()) GTEST_SKIP();
    TempDir dir;
    auto server = std::make_shared<UpdateServer>();
    server->package = "package bytes";
    auto fetch = [server](const std::string& u, int64_t f, int64_t t) { return (*server)(u, f, t); };
    const std::string url = "https://u.example.com/manifest.json";

    server->manifest = manifestJson("0.1.0-beta", shaOf(dir, server->package), "https://dl.example.com/p");
    Updates::Updater same("0.1.0-beta", "beta", url, dir.file("u1"), fetch);
    same.checkAsync();
    ASSERT_TRUE(same.waitIdle(5000));
    EXPECT_EQ(same.state().status, Updates::Phase::UpToDate);

    server->manifestStatus = 404;   // nothing published yet: not an error
    Updates::Updater none("0.1.0-beta", "beta", url, dir.file("u2"), fetch);
    none.checkAsync();
    ASSERT_TRUE(none.waitIdle(5000));
    EXPECT_EQ(none.state().status, Updates::Phase::UpToDate);

    server->manifestStatus = 200;
    server->manifest = manifestJson("9.0.0", std::string(64, '0'), "https://dl.example.com/p");
    Updates::Updater bad("0.1.0-beta", "beta", url, dir.file("u3"), fetch);
    bad.checkAsync();
    ASSERT_TRUE(bad.waitIdle(5000));
    EXPECT_EQ(bad.state().status, Updates::Phase::Failed);
    EXPECT_NE(bad.state().error.find("checksum"), std::string::npos);
    EXPECT_TRUE(Updates::Updater::pendingPackage(dir.file("u3")).empty());
}

TEST(Updates, NeolyxOSLeavesUpdatesToTheAppStore) {
    setenv("ZEPRA_UPDATES", "store", 1);
    TempDir dir;
    std::atomic<int> calls{0};
    Updates::Updater u("0.1.0-beta", "beta", "https://u.example.com/m.json", dir.file("u"),
                       [&](const std::string&, int64_t, int64_t) {
                           calls++;
                           return Downloads::RangeResponse{};
                       });
    u.checkAsync();
    EXPECT_EQ(u.state().status, Updates::Phase::ManagedByStore);
    EXPECT_EQ(calls.load(), 0);
    unsetenv("ZEPRA_UPDATES");
}
