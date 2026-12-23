// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
// Site icons: ICO parsing (embedded PNG, 32-bit and masked BMP entries),
// choosing a <link rel=icon>, the memory and disk cache, and the UTF-8-safe
// cutting of titles to a width.

#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "stb_image.h"

#include "favicons.hpp"
#include "text_fit.hpp"

namespace FI = ZepraBrowser::Favicons;
namespace TF = ZepraBrowser::TextFit;

namespace {

void put16(std::string& s, uint16_t v) {
    s += (char)(v & 0xFF);
    s += (char)(v >> 8);
}
void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; i++) s += (char)((v >> (8 * i)) & 0xFF);
}

FI::Image solid(int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    FI::Image img;
    img.width = w;
    img.height = h;
    for (int i = 0; i < w * h; i++) {
        img.rgba.push_back(r);
        img.rgba.push_back(g);
        img.rgba.push_back(b);
        img.rgba.push_back(a);
    }
    return img;
}

struct IcoImage {
    int w, h, bpp;
    std::string bytes;
};

/// An ICO file holding the given images (PNG or DIB bytes)
std::string makeIco(const std::vector<IcoImage>& images) {
    std::string out;
    put16(out, 0);
    put16(out, 1);
    put16(out, (uint16_t)images.size());
    uint32_t offset = 6 + 16 * (uint32_t)images.size();
    for (const IcoImage& im : images) {
        out += (char)(im.w >= 256 ? 0 : im.w);
        out += (char)(im.h >= 256 ? 0 : im.h);
        out += (char)0;
        out += (char)0;
        put16(out, 1);
        put16(out, (uint16_t)im.bpp);
        put32(out, (uint32_t)im.bytes.size());
        put32(out, offset);
        offset += (uint32_t)im.bytes.size();
    }
    for (const IcoImage& im : images) out += im.bytes;
    return out;
}

/// A BITMAPINFOHEADER DIB, bottom-up, with an AND mask. `pixel(x, y)` gives
/// RGBA for image row y (0 = top); `masked(x, y)` sets the mask bit.
std::string makeDib(int w, int h, int bpp, const std::function<uint32_t(int, int)>& pixel,
                    const std::function<bool(int, int)>& masked) {
    std::string out;
    put32(out, 40);
    put32(out, (uint32_t)w);
    put32(out, (uint32_t)(h * 2));
    put16(out, 1);
    put16(out, (uint16_t)bpp);
    put32(out, 0);   // BI_RGB
    put32(out, 0);
    put32(out, 0);
    put32(out, 0);
    put32(out, bpp == 1 ? 2 : 0);
    put32(out, 0);
    if (bpp == 1) {
        put32(out, 0x00000000);   // index 0: black
        put32(out, 0x00FFFFFF);   // index 1: white
    }
    const size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
    for (int row = 0; row < h; row++) {
        int y = h - 1 - row;
        std::string line(stride, '\0');
        for (int x = 0; x < w; x++) {
            uint32_t p = pixel(x, y);
            uint8_t r = p >> 24, g = p >> 16, b = p >> 8, a = p;
            if (bpp == 32) {
                line[x * 4] = (char)b; line[x * 4 + 1] = (char)g; line[x * 4 + 2] = (char)r; line[x * 4 + 3] = (char)a;
            } else if (bpp == 24) {
                line[x * 3] = (char)b; line[x * 3 + 1] = (char)g; line[x * 3 + 2] = (char)r;
            } else if (bpp == 1) {
                if (r > 127) line[x / 8] = (char)(line[x / 8] | (0x80 >> (x % 8)));
            }
        }
        out += line;
    }
    const size_t maskStride = (((size_t)w + 31) / 32) * 4;
    for (int row = 0; row < h; row++) {
        int y = h - 1 - row;
        std::string line(maskStride, '\0');
        for (int x = 0; x < w; x++) {
            if (masked(x, y)) line[x / 8] = (char)(line[x / 8] | (0x80 >> (x % 8)));
        }
        out += line;
    }
    return out;
}

const uint8_t* bytesOf(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }

const uint8_t* px(const FI::Image& img, int x, int y) { return &img.rgba[((size_t)y * img.width + x) * 4]; }

/// Width in "pixels": 10 per code point (so the tests know where cuts land)
float codepointWidth(const std::string& s) {
    float w = 0;
    for (size_t i = 0; i < s.size(); i = TF::nextBoundary(s, i)) w += 10;
    return w;
}

bool strictlyValidUtf8(const std::string& s) {
    for (size_t i = 0; i < s.size();) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!len || i + len > s.size()) return false;
        for (size_t k = 1; k < len; k++) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

} // namespace

// -- ICO ------------------------------------------------------------------------------

TEST(FaviconIco, EmbeddedPngDecodes) {
    std::string png = FI::encodePng(solid(32, 32, 10, 200, 30, 255));
    ASSERT_FALSE(png.empty());
    std::string ico = makeIco({{32, 32, 32, png}});
    std::vector<FI::IcoEntry> entries;
    ASSERT_TRUE(FI::parseIcoDirectory(bytesOf(ico), ico.size(), entries));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_TRUE(entries[0].png);
    FI::Image out;
    ASSERT_TRUE(FI::decodeIco(bytesOf(ico), ico.size(), 32, out));
    ASSERT_EQ(out.width, 32);
    ASSERT_EQ(out.height, 32);
    EXPECT_EQ(px(out, 5, 5)[0], 10);
    EXPECT_EQ(px(out, 5, 5)[1], 200);
    EXPECT_EQ(px(out, 5, 5)[2], 30);
    EXPECT_EQ(px(out, 5, 5)[3], 255);
}

TEST(FaviconIco, Bmp32WithAlphaIsTopRowFirst) {
    // Top half red and opaque, bottom half blue at half alpha
    auto pixel = [](int, int y) -> uint32_t { return y < 2 ? 0xFF0000FFu : 0x0000FF80u; };
    std::string dib = makeDib(4, 4, 32, pixel, [](int, int) { return false; });
    std::string ico = makeIco({{4, 4, 32, dib}});
    FI::Image out;
    ASSERT_TRUE(FI::decodeIco(bytesOf(ico), ico.size(), 32, out));
    ASSERT_EQ(out.width, 4);
    ASSERT_EQ(out.height, 4);
    EXPECT_EQ(px(out, 0, 0)[0], 255);
    EXPECT_EQ(px(out, 0, 0)[2], 0);
    EXPECT_EQ(px(out, 0, 0)[3], 255);
    EXPECT_EQ(px(out, 3, 3)[2], 255);
    EXPECT_EQ(px(out, 3, 3)[3], 0x80);
}

TEST(FaviconIco, Bmp32WithoutAlphaUsesTheMask) {
    // Alpha all zero (an old 32-bit icon): the AND mask decides
    auto pixel = [](int, int) -> uint32_t { return 0x00FF0000u; };
    std::string dib = makeDib(8, 8, 32, pixel, [](int x, int) { return x >= 4; });
    FI::Image out;
    ASSERT_TRUE(FI::decodeDib(bytesOf(dib), dib.size(), out));
    EXPECT_EQ(px(out, 1, 1)[3], 255);
    EXPECT_EQ(px(out, 1, 1)[1], 255);
    EXPECT_EQ(px(out, 6, 1)[3], 0);
}

TEST(FaviconIco, Bmp24AndMonochromeHonourTheMask) {
    auto pixel = [](int x, int) -> uint32_t { return x % 2 ? 0xFFFFFF00u : 0x00000000u; };
    auto mask = [](int, int y) { return y == 0; };
    for (int bpp : {24, 1}) {
        std::string dib = makeDib(16, 16, bpp, pixel, mask);
        FI::Image out;
        ASSERT_TRUE(FI::decodeDib(bytesOf(dib), dib.size(), out)) << bpp;
        EXPECT_EQ(px(out, 1, 0)[3], 0) << bpp;      // masked row
        EXPECT_EQ(px(out, 1, 5)[3], 255) << bpp;
        EXPECT_EQ(px(out, 1, 5)[0], 255) << bpp;    // odd columns white
        EXPECT_EQ(px(out, 2, 5)[0], 0) << bpp;
    }
}

TEST(FaviconIco, ChoosesTheSmallestEntryAtLeastTheTarget) {
    std::vector<FI::IcoEntry> e(4);
    e[0].width = e[0].height = 16; e[0].bitCount = 32;
    e[1].width = e[1].height = 48; e[1].bitCount = 32;
    e[2].width = e[2].height = 32; e[2].bitCount = 8;
    e[3].width = e[3].height = 32; e[3].bitCount = 32;
    EXPECT_EQ(FI::chooseIcoEntry(e, 32), 3);
    EXPECT_EQ(FI::chooseIcoEntry(e, 40), 1);
    EXPECT_EQ(FI::chooseIcoEntry(e, 64), 1);   // none big enough: the biggest
    EXPECT_EQ(FI::chooseIcoEntry({}, 32), -1);
}

TEST(FaviconIco, RejectsBrokenFiles) {
    std::vector<FI::IcoEntry> entries;
    std::string png = FI::encodePng(solid(16, 16, 1, 2, 3, 255));
    std::string ico = makeIco({{16, 16, 32, png}});
    // Truncated: the entry no longer fits
    std::string cut = ico.substr(0, ico.size() - 10);
    EXPECT_FALSE(FI::parseIcoDirectory(bytesOf(cut), cut.size(), entries));
    // The directory itself cut short
    EXPECT_FALSE(FI::parseIcoDirectory(bytesOf(ico), 12, entries));
    // Not an icon
    std::string junk = "GIF89a....";
    EXPECT_FALSE(FI::parseIcoDirectory(bytesOf(junk), junk.size(), entries));
    // An offset pointing into the directory
    std::string bad = ico;
    bad[6 + 12] = 2;
    bad[6 + 13] = bad[6 + 14] = bad[6 + 15] = 0;
    EXPECT_FALSE(FI::parseIcoDirectory(bytesOf(bad), bad.size(), entries));
    // A DIB whose pixels run past its end
    std::string dib = makeDib(16, 16, 32, [](int, int) { return 0xFFFFFFFFu; }, [](int, int) { return false; });
    FI::Image out;
    EXPECT_FALSE(FI::decodeDib(bytesOf(dib), 200, out));
    EXPECT_FALSE(FI::decodeIcon(std::string(), "", 32, out));
}

TEST(FaviconIco, DecodeIconScalesToTheTarget) {
    std::string ico = makeIco({{16, 16, 32, FI::encodePng(solid(16, 16, 0, 0, 255, 255))}});
    FI::Image out;
    ASSERT_TRUE(FI::decodeIcon(ico, "image/x-icon", 32, out));
    EXPECT_EQ(out.width, 32);
    EXPECT_EQ(out.height, 32);
    EXPECT_EQ(px(out, 16, 16)[2], 255);
    EXPECT_EQ(px(out, 16, 16)[3], 255);
    // A fully transparent icon counts as none
    std::string clear = FI::encodePng(solid(16, 16, 0, 0, 0, 0));
    EXPECT_FALSE(FI::decodeIcon(clear, "image/png", 32, out));
}

TEST(FaviconIco, WideImageIsCentredInTheSquare) {
    FI::Image wide = solid(64, 32, 255, 0, 0, 255);
    FI::Image out = FI::scaleToSquare(wide, 32);
    ASSERT_EQ(out.width, 32);
    EXPECT_EQ(px(out, 16, 2)[3], 0);     // above the image
    EXPECT_EQ(px(out, 16, 16)[3], 255);  // inside it
    EXPECT_EQ(px(out, 16, 16)[0], 255);
}

TEST(FaviconSvg, SvgIconsRasterize) {
    std::string svg = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 10 10'><rect width='10' height='10' fill='#00ff00'/></svg>";
    FI::Image out;
    ASSERT_TRUE(FI::decodeIcon(svg, "image/svg+xml", 32, out));
    EXPECT_EQ(out.width, 32);
    EXPECT_GT(px(out, 16, 16)[1], 200);
}

TEST(FaviconPng, EncodedPngRoundTrips) {
    FI::Image img = solid(32, 32, 0, 0, 0, 0);
    img.rgba[(5 * 32 + 7) * 4 + 0] = 99;
    img.rgba[(5 * 32 + 7) * 4 + 3] = 255;
    std::string png = FI::encodePng(img);
    int w = 0, h = 0, comp = 0;
    unsigned char* data = stbi_load_from_memory(bytesOf(png), (int)png.size(), &w, &h, &comp, 4);
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(w, 32);
    EXPECT_EQ(h, 32);
    EXPECT_EQ(std::memcmp(data, img.rgba.data(), img.rgba.size()), 0);
    stbi_image_free(data);
}

// -- Choosing ---------------------------------------------------------------------------

TEST(FaviconLinks, PicksTheSizeNearest32) {
    std::vector<FI::IconLink> links = {
        {"https://a.test/16.png", "icon", "16x16", "image/png"},
        {"https://a.test/180.png", "apple-touch-icon", "", ""},
        {"https://a.test/48.png", "icon", "48x48", "image/png"},
        {"https://a.test/32.png", "shortcut icon", "32x32", "image/png"},
        {"https://a.test/style.css", "stylesheet", "", ""},
    };
    EXPECT_EQ(FI::pickIconUrl(links), "https://a.test/32.png");
    links.push_back({"https://a.test/i.svg", "icon", "any", "image/svg+xml"});
    EXPECT_EQ(FI::pickIconUrl(links), "https://a.test/i.svg");
    // Only a small one: still better than nothing
    EXPECT_EQ(FI::pickIconUrl({{"https://a.test/16.png", "ICON", "", ""}}), "https://a.test/16.png");
    EXPECT_EQ(FI::pickIconUrl({{"javascript:alert(1)", "icon", "", ""}}), "");
    EXPECT_EQ(FI::pickIconUrl({}), "");
}

TEST(FaviconLinks, FallbackAndHostKey) {
    EXPECT_EQ(FI::fallbackIconUrl("https://www.Example.com:8443/a/b?c#d"), "https://www.example.com:8443/favicon.ico");
    EXPECT_EQ(FI::fallbackIconUrl("http://user:pw@host.test/x"), "http://host.test/favicon.ico");
    EXPECT_EQ(FI::fallbackIconUrl("file:///tmp/a.html"), "");
    EXPECT_EQ(FI::fallbackIconUrl("zepra://start"), "");
    EXPECT_EQ(FI::hostKey("https://www.Example.com:8443/a"), "example.com");
    EXPECT_EQ(FI::hostKey("http://[::1]:8080/"), "[::1]");
    EXPECT_EQ(FI::hostKey("data:text/html,hi"), "");
}

TEST(FaviconLinks, ScansTheHeadOfRawHtml) {
    std::string html =
        "<!doctype html><html><head><!-- <link rel=icon href=/commented.png> -->"
        "<script>var s = '<link rel=\"icon\" href=\"/script.png\">';</script>"
        "<link rel=\"stylesheet\" href=\"/s.css\">"
        "<LINK REL='Shortcut Icon' HREF=' /a.ico?x=1&amp;y=2 ' sizes=16x16>"
        "<link rel=icon href=/b.png sizes=\"32x32\" type=image/png/>"
        "</head><body><link rel=icon href=/body.png></body></html>";
    std::vector<FI::IconLink> links = FI::scanHtmlForIconLinks(html);
    ASSERT_EQ(links.size(), 2u);
    EXPECT_EQ(links[0].href, "/a.ico?x=1&y=2");
    EXPECT_EQ(links[0].sizes, "16x16");
    EXPECT_EQ(links[1].href, "/b.png");
    EXPECT_EQ(links[1].type, "image/png/");
    EXPECT_EQ(FI::largestSize("16x16 32x32 bogus 99"), 32);
    EXPECT_EQ(FI::largestSize("any"), FI::kAnySize);
}

TEST(FaviconDisk, FileNamesStayInTheFolder) {
    EXPECT_EQ(FI::diskFileName("example.com"), "example.com.png");
    EXPECT_EQ(FI::diskFileName("[::1]"), "___1_.png");
    EXPECT_EQ(FI::diskFileName("../etc"), "_.._etc.png");
    EXPECT_EQ(FI::diskFileName("a/b\\c"), "a_b_c.png");
}

// -- The service ---------------------------------------------------------------------------

TEST(FaviconService, FetchesCachesAndReadsBackFromDisk) {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("zepra-favicon-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::remove_all(dir);

    std::vector<std::string> fetched;
    std::string icoBytes = makeIco({{16, 16, 32, FI::encodePng(solid(16, 16, 200, 0, 0, 255))}});
    double now = 1000;
    {
        FI::Service s;
        s.setClock([&] { return now; });
        s.configure(
            [&](const std::string& url, const std::string&, int) {
                fetched.push_back(url);
                FI::FetchResult r;
                if (url == "https://www.site.test/favicon.ico") {
                    r.ok = true;
                    r.data = icoBytes;
                    r.contentType = "image/vnd.microsoft.icon";
                }
                return r;   // the <link>ed icon is gone (404)
            },
            [](const std::string&, std::function<void()> job) { job(); },   // at once, on this thread
            dir.string());
        EXPECT_EQ(s.lookup("site.test"), nullptr);
        s.onPageCommitted("https://www.site.test/page", {{"https://site.test/gone.png", "icon", "32x32", ""}}, 1);
        EXPECT_TRUE(s.pump());
        ASSERT_EQ(fetched.size(), 2u);   // the link, then the fallback
        EXPECT_EQ(fetched[1], "https://www.site.test/favicon.ico");
        uint64_t version = 0;
        const FI::Image* img = s.lookup("site.test", &version);
        ASSERT_NE(img, nullptr);
        EXPECT_EQ(img->width, FI::kIconPx);
        EXPECT_EQ(px(*img, 16, 16)[0], 200);
        EXPECT_NE(version, 0u);

        // Soon after, the same page asks for nothing
        now += 1000;
        s.onPageCommitted("https://www.site.test/page", {{"https://site.test/gone.png", "icon", "32x32", ""}}, 1);
        s.pump();
        EXPECT_EQ(fetched.size(), 2u);
        // A page without icons, nor a non-web page, fetches nothing
        s.onPageCommitted("file:///tmp/x.html", {}, 1);
        EXPECT_EQ(fetched.size(), 2u);
    }
    ASSERT_TRUE(fs::exists(dir / "site.test.png"));
    {
        // The next start: the disk copy, before any page loads
        FI::Service s;
        s.configure(nullptr, nullptr, dir.string());
        const FI::Image* img = s.lookup("site.test");
        ASSERT_NE(img, nullptr);
        EXPECT_EQ(px(*img, 16, 16)[0], 200);
        EXPECT_EQ(s.lookup("other.test"), nullptr);
    }
    fs::remove_all(dir);
}

// -- Text ---------------------------------------------------------------------------------

TEST(TextFit, CutsCjkAndEmojiAtCodePointBoundaries) {
    const std::string cjk = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x82\xBF\xE3\x82\xA4\xE3\x83\x88\xE3\x83\xAB";  // 日本語のタイトル
    const std::string emoji = "Hi \xF0\x9F\x98\x80\xF0\x9F\x8E\x89 party \xF0\x9F\x8E\x82 time";
    for (const std::string& s : {cjk, emoji}) {
        for (float w = 0; w <= 200; w += 5) {
            std::string out = TF::fit(s, w, codepointWidth);
            EXPECT_TRUE(strictlyValidUtf8(out)) << w;
            EXPECT_LE(codepointWidth(out), std::max(0.0f, w)) << w;
            if (out != s && !out.empty()) {
                ASSERT_GE(out.size(), 2u);
                EXPECT_EQ(out.substr(out.size() - 2), "..");
                std::string head = out.substr(0, out.size() - 2);
                EXPECT_EQ(s.compare(0, head.size(), head), 0) << w;
            }
        }
    }
    EXPECT_EQ(TF::fit(cjk, 1000, codepointWidth), cjk);
    // 5 code points of room: 3 characters and the ellipsis
    EXPECT_EQ(TF::fit(cjk, 50, codepointWidth), "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E..");
    // Trailing spaces go before the ellipsis
    EXPECT_EQ(TF::fit("ab cdefgh", 50, codepointWidth), "ab..");
    EXPECT_EQ(TF::fit("abc", 15, codepointWidth), "");
}

TEST(TextFit, BoundariesAndStrayBytes) {
    const std::string s = "a\xE2\x82\xAC" "b";   // a€b
    EXPECT_EQ(TF::codepointStart(s, 2), 1u);
    EXPECT_EQ(TF::codepointStart(s, 3), 1u);
    EXPECT_EQ(TF::nextBoundary(s, 1), 4u);
    EXPECT_EQ(TF::prevBoundary(s, 4), 1u);
    EXPECT_EQ(TF::prefixWithin(s, 3), "a");
    const std::string stray = "x\x80\x80\x80\x80y";
    EXPECT_EQ(TF::codepointStart(stray, 4), 4u);
    std::string out = TF::fit(stray, 30, codepointWidth);
    EXPECT_LE(codepointWidth(out), 30.0f);
}

TEST(TextFit, CleansTitles) {
    EXPECT_EQ(TF::cleanDisplayText("  Hello\n\t  World  "), "Hello World");
    EXPECT_EQ(TF::cleanDisplayText("bad\xFF" "byte"), "bad\xEF\xBF\xBD" "byte");
    EXPECT_EQ(TF::cleanDisplayText("over\xC0\xAFlong"), "over\xEF\xBF\xBD\xEF\xBF\xBDlong");
    EXPECT_EQ(TF::cleanDisplayText("cut\xE6\x97"), "cut\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_TRUE(strictlyValidUtf8(TF::cleanDisplayText("\xED\xA0\x80 surrogate")));
    EXPECT_EQ(TF::decodeBasicEntities("Tom &amp; Jerry &#8211; &#x1F600; &bogus; &lt;b&gt;"),
              "Tom & Jerry \xE2\x80\x93 \xF0\x9F\x98\x80 &bogus; <b>");
    EXPECT_EQ(TF::cleanDisplayText(TF::decodeBasicEntities("a&nbsp;&nbsp;b")), "a b");
}
