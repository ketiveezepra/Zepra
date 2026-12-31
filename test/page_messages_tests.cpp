// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file page_messages_tests.cpp
 * @brief The fields of the messages between the browser and a page process:
 *        every message there and back, damaged, too long and out of range
 */

#include "page_messages.hpp"

#include "rpc.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <random>

using namespace Zepra::PageProcess;
using Zepra::Ipc::Writer;

namespace {

using Bytes = std::vector<uint8_t>;
using Kind = FrameDocumentAnswer::Kind;

const std::string kUrl = "https://a.test/x?q=\xC3\xA9#f";
const std::string kNoText = std::string("a\xFF\0b", 4);   // bytes that are no UTF-8

Body inlineBody() { return {0, 4, kNoText}; }

FrameDocumentAnswer frameAnswer() {
    return {Kind::Document, 7, 200, kUrl, "text/html; charset=x", "inline", "https://a.test/", {"sandbox", "frame-src *"},
            {9, 100'000, "<p>"}, ""};
}

Commit commit() {
    return {kTabDocument, kUrl, "text/html", "T\xC3\xAFtle", "https://b.test/", {"frame-src 'self'", kNoText}, 3, 5000, 4,
            60, 12.5, true, true, true, 6, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10.25}, true, 404, 1ull << 40};
}

FetchAnswer fetchAnswer() {
    return {206, "Partial\xE9", {{"x-a", kNoText}, {"x-b", ""}}, kUrl, true, true, "why", inlineBody()};
}

/// Calls `each` with messages of every struct. No field has its default
/// value in all of a struct's messages, so a field left out is noticed.
template <class Each>
void forEveryMessage(Each each) {
    each(Hello{"abc"});
    each(commit());
    each(InputEvent{~0ull, InputKind::Text, -1.5f, 2.25f, 5, kShift | kMeta, true, true, -1, 77, "\xC3\xA9", true});
    each(ResizeView{1280, 720, 1.1f, 2});
    each(Visibility{true, false, false});
    each(Visibility{false, true, false});
    each(Visibility{false, false, true});
    each(SurfaceBuffer{3, 1, 100, 50, 448, 24576});
    each(StorageChanged{2});
    each(FrameDone{8, 1});
    each(Environment{1920, 1080, true, false, Contrast::Custom});
    each(Environment{1920, 1080, false, true, Contrast::More});
    each(ShowEntry{kUrl, true, 5, 4096, true, 300.5f, 9});
    each(EditCommand{EditKind::Paste, "pasted"});
    each(EditCommand{EditKind::SelectAll, ""});
    each(Ready{"abc", 13, -1, "detail", 3, 6});
    each(FrameReady{4, 1});
    each(Title{"A title"});
    each(Cursor{true});
    each(Tint{true, 0xFFEEDD});
    each(ScrollState{1.5f, 9000});
    each(UnhandledKey{1ull << 50});
    each(ConsoleLine{ConsoleLevel::Clear, "text", "https://a.test/a.js", 12});
    each(NavigateRequest{2, NavigateWhere::OtherApp, NavigateCause::Form, kUrl, true, "text/plain", 6, true});
    each(HistoryUpdate{true, kUrl, true, 7, true, 55.5f});
    each(HistoryTraverse{-2});
    each(CopyText{3, 12});
    each(LoadState{true, false});
    each(LoadState{false, true});
    each(DocumentGone{2});
    each(FetchRequest{1, 2, kUrl, "PUT", "font", "no-cors", "include", {{"accept", "*/*"}}, 3, 2, true, kUrl});
    each(fetchAnswer());
    each(FetchCancel{1, 2});
    each(CookieGet{1});
    each(CookieGetAnswer{inlineBody()});
    each(CookieSet{1, "a=" + kNoText});
    each(CookieSetAnswer{true});
    each(BodyRead{1, 61440});
    each(BodyReadAnswer{kNoText});
    each(UploadChunk{1, kNoText, true});
    each(FrameDocument{1, 2, kUrl, true, "multipart/form-data; boundary=----ZepraFormBoundary01", 3, "origin", true});
    each(frameAnswer());
    FrameDocumentAnswer other;
    other.kind = Kind::Error;
    other.error = "Refused";
    each(other);
    other = {};
    each(other);
    other.kind = Kind::NoContent;
    each(other);
    each(LocalDocument{1, 2, true});
    each(LocalDocumentAnswer{2});
    each(StorageOp{1, StorageOpKind::Set, StorageArea::Session, kNoText, kNoText, 0, 4});
    each(StorageOp{1, StorageOpKind::Set, StorageArea::Local, "k", "", 5, 0});
    each(StorageOpAnswer{true, false, 6, inlineBody()});
    each(StorageOpAnswer{false, true, 6, {2, 9, "12345678"}});
    each(DocumentPolicies{1, {"frame-src 'none'"}});
}

template <class T>
size_t room() {
    if constexpr (requires { T::kType; }) {
        const auto* rule = Zepra::Ipc::ruleFor(static_cast<uint16_t>(T::kType));
        return rule->maxPayload - (rule->pipe == Zepra::Ipc::Pipe::Rpc ? 8 : 0);
    }
    return Zepra::Ipc::kMaxReplyBody;
}

template <class T>
testing::AssertionResult returns(const T& message) {
    const Bytes bytes = encode(message);
    if (bytes.empty()) return testing::AssertionFailure() << "not encoded";
    if (bytes.size() > room<T>()) return testing::AssertionFailure() << bytes.size() << " bytes are too many";
    T back;
    if (!decode(bytes, back)) return testing::AssertionFailure() << "not decoded";
    if (!(back == message)) return testing::AssertionFailure() << "came back changed";
    return testing::AssertionSuccess();
}

/// encode() refuses what decode() would
template <class T>
testing::AssertionResult refused(const T& message) {
    return encode(message).empty() ? testing::AssertionSuccess() : testing::AssertionFailure() << "encoded";
}

template <class T>
bool reads(const Bytes& bytes) {
    T out;
    return decode(bytes, out);
}

/// Changes one byte
Bytes with(Bytes bytes, size_t at, uint8_t value) {
    bytes.at(at) = value;
    return bytes;
}

} // namespace

TEST(PageMessages, EveryMessageComesBack) {
    forEveryMessage([](const auto& message) { EXPECT_TRUE(returns(message)) << typeid(message).name(); });
}

TEST(PageMessages, CutShortOrWithBytesLeftIsRefused) {
    forEveryMessage([](const auto& message) {
        using T = std::remove_cvref_t<decltype(message)>;
        Bytes bytes = encode(message);
        T untouched = message;
        for (size_t size = 0; size < bytes.size(); ++size) {
            EXPECT_FALSE(decode(std::span(bytes).first(size), untouched)) << typeid(T).name() << " at " << size;
            ASSERT_TRUE(untouched == message);
        }
        bytes.push_back(0);
        EXPECT_FALSE(decode(bytes, untouched)) << typeid(T).name();
    });
}

// Whatever is accepted is within the limits: it can be written again
TEST(PageMessages, DamagedBytes) {
    std::mt19937 random(1);
    size_t passed = 0;
    forEveryMessage([&](const auto& message) {
        using T = std::remove_cvref_t<decltype(message)>;
        const Bytes good = encode(message);
        for (int round = 0; round < 3000; ++round) {
            Bytes bytes = good;
            for (unsigned changes = 1 + random() % 3; changes > 0; --changes)
                bytes[random() % bytes.size()] = static_cast<uint8_t>(random() % 2 ? random() : 0xFF);
            T out;
            if (!decode(bytes, out)) continue;
            ++passed;
            ASSERT_EQ(encode(out), bytes) << typeid(T).name();
        }
    });
    EXPECT_GT(passed, 0u);
}

TEST(PageMessages, NoNumberThatIsNone) {
    for (double bad : {std::nan(""), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        const float small = static_cast<float>(bad);
        EXPECT_TRUE(refused(ScrollState{small, 1}));
        EXPECT_TRUE(refused(ScrollState{1, small}));
        EXPECT_TRUE(refused(ResizeView{1, 1, small, 1}));
        Commit one = commit();
        one.scrollTo = bad;
        EXPECT_TRUE(refused(one));
        one = commit();
        one.timing[9] = bad;
        EXPECT_TRUE(refused(one));
        const auto bits = std::bit_cast<uint32_t>(small);
        EXPECT_FALSE(reads<ScrollState>(Writer().u32(bits).u32(0).payload()));
        EXPECT_FALSE(reads<ScrollState>(Writer().u32(0).u32(bits).payload()));
        const auto wide = std::bit_cast<uint64_t>(bad);
        const Bytes good = encode(commit());
        const Bytes scroll = Writer().u64(std::bit_cast<uint64_t>(12.5)).payload();
        const auto at = std::search(good.begin(), good.end(), scroll.begin(), scroll.end());
        ASSERT_NE(at, good.end());
        Bytes changed = good;
        const Bytes replacement = Writer().u64(wide).payload();
        std::copy(replacement.begin(), replacement.end(), changed.begin() + (at - good.begin()));
        EXPECT_FALSE(reads<Commit>(changed));
    }
    EXPECT_TRUE(reads<ScrollState>(Writer().u32(0).u32(0).payload()));
}

TEST(PageMessages, UnknownEnumValuesAreRefused) {
    const auto edges = [](auto read, const Bytes& good, size_t at, uint8_t last) {
        EXPECT_TRUE(read(with(good, at, last)));
        for (int bad : {last + 1, 0x7F, 0xFF}) EXPECT_FALSE(read(with(good, at, static_cast<uint8_t>(bad)))) << bad;
    };
    edges(reads<InputEvent>, encode(InputEvent{}), 8, 6);
    edges(reads<InputEvent>, encode(InputEvent{}), 17, 5);    // the button
    edges(reads<InputEvent>, encode(InputEvent{}), 18, 15);   // the modifiers
    edges(reads<InputEvent>, encode(InputEvent{}), 19, 1);    // a boolean
    edges(reads<Environment>, encode(Environment{}), 10, 3);
    edges(reads<EditCommand>, encode(EditCommand{}), 0, 3);
    edges(reads<ConsoleLine>, encode(ConsoleLine{}), 0, 7);
    NavigateRequest navigate;
    navigate.fromDoc = 1;
    edges(reads<NavigateRequest>, encode(navigate), 4, 3);
    edges(reads<NavigateRequest>, encode(navigate), 5, 2);
    edges(reads<StorageOp>, encode(StorageOp{1}), 4, 6);
    edges(reads<StorageOp>, encode(StorageOp{1}), 5, 1);
    edges(reads<FrameReady>, encode(FrameReady{}), 4, 1);
    edges(reads<FrameDone>, encode(FrameDone{}), 4, 1);
    Ready ready;
    edges(reads<Ready>, encode(ready), 4, 16);
    edges(reads<Ready>, encode(ready), 13, 3);
    FrameDocumentAnswer frame;
    frame.kind = Kind::NoContent;
    EXPECT_TRUE(reads<FrameDocumentAnswer>({2}) && reads<FrameDocumentAnswer>({3}));
    EXPECT_FALSE(reads<FrameDocumentAnswer>({4}) || reads<FrameDocumentAnswer>({0xFF}));
    FetchRequest fetch{1, 1};
    fetch.priority = 3;
    EXPECT_TRUE(refused(fetch));
}

TEST(PageMessages, DocumentNumbers) {
    EXPECT_TRUE(refused(StorageChanged{0}));
    EXPECT_TRUE(refused(DocumentGone{0}));
    EXPECT_TRUE(refused(DocumentGone{kTabDocument}));
    EXPECT_TRUE(refused(CookieGet{0}));
    EXPECT_TRUE(refused(LocalDocument{1, 0}));
    EXPECT_TRUE(refused(LocalDocumentAnswer{kTabDocument}));
    EXPECT_FALSE(reads<DocumentGone>(Writer().u32(1).payload()));
    EXPECT_FALSE(reads<CookieGet>(Writer().u32(0).payload()));
    Commit one = commit();
    one.doc = 2;
    EXPECT_TRUE(refused(one));
    FrameDocument frame{1, 0, kUrl};   // whoever asked may be gone
    EXPECT_TRUE(returns(frame));
    frame.around = 0;
    EXPECT_TRUE(refused(frame));
}

TEST(PageMessages, NumbersInRange) {
    EXPECT_TRUE(refused(ResizeView{16385, 1}));
    EXPECT_TRUE(refused(ResizeView{1, 1, 0, 1}));
    EXPECT_TRUE(refused(ResizeView{1, 1, 1, -1}));
    EXPECT_TRUE(refused(Tint{true, 0x1000000}));
    EXPECT_TRUE(returns(SurfaceBuffer{1, 0, 8192, 8192, 32768, 8192ull * 32768}));
    EXPECT_TRUE(refused(SurfaceBuffer{1, 0, 8193, 1, 40000, 40000}));
    EXPECT_TRUE(refused(SurfaceBuffer{1, 0, 0, 1, 40, 40}));
    EXPECT_TRUE(refused(SurfaceBuffer{1, 0, 10, 2, 39, 100}));   // a row is shorter than its pixels
    EXPECT_TRUE(refused(SurfaceBuffer{1, 0, 10, 2, 40, 79}));    // the memory is shorter than its rows
    EXPECT_TRUE(refused(SurfaceBuffer{1, 0, 8192, 8192, 0x80000000, 0}));
    FetchAnswer answer;
    answer.status = -1;
    EXPECT_TRUE(refused(answer));
    EXPECT_TRUE(refused(CopyText{0, 1}));
    EXPECT_TRUE(refused(CopyText{1, kMostUpload + 1}));
}

TEST(PageMessages, BodiesAreConsistent) {
    EXPECT_TRUE(refused(CookieGetAnswer{{0, 5, "1234"}}));   // more, but no number to read it with
    EXPECT_TRUE(refused(CookieGetAnswer{{3, 4, "1234"}}));   // a number, but nothing left to read
    EXPECT_TRUE(refused(CookieGetAnswer{{3, 3, "1234"}}));
    EXPECT_TRUE(refused(CookieGetAnswer{{3, kMostBody + 1, ""}}));
    EXPECT_TRUE(returns(CookieGetAnswer{{3, kMostBody, ""}}));
    EXPECT_FALSE(reads<CookieGetAnswer>(Writer().u32(0).u64(9).string("1234").payload()));
    Commit one = commit();
    one.bodyId = 0;
    EXPECT_TRUE(refused(one));
    one.bodySize = 0;
    EXPECT_TRUE(returns(one));
    EXPECT_TRUE(refused(ShowEntry{kUrl, false, 5, 10}));
    EXPECT_TRUE(refused(ShowEntry{kUrl, true, 0, 0}));
    EXPECT_TRUE(refused(HistoryUpdate{true, kUrl, false, 5}));
    EXPECT_TRUE(refused(StorageOp{1, StorageOpKind::Get, StorageArea::Local, "k", "v"}));
    EXPECT_TRUE(refused(StorageOp{1, StorageOpKind::Remove, StorageArea::Local, "k", "", 1}));
    EXPECT_TRUE(refused(StorageOp{1, StorageOpKind::Set, StorageArea::Local, "k", "v", 1}));
    EXPECT_TRUE(refused(EditCommand{EditKind::Copy, "text"}));
}

TEST(PageMessages, TextsAtTheirLimits) {
    const auto text = [](size_t size) { return std::string(size, 'u'); };
    EXPECT_TRUE(returns(HistoryUpdate{true, text(kMostUrl)}));
    EXPECT_TRUE(refused(HistoryUpdate{true, text(kMostUrl + 1)}));
    EXPECT_FALSE(reads<HistoryUpdate>(
        Writer().u8(1).string(text(kMostUrl + 1)).u8(0).u32(0).u8(0).u32(0).payload()));
    EXPECT_TRUE(refused(HistoryUpdate{true, "\xFF"}));
    EXPECT_TRUE(returns(EditCommand{EditKind::Paste, text(kMostPaste)}));
    EXPECT_TRUE(refused(EditCommand{EditKind::Paste, text(kMostPaste + 1)}));
    InputEvent typed;
    typed.text = text(kMostTypedText);
    EXPECT_TRUE(returns(typed));
    typed.text += 'u';
    EXPECT_TRUE(refused(typed));
    EXPECT_TRUE(returns(CookieSet{1, text(kMostCookieText)}));
    EXPECT_TRUE(refused(CookieSet{1, text(kMostCookieText + 1)}));
    EXPECT_TRUE(returns(UploadChunk{1, text(kBodyPiece)}));
    EXPECT_TRUE(refused(UploadChunk{1, text(kBodyPiece + 1)}));
    EXPECT_TRUE(returns(BodyReadAnswer{text(kBodyPiece)}));
    EXPECT_TRUE(refused(BodyReadAnswer{text(kBodyPiece + 1)}));
    EXPECT_TRUE(returns(StorageOp{1, StorageOpKind::Set, StorageArea::Local, text(kMostStorageKey), text(kMostInlineValue)}));
    EXPECT_TRUE(refused(StorageOp{1, StorageOpKind::Get, StorageArea::Local, text(kMostStorageKey + 1)}));

    FetchRequest fetch{1, 1};
    fetch.headers.assign(kMostHeaders, {"a", "b"});
    EXPECT_TRUE(returns(fetch));
    fetch.headers.emplace_back("a", "b");
    EXPECT_TRUE(refused(fetch));
    EXPECT_FALSE(reads<FetchRequest>(
        Writer().u32(1).u32(1).string("").string("").string("").string("").string("").u32(0xFFFFFFFF).payload()));
    fetch.headers.assign(2, {"a", text(40'000)});   // each fits, both do not
    EXPECT_TRUE(refused(fetch));
    fetch.headers.clear();
    fetch.method = text(65);
    EXPECT_TRUE(refused(fetch));

    // Only shown: cut by the sender, but a receiver takes no more than the limit
    Title title;
    ASSERT_TRUE(decode(encode(Title{text(5000) + "\xFF"}), title));
    EXPECT_EQ(title.title, text(kMostTitle));
    EXPECT_FALSE(reads<Title>(Writer().string(text(kMostTitle + 1)).payload()));
    EXPECT_FALSE(reads<Title>(Writer().bytes(Bytes{0xFF}).payload()));
    ConsoleLine line;
    ASSERT_TRUE(decode(encode(ConsoleLine{ConsoleLevel::Log, text(100'000), text(100'000), 1}), line));
    EXPECT_EQ(line.text.size(), kMostConsoleText);
    Ready ready;
    ASSERT_TRUE(decode(encode(Ready{text(128), 16, 1, text(5000), 3, 9}), ready));
}

TEST(PageMessages, TheLargestDocumentFits) {
    Commit large = commit();
    large.url = std::string(kMostUrl, 'u');
    large.mimeType = std::string(kMostHeaderValue, 'm');
    large.title = std::string(kMostTitle, 't');
    large.referrer = std::string(kMostReferrer, 'r');
    large.policies.assign(kMostPolicies, std::string(kMostPolicyText / kMostPolicies, 'p'));
    EXPECT_TRUE(returns(large));

    FrameDocumentAnswer frame = frameAnswer();
    frame.url = large.url;
    frame.contentType = frame.disposition = large.mimeType;
    frame.referrer = large.referrer;
    frame.policies = large.policies;
    EXPECT_TRUE(returns(frame));

    // What is longer still
    large.mimeType += 'm';
    large.title += 't';
    large.referrer += 'r';
    large.policies.push_back("sandbox");
    Commit got;
    ASSERT_TRUE(decode(encode(large), got));
    EXPECT_EQ(got.url, large.url);
    EXPECT_EQ(got.mimeType, "application/octet-stream");
    EXPECT_EQ(got.title.size(), kMostTitle);
    EXPECT_EQ(got.referrer, "");
    EXPECT_EQ(got.policies, std::vector<std::string>{"frame-src 'none'; sandbox"});
    frame.policies = {std::string(kMostPolicyText + 1, 'p')};
    frame.disposition = "attachment; filename=" + std::string(5000, 'n');
    frame.contentType.clear();
    FrameDocumentAnswer gotFrame;
    ASSERT_TRUE(decode(encode(frame), gotFrame));
    EXPECT_EQ(gotFrame.policies, got.policies);
    EXPECT_EQ(gotFrame.disposition, frame.disposition.substr(0, kMostHeaderValue));
    large.url += 'u';
    EXPECT_TRUE(refused(large));
}

TEST(PageMessages, OtherOriginSaysNothingElse) {
    FrameDocumentAnswer answer = frameAnswer();
    answer.error = "secret";
    answer.kind = Kind::OtherOrigin;
    EXPECT_EQ(encode(answer), Bytes{2});
    answer.kind = Kind::NoContent;
    EXPECT_EQ(encode(answer), Bytes{3});
}

TEST(PageMessages, OnlyFormContentTypes) {
    for (const char* good : {"application/x-www-form-urlencoded", "text/plain", "multipart/form-data; boundary=----Zepra_0aZ"})
        EXPECT_TRUE(isFormType(good)) << good;
    for (const char* bad : {"", "application/json", "text/plain; charset=utf-8", "TEXT/PLAIN", "multipart/form-data",
                            "multipart/form-data; boundary=", "multipart/form-data; boundary=a\r\nX: y",
                            "multipart/form-data; boundary=a; b=c", "text/plain\n"})
        EXPECT_FALSE(isFormType(bad)) << bad;
    EXPECT_FALSE(isFormType("multipart/form-data; boundary=" + std::string(71, 'a')));
    NavigateRequest navigate{1, NavigateWhere::Here, NavigateCause::Form, kUrl, true, "application/json", 1};
    EXPECT_TRUE(refused(navigate));
    FrameDocument frame{1, 1, kUrl, true, "application/json", 1};
    EXPECT_TRUE(refused(frame));
    navigate.contentType = "text/plain";
    ASSERT_TRUE(returns(navigate));
    navigate.post = false;   // a GET has neither
    EXPECT_TRUE(refused(navigate));
    navigate.contentType.clear();
    EXPECT_TRUE(refused(navigate));
    navigate.uploadId = 0;
    EXPECT_TRUE(returns(navigate));
    // From a sender that does not check
    const auto bytes = [](const char* type) {
        return Writer().u32(1).u8(0).u8(1).string("https://b.test/").u8(1).string(type).u32(1).u8(0).payload();
    };
    EXPECT_TRUE(reads<NavigateRequest>(bytes("text/plain")));
    EXPECT_FALSE(reads<NavigateRequest>(bytes("application/json")));
}

TEST(PageMessages, BodiesStartInTheirAnswer) {
    FetchAnswer answer = fetchAnswer();
    ASSERT_TRUE(startBody(answer, "short", 5));
    EXPECT_EQ(answer.body, (Body{0, 5, "short"}));
    ASSERT_TRUE(startBody(answer, "", 5));
    EXPECT_EQ(answer.body, Body{});
    ASSERT_TRUE(startBody(answer, std::string(kBodyPiece, 'b'), 5));
    EXPECT_EQ(answer.body.id, 0u);

    const std::string large(200'000, 'b');
    ASSERT_TRUE(startBody(answer, large, 5));
    EXPECT_EQ(answer.body.id, 5u);
    EXPECT_EQ(answer.body.size, large.size());
    EXPECT_EQ(answer.body.first.size(), kBodyPiece);
    EXPECT_TRUE(returns(answer));
    EXPECT_FALSE(startBody(answer, large, 0));

    // Large headers leave less room, and at some point none
    answer.headers = {{"a", std::string(50'000, 'h')}};
    ASSERT_TRUE(startBody(answer, large, 5));
    EXPECT_LT(answer.body.first.size(), 16'000u);
    EXPECT_EQ(encode(answer).size(), Zepra::Ipc::kMaxReplyBody);
    EXPECT_TRUE(returns(answer));
    answer.headers = {{"a", std::string(65'500, 'h')}};
    EXPECT_FALSE(startBody(answer, "", 5));
}

TEST(PageMessages, StorageChanges) {
    const std::vector<StorageChange> changes = {
        {StorageArea::Session, false, kNoText, std::nullopt, std::string(3'000'000, 'v'), kUrl},
        {StorageArea::Local, true, "", std::nullopt, std::nullopt, kUrl},
        {StorageArea::Local, false, "k", "", std::nullopt, ""},
    };
    std::vector<StorageChange> back;
    ASSERT_TRUE(unpackChanges(packChanges(changes), back));
    EXPECT_EQ(back, changes);
    const std::string small = packChanges({changes[1], changes[2]});
    const size_t first = packChanges({changes[1]}).size();
    for (size_t size = 1; size < small.size(); ++size)
        EXPECT_EQ(unpackChanges(std::string_view(small).substr(0, size), back), size == first) << size;
    EXPECT_FALSE(unpackChanges("\x02" + small.substr(1), back));
    ASSERT_TRUE(unpackChanges("", back));
    EXPECT_TRUE(back.empty());
}

TEST(PageMessages, PolicyTexts) {
    using Texts = std::vector<std::string>;
    EXPECT_EQ(headerPolicyTexts({"script-src 'nonce-x'; Frame-Src  a.test ;sandbox allow-scripts", "img-src *",
                                 "default-src 'self', frame-ancestors 'none'; report-uri /r"}),
              (Texts{"Frame-Src  a.test; sandbox allow-scripts", "default-src 'self'", "frame-ancestors 'none'"}));
    EXPECT_EQ(headerPolicyTexts({"", ";;", " , ", "sandbox"}), Texts{"sandbox"});
    EXPECT_EQ(headerPolicyTexts({"frame-src 'none'; FRAME-SRC *;sandbox; sandbox x"}), Texts{"frame-src 'none'; sandbox"});
    EXPECT_EQ(metaPolicyTexts({"child-src a.test/x,y"}), Texts{"child-src a.test/x,y"});
    // The rest of a long header does not count
    EXPECT_EQ(headerPolicyTexts({"script-src " + std::string(50'000, 's') + "; frame-src b.test"}), Texts{"frame-src b.test"});
}

// More would only cost the browser time: metaPolicyTexts() never makes such a one
TEST(PageMessages, APolicyNamesADirectiveOnce) {
    const std::string all = "sandbox; frame-ancestors a; frame-src b; child-src c; default-src d";
    std::string many;
    for (int i = 0; i < 1000; ++i) many += all + "; x" + std::to_string(i) + ";";
    DocumentPolicies message{1, metaPolicyTexts({many})};
    ASSERT_EQ(message.policies, std::vector<std::string>{all});
    const std::vector<uint8_t> bytes = encode(message);
    DocumentPolicies back;
    ASSERT_TRUE(decode(bytes, back));
    EXPECT_EQ(back, message);
    EXPECT_TRUE(encode(DocumentPolicies{1, {all + ";"}}).empty());
    // The same length with one more ';' in it
    std::vector<uint8_t> changed = bytes;
    changed.back() = ';';
    EXPECT_FALSE(decode(changed, back));
}

TEST(PageMessages, TextIsCutBetweenCharacters) {
    EXPECT_EQ(fitText("abc", 3), "abc");
    EXPECT_EQ(fitText("abcd", 3), "abc");
    EXPECT_EQ(fitText("ab\xC3\xA9", 3), "ab");
    EXPECT_EQ(fitText("\xF0\x9F\x98\x80\xF0\x9F\x98\x80", 7), "\xF0\x9F\x98\x80");
    EXPECT_EQ(fitText("a\xFF" "b", 9), "a\xEF\xBF\xBD" "b");
    EXPECT_EQ(fitText("a\xC3", 9), "a\xEF\xBF\xBD");
    EXPECT_EQ(fitText("", 0), "");
}

TEST(PageMessages, BuildId) {
    EXPECT_GE(buildId().size(), 16u);
    EXPECT_EQ(buildId(), buildId());
    EXPECT_TRUE(returns(Hello{buildId()}));
    Ready ready;
    ready.buildId = buildId();
    EXPECT_TRUE(returns(ready));
    EXPECT_TRUE(refused(Hello{std::string(129, 'a')}));
}
