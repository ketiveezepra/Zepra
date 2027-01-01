// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// NeolyxOS port, phase 1, on Linux: the OS layer, the DNS packet code, the
// software renderer, the headless platform and the NeolyxOS window backend
// (against the fake libnxwindow in nxwindow_mock.cpp).

#include "nxwindow_mock.h"

#include "../../source/neolyx/start_scene.h"
#include "nxgfx/soft/soft_context.h"
#include "platform/headless_soft.h"
#include "platform/neolyx/neolyx_keymap.h"
#include "platform/neolyx/neolyx_platform.h"
#include "zepra/os/dns_message.h"
#include "zepra/os/fs.h"
#include "zepra/os/memory.h"
#include "zepra/os/net.h"
#include "zepra/os/paths.h"
#include "zepra/os/random.h"
#include "zepra/os/thread.h"
#include "zepra/os/time.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <unistd.h>

using namespace NXRender;

const char* fakeNeolyxOsName();
int fakeNeolyxTaskOrder();

namespace {

std::string tempDir(const char* tag) {
    char buf[] = "/tmp/zepra-neolyx-XXXXXX";
    const char* d = mkdtemp(buf);
    return std::string(d ? d : "/tmp") + "/" + tag;
}

struct Rgb { int r, g, b; };
Rgb rgbAt(const Soft::Framebuffer& fb, int x, int y) {
    uint32_t p = fb.at(x, y);
    return {Soft::redOf(p), Soft::greenOf(p), Soft::blueOf(p)};
}
#define EXPECT_RGB(fb, x, y, R, G, B, TOL)                                        \
    do {                                                                          \
        Rgb c_ = rgbAt(fb, x, y);                                                 \
        EXPECT_NEAR(c_.r, R, TOL) << "red at " << (x) << "," << (y);              \
        EXPECT_NEAR(c_.g, G, TOL) << "green at " << (x) << "," << (y);            \
        EXPECT_NEAR(c_.b, B, TOL) << "blue at " << (x) << "," << (y);             \
    } while (0)

// ---------------------------------------------------------------- PPM I/O
bool readPpm(const std::string& path, int& w, int& h, std::vector<uint8_t>& rgb) {
    std::string data;
    if (!zepra::os::readFile(path, data)) return false;
    int maxv = 0, consumed = 0;
    if (std::sscanf(data.c_str(), "P6 %d %d %d%n", &w, &h, &maxv, &consumed) != 3 || maxv != 255) return false;
    size_t off = static_cast<size_t>(consumed) + 1;
    size_t need = static_cast<size_t>(w) * h * 3;
    if (data.size() < off + need) return false;
    rgb.assign(data.begin() + static_cast<long>(off), data.begin() + static_cast<long>(off + need));
    return true;
}

} // namespace

// ================================================================ OS layer

TEST(ZepraOs, DetectsNeolyxWithoutTreatingItAsLinux) {
    EXPECT_STREQ(fakeNeolyxOsName(), "NeolyxOS");
    EXPECT_STREQ(ZEPRA_OS_NAME, "Linux");
}

TEST(ZepraOs, SingleThreadTaskQueueRunsInlineAndInOrder) {
    // 1 (runInBackground fell back to the queue), 2, then 3 (posted by 2)
    EXPECT_EQ(fakeNeolyxTaskOrder(), 123);
}

TEST(ZepraOs, MultiThreadSpawnRuns) {
    zepra::os::TaskQueue queue;
    std::atomic<int> ran{0};
    zepra::os::runInBackground(queue, [&] { ran = 1; });
    for (int i = 0; i < 200 && ran == 0; i++) zepra::os::sleepMs(5);
    EXPECT_EQ(ran.load(), 1);
    EXPECT_TRUE(queue.empty());
}

TEST(ZepraOs, FilesRoundTrip) {
    std::string dir = tempDir("fs/a/b");
    ASSERT_TRUE(zepra::os::createDirectories(dir));
    EXPECT_TRUE(zepra::os::isDir(dir));
    std::string file = zepra::os::joinPath(dir, "f.txt");
    ASSERT_TRUE(zepra::os::writeFileAtomic(file, "hello\nneolyx"));
    EXPECT_FALSE(zepra::os::exists(file + ".tmp"));
    std::string back;
    ASSERT_TRUE(zepra::os::readFile(file, back));
    EXPECT_EQ(back, "hello\nneolyx");
    EXPECT_EQ(zepra::os::fileSize(file), 12);
    std::set<std::string> names;
    ASSERT_TRUE(zepra::os::listDir(dir, [&](const zepra::os::DirEntry& e) { names.insert(e.name); }));
    EXPECT_EQ(names, std::set<std::string>{"f.txt"});
    std::string moved = zepra::os::joinPath(dir, "g.txt");
    EXPECT_TRUE(zepra::os::rename(file, moved));
    EXPECT_TRUE(zepra::os::remove(moved));
    EXPECT_FALSE(zepra::os::exists(moved));
    EXPECT_EQ(zepra::os::fileSize(moved), -1);
    EXPECT_FALSE(zepra::os::readFile(moved, back));
}

TEST(ZepraOs, FindsTheRunningProgram) {
    const std::string path = zepra::os::executablePath();
    ASSERT_FALSE(path.empty());
    EXPECT_EQ(path[0], '/');
    EXPECT_TRUE(zepra::os::exists(path));
    EXPECT_NE(path.find("neolyx_port_tests"), std::string::npos);
}

TEST(ZepraOs, JoinPath) {
    EXPECT_EQ(zepra::os::joinPath("/a/", "/b"), "/a/b");
    EXPECT_EQ(zepra::os::joinPath("/a", "b"), "/a/b");
    EXPECT_EQ(zepra::os::joinPath("", "b"), "b");
}

TEST(ZepraOs, PathArgumentsOverrideDefaults) {
    const char* argv[] = {"zepra", "--profile=/tmp/p", "--font-dir=/tmp/fonts", "--user=../evil",
                          "https://example.com", "--frames-dir=x"};
    EXPECT_EQ(zepra::os::applyPathArguments(6, argv), 3);
    EXPECT_EQ(zepra::os::profileDir(), "/tmp/p");
    ASSERT_FALSE(zepra::os::fontDirs().empty());
    EXPECT_EQ(zepra::os::fontDirs().front(), "/tmp/fonts");
    EXPECT_EQ(zepra::os::detail::userName(), "");  // a path is not a user name
    zepra::os::setOverride(zepra::os::PathKind::Profile, "");
    zepra::os::setOverride(zepra::os::PathKind::FontDir, "");
    EXPECT_NE(zepra::os::profileDir(), "/tmp/p");
}

TEST(ZepraOs, TimeRandomMemory) {
    uint64_t a = zepra::os::monotonicMs();
    zepra::os::sleepMs(5);
    EXPECT_GE(zepra::os::monotonicMs(), a + 4);
    EXPECT_GT(zepra::os::unixSeconds(), 1700000000);

    uint8_t buf[32] = {};
    ASSERT_TRUE(zepra::os::hasSecureRandom());
    ASSERT_TRUE(zepra::os::randomBytes(buf, sizeof(buf)));
    int nonzero = 0;
    for (uint8_t b : buf) nonzero += b != 0;
    EXPECT_GT(nonzero, 20);

    size_t page = zepra::os::pageSize();
    EXPECT_GE(page, 4096u);
    auto* p = static_cast<uint8_t*>(zepra::os::reservePages(page + 1));
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % page, 0u);
    EXPECT_EQ(p[page], 0);
    p[page] = 7;
    zepra::os::releasePages(p, page + 1);

    auto info = zepra::os::memoryInfo();
    EXPECT_GT(info.totalBytes, 0u);
    EXPECT_GT(info.processBytes, 0u);

    uintptr_t lo = 0, hi = 0;
    ASSERT_TRUE(zepra::os::stackBounds(lo, hi));
    // The frame address, not a local's: ASan may move locals to a fake stack
    uintptr_t here = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    EXPECT_GT(here, lo);
    EXPECT_LT(here, hi);
}

TEST(ZepraOs, ParseIpv4) {
    zepra::os::Ipv4 ip;
    ASSERT_TRUE(zepra::os::parseIpv4("10.0.2.3", ip));
    EXPECT_EQ(ip.b[0], 10);
    EXPECT_EQ(ip.b[3], 3);
    EXPECT_TRUE(zepra::os::parseIpv4("255.255.255.255", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("256.1.1.1", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("1.2.3", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("1.2.3.4.5", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("01.2.3.4", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("1..3.4", ip));
    EXPECT_FALSE(zepra::os::parseIpv4("example.com", ip));
}

// ================================================================ DNS packets

namespace {
// A recorded answer for "example.com" A, id 0xBEEF: a CNAME to
// "www.example.net" (compressed) and two A records for it, plus an A record
// for an unrelated name that must be ignored
std::vector<uint8_t> recordedAnswer() {
    std::vector<uint8_t> p = {
        0xBE, 0xEF, 0x81, 0x80, 0x00, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00,
        // question: example.com A IN (offset 12)
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01,
        // answer 1: pointer to 12, CNAME, IN, ttl 300, rdlength 17: www.example.net
        0xC0, 0x0C, 0x00, 0x05, 0x00, 0x01, 0x00, 0x00, 0x01, 0x2C, 0x00, 0x11,
        3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'n', 'e', 't', 0,
    };
    // offset of "www.example.net" = 12 + 17 + 12 = 41
    const uint8_t a1[] = {0xC0, 41, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 93, 184, 216, 34};
    const uint8_t a2[] = {0xC0, 41, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 93, 184, 216, 35};
    // an A record for "evil" (not in the chain)
    const uint8_t a3[] = {4, 'e', 'v', 'i', 'l', 0, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 6, 6, 6, 6};
    p.insert(p.end(), a1, a1 + sizeof(a1));
    p.insert(p.end(), a2, a2 + sizeof(a2));
    p.insert(p.end(), a3, a3 + sizeof(a3));
    return p;
}
}

TEST(DnsMessage, BuildsQuery) {
    std::vector<uint8_t> q;
    ASSERT_TRUE(zepra::os::dns::buildQuery("Example.COM.", 0x1234, q));
    const std::vector<uint8_t> expected = {
        0x12, 0x34, 0x01, 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0,
        7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0x00, 0x01, 0x00, 0x01,
    };
    EXPECT_EQ(q, expected);
    EXPECT_FALSE(zepra::os::dns::buildQuery("", 1, q));
    EXPECT_FALSE(zepra::os::dns::buildQuery("a..b", 1, q));
    EXPECT_FALSE(zepra::os::dns::buildQuery(std::string(64, 'a') + ".com", 1, q));
    EXPECT_FALSE(zepra::os::dns::buildQuery("bad host.com", 1, q));
    EXPECT_FALSE(zepra::os::dns::buildQuery(std::string("evil\0.com", 9), 1, q));
}

TEST(DnsMessage, ParsesRecordedAnswerFollowingCname) {
    auto p = recordedAnswer();
    zepra::os::dns::Answer a;
    ASSERT_TRUE(zepra::os::dns::parseResponse(p.data(), p.size(), 0xBEEF, "example.com", a));
    EXPECT_EQ(a.rcode, 0);
    ASSERT_EQ(a.addresses.size(), 2u);
    EXPECT_EQ(a.addresses[0][3], 34);
    EXPECT_EQ(a.addresses[1][3], 35);
    EXPECT_EQ(a.ttls[0], 60u);
}

TEST(DnsMessage, RejectsWrongIdQuestionAndQueries) {
    auto p = recordedAnswer();
    zepra::os::dns::Answer a;
    EXPECT_FALSE(zepra::os::dns::parseResponse(p.data(), p.size(), 0xBEEE, "example.com", a));
    EXPECT_FALSE(zepra::os::dns::parseResponse(p.data(), p.size(), 0xBEEF, "example.org", a));
    auto q = p;
    q[2] &= 0x7F;  // a query, not a response
    EXPECT_FALSE(zepra::os::dns::parseResponse(q.data(), q.size(), 0xBEEF, "example.com", a));
}

TEST(DnsMessage, NxDomainParsesWithoutAddresses) {
    auto p = recordedAnswer();
    p[3] = 0x83;  // rcode 3
    zepra::os::dns::Answer a;
    ASSERT_TRUE(zepra::os::dns::parseResponse(p.data(), p.size(), 0xBEEF, "example.com", a));
    EXPECT_EQ(a.rcode, 3);
    EXPECT_TRUE(a.addresses.empty());
}

TEST(DnsMessage, HostilePacketsNeverReadOutOfBounds) {
    auto p = recordedAnswer();
    zepra::os::dns::Answer a;
    // Every truncation
    for (size_t n = 0; n < p.size(); n++) {
        std::vector<uint8_t> t(p.begin(), p.begin() + static_cast<long>(n));
        zepra::os::dns::parseResponse(t.data(), t.size(), 0xBEEF, "example.com", a);
    }
    // A forward/self pointer loop in the answer name
    auto loop = p;
    loop[29] = 0xC0;
    loop[30] = 29;
    EXPECT_FALSE(zepra::os::dns::parseResponse(loop.data(), loop.size(), 0xBEEF, "example.com", a));
    // Random mutations (deterministic seed), run under ASan in CI
    uint32_t seed = 12345;
    for (int i = 0; i < 20000; i++) {
        auto m = p;
        for (int k = 0; k < 4; k++) {
            seed = seed * 1103515245u + 12345u;
            m[(seed >> 8) % m.size()] = static_cast<uint8_t>(seed >> 16);
        }
        zepra::os::dns::parseResponse(m.data(), m.size(), 0xBEEF, "example.com", a);
        for (const auto& addr : a.addresses) (void)addr;
    }
    SUCCEED();
}

// ================================================================ software renderer

TEST(SoftContext, FillsClipsAndBlends) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(100, 80));
    ctx.beginFrame();
    ctx.clear(Color(255, 255, 255));
    ctx.fillRect(Rect(10, 10, 20, 20), Color(255, 0, 0));
    ctx.pushClip(Rect(50, 0, 10, 80));
    ctx.fillRect(Rect(40, 40, 40, 10), Color(0, 0, 255));
    ctx.popClip();
    ctx.fillRect(Rect(10, 60, 20, 10), Color(0, 255, 0, 128));  // half-transparent green on white
    ctx.endFrame();
    auto fb = ctx.framebuffer();
    EXPECT_RGB(fb, 20, 20, 255, 0, 0, 0);
    EXPECT_RGB(fb, 9, 20, 255, 255, 255, 0);
    EXPECT_RGB(fb, 30, 20, 255, 255, 255, 0);  // right edge is exclusive
    EXPECT_RGB(fb, 55, 45, 0, 0, 255, 0);
    EXPECT_RGB(fb, 45, 45, 255, 255, 255, 0);  // clipped away
    EXPECT_RGB(fb, 65, 45, 255, 255, 255, 0);
    EXPECT_RGB(fb, 20, 65, 127, 255, 127, 2);
}

TEST(SoftContext, TransformsAndAntialiasing) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(64, 64));
    ctx.beginFrame();
    ctx.clear(Color(0, 0, 0));
    ctx.pushTransform();
    ctx.translate(10, 10);
    ctx.scale(2, 2);
    ctx.fillRect(Rect(0, 0, 5, 5), Color(255, 255, 255));  // device 10..20
    ctx.popTransform();
    ctx.fillRect(Rect(30.5f, 30, 4, 4), Color(255, 255, 255));  // half-covered left column
    ctx.endFrame();
    auto fb = ctx.framebuffer();
    EXPECT_RGB(fb, 15, 15, 255, 255, 255, 0);
    EXPECT_RGB(fb, 20, 15, 0, 0, 0, 0);
    EXPECT_RGB(fb, 30, 31, 128, 128, 128, 2);
    EXPECT_RGB(fb, 32, 31, 255, 255, 255, 0);
}

TEST(SoftContext, RotatedClipUsesMask) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(64, 64));
    ctx.beginFrame();
    ctx.clear(Color(0, 0, 0));
    ctx.pushTransform();
    ctx.translate(32, 32);
    ctx.rotate(0.785398f);  // 45 degrees: a diamond
    ctx.pushClip(Rect(-10, -10, 20, 20));
    ctx.popTransform();
    ctx.fillRect(Rect(0, 0, 64, 64), Color(255, 0, 0));
    ctx.popClip();
    ctx.endFrame();
    auto fb = ctx.framebuffer();
    EXPECT_RGB(fb, 32, 32, 255, 0, 0, 0);  // centre
    EXPECT_RGB(fb, 32, 20, 255, 0, 0, 0);  // top point of the diamond (half-diagonal 14)
    EXPECT_RGB(fb, 22, 22, 0, 0, 0, 0);    // the corner of the bounding box is outside
}

TEST(SoftContext, ReadPixelsMatchesGlOrientation) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(4, 4));
    ctx.beginFrame();
    ctx.clear(Color(0, 0, 0));
    ctx.fillRect(Rect(0, 0, 4, 1), Color(255, 0, 0));  // top row
    std::vector<uint8_t> rgb;
    ASSERT_TRUE(ctx.readPixels(0, 0, 4, 4, rgb));
    // GL: the first row returned is the bottom one
    EXPECT_EQ(rgb[0], 0);
    EXPECT_EQ(rgb[(3 * 4) * 3 + 0], 255);
}

TEST(SoftContext, DamageCoversWhatWasDrawn) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(200, 100));
    std::vector<Soft::IntRect> damage;
    ctx.takeDamage(damage);
    ASSERT_EQ(damage.size(), 1u);  // the first frame is everything
    EXPECT_EQ(damage[0].area(), 200 * 100);
    ctx.beginFrame();
    ctx.fillRect(Rect(10, 10, 5, 5), Color(1, 2, 3));
    ctx.drawText("hi", 100, 50, Color(0, 0, 0), 16);
    ctx.endFrame();
    ctx.takeDamage(damage);
    ASSERT_EQ(damage.size(), 2u);
    EXPECT_EQ(damage[0].x, 10);
    EXPECT_EQ(damage[0].w, 5);
    EXPECT_GE(damage[1].x, 100);
    ctx.takeDamage(damage);
    EXPECT_TRUE(damage.empty());
}

TEST(SoftContext, MergeDamageKeepsCoverage) {
    std::vector<Soft::IntRect> rects;
    for (int i = 0; i < 40; i++) rects.push_back({i * 10, (i % 5) * 7, 4, 4});
    auto before = rects;
    Soft::mergeDamage(rects, 16);
    EXPECT_EQ(rects.size(), 16u);
    for (const auto& r : before) {
        bool covered = false;
        for (const auto& m : rects) covered = covered || r.intersect(m).area() == r.area();
        EXPECT_TRUE(covered);
    }
}

TEST(SoftContext, TextMeasuresAndDraws) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(120, 40));
    Size s = ctx.measureText("abc", 16);
    EXPECT_FLOAT_EQ(s.width, 36);  // 3 cells of 6 px at scale 2
    ctx.beginFrame();
    ctx.clear(Color(255, 255, 255));
    ctx.drawText("H\xC3\xA9", 2, 2, Color(0, 0, 0), 16);  // UTF-8 e-acute: one box glyph
    ctx.endFrame();
    auto fb = ctx.framebuffer();
    // 'H' column 0 is fully lit (0x7F): x 2..3, rows 2..15
    EXPECT_RGB(fb, 2, 4, 0, 0, 0, 0);
    EXPECT_RGB(fb, 2, 14, 0, 0, 0, 0);
    // the box of the second character starts at 2 + 12
    EXPECT_RGB(fb, 14, 3, 0, 0, 0, 0);
    // nothing after two characters
    EXPECT_RGB(fb, 40, 8, 255, 255, 255, 0);
}

TEST(SoftContext, StartSceneMatchesExpectedPixels) {
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(Zepra::Neolyx::kSceneWidth, Zepra::Neolyx::kSceneHeight));
    Zepra::Neolyx::drawStartScene(ctx, "file:///test");
    EXPECT_EQ(Zepra::Neolyx::verifyStartScene(ctx.framebuffer()), "");
}

TEST(SoftContext, GoldenImage) {
    // A small fixed scene compared with test/neolyx/golden/soft_scene.ppm,
    // 2 per channel allowed. ZEPRA_UPDATE_GOLDEN=1 rewrites the file.
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(160, 100));
    ctx.beginFrame();
    ctx.clear(Color(250, 250, 250));
    ctx.fillRectGradient(Rect(0, 0, 160, 30), Color(0x63, 0x66, 0xF1), Color(0xEC, 0x48, 0x99), true);
    ctx.fillRoundedRect(Rect(10, 40, 60, 30), Color(0x22, 0xC5, 0x5E), 8);
    ctx.strokeCircle(115, 55, 18, Color(0x1E, 0x29, 0x3B), 3);
    ctx.fillPath({Point(90, 95), Point(140, 95), Point(115, 75)}, Color(0xEF, 0x44, 0x44));
    ctx.drawText("Zepra", 12, 78, Color(0x1E, 0x29, 0x3B), 16);
    ctx.drawLine(0, 99.5f, 160, 99.5f, Color(0, 0, 0), 1);
    ctx.endFrame();
    auto fb = ctx.framebuffer();

    const std::string golden = std::string(ZEPRA_TEST_SOURCE_DIR) + "/neolyx/golden/soft_scene.ppm";
    if (std::getenv("ZEPRA_UPDATE_GOLDEN")) {
        ASSERT_TRUE(Soft::writePpm(fb, golden.c_str()));
    }
    int w = 0, h = 0;
    std::vector<uint8_t> rgb;
    ASSERT_TRUE(readPpm(golden, w, h, rgb)) << golden;
    ASSERT_EQ(w, 160);
    ASSERT_EQ(h, 100);
    int bad = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            Rgb c = rgbAt(fb, x, y);
            const uint8_t* g = &rgb[(static_cast<size_t>(y) * w + x) * 3];
            if (std::abs(c.r - g[0]) > 2 || std::abs(c.g - g[1]) > 2 || std::abs(c.b - g[2]) > 2) bad++;
        }
    }
    EXPECT_EQ(bad, 0) << "pixels differing from " << golden;
}

// ================================================================ headless platform

TEST(HeadlessPlatform, WritesFramesAndReplaysScript) {
    std::vector<Event> got;
    uint64_t fakeNow = 1000;
    HeadlessPlatform::Options opts;
    opts.framesDir = tempDir("frames");
    HeadlessPlatform hp([&](const Event& e) { got.push_back(e); }, opts, [&] { return fakeNow; });
    ASSERT_TRUE(hp.init(32, 16, "t"));
    std::string err;
    ASSERT_TRUE(hp.loadScript("# comment\n"
                              "0 resize 64 32\n"
                              "5 down 3 4 right\n"
                              "5 key L ctrl\n"
                              "20 text hello world\n"
                              "30 close\n", &err)) << err;
    EXPECT_FALSE(hp.loadScript("x resize\n", &err));
    EXPECT_NE(err.find("line 1"), std::string::npos);
    ASSERT_TRUE(hp.loadScript("0 resize 64 32\n5 down 3 4 right\n5 key L ctrl\n20 text hello world\n30 close\n", &err));

    hp.pollEvents();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].type, EventType::Resize);
    EXPECT_EQ(hp.width(), 64);
    fakeNow += 10;
    hp.waitForEventsEx(0);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[1].type, EventType::MouseDown);
    EXPECT_EQ(got[1].mouse.button, MouseButton::Right);
    EXPECT_EQ(got[2].key.key, KeyCode::L);
    EXPECT_TRUE(got[2].key.modifiers.ctrl);
    fakeNow += 100;
    hp.pollEvents();
    ASSERT_EQ(got.size(), 5u);
    EXPECT_EQ(got[3].textInput, "hello world");
    EXPECT_EQ(got[4].type, EventType::Close);
    EXPECT_TRUE(hp.scriptDone());

    SoftContext ctx;
    ASSERT_TRUE(ctx.init(8, 4));
    ctx.beginFrame();
    ctx.clear(Color(10, 20, 30));
    ctx.endFrame();
    ASSERT_TRUE(hp.presentSoftware(ctx.framebuffer(), nullptr, 0));
    EXPECT_EQ(hp.framesPresented(), 1);
    int w, h;
    std::vector<uint8_t> rgb;
    ASSERT_TRUE(readPpm(hp.lastFramePath(), w, h, rgb));
    EXPECT_EQ(w, 8);
    EXPECT_EQ(h, 4);
    EXPECT_EQ(rgb[0], 10);
    EXPECT_EQ(rgb[1], 20);
    EXPECT_EQ(rgb[2], 30);
}

// ================================================================ NeolyxOS backend

namespace {
struct NeolyxFixture : ::testing::Test {
    std::vector<Event> events;
    std::unique_ptr<NeolyxPlatform> platform;
    void SetUp() override {
        nxwmock::reset();
        platform = std::make_unique<NeolyxPlatform>([this](const Event& e) { events.push_back(e); });
    }
    void TearDown() override { platform.reset(); }
};
}

TEST(NeolyxKeymap, ScancodesAndText) {
    using Neolyx::keyFromScancode;
    EXPECT_EQ(keyFromScancode(0x48, 0), KeyCode::Up);
    EXPECT_EQ(keyFromScancode(0x50, 0), KeyCode::Down);
    EXPECT_EQ(keyFromScancode(0x4B, 0), KeyCode::Left);
    EXPECT_EQ(keyFromScancode(0x4D, 0), KeyCode::Right);
    EXPECT_EQ(keyFromScancode(0x47, 0), KeyCode::Home);
    EXPECT_EQ(keyFromScancode(0x4F, 0), KeyCode::End);
    EXPECT_EQ(keyFromScancode(0x49, 0), KeyCode::PageUp);
    EXPECT_EQ(keyFromScancode(0x51, 0), KeyCode::PageDown);
    EXPECT_EQ(keyFromScancode(0x52, 0), KeyCode::Insert);
    EXPECT_EQ(keyFromScancode(0x53, 0), KeyCode::Delete);
    EXPECT_EQ(keyFromScancode(0x48, '8'), KeyCode::Num8);  // keypad 8 with Num Lock
    EXPECT_EQ(keyFromScancode(0x26, 'l'), KeyCode::L);
    EXPECT_EQ(keyFromScancode(0x26, 0x0C), KeyCode::L);    // Ctrl+L gives a control code
    EXPECT_EQ(keyFromScancode(0x10, 'a'), KeyCode::A);     // AZERTY: the character wins
    EXPECT_EQ(keyFromScancode(0x1C, '\n'), KeyCode::Enter);
    EXPECT_EQ(keyFromScancode(0x0E, 0x08), KeyCode::Backspace);
    EXPECT_EQ(keyFromScancode(0x01, 0x1B), KeyCode::Escape);
    EXPECT_EQ(keyFromScancode(0x3B, 0), KeyCode::F1);
    EXPECT_EQ(keyFromScancode(0x44, 0), KeyCode::F10);
    EXPECT_EQ(keyFromScancode(0x58, 0), KeyCode::F12);
    EXPECT_EQ(keyFromScancode(0x2A, 0), KeyCode::Shift);
    EXPECT_EQ(keyFromScancode(0x02, '!'), KeyCode::Num1);  // Shift+1 by position
    EXPECT_EQ(Neolyx::textFromKey('a', 0), "a");
    EXPECT_EQ(Neolyx::textFromKey('A', NXW_MOD_SHIFT), "A");
    EXPECT_EQ(Neolyx::textFromKey('l', NXW_MOD_CTRL), "");
    EXPECT_EQ(Neolyx::textFromKey(0, 0), "");
    Modifiers m = Neolyx::modifiersFrom(NXW_MOD_SHIFT | NXW_MOD_NX);
    EXPECT_TRUE(m.shift);
    EXPECT_TRUE(m.meta);
    EXPECT_FALSE(m.ctrl);
}

TEST_F(NeolyxFixture, InitCreatesClampedWindow) {
    nxwmock::state().info.max_size = 512;
    ASSERT_TRUE(platform->init(800, 300, "Zepra - a title that is much longer than sixty-three bytes, cut at a char"));
    EXPECT_EQ(nxwmock::state().width, 512u);
    EXPECT_EQ(nxwmock::state().height, 300u);
    EXPECT_LT(nxwmock::state().title.size(), static_cast<size_t>(NXW_TITLE_MAX));
    EXPECT_EQ(platform->width(), 512);
    EXPECT_TRUE(platform->focused());
    platform->setTitle("Page");
    EXPECT_EQ(nxwmock::state().title, "Page");
}

TEST_F(NeolyxFixture, InitFailsWithoutWindowServer) {
    nxwmock::state().connectResult = -NXW_ENOENT;
    EXPECT_FALSE(platform->init(100, 100, "x"));
    EXPECT_FALSE(platform->connected());
}

TEST_F(NeolyxFixture, PresentCopiesDamageAndDefersWhileBusy) {
    ASSERT_TRUE(platform->init(100, 50, "x"));
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(100, 50));
    std::vector<Soft::IntRect> damage;

    ctx.beginFrame();
    ctx.clear(Color(255, 0, 0));
    ctx.endFrame();
    ctx.takeDamage(damage);
    ASSERT_TRUE(platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size())));
    ASSERT_EQ(nxwmock::state().commits.size(), 1u);
    EXPECT_TRUE(nxwmock::state().commits[0].rects.empty());  // first buffer: whole commit
    EXPECT_EQ(nxwmock::pixel(50, 25), 0x00FF0000u);
    EXPECT_FALSE(platform->framePending());

    // Busy: the next present is remembered, not dropped
    ctx.beginFrame();
    ctx.fillRect(Rect(10, 10, 5, 5), Color(0, 0, 255));
    ctx.endFrame();
    ctx.takeDamage(damage);
    platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()));
    EXPECT_TRUE(platform->framePending());
    EXPECT_EQ(nxwmock::state().commits.size(), 1u);
    EXPECT_EQ(nxwmock::state().busyRefusals, 1);

    // Another frame while still busy: damage accumulates
    ctx.beginFrame();
    ctx.fillRect(Rect(80, 30, 4, 4), Color(0, 255, 0));
    ctx.endFrame();
    ctx.takeDamage(damage);
    platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()));

    // FRAME: the pending frame goes out with both rectangles
    nxwmock::pushFrameDone();
    platform->pollEvents();
    EXPECT_FALSE(platform->framePending());
    ASSERT_EQ(nxwmock::state().commits.size(), 2u);
    const auto& rects = nxwmock::state().commits[1].rects;
    ASSERT_EQ(rects.size(), 2u);
    EXPECT_EQ(rects[0].x, 10);
    EXPECT_EQ(rects[0].w, 5u);
    EXPECT_EQ(rects[1].x, 80);
    EXPECT_EQ(nxwmock::pixel(12, 12), 0x000000FFu);
    EXPECT_EQ(nxwmock::pixel(81, 31), 0x0000FF00u);
    EXPECT_EQ(nxwmock::pixel(50, 25), 0x00FF0000u);  // kept from the first frame
}

TEST_F(NeolyxFixture, MoreThanSixteenDamageRectsAreMerged) {
    ASSERT_TRUE(platform->init(400, 100, "x"));
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(400, 100));
    std::vector<Soft::IntRect> damage;
    ctx.takeDamage(damage);
    platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()));
    nxwmock::pushFrameDone();
    platform->pollEvents();

    ctx.beginFrame();
    for (int i = 0; i < 30; i++) ctx.fillRect(Rect(i * 13.0f, (i % 3) * 30.0f, 3, 3), Color(9, 9, 9));
    ctx.endFrame();
    ctx.takeDamage(damage);
    ASSERT_EQ(damage.size(), 30u);
    platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()));
    ASSERT_EQ(nxwmock::state().commits.size(), 2u);
    EXPECT_LE(nxwmock::state().commits[1].rects.size(), static_cast<size_t>(NXW_DAMAGE_MAX));
    for (int i = 0; i < 30; i++) EXPECT_EQ(nxwmock::pixel(i * 13 + 1, (i % 3) * 30 + 1), 0x00090909u);
}

TEST_F(NeolyxFixture, ConfigureResizesAndRepaintsFully) {
    ASSERT_TRUE(platform->init(100, 50, "x"));
    nxwmock::pushConfigure(200, 120, NXW_STATE_ACTIVE);
    platform->pollEvents();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].type, EventType::Resize);
    EXPECT_EQ(events[0].window.width, 200);
    EXPECT_EQ(events[0].window.height, 120);

    // The app redraws at the new size; the new buffer is copied whole
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(200, 120));
    ctx.beginFrame();
    ctx.clear(Color(0, 0, 0));
    ctx.fillRect(Rect(190, 110, 10, 10), Color(255, 255, 255));
    ctx.endFrame();
    std::vector<Soft::IntRect> damage;
    ctx.takeDamage(damage);
    platform->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()));
    ASSERT_EQ(nxwmock::state().commits.size(), 1u);
    EXPECT_TRUE(nxwmock::state().commits[0].rects.empty());
    EXPECT_EQ(nxwmock::pixel(195, 115), 0x00FFFFFFu);
}

TEST_F(NeolyxFixture, FocusBlurCloseAndDisconnect) {
    ASSERT_TRUE(platform->init(100, 50, "x"));
    nxwmock::pushConfigure(100, 50, 0);                 // lost focus, same size
    nxwmock::pushConfigure(100, 50, NXW_STATE_ACTIVE);  // back
    nxwmock::pushSimple(NXW_EV_CLOSE);
    nxwmock::pushSimple(NXW_EV_DISCONNECTED);
    platform->pollEvents();
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[0].type, EventType::Blur);
    EXPECT_EQ(events[1].type, EventType::Focus);
    EXPECT_EQ(events[2].type, EventType::Close);
    EXPECT_EQ(events[3].type, EventType::Close);
    EXPECT_FALSE(platform->connected());
    SoftContext ctx;
    ASSERT_TRUE(ctx.init(10, 10));
    EXPECT_FALSE(platform->presentSoftware(ctx.framebuffer(), nullptr, 0));
}

TEST_F(NeolyxFixture, PointerButtonsAreDiffed) {
    ASSERT_TRUE(platform->init(100, 50, "x"));
    nxwmock::pushPointer(NXW_PTR_MOTION, 5, 6, 0);
    nxwmock::pushPointer(NXW_PTR_BUTTON, 5, 6, NXW_BUTTON_LEFT);
    nxwmock::pushPointer(NXW_PTR_BUTTON, 5, 6, NXW_BUTTON_LEFT | NXW_BUTTON_RIGHT);
    nxwmock::pushPointer(NXW_PTR_BUTTON, 7, 8, 0);
    nxwmock::pushPointer(NXW_PTR_WHEEL, 7, 8, 0, 2);
    nxwmock::pushKey(0x2A, 0, true, NXW_MOD_SHIFT);
    nxwmock::pushPointer(NXW_PTR_BUTTON, 7, 8, NXW_BUTTON_MIDDLE);
    platform->pollEvents();
    std::vector<std::pair<EventType, MouseButton>> seq;
    for (const auto& e : events) {
        if (e.isMouse()) seq.push_back({e.type, e.mouse.button});
    }
    const std::vector<std::pair<EventType, MouseButton>> expected = {
        {EventType::MouseMove, MouseButton::None},
        {EventType::MouseDown, MouseButton::Left},
        {EventType::MouseDown, MouseButton::Right},
        {EventType::MouseUp, MouseButton::Left},
        {EventType::MouseUp, MouseButton::Right},
        {EventType::MouseWheel, MouseButton::None},
        {EventType::MouseDown, MouseButton::Middle},
    };
    EXPECT_EQ(seq, expected);
    // Wheel: 2 notches toward the end is -2 in NXRender (down)
    for (const auto& e : events) {
        if (e.type == EventType::MouseWheel) EXPECT_FLOAT_EQ(e.mouse.wheelDelta, -2.0f);
    }
    // Shift held from the key event applies to the next click
    EXPECT_TRUE(events.back().mouse.modifiers.shift);
    EXPECT_FLOAT_EQ(events.back().mouse.x, 7.0f);
}

TEST_F(NeolyxFixture, KeysCarryTypedText) {
    ASSERT_TRUE(platform->init(100, 50, "x"));
    nxwmock::pushKey(0x1E, 'a', true, 0);
    nxwmock::pushKey(0x1E, 'a', false, 0);
    nxwmock::pushKey(0x26, 0x0C, true, NXW_MOD_CTRL);
    nxwmock::pushKey(0x48, 0, true, 0);
    platform->pollEvents();
    ASSERT_EQ(events.size(), 4u);
    EXPECT_EQ(events[0].type, EventType::KeyDown);
    EXPECT_EQ(events[0].key.key, KeyCode::A);
    EXPECT_EQ(events[0].textInput, "a");
    EXPECT_EQ(events[1].type, EventType::KeyUp);
    EXPECT_EQ(events[1].textInput, "");
    EXPECT_EQ(events[2].key.key, KeyCode::L);
    EXPECT_TRUE(events[2].key.modifiers.ctrl);
    EXPECT_EQ(events[2].textInput, "");
    EXPECT_EQ(events[3].key.key, KeyCode::Up);
}
