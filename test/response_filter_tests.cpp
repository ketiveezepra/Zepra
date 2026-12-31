// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * response_filter_tests.cpp - which responses of another site may reach a page
 * that asked without CORS (source/integration/broker/response_filter.cpp):
 * Opaque Response Blocking, nosniff and Cross-Origin-Resource-Policy.
 *
 * "WPT" marks cases of web-platform-tests fetch/orb.
 */

#include <gtest/gtest.h>

#include "broker/response_filter.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace ZepraBrowser::Broker;
using namespace std::string_literals;

namespace {

using HeaderList = std::vector<std::pair<std::string, std::string>>;

const std::string kUrl = "https://bank.test/account";

const std::string kPng = "\x89PNG\r\n\x1a\n\0\0\0\rIHDR"s;
const std::string kJpeg = "\xff\xd8\xff\xe0\0\x10JFIF"s;
const std::string kMp4 = "\0\0\0\x18" "ftypmp42\0\0\0\0mp42isom"s;
const std::string kAvif = "\0\0\0\x1c" "ftypavif\0\0\0\0avifmif1miaf"s;
const std::string kWebm = "\x1a\x45\xdf\xa3\x9f\x42\x86\x81\x01\x42\x82\x84webm"s;
const std::string kWoff2 = "wOF2\0\1\0\0\0\0"s;

const std::string kHtml = "<!DOCTYPE html>\n<html><head><title>Balance</title></head><body>12,345</body></html>";
const std::string kJson = "{\"name\": \"Ada\", \"balance\": [1, 2.5, -3e4, null, true]}\n";
const std::string kXml = "<?xml version=\"1.0\"?>\n<account><balance>12</balance></account>";
const std::string kPdf = "%PDF-1.7\n1 0 obj << /Type /Catalog >> endobj";
const std::string kCsv = "id,name,balance\n1,Ada,500\n2,Bob,300\n";
const std::string kText = "Dear Ada, your balance is 500. Don't tell anyone.\n";

const std::string kScript = "\"use strict\";\n(function (w) { w.ready = true; })(window);\n";

HeaderList typed(const std::string& type) { return {{"Content-Type", type}}; }
HeaderList nosniff(const std::string& type) {
    return {{"Content-Type", type}, {"X-Content-Type-Options", "nosniff"}};
}

bool allowed(const std::string& destination, const HeaderList& headers, const std::string& body, int status = 200) {
    return judgeOpaqueResponse(destination, status, headers, kUrl, body) == Verdict::Allow;
}
bool scriptText(const std::string& body) { return allowed("script", typed("text/plain"), body); }

const std::vector<std::string> kDestinations = {"image", "script", "style", "font", "audio",
                                                "video", "track",  "",      "object"};

}  // namespace

// ---------------------------------------------------------------------------
// What must not get through
// ---------------------------------------------------------------------------

TEST(ResponseFilterOrb, DocumentsAndDataAreBlockedForEveryDestination) {
    const std::vector<std::pair<std::string, std::string>> secrets = {
        {"text/html; charset=utf-8", kHtml}, {"application/json", kJson},   {"text/json", kJson},
        {"application/ld+json", kJson},      {"text/xml", kXml},            {"application/xml", kXml},
        {"application/rss+xml", kXml},       {"application/xhtml+xml", kHtml}, {"application/pdf", kPdf},
        {"text/csv", kCsv},                  {"text/plain", kText},         {"text/plain", kCsv},
        {"text/plain", kJson},               {"text/event-stream", "data: 1\n\n"},
        {"application/zip", "PK\3\4"},       {"application/x-protobuf", "\n\3Ada"},
        {"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", "PK\3\4"}};
    for (const auto& destination : kDestinations)
        for (const auto& [type, body] : secrets) {
            EXPECT_FALSE(allowed(destination, typed(type), body)) << destination << " " << type;
            EXPECT_FALSE(allowed(destination, nosniff(type), body)) << destination << " nosniff " << type;
        }
}

TEST(ResponseFilterOrb, AWrongOrMissingTypeDoesNotLetThemThrough) {
    for (const auto& destination : kDestinations)
        for (const auto& body : {kHtml, kJson, kXml, kPdf, kCsv, kText}) {
            EXPECT_FALSE(allowed(destination, {}, body)) << destination << " " << body;
            for (const char* type : {"", "*/*", "nonsense", "application/octet-stream", "text/plain", "image/png", "video/mp4"})
                EXPECT_FALSE(allowed(destination, typed(type), body)) << destination << " " << type << " " << body;
        }
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------

TEST(ResponseFilterOrb, ImagesAreToldByTheirBytes) {
    const std::vector<std::string> images = {
        kPng, kJpeg, kAvif, "GIF89a\1\0\1\0"s, "GIF87a\1\0"s, "RIFF\x24\0\0\0WEBPVP8 "s, "\0\0\1\0\1\0"s,
        "BM\x36\0\0\0\0\0\0\0\x36\0\0\0\x28\0\0\0\1"s, "\0\0\0\x0cJXL \r\n\x87\n"s};
    for (const auto& body : images) {
        for (const char* type : {"image/png", "image/avif", "application/octet-stream", "text/html", "text/plain",
                                 "text/css", "text/javascript", "nonsense"})   // WPT: a PNG called text/html
            EXPECT_TRUE(allowed("image", typed(type), body)) << type;
        EXPECT_TRUE(allowed("image", {}, body));
        EXPECT_TRUE(allowed("image", nosniff("image/png"), body));
        EXPECT_TRUE(allowed("image", nosniff("application/octet-stream"), body));
        EXPECT_TRUE(allowed("image", typed("image/png"), body, 404));   // the picture of an error page
        EXPECT_TRUE(allowed("", typed("image/png"), body));
    }
    // WPT img-mime-types-coverage: these types win over the bytes
    for (const char* type : {"text/html", "application/json", "text/xml", "text/plain"})
        EXPECT_FALSE(allowed("image", nosniff(type), kPng)) << type;
    for (const char* type : {"application/pdf", "text/csv", "application/zip", "multipart/byteranges"})
        EXPECT_FALSE(allowed("image", typed(type), kPng)) << type;
    // Not every text that starts like a signature
    EXPECT_FALSE(allowed("image", {}, "BMW prices, confidential, 2027"));
    EXPECT_FALSE(allowed("image", typed("image/png"), ""));
}

TEST(ResponseFilterOrb, SvgIsAnImageByItsType) {
    const std::string svg = "<svg xmlns=\"http://www.w3.org/2000/svg\"/>";
    EXPECT_TRUE(allowed("image", typed("image/svg+xml"), svg));
    EXPECT_TRUE(allowed("image", nosniff("Image/SVG+XML; charset=utf-8"), svg));
    // As XML or text it might be anything
    for (const char* type : {"text/xml", "application/xml", "text/plain", "text/html", "image/png"})
        EXPECT_FALSE(allowed("image", typed(type), svg)) << type;
    EXPECT_FALSE(allowed("script", typed("image/svg+xml"), svg));
    EXPECT_FALSE(allowed("style", typed("image/svg+xml"), svg));
}

// ---------------------------------------------------------------------------
// Scripts
// ---------------------------------------------------------------------------

TEST(ResponseFilterOrb, ScriptsWithAJavaScriptType) {
    for (const char* type : {"text/javascript", "application/javascript; charset=utf-8", "application/x-javascript",
                             "TEXT/JavaScript", "text/ecmascript", "text/jscript"}) {
        EXPECT_TRUE(allowed("script", typed(type), kScript)) << type;
        EXPECT_TRUE(allowed("script", nosniff(type), kScript)) << type;
        EXPECT_FALSE(allowed("image", typed(type), kScript)) << type;
    }
    EXPECT_TRUE(allowed("script", typed("text/javascript"), kScript, 404));
}

TEST(ResponseFilterOrb, ScriptsWithOddTypes) {
    for (const char* type : {"text/plain", "text/html", "application/json", "application/octet-stream",
                             "binary/octet-stream", "text/xml", "text/css", "text/x-js", "nonsense", ""}) {
        EXPECT_TRUE(allowed("script", typed(type), kScript)) << type;
        EXPECT_FALSE(allowed("script", nosniff(type), kScript)) << type;
        EXPECT_FALSE(allowed("script", typed(type), kScript, 404)) << type;
    }
    EXPECT_TRUE(allowed("script", {}, kScript));
    EXPECT_FALSE(allowed("script", {{"X-Content-Type-Options", "NoSniff"}}, kScript));
    // Fetch 2.9: never as a picture, sound or table
    for (const char* type : {"image/gif", "audio/mpeg", "video/mp4", "text/csv"})
        EXPECT_FALSE(allowed("script", typed(type), kScript)) << type;
}

TEST(ResponseFilterOrb, WhatCountsAsAScript) {
    for (const char* text : {
             "callback({\"id\": 1, \"name\": \"Ada\"});",
             "/**/ typeof cb === 'function' && cb([1,2]);",
             "var data = {\"a\": 1};",
             "data = {\"a\": 1}",
             "window.has_executed_script = true;\n",
             "function f() {\n  \"use asm\";\n  return;\n}\n",
             "!function(e,t){\"object\"==typeof exports?t(exports):t(e.x={})}(this,function(e){});",
             "let {a, b: [c]} = window, d = a ?? b?.[0]?.(1) ?? .5;",
             "const re = /[/\"']+/g, x = a / b / c; if (x) /y'/.test(z)",
             "const t = `it's ${a ? `b${c}` : {d: 1}.d} ok`; f(t)",
             "class A extends B { static #n = 1; get x() { return this.#n } *[Symbol.iterator]() { yield* [] } }",
             "for (const x of y) { f(x) }\nfor (;;) { const {v} = await r.read(); if (!v) break }",
             "async function g() { for await (const x of y) z(x); }",
             "a = b\n++c\nd()",
             "do x(); while (y) z()",
             "<!-- hidden from old browsers\nf();\n//-->",
             "#!/usr/bin/env node\nf()",
             "\xef\xbb\xbf" "f(\"\xe4\xbd\xa0\")",
             "o = {if: 1, class: 2, default: 3, get: 4}; o.delete(1).in; f(1e-3, 0xFFn, 1..toFixed())",
             "x = y\n/* a\n */ z(1)",
             "// nothing but a comment",
         })
        EXPECT_TRUE(scriptText(text)) << text;
    EXPECT_TRUE(scriptText(""));

    for (const char* text : {
             "{}\n",                                   // WPT empty.json
             "[\"\xe4\xbd\xa0\xe5\xa5\xbd\"]",         // WPT data_non_ascii.json
             "hello, world!\n",                        // WPT text.txt
             "\"a string\"", "12345", "true",
             "{\"a\": 1}\n{\"a\": 2}\n",
             "for(;;);{\"secret\": 1}", "while(1);[1, 2]", ")]}',\n{\"secret\": 1}", "{}&&{\"secret\": 1}",
             "throw 1; < don't be evil >{\"secret\": 1}",
             "/*{\"secret\": 1}*/ [1]",
             "id,balance\n1,500\n2,300\n",             // valid JavaScript to a parser
             "KEY=\"value\"\nTOKEN=abc123\n",          // this as well
             "user: ada\ntoken: abc123\n",
             "Name (first), Name (last)\nAda, Lovelace King\n",
             "See the manual (page 3) for more information.",
             "function of the liver (total)",
             "ada@example.com, bob@example.com (home)",
             "2026-12-30 10:15:02 login(ada) ok",
             "for example (this)",
             "f(", "f(]", "f('a)", "f(`a${b)", "f(1) +", "f(\0)",
         })
        EXPECT_FALSE(scriptText(text)) << text;
}

TEST(ResponseFilterOrb, ScriptsInUtf16) {
    std::string little, big;
    for (char c : kScript) {
        little += {c, '\0'};
        big += {'\0', c};
    }
    EXPECT_TRUE(allowed("script", typed("application/json"), "\xff\xfe" + little));                    // WPT
    EXPECT_TRUE(allowed("script", typed("application/json"), "\xfe\xff" + big));
    EXPECT_TRUE(allowed("script", typed("application/json; charset=utf-16"), little));                 // WPT
    EXPECT_TRUE(allowed("script", typed("application/json; charset=\"UTF-16BE\""), big));
    EXPECT_FALSE(allowed("script", typed("application/json"), little));
    std::string json;
    for (char c : kJson) json += {c, '\0'};
    EXPECT_FALSE(allowed("script", typed("application/json"), "\xff\xfe" + json));
}

// ---------------------------------------------------------------------------
// Style sheets, fonts, text tracks
// ---------------------------------------------------------------------------

TEST(ResponseFilterOrb, StyleSheets) {
    const std::string css = "/* site */\nbody { color: red }";
    EXPECT_TRUE(allowed("style", typed("text/css"), css));
    EXPECT_TRUE(allowed("style", nosniff("text/css; charset=utf-8"), css));
    for (const char* type : {"text/plain", "text/html", "application/octet-stream"})
        EXPECT_FALSE(allowed("style", typed(type), css)) << type;
    // Without a type, when there is a rule in it
    for (const char* text : {"/* site */\nbody { color: red }", "@import url(a.css);", "@charset \"utf-8\";\na{}",
                             "[data-x=\"1.\"]{--y:1}", ".a:hover,#b>c::before{}", "*{*zoom:1}",
                             "a:not(.b)\n{\n  /* c */ color : red", "@-ms-viewport{width:device-width}",
                             ".street.home {\n  .lead{font-size:1em}\n}", ""})
        EXPECT_TRUE(allowed("style", {}, text)) << text;
    for (const char* text : {"[{\"a\": 1}]", "{\"a\": {\"b\": 1}}", "<html>{}*{color:red}", "Dear Ada", "a,b\n1,2", "@", "@ada: {color: red}",
                             "# Title\n\n    {color: red}", "Your balance is 500. {color: red}", "{color: red}",
                             "var a = {b: 1}", "function f() {return", "token {abc123}", "[1, 2]\n{\"a\": 1}"})
        EXPECT_FALSE(allowed("style", {}, text)) << text;
    EXPECT_FALSE(allowed("style", {{"x-content-type-options", "nosniff"}}, css));
    EXPECT_FALSE(allowed("style", {}, css, 404));
}

TEST(ResponseFilterOrb, FontsAreToldByTheirBytes) {
    for (const auto& body : {kWoff2, "wOFF\0\1\0\0"s, "\0\1\0\0\0\x0c"s, "OTTO\0\x0b"s, "ttcf\0\1\0\0"s, "true\0\x0c"s}) {
        for (const char* type : {"font/woff2", "application/x-font-woff", "application/octet-stream", "text/plain", "text/html"})
            EXPECT_TRUE(allowed("font", typed(type), body)) << type;
        EXPECT_TRUE(allowed("font", {}, body));
        EXPECT_FALSE(allowed("font", {}, body, 404));
        EXPECT_FALSE(allowed("script", typed("font/woff2"), body));   // WPT: font.ttf
    }
    EXPECT_FALSE(allowed("font", typed("font/ttf"), "true"));
    EXPECT_FALSE(allowed("font", typed("font/otf"), "OTTO sent you 500 euros"));
}

TEST(ResponseFilterOrb, TextTracks) {
    EXPECT_TRUE(allowed("track", typed("text/vtt"), "WEBVTT\n\n00:01.000 --> 00:02.000\nHi"));
    EXPECT_TRUE(allowed("track", typed("text/plain"), "\xef\xbb\xbfWEBVTT - film\n"));
    EXPECT_FALSE(allowed("track", typed("text/vtt"), "WEBVTTX"));
    EXPECT_FALSE(allowed("track", typed("text/vtt"), kText));
    EXPECT_FALSE(allowed("track", typed("text/vtt"), "WEBVTT\n", 404));
}

// ---------------------------------------------------------------------------
// Audio and video
// ---------------------------------------------------------------------------

TEST(ResponseFilterOrb, MediaIsToldByItsBytes) {
    // Two frames: MPEG-1 layer III, 128 kbit/s, 44100 Hz: 417 bytes; ADTS: 16 bytes
    const std::string mp3 = "\xff\xfb\x90\x64" + std::string(413, '\0') + "\xff\xfb\x90\x64";
    const std::string aac = "\xff\xf1\x50\x80\x02\x1f\xfc" + std::string(9, '\0') + "\xff\xf1\x50\x80\x02\x1f\xfc";
    std::string ts(377, '\0');
    ts[0] = ts[188] = ts[376] = 'G';
    for (const auto& body : {kMp4, kWebm, mp3, aac, ts, "ID3\4\0\0\0\0\0\0"s, "OggS\0\2"s, "RIFF\0\0\0\0WAVEfmt "s,
                             "fLaC\0\0\0\x22"s, "\0\0\0\x14" "ftypqt  \0\0\0\0qt  "s, "#EXTM3U\n#EXT-X-VERSION:3\n"s})
        for (const char* destination : {"audio", "video"}) {
            for (const char* type : {"video/mp4", "application/octet-stream", "text/plain", "application/x-mpegurl"})
                EXPECT_TRUE(allowed(destination, typed(type), body)) << type << " " << body.substr(0, 12);
            EXPECT_TRUE(allowed(destination, {}, body));
            EXPECT_TRUE(allowed(destination, nosniff("video/mp4"), body));
            EXPECT_FALSE(allowed(destination, nosniff("text/html"), body));
            EXPECT_FALSE(allowed(destination, typed("video/mp4"), body, 404));
        }
    EXPECT_FALSE(allowed("image", typed("video/mp4"), kMp4));
    EXPECT_FALSE(allowed("video", typed("image/png"), kPng));
    EXPECT_FALSE(allowed("audio", {}, "ID3 is a tag format, said Ada"));
    // One frame and then something else
    EXPECT_FALSE(allowed("audio", {}, "\xff\xfb\x90\x64" + std::string(413, '\0') + "text"));
    // Types that need no look: streams, playlists and manifests
    for (const char* type : {"audio/mpeg", "audio/aac", "application/vnd.apple.mpegurl", "application/dash+xml"}) {
        EXPECT_TRUE(allowed("audio", typed(type), "\1\2\3")) << type;
        EXPECT_FALSE(allowed("script", typed(type), "\1\2\3")) << type;
    }
}

TEST(ResponseFilterOrb, PiecesOfAFile) {
    auto piece = [](const std::string& type, const std::string& range, const std::string& body, bool seen = false,
                    const std::string& destination = "video", int status = 206) {
        HeaderList headers = typed(type);
        if (!range.empty()) headers.push_back({"Content-Range", range});
        return judgeOpaqueResponse(destination, status, headers, kUrl, body, {"", seen}) == Verdict::Allow;
    };
    EXPECT_TRUE(piece("video/mp4", "bytes 0-99/1010", kMp4));
    EXPECT_TRUE(piece("video/mp4", "Bytes 0-99/*", kMp4));
    EXPECT_TRUE(piece("image/png", "bytes 0-99/1010", kPng, false, "image"));   // WPT content-range
    EXPECT_FALSE(piece("image/png", "bytes 10-99/1010", kPng, false, "image"));  // WPT content-range
    for (const char* range : {"", "bytes 10-99/1010", "bytes 0-99", "bytes 0-/10", "bytes 0-99/50", "bytes */1010",
                              "0-99/1010", "bytes 0-99/1010x", "bytes 00000000000000000000000001-2/3"})
        EXPECT_FALSE(piece("video/mp4", range, kMp4)) << range;
    // The middle of a file: only when its start was seen, and only for media
    EXPECT_FALSE(piece("video/mp4", "bytes 5000-5003/9000", "\1\2\3\4"));
    EXPECT_TRUE(piece("video/mp4", "bytes 5000-5003/9000", "\1\2\3\4", true));
    EXPECT_FALSE(piece("text/plain", "bytes 5000-5003/9000", "f(1)", true, "script"));
    EXPECT_FALSE(piece("image/png", "bytes 5000-5003/9000", "\1\2\3\4", true, "image"));
    // Never a page or data, whatever was seen before
    for (const char* type : {"text/html", "application/json", "text/xml", "text/csv", "application/pdf"}) {
        EXPECT_FALSE(piece(type, "bytes 5000-5003/9000", "\1\2\3\4", true)) << type;
        EXPECT_FALSE(piece(type, "bytes 0-99/1010", kMp4)) << type;
    }
    // A whole answer is looked at again
    EXPECT_FALSE(piece("application/octet-stream", "", kHtml, true, "video", 200));
}

// ---------------------------------------------------------------------------
// Headers
// ---------------------------------------------------------------------------

TEST(ResponseFilterHeaders, TheLastReadableTypeCounts) {
    // Fetch 3.5, "extract a MIME type"
    EXPECT_TRUE(allowed("script", typed("text/plain, text/javascript"), kHtml));
    EXPECT_FALSE(allowed("script", typed("text/javascript, text/html"), kHtml));
    EXPECT_TRUE(allowed("script", {{"content-type", "text/html"}, {"CONTENT-TYPE", "text/javascript"}}, kHtml));
    EXPECT_FALSE(allowed("script", {{"Content-Type", "text/html"}, {"Content-Type", "cannot-parse"}}, kHtml));
    EXPECT_TRUE(allowed("script", typed("text/javascript, */*"), kHtml));
    EXPECT_FALSE(allowed("script", typed("text/html;x=\", text/javascript\""), kHtml));
}

TEST(ResponseFilterHeaders, NosniffIsTheFirstValue) {
    auto script = [](const std::string& value) {
        return allowed("script", {{"Content-Type", "text/plain"}, {"x-content-type-options", value}}, kScript);
    };
    EXPECT_FALSE(script("nosniff"));
    EXPECT_FALSE(script(" NOSNIFF , x"));
    EXPECT_TRUE(script("x, nosniff"));
    EXPECT_TRUE(script("\"nosniff\""));
    EXPECT_TRUE(script(""));
}

TEST(ResponseFilterPolicy, CrossOriginResourcePolicy) {
    auto image = [](const std::string& policy, const std::string& requester,
                    const std::string& url = "https://img.shop.test/a.png") {
        return judgeOpaqueResponse("image", 200, {{"Content-Type", "image/png"}, {"cross-origin-resource-policy", policy}},
                                   url, kPng, {requester, false}) == Verdict::Allow;
    };
    EXPECT_TRUE(image("cross-origin", "https://evil.test"));
    EXPECT_FALSE(image("same-origin", "https://evil.test"));
    EXPECT_FALSE(image("same-origin", "https://www.shop.test"));
    EXPECT_FALSE(image("same-origin", "https://img.shop.test:8443"));
    EXPECT_TRUE(image("same-origin", "https://img.shop.test"));   // back from a redirect
    EXPECT_TRUE(image("same-site", "https://www.shop.test"));
    EXPECT_TRUE(image("same-site", "https://www.shop.test/page?x#y"));
    EXPECT_FALSE(image("same-site", "https://evil.test"));
    // What came over TLS does not go to a page that did not
    EXPECT_FALSE(image("same-site", "http://www.shop.test"));
    EXPECT_TRUE(image("same-site", "http://www.shop.test", "http://img.shop.test/a.png"));
    EXPECT_TRUE(image("same-site", "https://www.shop.test", "http://img.shop.test/a.png"));
    // Two customers of one host are two sites
    EXPECT_FALSE(image("same-site", "https://a.github.io", "https://b.github.io/x.png"));
    // An opaque or unknown requester is of no site
    for (const char* nobody : {"", "null", "about:srcdoc", "data:text/html,x", "file:///home/x.html"}) {
        EXPECT_FALSE(image("same-site", nobody)) << nobody;
        EXPECT_FALSE(image("same-origin", nobody)) << nobody;
        EXPECT_TRUE(image("cross-origin", nobody)) << nobody;
    }
    EXPECT_FALSE(image("same-site", "", ""));   // two unknowns are not the same site
    EXPECT_FALSE(image("same-origin", "", ""));
    // Case matters, and two values are none
    for (const char* none : {"Same-Origin", "same-origin, same-site", "nonsense", ""})
        EXPECT_TRUE(image(none, "https://evil.test")) << none;
    // It does not open what ORB blocks
    EXPECT_FALSE(allowed("image", {{"Content-Type", "text/html"}, {"Cross-Origin-Resource-Policy", "cross-origin"}}, kHtml));
}

TEST(ResponseFilterPolicy, WithoutFactsTheRequesterIsUnknown) {
    for (const char* policy : {"same-origin", "same-site"})
        EXPECT_FALSE(allowed("image", {{"Cross-Origin-Resource-Policy", policy}}, kPng)) << policy;
    EXPECT_TRUE(allowed("image", {}, kPng));
}
