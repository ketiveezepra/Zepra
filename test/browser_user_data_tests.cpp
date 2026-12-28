// Tests for the browser's own data: settings, search URLs, bookmarks,
// history and the download engine (with a fake network).
#include <gtest/gtest.h>

#include "platform/resource_path.h"
#include "crash_log.hpp"
#include "downloads.hpp"
#include "page_find.hpp"
#include "page_selection.hpp"
#include "site_info.hpp"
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

// setenv/unsetenv are POSIX; Windows has _putenv_s (an empty value removes the variable)
static void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}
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
// The browser's own files
// ---------------------------------------------------------------------------

TEST(ResourceDirectory, IsNextToTheInstalledBinary) {
    TempDir dir;
    const fs::path exe = dir.path / "bin" / "zepra_browser";
    // A developer build: no resources folder there, so the source tree's is used
    EXPECT_EQ(Zepra::Platform::resourceDirectoryFor(exe, "/src/resources"), "/src/resources");
    fs::create_directories(dir.path / "resources" / "icons");
    EXPECT_EQ(Zepra::Platform::resourceDirectoryFor(exe, "/src/resources"), (dir.path / "resources").string());
    EXPECT_EQ(Zepra::Platform::resourceDirectoryFor("", "/src/resources"), "/src/resources");
}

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

TEST(Settings, KeepsTheLook) {
    UserData::Settings s;
    s.layout = "side-tabs";
    s.colors = "pack:morning-mint";
    s.glassLevel = "clear";
    s.tintFromPage = false;
    s.wallpaper = "own:start-wallpaper-1.jpg";
    s.startClock = "analog";
    s.startFont = "serif";
    s.clock24h = false;
    s.showFavorites = false;
    s.showFrequent = false;
    const UserData::Settings back = UserData::Settings::parse(s.serialize());
    EXPECT_EQ(back.layout, "side-tabs");
    EXPECT_EQ(back.colors, "pack:morning-mint");
    EXPECT_EQ(back.glassLevel, "clear");
    EXPECT_FALSE(back.tintFromPage);
    EXPECT_EQ(back.wallpaper, "own:start-wallpaper-1.jpg");
    EXPECT_EQ(back.startClock, "analog");
    EXPECT_EQ(back.startFont, "serif");
    EXPECT_FALSE(back.clock24h);
    EXPECT_FALSE(back.showFavorites);
    EXPECT_FALSE(back.showFrequent);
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
    // What a link's download attribute says comes before the URL, after the server
    EXPECT_EQ(suggestedFilename("https://h.com/x", "", "text/plain", "a/b.txt"), "a_b.txt");
    EXPECT_EQ(suggestedFilename("https://h.com/x", "attachment; filename=s.txt", "", "a.txt"), "s.txt");
    EXPECT_EQ(suggestedFilename("data:text/csv,a/b", "", "text/csv"), "download" + extensionForMimeType("text/csv"));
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

// The name a link gives counts for its own origin's file, not for one of
// another origin it was redirected to
TEST(DownloadEngine, TheLinksNameIsForItsOwnOrigin) {
    for (const auto& [landed, name] : std::vector<std::pair<std::string, std::string>>{
             {"https://a.example/files/9", "invoice.pdf"}, {"https://b.example/account", "account"}}) {
        TempDir dir;
        auto server = std::make_shared<FakeServer>();
        server->file = "data";
        Downloads::Manager m;
        m.setDownloadDir(dir.path.string());
        m.setFetcher([server, landed = landed](const std::string& u, int64_t f, int64_t t) {
            auto answer = (*server)(u, f, t);
            answer.finalUrl = landed;
            return answer;
        });
        m.start("https://a.example/out", "", "invoice.pdf");
        ASSERT_TRUE(m.waitIdle(5000));
        EXPECT_EQ(m.list()[0].filename, name) << landed;
    }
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

// A program or script stays "<name>.part" until the user keeps it
TEST(Downloads, DangerousFileWaitsForKeep) {
    EXPECT_TRUE(Downloads::isDangerousFile("setup.EXE"));
    EXPECT_TRUE(Downloads::isDangerousFile("install.sh"));
    EXPECT_TRUE(Downloads::isDangerousFile("app.AppImage"));
    EXPECT_TRUE(Downloads::isDangerousFile("tool.desktop"));
    EXPECT_TRUE(Downloads::isDangerousFile("evil.exe."));
    EXPECT_FALSE(Downloads::isDangerousFile("photo.png"));
    EXPECT_FALSE(Downloads::isDangerousFile("report.pdf"));
    EXPECT_FALSE(Downloads::isDangerousFile("exe"));

    TempDir dir;
    {
        Downloads::Manager m;
        m.setDownloadDir(dir.path.string());
        m.setHistoryPath(dir.file("downloads.tsv"));
        m.saveResponse("https://h.com/get", "application/octet-stream", "attachment; filename=run.sh", "echo hi\n");
        ASSERT_TRUE(m.waitIdle(5000));
        auto info = m.list()[0];
        EXPECT_EQ(info.state, Downloads::State::Completed);
        EXPECT_TRUE(info.awaitingKeep);
        EXPECT_FALSE(std::filesystem::exists(dir.file("run.sh")));
        EXPECT_EQ(readAll(dir.file("run.sh.part")), "echo hi\n");
    }
    // Still waiting after a restart
    Downloads::Manager again;
    again.setDownloadDir(dir.path.string());
    again.setHistoryPath(dir.file("downloads.tsv"));
    auto list = again.list();
    ASSERT_EQ(list.size(), 1u);
    EXPECT_TRUE(list[0].awaitingKeep);
    EXPECT_TRUE(again.keep(list[0].id));
    EXPECT_FALSE(again.list()[0].awaitingKeep);
    EXPECT_EQ(readAll(dir.file("run.sh")), "echo hi\n");
    EXPECT_FALSE(std::filesystem::exists(dir.file("run.sh.part")));
    EXPECT_FALSE(again.keep(list[0].id));   // only once

    // Discard deletes it
    again.saveResponse("https://h.com/get2", "application/octet-stream", "attachment; filename=x.exe", "MZ");
    ASSERT_TRUE(again.waitIdle(5000));
    auto second = again.list()[0];
    ASSERT_TRUE(second.awaitingKeep);
    again.discard(second.id);
    EXPECT_EQ(again.list()[0].state, Downloads::State::Cancelled);
    EXPECT_FALSE(std::filesystem::exists(dir.file("x.exe.part")));
    EXPECT_FALSE(std::filesystem::exists(dir.file("x.exe")));
}

// ---------------------------------------------------------------------------
// Fast downloads (several connections)
// ---------------------------------------------------------------------------

TEST(UserDataSettings, UnloadTabs) {
    EXPECT_TRUE(UserData::Settings{}.unloadTabs);
    auto s = UserData::Settings::parse("unload_tabs=false\n");
    EXPECT_FALSE(s.unloadTabs);
    EXPECT_FALSE(UserData::Settings::parse(s.serialize()).unloadTabs);
}

TEST(UserDataSettings, AutoplayBlocksSoundByDefault) {
    EXPECT_EQ(UserData::Settings{}.autoplay, "block-audio");
    UserData::Settings s = UserData::Settings::parse("autoplay=allow\n");
    EXPECT_EQ(s.autoplay, "allow");
    EXPECT_EQ(UserData::Settings::parse(s.serialize()).autoplay, "allow");
    EXPECT_EQ(UserData::Settings::parse("autoplay=sometimes\n").autoplay, "block-audio");
    // Sites can be allowed one by one; until then they are blocked
    EXPECT_EQ(UserData::defaultSetting(UserData::SitePermission::Autoplay), UserData::PermissionSetting::Block);
    EXPECT_TRUE(UserData::permissionEnforced(UserData::SitePermission::Autoplay));
    UserData::SitePermissionStore store;
    store.set("example.com", UserData::SitePermission::Autoplay, UserData::PermissionSetting::Allow);
    UserData::SitePermissionStore again;
    again.parse(store.serialize());
    EXPECT_EQ(again.get("example.com", UserData::SitePermission::Autoplay), UserData::PermissionSetting::Allow);
    EXPECT_EQ(again.get("other.org", UserData::SitePermission::Autoplay), UserData::PermissionSetting::Block);
}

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
    setEnv("ZEPRA_UPDATES", nullptr);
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
    setEnv("ZEPRA_UPDATES", nullptr);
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
    setEnv("ZEPRA_UPDATES", "store");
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
    setEnv("ZEPRA_UPDATES", nullptr);
}

// ---------------------------------------------------------------------------
// Site permissions
// ---------------------------------------------------------------------------

TEST(SitePermissions, DefaultsChoicesAndPersistence) {
    using UserData::PermissionSetting;
    using UserData::SitePermission;
    TempDir dir;
    UserData::SitePermissionStore s(dir.file("perms.tsv"));
    EXPECT_EQ(s.get("a.com", SitePermission::Cookies), PermissionSetting::Allow);
    EXPECT_EQ(s.get("a.com", SitePermission::Location), PermissionSetting::Ask);
    EXPECT_FALSE(s.customized("a.com"));

    s.set("a.com", SitePermission::Cookies, PermissionSetting::Block);
    s.set("b.org", SitePermission::Camera, PermissionSetting::Allow);
    s.set("b.org", SitePermission::Downloads, PermissionSetting::Allow);   // the default: not stored
    EXPECT_TRUE(s.customized("a.com"));
    EXPECT_EQ(s.sites(), (std::vector<std::string>{"a.com", "b.org"}));
    ASSERT_TRUE(s.save());

    UserData::SitePermissionStore t(dir.file("perms.tsv"));
    t.load();
    EXPECT_EQ(t.get("a.com", SitePermission::Cookies), PermissionSetting::Block);
    EXPECT_EQ(t.get("b.org", SitePermission::Camera), PermissionSetting::Allow);
    EXPECT_EQ(t.get("a.com", SitePermission::Camera), PermissionSetting::Ask);
    t.set("a.com", SitePermission::Cookies, PermissionSetting::Allow);   // back to the default
    EXPECT_FALSE(t.customized("a.com"));
    t.reset("b.org");
    EXPECT_TRUE(t.sites().empty());

    t.parse("x.com\tcookies\tblock\nbad line\ny.com\tnope\tallow\nz.com\tcamera\tmaybe\n");
    EXPECT_EQ(t.sites(), std::vector<std::string>{"x.com"});
    EXPECT_EQ(UserData::settingChoices(SitePermission::Cookies).size(), 2u);
    EXPECT_EQ(UserData::settingChoices(SitePermission::Microphone).size(), 3u);
}

// ---------------------------------------------------------------------------
// Page text selection
// ---------------------------------------------------------------------------

namespace {
// 10 px per byte keeps the arithmetic readable
const Selection::WidthFn kTenPx = [](const std::string& t, float, const LayoutBox*) { return 10.0f * t.size(); };

LayoutBox textBox(const std::string& text, float x, float y) {
    LayoutBox b;
    b.type = LayoutType::Text;
    b.text = text;
    b.screenX = x;
    b.screenY = y;
    b.fontSize = 16;
    b.lineHeight = 20;
    return b;
}
}  // namespace

TEST(PageSelection, PreservedNewlinesAreCopied) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox first = textBox("if x:\n  y\n", 0, 0);   // white-space: pre
    first.textLines.push_back({0, 5, 0, 0, 50});
    first.textLines.push_back({6, 3, 0, 20, 30});
    LayoutBox blank = textBox("\n", 0, 0);
    blank.textLines.push_back({});
    LayoutBox wrapped = textBox("aa bb", 0, 60);
    wrapped.textLines.push_back({0, 2, 0, 0, 20, 5});
    wrapped.textLines.push_back({3, 2, 0, 20, 20});
    root.children = {first, blank, wrapped};
    auto runs = Selection::collectRuns(root, kTenPx);
    EXPECT_EQ(Selection::textBetween(runs, Selection::startOf(runs), Selection::endOf(runs)),
              "if x:\n  y\n\naa bb");
}

TEST(PageFind, MatchesAcrossInlineElementsAndWrappedLines) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox p1;
    p1.type = LayoutType::Block;
    p1.children.push_back(textBox("The nee", 0, 0));
    p1.children.push_back(textBox("dle, NEEDLE", 70, 0));   // touching: one word
    LayoutBox p2;
    p2.type = LayoutType::Block;
    LayoutBox wrapped = textBox("second para here", 0, 100);
    wrapped.textLines.push_back({0, 11, 0, 0, 110});
    wrapped.textLines.push_back({12, 4, 0, 20, 40});
    p2.children.push_back(wrapped);
    root.children.push_back(p1);
    root.children.push_back(p2);
    auto runs = Selection::collectRuns(root, kTenPx);

    auto needles = Find::findAll(runs, "Needle");
    ASSERT_EQ(needles.size(), 2u);
    EXPECT_EQ(needles[0].from, (Selection::Point{0, 4}));
    EXPECT_EQ(needles[0].to, (Selection::Point{1, 3}));
    EXPECT_EQ(Find::findAll(runs, "para  here").size(), 1u);     // over the line break
    EXPECT_TRUE(Find::findAll(runs, "NEEDLE second").empty());   // not into another block
    EXPECT_TRUE(Find::findAll(runs, "").empty());
    EXPECT_TRUE(Find::findAll(runs, " ").empty());
}

TEST(PageFind, FoldsCaseBeyondAsciiAndDoesNotOverlap) {
    LayoutBox root;
    root.type = LayoutType::Block;
    root.children.push_back(textBox("\u00C9T\u00C9 \u041C\u0418\u0420 \u03A3\u039F\u03A6\u039F\u03A3 aaaa", 0, 0));
    auto runs = Selection::collectRuns(root, kTenPx);
    EXPECT_EQ(Find::findAll(runs, "\u00E9t\u00E9").size(), 1u);
    EXPECT_EQ(Find::findAll(runs, "\u043C\u0438\u0440").size(), 1u);
    EXPECT_EQ(Find::findAll(runs, "\u03C3\u03BF\u03C6\u03BF\u03C2").size(), 1u);
    EXPECT_EQ(Find::findAll(runs, "aa").size(), 2u);
}

TEST(PageZoom, StepsAndRemembersPerSite) {
    EXPECT_EQ(UserData::nextZoomLevel(100, 1), 110);
    EXPECT_EQ(UserData::nextZoomLevel(100, -1), 90);
    EXPECT_EQ(UserData::nextZoomLevel(300, 1), 300);
    EXPECT_EQ(UserData::nextZoomLevel(30, -1), 30);
    UserData::SiteZoomStore store;
    store.set("a.com", 150);
    store.set("b.org", 9000);
    store.set("c.net", 100);   // the default is not kept
    UserData::SiteZoomStore read;
    read.parse(store.serialize() + "broken\nd.com\tx\n");
    EXPECT_EQ(read.get("a.com"), 150);
    EXPECT_EQ(read.get("b.org"), 300);
    EXPECT_EQ(read.get("c.net"), 100);
    EXPECT_EQ(read.get("d.com"), 100);
    EXPECT_EQ(read.serialize(), store.serialize());
}

TEST(PageSelection, CollectsRunsAndHitTests) {
    LayoutBox root;
    root.type = LayoutType::Block;
    LayoutBox p1;
    p1.type = LayoutType::Block;
    p1.children.push_back(textBox("Hello world", 100, 50));
    LayoutBox p2;
    p2.type = LayoutType::Block;
    // A wrapped box: two lines of one text
    LayoutBox wrapped = textBox("second para here", 100, 100);
    wrapped.textLines.push_back({0, 11, 0, 0, 110});    // "second para"
    wrapped.textLines.push_back({12, 4, 0, 20, 40});    // "here"
    p2.children.push_back(wrapped);
    LayoutBox field = textBox("typed", 100, 200);
    field.isInput = true;   // fields keep their own selection
    p2.children.push_back(field);
    root.children.push_back(p1);
    root.children.push_back(p2);

    auto runs = Selection::collectRuns(root, kTenPx);
    ASSERT_EQ(runs.size(), 3u);
    EXPECT_EQ(runs[0].text, "Hello world");
    EXPECT_EQ(runs[1].text, "second para");
    EXPECT_EQ(runs[2].text, "here");
    EXPECT_FLOAT_EQ(runs[2].y, 120);

    // On a line: the nearest character boundary
    auto p = Selection::hitTest(runs, 134, 60, kTenPx);
    EXPECT_EQ(p.run, 0);
    EXPECT_EQ(p.offset, 3u);
    // Past a line's end: its end; above everything: the first start
    EXPECT_EQ(Selection::hitTest(runs, 900, 60, kTenPx).offset, 11u);
    EXPECT_EQ(Selection::hitTest(runs, 0, 0, kTenPx), (Selection::Point{0, 0}));
    // Between lines: the end of the line above
    auto gap = Selection::hitTest(runs, 120, 85, kTenPx);
    EXPECT_EQ(gap.run, 0);
    EXPECT_EQ(gap.offset, 11u);

    // Blocks join with a newline, wrapped lines with a space
    std::string all = Selection::textBetween(runs, Selection::endOf(runs), Selection::startOf(runs));
    EXPECT_EQ(all, "Hello world\nsecond para here");
    EXPECT_EQ(Selection::textBetween(runs, {0, 6}, {1, 6}), "world\nsecond");

    auto rects = Selection::highlightRects(runs, {0, 6}, {2, 2}, kTenPx);
    ASSERT_EQ(rects.size(), 3u);
    EXPECT_FLOAT_EQ(rects[0].x, 160);
    EXPECT_FLOAT_EQ(rects[0].w, 50);
    EXPECT_FLOAT_EQ(rects[2].w, 20);
    EXPECT_TRUE(Selection::highlightRects(runs, {0, 3}, {0, 3}, kTenPx).empty());
}

TEST(PageSelection, WordAt) {
    std::string t = "Hello, wide_world 42!";
    EXPECT_EQ(Selection::wordAt(t, 2), (std::pair<size_t, size_t>{0, 5}));
    EXPECT_EQ(Selection::wordAt(t, 5), (std::pair<size_t, size_t>{0, 5}));     // right after a word
    EXPECT_EQ(Selection::wordAt(t, 9), (std::pair<size_t, size_t>{7, 17}));
    EXPECT_EQ(Selection::wordAt(t, 6), (std::pair<size_t, size_t>{6, 7}));     // the space alone
    const std::string lines = "one\ntwo words\n";
    EXPECT_EQ(Selection::lineAt(lines, 0), (std::pair<size_t, size_t>{0, 3}));
    EXPECT_EQ(Selection::lineAt(lines, 3), (std::pair<size_t, size_t>{0, 3}));    // at its end
    EXPECT_EQ(Selection::lineAt(lines, 4), (std::pair<size_t, size_t>{4, 13}));   // at its start
    EXPECT_EQ(Selection::lineAt(lines, 14), (std::pair<size_t, size_t>{14, 14})); // the empty last one
    EXPECT_EQ(Selection::lineAt("", 5), (std::pair<size_t, size_t>{0, 0}));
    EXPECT_EQ(Selection::wordAt("naïve café", 2), (std::pair<size_t, size_t>{0, 6}));
}

// ---------------------------------------------------------------------------
// Site certificate
// ---------------------------------------------------------------------------

TEST(SiteInfo, PortOf) {
    EXPECT_EQ(SiteInfo::portOf("https://a.com/x"), 443);
    EXPECT_EQ(SiteInfo::portOf("https://a.com:8443/x"), 8443);
    EXPECT_EQ(SiteInfo::portOf("http://a.com/"), 80);
}

TEST(SiteInfo, ReadsASelfSignedCertificate) {
#ifdef _WIN32
    GTEST_SKIP() << "uses a POSIX shell";
#endif
    if (std::system("command -v openssl >/dev/null 2>&1") != 0) GTEST_SKIP() << "no openssl tool";
    TempDir dir;
    std::string key = dir.file("k.pem"), crt = dir.file("c.pem");
    std::string gen = "openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj /CN=localhost/O=Zepra\\ Test "
                      "-addext subjectAltName=DNS:localhost -keyout " + key + " -out " + crt + " >/dev/null 2>&1";
    ASSERT_EQ(std::system(gen.c_str()), 0);
    int port = 20000 + (::getpid() % 20000);
    std::string serve = "openssl s_server -quiet -accept " + std::to_string(port) + " -key " + key + " -cert " +
                        crt + " >/dev/null 2>&1 & echo $! > " + dir.file("pid");
    ASSERT_EQ(std::system(serve.c_str()), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    SiteInfo::Report r = SiteInfo::fetchCertificate("localhost", port, 5000);
    std::system(("kill $(cat " + dir.file("pid") + ") 2>/dev/null").c_str());
    ASSERT_TRUE(r.connected) << r.problem;
    EXPECT_FALSE(r.trusted);   // self-signed: no trusted root
    EXPECT_FALSE(r.problem.empty());
    ASSERT_FALSE(r.chain.empty());
    EXPECT_EQ(r.chain[0].commonName, "localhost");
    EXPECT_EQ(r.chain[0].issuerName, "Zepra Test");
    EXPECT_GE(r.chain[0].daysLeft, 28);
    EXPECT_EQ(r.chain[0].altNames, std::vector<std::string>{"localhost"});
    EXPECT_EQ(r.chain[0].keyType, "RSA 2048");
    EXPECT_EQ(r.chain[0].sha256.size(), 95u);   // 32 bytes as AA:BB:…
    EXPECT_FALSE(r.protocol.empty());
}

// ---------------------------------------------------------------------------
// Session (crash recovery)
// ---------------------------------------------------------------------------

TEST(Session, RoundTripsTabsTitlesAndTheCleanFlag) {
    UserData::Session s;
    s.cleanExit = false;
    s.activeIndex = 1;
    s.tabs = {{"https://example.com/a?q=1", "A\ttab"}, {"https://example.org/", "Line\nbreak"}};
    UserData::Session back = UserData::Session::parse(s.serialize());
    EXPECT_FALSE(back.cleanExit);
    EXPECT_EQ(back.activeIndex, 1u);
    ASSERT_EQ(back.tabs.size(), 2u);
    EXPECT_EQ(back.tabs[0].url, "https://example.com/a?q=1");
    EXPECT_EQ(back.tabs[0].title, "A tab");       // titles are kept on one line
    EXPECT_EQ(back.tabs[1].title, "Line break");
    s.cleanExit = true;
    EXPECT_TRUE(UserData::Session::parse(s.serialize()).cleanExit);
}

TEST(Session, KeepsWhichTabsArePinned) {
    UserData::Session s;
    s.tabs.resize(2);
    s.tabs[0].url = "https://pinned.example/";
    s.tabs[0].pinned = true;
    s.tabs[1].url = "https://plain.example/";
    UserData::Session back = UserData::Session::parse(s.serialize());
    ASSERT_EQ(back.tabs.size(), 2u);
    EXPECT_TRUE(back.tabs[0].pinned);
    EXPECT_FALSE(back.tabs[1].pinned);
    EXPECT_TRUE(back.restorable().tabs[0].pinned);
}

TEST(Settings, GlassAndMotionAreOnUntilTurnedOff) {
    EXPECT_TRUE(UserData::Settings::parse("").glassEffects);
    EXPECT_TRUE(UserData::Settings::parse("").smoothMotion);
    UserData::Settings s;
    s.glassEffects = false;
    s.smoothMotion = false;
    UserData::Settings back = UserData::Settings::parse(s.serialize());
    EXPECT_FALSE(back.glassEffects);
    EXPECT_FALSE(back.smoothMotion);
}

TEST(Session, MissingOrForeignFileIsCleanAndEmpty) {
    for (const char* text : {"", "garbage\n", "tab\thttps://x/\tx\n"}) {
        UserData::Session s = UserData::Session::parse(text);
        EXPECT_TRUE(s.cleanExit) << text;
        EXPECT_TRUE(s.tabs.empty()) << text;
    }
    // Cut off before its clean line: the run that wrote it did not finish
    EXPECT_FALSE(UserData::Session::parse("zepra-session\t1\n").cleanExit);
}

TEST(Session, RestorableSkipsStartAndBlankTabsAndFollowsTheActiveOne) {
    UserData::Session s;
    s.activeIndex = 2;
    s.tabs = {{"zepra://start", "New Tab"}, {"https://a.example/", "A"}, {"https://b.example/", "B"}, {"about:blank", ""}};
    UserData::Session r = s.restorable();
    ASSERT_EQ(r.tabs.size(), 2u);
    EXPECT_EQ(r.tabs[0].url, "https://a.example/");
    EXPECT_EQ(r.activeIndex, 1u);   // still B
    s.activeIndex = 0;              // the start page was active: the first restored tab is
    EXPECT_EQ(s.restorable().activeIndex, 0u);
}

TEST(Session, OffersTabsOnlyAfterAnUncleanExit) {
    TempDir dir;
    std::string session = dir.file("session.tsv"), restore = dir.file("session-restore.tsv");
    UserData::Session s;
    s.tabs = {{"https://a.example/", "A"}, {"zepra://start", "New Tab"}};

    // First run ever: nothing to offer
    EXPECT_TRUE(UserData::takeCrashedSession(session, restore).tabs.empty());

    // A clean exit: nothing to offer
    s.cleanExit = true;
    ASSERT_TRUE(s.save(session));
    EXPECT_TRUE(UserData::takeCrashedSession(session, restore).tabs.empty());

    // Killed while browsing: the web tabs are offered and kept aside
    s.cleanExit = false;
    ASSERT_TRUE(s.save(session));
    UserData::Session offer = UserData::takeCrashedSession(session, restore);
    ASSERT_EQ(offer.tabs.size(), 1u);
    EXPECT_EQ(offer.tabs[0].url, "https://a.example/");
    EXPECT_TRUE(fs::exists(restore));

    // The next run crashes too before the user answered, with only a start page
    // open: the earlier tabs are still offered
    UserData::Session startOnly;
    startOnly.tabs = {{"zepra://start", "New Tab"}};
    ASSERT_TRUE(startOnly.save(session));
    offer = UserData::takeCrashedSession(session, restore);
    ASSERT_EQ(offer.tabs.size(), 1u);
    EXPECT_EQ(offer.tabs[0].url, "https://a.example/");

    // Once the offer file is gone (restored, or a clean exit), nothing is offered
    fs::remove(restore);
    EXPECT_TRUE(UserData::takeCrashedSession(session, restore).tabs.empty());
}

// ---------------------------------------------------------------------------
// Crash log and problem report
// ---------------------------------------------------------------------------

TEST(CrashLogTests, WritesTheLogAndReplacesTheOneBefore) {
    TempDir dir;
    const std::string path = (dir.path / "crash.log").string();
    std::ofstream(path) << "an older and much longer crash log";
    CrashLog::setPath(path);
    CrashLog::begin();
    CrashLog::write("[FATAL] Signal: SIGSEGV\n");
    EXPECT_EQ(CrashLog::readLast(path), "[FATAL] Signal: SIGSEGV\n");
    CrashLog::setPath("");
}

TEST(CrashLogTests, NoCrashNoLog) {
    TempDir dir;
    EXPECT_EQ(CrashLog::readLast((dir.path / "crash.log").string()), "");
    CrashLog::Report report = CrashLog::problemReport("0.1.0-beta", "Ubuntu", "");
    EXPECT_EQ(report.url.rfind("https://github.com/ketiveezepra/Zepra/issues/new?title=", 0), 0u);
    EXPECT_NE(report.url.find("0.1.0-beta%20on%20Ubuntu"), std::string::npos);
    EXPECT_EQ(report.url.find("crash"), std::string::npos);
    EXPECT_TRUE(report.clipboard.empty());
}

TEST(CrashLogTests, ReportLeavesOutThePageAddressAndHomeFolder) {
    setEnv("HOME", "/home/someone");
    const std::string log = "[FATAL] Signal: SIGABRT\n[FATAL] Last URL: https://bank.example/?token=abc\n"
                            "/home/someone/zepra(main+0x1)\n";
    CrashLog::Report report = CrashLog::problemReport("0.1.0-beta", "Ubuntu", log);
    EXPECT_NE(report.url.find("SIGABRT"), std::string::npos);
    EXPECT_EQ(report.url.find("bank.example"), std::string::npos);
    EXPECT_EQ(report.url.find("someone"), std::string::npos);
}

TEST(CrashLogTests, LongLogGoesToTheClipboard) {
    const std::string log = "[FATAL] Last URL: https://private.example/\n" + std::string(20000, 'x') + "\n";
    CrashLog::Report report = CrashLog::problemReport("0.1.0-beta", "Ubuntu", log);
    EXPECT_LT(report.url.size(), 8000u);
    EXPECT_GE(report.clipboard.size(), 20000u);
    EXPECT_EQ(report.clipboard.find("private.example"), std::string::npos);
}
