// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * page_process_child_tests.cpp - the real browser program as a page process
 * (UI/browser/page_process.hpp), with the browser's side played by RemotePage
 * and the brokers over a site in memory. No network is used.
 *
 * ZEPRA_PAGE_FRAMES=<folder> keeps the last frame of every step as a PNG.
 */

#include <gtest/gtest.h>

#include "broker/document_broker.hpp"
#include "broker/net_broker.hpp"
#include "channel.hpp"
#include "cookie_manager.hpp"
#include "fetch_pool.hpp"
#include "input/events.h"
#include "nxmedia/decoder.h"
#include "page_ends.hpp"
#include "page_messages.hpp"
#include "process_launcher.hpp"
#include "remote_page.hpp"
#include "rpc.hpp"
#include "user_activation.hpp"

#include <unistd.h>
#include <zlib.h>

#include <atomic>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

// webcore takes these from the browser
int g_width = 1280;
int g_height = 800;

using namespace ZepraBrowser;
using namespace std::chrono_literals;
namespace PP = Zepra::PageProcess;
namespace Ipc = Zepra::Ipc;
namespace fs = std::filesystem;
using Broker::FrameToken;
using Broker::TransportRequest;
using Broker::TransportResponse;
using Clock = std::chrono::steady_clock;
using NXRender::KeyCode;
using PP::InputKind;

namespace {

/// The build of the program under test, which its Ready says. This program is another one.
std::string programsBuild;

} // namespace

// RemotePage compares with its own build: the linker sends it here (--wrap)
extern "C" const std::string& __wrap__ZN5Zepra11PageProcess7buildIdB5cxx11Ev() { return programsBuild; }

namespace {

const std::string kSite = "https://a.test";
constexpr int kWidth = 640, kHeight = 480;

struct Colour {
    int r = -1, g = -1, b = -1;
    bool operator==(const Colour&) const = default;
};
std::ostream& operator<<(std::ostream& out, const Colour& c) { return out << c.r << "," << c.g << "," << c.b; }

struct Picture {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    Colour at(int x, int y) const {
        const size_t i = (static_cast<size_t>(y) * width + x) * 4;
        return i + 3 < rgba.size() ? Colour{rgba[i], rgba[i + 1], rgba[i + 2]} : Colour{};
    }
    /// Pixels of the area that are darker than a grey
    int dark(int x, int y, int w, int h) const {
        int found = 0;
        for (int row = y; row < y + h; ++row)
            for (int column = x; column < x + w; ++column) {
                const Colour c = at(column, row);
                found += c.r >= 0 && c.r + c.g + c.b < 3 * 128;
            }
        return found;
    }
};

std::string png(int width, int height, const std::vector<uint8_t>& rgba) {
    std::string rows;
    for (int y = 0; y < height; ++y) {
        rows += '\0';
        rows.append(reinterpret_cast<const char*>(rgba.data()) + static_cast<size_t>(y) * width * 4, static_cast<size_t>(width) * 4);
    }
    uLongf size = compressBound(rows.size());
    std::string packed(size, '\0');
    compress2(reinterpret_cast<Bytef*>(packed.data()), &size, reinterpret_cast<const Bytef*>(rows.data()), rows.size(), 6);
    packed.resize(size);
    const auto number = [](uint32_t n) {
        return std::string{static_cast<char>(n >> 24), static_cast<char>(n >> 16), static_cast<char>(n >> 8), static_cast<char>(n)};
    };
    std::string out = "\x89PNG\r\n\x1a\n";
    const auto chunk = [&](const std::string& type, const std::string& data) {
        const std::string all = type + data;
        out += number(static_cast<uint32_t>(data.size())) + all +
               number(static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(all.data()), static_cast<uInt>(all.size()))));
    };
    chunk("IHDR", number(width) + number(height) + std::string("\x08\x06\0\0\0", 5));
    chunk("IDAT", packed);
    chunk("IEND", "");
    return out;
}

std::string solid(int width, int height, Colour c) {
    std::vector<uint8_t> rgba;
    for (int i = 0; i < width * height; ++i)
        for (int part : {c.r, c.g, c.b, 255}) rgba.push_back(static_cast<uint8_t>(part));
    return png(width, height, rgba);
}

std::string fileText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

/// A font of the system that no page gets without asking: a fixed width one
std::string monospaceFont() {
    for (const char* folder : {"/usr/share/fonts", "/usr/local/share/fonts"}) {
        std::error_code error;
        for (const auto& entry : fs::recursive_directory_iterator(folder, fs::directory_options::skip_permission_denied, error)) {
            const std::string name = entry.path().filename().string();
            if (entry.path().extension() == ".ttf" && name.find("Mono") != std::string::npos) return fileText(entry.path());
        }
    }
    return {};
}

/// The process's memory of itself, as the kernel tells it
std::string threadField(const fs::path& status, const std::string& name) {
    std::ifstream in(status);
    for (std::string line; std::getline(in, line);)
        if (line.rfind(name + ":", 0) == 0) return line.substr(line.find_first_not_of(" \t", name.size() + 1));
    return {};
}

class PageProcessChildTest : public ::testing::Test {
protected:
    PageProcessChildTest()
        : storage(frames), cookies(frames, jar), net(frames, [this](const TransportRequest& r) { return answer(r); }),
          documents(frames, [this](const TransportRequest& r) { return answer(r); }) {
        UA::clearAll();
        home = fs::temp_directory_path() / ("zepra-page-child-" + std::to_string(::getpid()));
        fs::create_directories(home);
        PageHostWiring wiring;
        wiring.fetch = [this](FrameToken token, const Broker::PageRequest& request, int, std::string* reason) {
            return net.fetch(token, request, reason);
        };
        wiring.document = [this](const Broker::FrameRecord& asker, FrameToken around, int pageId,
                                 const Broker::DocumentRequest& request, const std::function<bool()>& wanted) {
            return documents.fetch(asker, around, pageId, request, wanted);
        };
        wiring.post = [this](PagePool pool, const std::string& host, uint8_t priority, std::function<void()> job) {
            (pool == PagePool::Fetch ? fetchPool : framePool)->post(host, static_cast<FetchPool::Priority>(priority), std::move(job));
        };
        wiring.wake = [this](bool) {
            {
                std::lock_guard lock(wakeMutex);
                woken = true;
            }
            wakes.notify_one();
        };
        wiring.print = [this](const std::string& text) {
            std::lock_guard lock(mutex);
            printed += text;
        };
        wiring.launch = [this](PageEnds& ends) { launch(ends); };
        wiring.newPageId = [this](int) { return ++lastPageId; };
        wiring.forgetPageId = [](int) {};
        wiring.upload = [this](uint32_t texture, int width, int height, const uint8_t* pixels) {
            ++paints;
            shown = {width, height, {pixels, pixels + static_cast<size_t>(width) * height * 4}};
            return texture ? texture : ++lastTexture;
        };
        wiring.dropTexture = [](uint32_t) {};
        wiring.frames = &frames;
        wiring.cookies = &cookies;
        wiring.storage = &storage;
        if (programsBuild.empty()) askForBuild();
        host = std::make_unique<PageHost>(std::move(wiring));
    }

    ~PageProcessChildTest() override {
        page.reset();
        host.reset();
        fetchPool.reset();
        framePool.reset();
        UA::clearAll();
        std::error_code error;
        fs::remove_all(home, error);
        if (HasFailure()) std::cerr << printed;
    }

    void launch(PageEnds& ends) {
        Ipc::UniqueFd events, rpc, output;
        ASSERT_TRUE(Ipc::Channel::makePair(ends.events, events));
        ASSERT_TRUE(Ipc::Channel::makePair(ends.rpc, rpc));
        ASSERT_TRUE(makeOutputPipe(ends.output, output));
        const Ipc::UniqueFd program = Ipc::openProgram(ZEPRA_BROWSER_PROGRAM);
        Ipc::LaunchOptions options;
        options.program = program.get();
        options.arguments = {"zepra_browser", "--page-process"};
        options.environment = {"HOME=" + home.string(), "LANG=en_US.UTF-8"};
        options.descriptors = {{output.get(), 1}, {output.get(), 2}, {events.get(), 3}, {rpc.get(), 4}};
        Ipc::LaunchResult result = Ipc::launch(options);
        ASSERT_EQ(result.error, Ipc::LaunchError::None) << Ipc::describe(result.error);
        ends.process = std::move(result.process);
        pid = ends.process.pid();
    }

    /// Starts one that only says who it is
    void askForBuild() {
        PageEnds ends;
        launch(ends);
        Ipc::Channel events(std::move(ends.events), {Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web});
        const auto end = Clock::now() + 20s;
        while (Clock::now() < end) {
            Ipc::Message message;
            const auto got = events.receive(message);
            if (got == Ipc::ReceiveResult::Message) {
                PP::Ready ready;
                ASSERT_TRUE(message.type == PP::Ready::kType && PP::decode(message.payload, ready));
                std::string output;
                readOutput(ends.output.get(), output);
                ASSERT_EQ(ready.failure, 0) << ready.detail << "\n" << output;
                programsBuild = ready.buildId;
                return;
            }
            if (got != Ipc::ReceiveResult::Empty) break;
            std::this_thread::sleep_for(2ms);
        }
        std::string output;
        readOutput(ends.output.get(), output);
        FAIL() << "the program did not get ready\n" << output;
    }

    // ---- The site ----

    void serve(const std::string& path, const std::string& type, const std::string& body,
               Security::HeaderList headers = {}) {
        TransportResponse response;
        response.status = 200;
        response.headers = std::move(headers);
        response.headers.emplace_back("Content-Type", type);
        response.body = body;
        site[path.rfind("http", 0) == 0 ? path : kSite + path] = response;
    }

    TransportResponse answer(const TransportRequest& request) {
        std::lock_guard lock(mutex);
        asked.push_back(request);
        const auto found = site.find(request.url.substr(0, request.url.find('#')));
        TransportResponse response;
        if (found != site.end()) response = found->second;
        else response.status = 404;
        response.url = request.url;
        return response;
    }

    int asksFor(const std::string& url) {
        std::lock_guard lock(mutex);
        return static_cast<int>(std::count_if(asked.begin(), asked.end(), [&](const auto& one) { return one.url.rfind(url, 0) == 0; }));
    }

    // ---- The tab ----

    void open(const std::string& body, const std::string& path = "/", const std::string& type = "text/html",
              std::function<void(PP::Commit&)> change = {}) {
        page = host->start(1);
        page->environment({1920, 1080, false, false, {}});
        page->resize({kWidth, kHeight, 1, 1});
        page->show({true, true, true}, true);
        RemoteDocument document;
        document.head.url = kSite + path;
        document.head.mimeType = type;
        document.head.status = 200;
        if (change) change(document.head);
        document.body = body;
        ASSERT_TRUE(page->commit(std::move(document)));
        ASSERT_TRUE(until([&] { return page->hasPainted() && !page->look().loading; }, 20s)) << trouble();
    }

    template <class Condition> bool until(Condition condition, std::chrono::milliseconds limit = 8s) {
        const auto end = Clock::now() + limit;
        for (;;) {
            host->runMainThreadCalls();
            for (PageNews& one : page->takeNews()) {
                if (const auto* line = std::get_if<PP::ConsoleLine>(&one)) console += line->text + "\n";
                news.push_back(std::move(one));
            }
            page->picture();
            if (condition()) return true;
            if (Clock::now() > end || page->failure() != PageFailure::None) return false;
            // As the browser's loop, which a call of the page's wakes
            std::unique_lock lock(wakeMutex);
            wakes.wait_for(lock, 5ms, [this] { return woken; });
            woken = false;
        }
    }
    void settle(std::chrono::milliseconds time = 250ms) {
        until([] { return false; }, time);
    }
    bool says(const std::string& text) {
        return until([&] { return console.find(text + "\n") != std::string::npos; });
    }
    bool pixelIs(int x, int y, Colour colour) {
        return until([&] { return shown.at(x, y) == colour; });
    }
    std::string trouble() {
        std::lock_guard lock(mutex);
        return page->failureText() + " " + page->failureDetail() + "\nconsole:\n" + console + "printed:\n" + printed;
    }
    template <class T> std::vector<T> newsOf() {
        std::vector<T> out;
        for (const PageNews& one : news)
            if (const T* mine = std::get_if<T>(&one)) out.push_back(*mine);
        return out;
    }

    void keep(const std::string& name) {
        const char* folder = std::getenv("ZEPRA_PAGE_FRAMES");
        if (!folder || shown.rgba.empty()) return;
        std::ofstream(fs::path(folder) / (name + ".png"), std::ios::binary) << png(shown.width, shown.height, shown.rgba);
    }

    // ---- The user ----

    void pointer(InputKind kind, float x, float y, float wheel = 0) {
        PP::InputEvent event;
        event.kind = kind;
        event.x = x;
        event.y = y;
        event.over = true;
        event.wheel = wheel;
        if (kind == InputKind::Down || kind == InputKind::Up) event.button = static_cast<uint8_t>(NXRender::MouseButton::Left);
        event.pressed = kind == InputKind::Down;
        page->input(event);
    }
    void click(float x, float y) {
        pointer(InputKind::Move, x, y);
        pointer(InputKind::Down, x, y);
        pointer(InputKind::Up, x, y);
    }
    void key(KeyCode code, const std::string& text = "", uint8_t modifiers = 0) {
        PP::InputEvent event;
        event.kind = InputKind::Key;
        event.key = static_cast<uint32_t>(code);
        event.text = text;
        event.modifiers = modifiers;
        page->input(event);
        event.kind = InputKind::KeyUp;
        event.text.clear();
        page->input(event);
    }

    /// Every thread is under the filter and cannot gain rights
    void expectLocked() {
        int threads = 0;
        for (const auto& task : fs::directory_iterator("/proc/" + std::to_string(pid) + "/task")) {
            ++threads;
            EXPECT_EQ(threadField(task.path() / "status", "Seccomp"), "2") << threadField(task.path() / "status", "Name");
            EXPECT_EQ(threadField(task.path() / "status", "NoNewPrivs"), "1") << threadField(task.path() / "status", "Name");
        }
        EXPECT_GT(threads, 0);
    }

    fs::path home;
    std::mutex wakeMutex;
    std::condition_variable wakes;
    bool woken = false;
    std::mutex mutex;   // site, asked, printed
    std::map<std::string, TransportResponse> site;
    std::vector<TransportRequest> asked;
    std::string printed, console;
    std::vector<PageNews> news;
    Picture shown;
    int paints = 0, lastPageId = 1000;
    uint32_t lastTexture = 0;
    pid_t pid = 0;

    Broker::FrameRegistry frames;
    Zepra::Networking::CookieManager jar;
    Broker::StorageBroker storage;
    Broker::CookieBroker cookies;
    Broker::NetBroker net;
    Broker::DocumentBroker documents;
    std::unique_ptr<FetchPool> fetchPool = std::make_unique<FetchPool>(4, 4), framePool = std::make_unique<FetchPool>(2, 2);
    std::unique_ptr<PageHost> host;
    std::unique_ptr<RemotePage> page;
};

constexpr const char* kHead = "<!doctype html><meta charset=utf-8><style>body{margin:0;font:16px sans-serif}</style>";

// ---------------------------------------------------------------------------
// What it shows
// ---------------------------------------------------------------------------

TEST_F(PageProcessChildTest, TextStylesImagesAndAWebFont) {
    const std::string font = monospaceFont();
    ASSERT_FALSE(font.empty()) << "no monospace font on this machine";
    serve("/style.css", "text/css", "@font-face{font-family:Told;src:url(/told.ttf)}"
                                    ".box{position:absolute;top:0;left:0;width:100px;height:100px;background:rgb(10,120,30)}"
                                    "#told{font-family:Told,sans-serif}.told{position:absolute;left:20px;top:200px;font-size:24px}");
    serve("/told.ttf", "font/ttf", font);
    serve("/red.png", "image/png", solid(20, 20, {200, 0, 0}));
    serve("/shape.svg", "image/svg+xml",
          "<svg xmlns='http://www.w3.org/2000/svg' width='50' height='50'><rect width='50' height='50' fill='#0000ff'/></svg>");
    open(std::string(kHead) + "<title>First page</title><link rel=stylesheet href=/style.css><div class=box></div>"
         "<img src=/red.png style='position:absolute;left:100px;top:0;width:100px;height:100px'>"
         "<img src=/shape.svg style='position:absolute;left:200px;top:0'>"
         "<div style='position:absolute;left:300px;top:0;width:100px;height:100px;border-radius:50px;"
         "background:linear-gradient(#ff0,#f0f)'></div>"
         "<p style='position:absolute;left:20px;top:120px;font-size:32px;margin:0'>Hello from the page</p>"
         "<div class=told><span id=told>iiiii</span></div>"
         "<script>document.fonts.load('24px Told').then(()=>{const w=t=>{const c=document.getElementById('told');c.textContent=t;"
         "return c.getBoundingClientRect().width};setTimeout(()=>{console.log('mono '+(w('iiiii')===w('WWWWW')));"
         "document.getElementById('told').textContent='Fixed width'},300)})</script>");
    EXPECT_TRUE(pixelIs(50, 50, {10, 120, 30})) << shown.at(50, 50);
    EXPECT_TRUE(pixelIs(150, 50, {200, 0, 0})) << shown.at(150, 50);
    EXPECT_TRUE(pixelIs(225, 25, {0, 0, 255})) << shown.at(225, 25);
    EXPECT_EQ(shown.at(600, 400), (Colour{255, 255, 255}));
    EXPECT_GT(shown.dark(20, 120, 320, 40), 300);
    EXPECT_TRUE(says("mono true")) << trouble();
    EXPECT_EQ(page->look().title, "First page");
    settle();
    keep("text");
    expectLocked();
}

TEST_F(PageProcessChildTest, CanvasAndWebGl) {
    open(std::string(kHead) +
         "<canvas id=a width=200 height=200 style='position:absolute;left:0;top:0'></canvas>"
         "<canvas id=b width=200 height=200 style='position:absolute;left:200px;top:0'></canvas><script>"
         "const c=a.getContext('2d');c.fillStyle='rgb(1,2,200)';c.fillRect(0,0,200,200);c.fillStyle='#fff';"
         "c.font='30px sans-serif';c.fillText('Canvas',20,100);"
         "console.log('read '+c.getImageData(5,5,1,1).data.join());console.log('url '+a.toDataURL().slice(0,22));"
         "const g=b.getContext('webgl');if(!g)console.log('no webgl');else{"
         "g.clearColor(0,1,0,1);g.clear(g.COLOR_BUFFER_BIT);"
         "const s=(t,x)=>{const o=g.createShader(t);g.shaderSource(o,x);g.compileShader(o);"
         "if(!g.getShaderParameter(o,g.COMPILE_STATUS))console.log(g.getShaderInfoLog(o));return o};"
         "const p=g.createProgram();g.attachShader(p,s(g.VERTEX_SHADER,'attribute vec2 v;void main(){gl_Position=vec4(v,0,1);}'));"
         "g.attachShader(p,s(g.FRAGMENT_SHADER,'precision mediump float;void main(){gl_FragColor=vec4(1,0,0,1);}'));"
         "g.linkProgram(p);console.log('linked '+g.getProgramParameter(p,g.LINK_STATUS));g.useProgram(p);"
         "g.bindBuffer(g.ARRAY_BUFFER,g.createBuffer());"
         "g.bufferData(g.ARRAY_BUFFER,new Float32Array([-.5,-.5,.5,-.5,0,.5]),g.STATIC_DRAW);"
         "g.enableVertexAttribArray(0);g.vertexAttribPointer(0,2,g.FLOAT,false,0,0);g.drawArrays(g.TRIANGLES,0,3);"
         "console.log('error '+g.getError())}</script>");
    EXPECT_TRUE(says("read 1,2,200,255")) << trouble();
    EXPECT_TRUE(says("url data:image/png;base64,")) << trouble();
    EXPECT_TRUE(says("linked true")) << trouble();
    EXPECT_TRUE(says("error 0")) << trouble();
    EXPECT_TRUE(pixelIs(10, 10, {1, 2, 200})) << shown.at(10, 10);
    EXPECT_TRUE(pixelIs(210, 10, {0, 255, 0})) << shown.at(210, 10);
    EXPECT_TRUE(pixelIs(300, 110, {255, 0, 0})) << shown.at(300, 110);
    keep("canvas");
    expectLocked();
}

TEST_F(PageProcessChildTest, ScriptsAndWhatTheyAskFor) {
    serve("/a.js", "text/javascript", "window.order=(window.order||'')+'a'");
    serve("/b.js", "text/javascript", "window.order=(window.order||'')+'b'");
    serve("/m.js", "text/javascript", "export const word='module'");
    serve("/data.json", "application/json", "{\"n\":42}");
    serve("https://b.test/open.txt", "text/plain", "from b", {{"Access-Control-Allow-Origin", "*"}});
    serve("https://b.test/closed.txt", "text/plain", "secret of b");
    open(std::string(kHead) + "<script src=/a.js></script><script defer src=/b.js></script>"
         "<script type=module>import {word} from '/m.js';console.log('import '+word)</script><p>Scripts</p><script>"
         "const log=(n,p)=>p.then(v=>console.log(n+' '+v),e=>console.log(n+' failed '+e));"
         "addEventListener('load',()=>console.log('order '+order));"
         "log('fetch',fetch('/data.json').then(r=>r.json()).then(j=>j.n));"
         "log('cors',fetch('https://b.test/open.txt').then(r=>r.text()));"
         "log('closed',fetch('https://b.test/closed.txt').then(r=>r.text()).catch(()=>'refused'));"
         "const x=new XMLHttpRequest;x.open('GET','/data.json',false);x.send();console.log('xhr '+x.responseText);"
         "localStorage.setItem('k','v1');console.log('local '+localStorage.getItem('k'));"
         "sessionStorage.setItem('k','v2');console.log('session '+sessionStorage.getItem('k'));"
         "document.cookie='c=1';console.log('cookie '+document.cookie);"
         "console.log('random '+crypto.getRandomValues(new Uint8Array(8)).length);"
         "log('digest',crypto.subtle.digest('SHA-256',new Uint8Array(3)).then(d=>d.byteLength));"
         "console.log('date '+new Date(0).toLocaleString('en-US',{timeZone:'Asia/Kolkata'}));"
         "console.log('number '+new Intl.NumberFormat('de-DE').format(1234.5));"
         "const w=new Worker(URL.createObjectURL(new Blob(['postMessage(6*7)'])));w.onmessage=e=>console.log('worker '+e.data);"
         "requestAnimationFrame(()=>console.log('frame'));setTimeout(()=>console.log('timer'),30);"
         "console.log('origin '+location.origin+' '+self.origin);"
         "</script>");
    for (const char* line : {"order ab", "import module", "fetch 42", "cors from b", "closed refused", "xhr {\"n\":42}", "local v1",
                             "session v2", "cookie c=1", "random 8", "digest 32", "date 1/1/1970, 5:30:00 AM", "number 1.234,5",
                             "worker 42", "frame", "timer", "origin https://a.test https://a.test"})
        EXPECT_TRUE(says(line)) << line << "\n" << trouble();
    EXPECT_GT(storage.localUsage(kSite).first, 0u) << "the browser holds what it stored";
    expectLocked();
}

TEST_F(PageProcessChildTest, FramesOfItsOriginAndPlaceholdersForOthers) {
    serve("/inside.html", "text/html", "<body style='margin:0;background:rgb(0,90,200)'><script>parent.told=location.pathname;"
                                       "parent.postMessage('hi '+(parent.document.title),'*')</script>");
    serve("https://b.test/", "text/html", "<body style='background:#f00'>other");
    open(std::string(kHead) + "<title>Around</title><style>iframe{border:0;position:absolute;top:0;width:150px;height:150px}</style>"
         "<script>addEventListener('message',e=>console.log('message '+e.data+' '+e.origin))</script>"
         "<iframe id=one src=/inside.html></iframe>"
         "<iframe id=two src=https://b.test/ style='left:160px;width:200px'></iframe>"
         "<iframe id=three style='left:370px' srcdoc='<body style=\"margin:0;background:rgb(200,200,0)\">'></iframe>"
         "<iframe id=four style='left:0;top:200px' sandbox=allow-scripts srcdoc='<script>parent.postMessage(origin,\"*\")</script>'>"
         "</iframe><script>addEventListener('load',()=>{let d;try{d=two.contentDocument}catch(e){d='threw'}"
         "console.log('other '+d);console.log('own '+(one.contentDocument!==null)+' '+told)})</script>");
    EXPECT_TRUE(says("message hi Around https://a.test")) << trouble();
    EXPECT_TRUE(says("message null null")) << trouble();
    EXPECT_TRUE(says("other null")) << trouble();
    EXPECT_TRUE(says("own true /inside.html")) << trouble();
    EXPECT_TRUE(pixelIs(75, 75, {0, 90, 200})) << shown.at(75, 75);
    EXPECT_TRUE(pixelIs(440, 75, {200, 200, 0})) << shown.at(440, 75);
    settle();
    EXPECT_NE(shown.at(250, 140), (Colour{255, 0, 0}));
    EXPECT_GT(shown.dark(160, 0, 200, 150), 50) << "no words in the placeholder";
    EXPECT_EQ(asksFor("https://b.test"), 0);
    keep("frames");
    click(200, 46);
    ASSERT_TRUE(until([&] { return newsOf<PageNavigation>().size() == 1; })) << trouble();
    EXPECT_EQ(newsOf<PageNavigation>()[0].url, "https://b.test/");
    EXPECT_EQ(newsOf<PageNavigation>()[0].where, PP::NavigateWhere::NewTab);
    expectLocked();
}

/// One script after the other: what only the browser has fails for the page, and the page goes on
TEST_F(PageProcessChildTest, WhatThePageMayTryDoesNotEndIt) {
    serve("/tone.ogg", "audio/ogg", fileText(fs::path(ZEPRA_TEST_FOLDER) / "media/sine.ogg"));
    serve("/v.webm", "video/webm", fileText(fs::path(ZEPRA_TEST_FOLDER) / "media/video_vp9.webm"));
    const char* tries[] = {
        "indexedDB", "new Promise((y,n)=>{const r=indexedDB.open('x');r.onsuccess=()=>y('open');r.onerror=()=>y('error');r.onblocked=y})",
        "socket", "new Promise(y=>{const w=new WebSocket('wss://a.test/');w.onclose=()=>y('closed');w.onopen=()=>y('open')})",
        "events", "new Promise(y=>{const e=new EventSource('/events');e.onerror=()=>{e.close();y('error')};e.onopen=()=>y('open')})",
        "channel", "new Promise(y=>{const a=new BroadcastChannel('c'),b=new BroadcastChannel('c');b.onmessage=e=>y(e.data);"
                   "a.postMessage('heard');setTimeout(()=>y('silent'),500)})",
        "alert", "alert('x')", "confirm", "confirm('x')", "prompt", "prompt('x','y')", "print", "print()",
        "open", "window.open('/pop')", "notification", "Notification.requestPermission()",
        "clipboard", "navigator.clipboard.readText()", "write", "navigator.clipboard.writeText('x')",
        "position", "new Promise((y,n)=>navigator.geolocation.getCurrentPosition(y,e=>y(e.code)))",
        "estimate", "navigator.storage.estimate().then(e=>e.quota>0)", "threads", "navigator.hardwareConcurrency>0",
        "fullscreen", "document.documentElement.requestFullscreen()", "caches", "caches.open('x')",
        "key", "crypto.subtle.generateKey({name:'ECDSA',namedCurve:'P-256'},false,['sign']).then(k=>typeof k)",
        "wasm", "WebAssembly.instantiate(new Uint8Array([0,97,115,109,1,0,0,0])).then(()=>'ran')",
        "large", "new Uint8Array(200e6).length", "sound", "new Audio('/tone.ogg').play().then(()=>'plays')",
        "context", "new AudioContext().state", "webm", "new Promise(y=>{const v=document.createElement('video');v.muted=true;v.src='/v.webm';"
                                                      "v.onended=()=>y('ended');v.onerror=()=>y('error');v.play()})",
        "zones", "['Europe/London','America/New_York','Asia/Tokyo'].map(z=>new Date(0).toLocaleTimeString('en-GB',{timeZone:z})).join()",
        "compare", "['z','a','é'].sort(new Intl.Collator('fr').compare).join('')",
        "service", "navigator.serviceWorker.register('/sw.js')", "shared", "new SharedWorker('/sw.js')",
        "file", "(()=>{const i=document.createElement('input');i.type='file';i.click()})()",
        "download", "(()=>{const a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['x']));a.download='x';a.click()})()",
        "workers", "Promise.all([1,2,3,4,5,6].map(n=>new Promise(y=>{const w=new Worker(URL.createObjectURL("
                   "new Blob(['onmessage=e=>postMessage(e.data*2)'])));w.onmessage=e=>y(e.data);w.postMessage(n)}))).then(a=>a.join())"};
    std::string script = "<script>const wait=(p)=>Promise.race([p,new Promise(y=>setTimeout(()=>y('no answer'),4000))]);"
                         "const all=[];const go=async()=>{for(const [n,f] of all){let r;try{r=await wait(f())}catch(e){r='threw '+e}"
                         "console.log(n+': '+String(r))}console.log('all done')};addEventListener('load',go);";
    for (size_t i = 0; i < std::size(tries); i += 2)
        script += "all.push(['" + std::string(tries[i]) + "',()=>" + tries[i + 1] + "]);";
    open(std::string(kHead) + "<p>Tries</p>" + script + "</script>");
    EXPECT_TRUE(until([&] { return console.find("all done\n") != std::string::npos; }, 60s)) << trouble();
    for (const char* line : {"socket: closed", "events: error", "channel: silent", "confirm: false", "open: null", "wasm: ran", "large: 200000000",
                             "zones: 01:00:00,19:00:00,09:00:00", "workers: 2,4,6,8,10,12"})
        EXPECT_NE(console.find(std::string(line) + "\n"), std::string::npos) << line;
    const std::string video = nxmedia::avcodecAvailable() ? "webm: ended\n" : "webm: error\n";
    EXPECT_NE(console.find(video), std::string::npos) << video << console;
    EXPECT_EQ(page->failure(), PageFailure::None);
    expectLocked();
}

TEST_F(PageProcessChildTest, LettersOfManyScripts) {
    open(std::string(kHead) + "<div style='font-size:28px;padding:10px'>Latin \u00e9\u00df<br>\u0939\u093f\u0928\u094d\u0926\u0940<br>"
         "\u0ba4\u0bae\u0bbf\u0bb4\u0bcd<br>\u0627\u0644\u0639\u0631\u0628\u064a\u0629<br>\u4e2d\u6587 \u65e5\u672c\u8a9e<br>"
         "\U0001f600 \U0001f1ee\U0001f1f3<br><b>bold</b> <i>italic</i> <code>code</code> <span style='font-family:serif'>serif</span></div>");
    settle();
    keep("scripts");
    EXPECT_GT(shown.dark(0, 0, kWidth, kHeight), 1500);
    expectLocked();
}

TEST_F(PageProcessChildTest, PicturesOfManyKindsAndEffects) {
    std::string images;
    int number = 0;
    for (const char* folder : {"imagetest/img", "imagetest/svg"}) {
        for (const auto& entry : fs::directory_iterator(fs::path(ZEPRA_TEST_FOLDER) / folder)) {
            const std::string kind = entry.path().extension().string().substr(1), path = "/" + entry.path().filename().string();
            serve(path, kind == "svg" ? "image/svg+xml" : "image/" + std::string(kind == "jpg" ? "jpeg" : kind), fileText(entry.path()));
            images += "<img src='" + path + "' width=90 height=60 onload=\"console.log('shown')\" onerror=\"console.log('broken " + path + "')\"> ";
            ++number;
        }
    }
    open(std::string(kHead) + images + "<div style='display:flex;gap:10px'>"
         "<div style='width:80px;height:80px;background:#08f;filter:blur(4px)'></div>"
         "<div style='width:80px;height:80px;background:#f80;box-shadow:4px 4px 12px #000;transform:rotate(20deg)'></div>"
         "<div style='width:80px;height:80px;background:conic-gradient(red,blue,red);clip-path:circle(40%)'></div>"
         "<div style='width:80px;height:80px;background:#0a0;mix-blend-mode:multiply;opacity:.5'></div>"
         "<div style='width:80px;height:80px;backdrop-filter:blur(3px);border:2px dashed #a0a'></div></div>");
    settle(600ms);
    keep("pictures");
    size_t loaded = 0;
    for (size_t at = 0; (at = console.find("shown\n", at)) != std::string::npos; ++at) ++loaded;
    EXPECT_EQ(loaded, static_cast<size_t>(number)) << trouble();
    page->resize({3000, 2000, 1, 1});
    EXPECT_TRUE(until([&] { return shown.width == 3000 && shown.height == 2000; })) << trouble();
    expectLocked();
}

TEST_F(PageProcessChildTest, FramesThatGoElsewhereAreUsedAndHeldBack) {
    {
        std::lock_guard lock(mutex);
        TransportResponse away;
        away.status = 302;
        away.headers = {{"Location", "https://b.test/"}};
        site[kSite + "/away"] = away;
    }
    serve("https://b.test/", "text/html", "<body style='background:#f00'>other");
    serve("/first.html", "text/html", "<body style='margin:0'><a href=/second.html style='display:block;height:60px'>on</a>"
                                      "<input id=i style='width:100px;height:30px' oninput='parent.console.log(\"in frame \"+this.value)'>");
    serve("/second.html", "text/html", "<body style='margin:0;background:rgb(9,99,9)'><script>console.log('second '+history.length)</script>");
    open(std::string(kHead) + "<style>iframe{border:0;position:absolute;top:0;width:200px;height:150px}</style>"
         "<iframe src=/first.html></iframe><iframe src=/away style='left:220px'></iframe>");
    settle();
    EXPECT_EQ(asksFor(kSite + "/away"), 1);
    EXPECT_EQ(asksFor("https://b.test"), 0);
    EXPECT_NE(shown.at(300, 140), (Colour{255, 0, 0}));
    click(30, 75);
    key(KeyCode::X, "x");
    EXPECT_TRUE(says("in frame x")) << trouble();
    click(8, 8);
    EXPECT_TRUE(says("second 2")) << trouble();
    EXPECT_TRUE(pixelIs(100, 100, {9, 99, 9})) << shown.at(100, 100);
    EXPECT_TRUE(newsOf<PageNavigation>().empty()) << "a frame's link is not the tab's";
}

TEST_F(PageProcessChildTest, WhatTheDocumentCameWith) {
    serve("/inside.html", "text/html", "<body style='background:#f00'>");
    open(std::string(kHead) + "<div style='height:2000px'>tall</div><iframe src=/inside.html></iframe>"
         "<script>addEventListener('load',()=>{const t=performance.getEntriesByType('navigation')[0];"
         "console.log('from '+document.referrer);console.log('entries '+history.length);"
         "console.log('took '+(t.responseEnd>t.requestStart))})</script>",
         "/", "text/html", [](PP::Commit& head) {
             head.referrer = "https://b.test/";
             head.historyLength = 5;
             head.scrollTo = 700;
             head.policies = {"frame-src 'none'"};
             // (on the steady clock, which both processes read alike)
             const double asked = std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count() - 200;
             for (size_t i = 0; i < head.timing.size(); ++i) head.timing[i] = asked + 10.0 * i;
         });
    EXPECT_TRUE(says("from https://b.test/")) << trouble();
    EXPECT_TRUE(says("entries 5")) << trouble();
    EXPECT_TRUE(says("took true")) << trouble();
    EXPECT_TRUE(until([&] { return page->look().scrollY == 700; })) << page->look().scrollY;
    EXPECT_EQ(asksFor(kSite + "/inside.html"), 0);
}

TEST_F(PageProcessChildTest, ADocumentThatIsAnImage) {
    serve("/red.png", "image/png", solid(60, 60, {200, 0, 0}));
    open(solid(60, 60, {200, 0, 0}), "/red.png", "image/png");
    EXPECT_TRUE(until([&] {
        for (int y = 0; y < shown.height; y += 20)
            for (int x = 0; x < shown.width; x += 20) if (shown.at(x, y) == Colour{200, 0, 0}) return true;
        return false;
    })) << trouble();
    keep("image");
    expectLocked();
}

TEST_F(PageProcessChildTest, ADocumentThatIsAPdf) {
    const std::string pdf = fileText(fs::path(ZEPRA_TEST_FOLDER) / "fixtures/hello.pdf");
    ASSERT_FALSE(pdf.empty());
    open(pdf, "/hello.pdf", "application/pdf");
    EXPECT_TRUE(until([&] { return shown.dark(0, 0, kWidth, kHeight) > 100; })) << trouble();
    settle();
    keep("pdf");
    expectLocked();
}

TEST_F(PageProcessChildTest, AVideoInThePage) {
    if (!nxmedia::avcodecAvailable()) GTEST_SKIP() << "FFmpeg's libavcodec is not installed";
    const std::string video = fileText(fs::path(ZEPRA_TEST_FOLDER) / "media/video_h264.mp4");
    ASSERT_FALSE(video.empty());
    serve("/v.mp4", "video/mp4", video);
    open(std::string(kHead) + "<video id=v src=/v.mp4 controls muted style='position:absolute;left:0;top:0;width:320px;height:240px'>"
         "</video><script>v.onloadedmetadata=()=>console.log('size '+(v.videoWidth>0));"
         "v.onplaying=()=>console.log('playing');v.onended=()=>console.log('ended');"
         "v.play().then(()=>console.log('play'),e=>console.log('refused '+e))</script>");
    EXPECT_TRUE(says("size true")) << trouble();
    EXPECT_TRUE(says("play")) << trouble();
    EXPECT_TRUE(says("ended")) << trouble();
    settle();
    keep("video");
    expectLocked();
}

// ---------------------------------------------------------------------------
// What the user does
// ---------------------------------------------------------------------------

TEST_F(PageProcessChildTest, LinksFormsAndScriptsNavigate) {
    open(std::string(kHead) + "<style>a,button{position:absolute;left:0;width:200px;height:30px;display:block}</style>"
         "<a href=/next?x=1 style='top:0'>next</a><a href=https://b.test/new target=_blank style='top:40px'>new tab</a>"
         "<a href=mailto:x@b.test style='top:80px'>mail</a>"
         "<form method=post action=/send><input type=hidden name=q value='a b'>"
         "<button style='top:120px' type=submit>send</button></form>"
         "<button style='top:160px' onclick=\"location.replace('/script')\">script</button>"
         "<button style='top:200px' onclick=\"history.pushState({n:1},'','/pushed');console.log('at '+location.pathname+history.length)\">"
         "push</button><button style='top:240px' onclick='history.back()'>back</button>"
         "<div style='position:absolute;top:300px' id=over>nothing</div>");
    pointer(InputKind::Move, 20, 10);
    EXPECT_TRUE(until([&] { return page->look().overLink; }));
    pointer(InputKind::Move, 400, 400);
    EXPECT_TRUE(until([&] { return !page->look().overLink; }));

    const auto next = [&](size_t n) { return until([&] { return newsOf<PageNavigation>().size() == n; }); };
    click(20, 10);
    ASSERT_TRUE(next(1)) << trouble();
    EXPECT_EQ(newsOf<PageNavigation>()[0].url, kSite + "/next?x=1");
    EXPECT_EQ(newsOf<PageNavigation>()[0].where, PP::NavigateWhere::Here);
    EXPECT_FALSE(newsOf<PageNavigation>()[0].post);
    click(20, 50);
    ASSERT_TRUE(next(2)) << trouble();
    EXPECT_EQ(newsOf<PageNavigation>()[1].url, "https://b.test/new");
    EXPECT_EQ(newsOf<PageNavigation>()[1].where, PP::NavigateWhere::NewTab);
    click(20, 90);
    ASSERT_TRUE(next(3)) << trouble();
    EXPECT_EQ(newsOf<PageNavigation>()[2].where, PP::NavigateWhere::OtherApp);
    click(20, 130);
    ASSERT_TRUE(next(4)) << trouble();
    EXPECT_TRUE(newsOf<PageNavigation>()[3].post);
    EXPECT_EQ(newsOf<PageNavigation>()[3].url, kSite + "/send");
    EXPECT_EQ(newsOf<PageNavigation>()[3].body, "q=a+b");
    click(20, 170);
    ASSERT_TRUE(next(5)) << trouble();
    EXPECT_EQ(newsOf<PageNavigation>()[4].url, kSite + "/script");
    EXPECT_TRUE(newsOf<PageNavigation>()[4].replace);

    click(20, 210);
    EXPECT_TRUE(says("at /pushed2")) << trouble();
    ASSERT_TRUE(until([&] { return newsOf<PageHistoryEntry>().size() == 1; }));
    EXPECT_TRUE(newsOf<PageHistoryEntry>()[0].push);
    EXPECT_EQ(newsOf<PageHistoryEntry>()[0].url, kSite + "/pushed");
    EXPECT_NE(newsOf<PageHistoryEntry>()[0].state, nullptr);
    click(20, 250);
    ASSERT_TRUE(until([&] { return newsOf<PageTraversal>().size() == 1; })) << trouble();
    EXPECT_EQ(newsOf<PageTraversal>()[0].delta, -1);
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(PageProcessChildTest, TheBrowserGoesToAnotherEntry) {
    open(std::string(kHead) + "<div style='height:3000px'>tall</div><script>"
         "onpopstate=e=>console.log('pop '+JSON.stringify(e.state)+' '+location.pathname+' '+history.length)</script>");
    page->showEntry(kSite + "/before", nullptr, false, 500, 7);
    EXPECT_TRUE(says("pop null /before 7")) << trouble();
    EXPECT_TRUE(until([&] { return page->look().scrollY == 500; })) << page->look().scrollY;
}

TEST_F(PageProcessChildTest, TypingCopyingAndTheKeysItLeaves) {
    open(std::string(kHead) + "<input id=f style='position:absolute;left:10px;top:10px;width:300px;height:30px;font-size:20px'>"
         "<input id=g style='position:absolute;left:10px;top:60px;width:300px;height:30px'>"
         "<select id=s style='position:absolute;left:10px;top:110px;width:200px;height:30px'><option>one<option>two<option>three</select>"
         "<script>f.oninput=()=>console.log('f '+f.value);g.oninput=()=>console.log('g '+g.value);"
         "f.onkeydown=e=>console.log('key '+e.key+' '+e.code);s.onchange=()=>console.log('picked '+s.value)</script>");
    click(100, 25);
    key(KeyCode::H, "h");
    key(KeyCode::I, "i");
    EXPECT_TRUE(says("f hi")) << trouble();
    EXPECT_TRUE(says("key h KeyH")) << trouble();
    EXPECT_TRUE(until([&] { return page->look().tookTyping; }));
    settle();
    keep("typing");
    EXPECT_GT(shown.dark(12, 12, 60, 26), 20) << "the text is not painted";

    key(KeyCode::A, "", PP::kCtrl);
    key(KeyCode::C, "", PP::kCtrl);
    ASSERT_TRUE(until([&] { return newsOf<PageCopy>().size() == 1; })) << trouble();
    EXPECT_EQ(newsOf<PageCopy>()[0].text, "hi");
    key(KeyCode::Tab);
    page->edit({PP::EditKind::Paste, "pasted \xE0\xA4\xA8"});
    EXPECT_TRUE(says("g pasted \xE0\xA4\xA8")) << trouble();

    key(KeyCode::T, "", PP::kCtrl);
    EXPECT_TRUE(until([&] { return !newsOf<PageKey>().empty(); })) << trouble();
    EXPECT_EQ(newsOf<PageKey>().back().event.key, static_cast<uint32_t>(KeyCode::T));

    click(100, 125);
    settle();
    keep("select");
    key(KeyCode::Down);
    key(KeyCode::Down);
    key(KeyCode::Enter);
    EXPECT_TRUE(says("picked three")) << trouble();
}

TEST_F(PageProcessChildTest, ScrollsAndIsResized) {
    open(std::string(kHead) + "<style>div{height:480px}</style><div style='background:rgb(255,0,0)'></div>"
         "<div style='background:rgb(0,255,0)'></div><div style='background:rgb(0,0,255)'></div>"
         "<script>onscroll=()=>console.log('scrolled');onresize=()=>console.log('size '+innerWidth+'x'+innerHeight)</script>");
    EXPECT_TRUE(pixelIs(100, 240, {255, 0, 0}));
    EXPECT_EQ(page->look().pageHeight, 1440);
    pointer(InputKind::Move, 100, 100);
    for (int i = 0; i < 10; ++i) pointer(InputKind::Wheel, 100, 100, -1);
    EXPECT_TRUE(until([&] { return page->look().scrollY > 200; })) << page->look().scrollY;
    EXPECT_TRUE(says("scrolled"));
    key(KeyCode::End);
    EXPECT_TRUE(pixelIs(100, 240, {0, 0, 255})) << shown.at(100, 240);
    EXPECT_EQ(page->look().scrollY, 960);
    page->resize({400, 300, 1, 2});
    EXPECT_TRUE(says("size 400x300")) << trouble();
    EXPECT_TRUE(until([&] { return shown.width == 800 && shown.height == 600; })) << shown.width;
    EXPECT_TRUE(pixelIs(700, 500, {0, 0, 255})) << shown.at(700, 500);
    page->resize({400, 300, 2, 1});
    EXPECT_TRUE(says("size 200x150")) << trouble();

    // More than a frame can have: both sides cut it alike
    page->resize({5000, 100, 1, 2});
    EXPECT_TRUE(until([&] { return shown.width == static_cast<int>(PP::kMostSurfaceSide) && shown.height == 200; }))
        << shown.width << "x" << shown.height << trouble();
}

TEST_F(PageProcessChildTest, ManyChangesOfTheHistoryAreFine) {
    open(std::string(kHead) + "<script>addEventListener('load',()=>{for(let i=0;i<60000;i++)history.replaceState(i,'','#'+i);"
         "let made=0;try{for(;made<30000;made++)history.pushState(null,'','?'+made)}catch(e){console.log('refused '+e.name)}"
         "console.log('same '+(made>0&&location.search=='?'+(made-1)&&history.length==made+1));"
         "document.body.append('done')})</script>");
    EXPECT_TRUE(says("refused SecurityError")) << trouble();
    EXPECT_TRUE(says("same true")) << trouble();
    settle();
    EXPECT_EQ(page->failure(), PageFailure::None) << trouble();
    const auto entries = newsOf<PageHistoryEntry>();
    ASSERT_GE(entries.size(), 2u);
    EXPECT_FALSE(entries[0].push);
    EXPECT_EQ(entries[0].url, kSite + "/#59999");
    EXPECT_NE(entries[0].state, nullptr);
    EXPECT_TRUE(entries[1].push);
    EXPECT_EQ(entries.back().url, kSite + "/?" + std::to_string(entries.size() - 2)) << "the page has other entries";
}

TEST_F(PageProcessChildTest, CookiesAreThoseOfTheNewAddress) {
    jar.setCookie("one=1; Path=/one", kSite + "/one/", {});
    jar.setCookie("two=2; Path=/two", kSite + "/two/", {});
    open(std::string(kHead) + "<script>let wrong=0;for(let i=0;i<40;i++){"
         "history.pushState(i,'','/one/'+i);wrong+=document.cookie!='one=1';"
         "history.replaceState({i},'','/two/'+i);wrong+=document.cookie!='two=2'}"
         "console.log('wrong '+wrong)</script>");
    EXPECT_TRUE(says("wrong 0")) << trouble();
}

TEST_F(PageProcessChildTest, TheRefererIsTheAddressOfTheFetch) {
    open(std::string(kHead) + "<script>const all=[];for(let i=0;i<20;i++){"
         "history.pushState(i,'','/from/'+i);all.push(fetch('/x?'+i));"
         "history.replaceState(i,'','/again/'+i);all.push(fetch('/y?'+i))}"
         "Promise.all(all).then(()=>console.log('fetched'))</script>");
    ASSERT_TRUE(says("fetched")) << trouble();
    std::lock_guard lock(mutex);
    int seen = 0;
    for (const TransportRequest& one : asked) {
        for (const auto& [ask, from] : {std::pair{kSite + "/x?", kSite + "/from/"}, {kSite + "/y?", kSite + "/again/"}}) {
            if (one.url.rfind(ask, 0) != 0) continue;
            ++seen;
            std::string referer;
            for (const auto& [name, value] : one.headers) if (name == "Referer") referer = value;
            EXPECT_EQ(referer, from + one.url.substr(ask.size())) << one.url;
        }
    }
    EXPECT_EQ(seen, 40);
}

TEST_F(PageProcessChildTest, AKeyItUsesIsNotTheBrowsers) {
    open(std::string(kHead) + "<div style='height:300px'>keys</div><script>let busy=false;addEventListener('keydown',e=>{"
         "if(!busy){e.preventDefault();console.log('used '+e.key);return}"
         "console.log('busy');const end=Date.now()+2500;while(Date.now()<end);console.log('late')});"
         "addEventListener('click',()=>{busy=true;console.log('clicked')})</script>");
    key(KeyCode::F5);
    EXPECT_TRUE(says("used F5")) << trouble();
    settle(1300ms);   // (more than PageLimits::keyAnswer)
    EXPECT_TRUE(newsOf<PageKey>().empty());

    click(20, 20);
    ASSERT_TRUE(says("clicked")) << trouble();
    key(KeyCode::F5);
    ASSERT_TRUE(until([&] { return !newsOf<PageKey>().empty(); }, 2s)) << trouble();
    EXPECT_TRUE(newsOf<PageKey>()[0].unanswered);
    EXPECT_TRUE(says("late")) << trouble();
    settle();
    EXPECT_EQ(newsOf<PageKey>().size(), 1u) << "its own answer came too late";
}

TEST_F(PageProcessChildTest, AddressesThatAreTooLong) {
    open(std::string(kHead) + "<script>addEventListener('load',()=>{const long='a'.repeat(40000);"
         "const at=(n,f)=>{let r='taken';try{f()}catch(e){r=e.name}console.log(n+' '+r+' '+location.pathname+location.hash+' '"
         "+history.length+' '+JSON.stringify(history.state))};"
         "at('first',()=>history.pushState(1,'','/one'));at('push',()=>history.pushState(2,'','/y?'+long));"
         "at('replace',()=>history.replaceState(2,'','/z?'+long));at('hash',()=>{location.hash=long});"
         "location.href='/x?'+long})</script>");
    for (const char* line : {"first taken /one 2 1", "push SecurityError /one 2 1", "replace SecurityError /one 2 1",
                             "hash SecurityError /one 2 1"})
        EXPECT_TRUE(says(line)) << line << "\n" << trouble();
    EXPECT_TRUE(until([&] { return console.find("the address is too long") != std::string::npos; })) << trouble();
    settle();
    const auto entries = newsOf<PageHistoryEntry>();
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries[0].url, kSite + "/one");
    EXPECT_TRUE(newsOf<PageNavigation>().empty());
    EXPECT_EQ(page->failure(), PageFailure::None);
}

TEST_F(PageProcessChildTest, StorageDoesNotWaitForAFrame) {
    open(std::string(kHead) + "<script>addEventListener('load',()=>setTimeout(()=>{const n=2000;for(let i=0;i<100;i++)"
         "localStorage.setItem('k'+i,'value '+i);const time=(name,f)=>{const t=performance.now();for(let i=0;i<n;i++)f(i);"
         "const each=(performance.now()-t)/n;console.log(name+' '+(each*1000).toFixed(1)+' us');"
         "console.log(name+' quick '+(each<2))};"
         "time('get',i=>localStorage.getItem('k'+i%100));time('set',i=>localStorage.setItem('s','v'+i));"
         "time('key',i=>localStorage.key(i%100))},300))</script>");
    for (const char* line : {"get quick true", "set quick true", "key quick true"}) EXPECT_TRUE(says(line)) << trouble();
    if (std::getenv("ZEPRA_PAGE_TIMES")) std::cerr << console;
}

// ---------------------------------------------------------------------------
// Rest and end
// ---------------------------------------------------------------------------

TEST_F(PageProcessChildTest, AnIdlePageNeitherPaintsNorRuns) {
    open(std::string(kHead) + "<p>Still</p>");
    settle(1500ms);
    const int before = paints;
    const auto ticks = [&] {
        std::istringstream in(fileText("/proc/" + std::to_string(pid) + "/stat"));
        std::string field;
        long sum = 0;
        for (int i = 1; i <= 15 && in >> field; ++i) if (i >= 14) sum += std::stol(field);
        return sum;
    };
    const long used = ticks();
    settle(2000ms);
    EXPECT_EQ(paints, before);
    EXPECT_LE(ticks() - used, 5) << "hundredths of a second in two";

    // Hidden, a page that moves is not painted either
    page.reset();
    open(std::string(kHead) + "<p id=n></p><script>let i=0;(function f(){n.textContent=i++;requestAnimationFrame(f)})()</script>");
    const int moving = paints;
    EXPECT_TRUE(until([&] { return paints > moving + 5; }));
    page->show({false, false, false}, false);
    settle(500ms);
    const int hidden = paints;
    settle(1000ms);
    EXPECT_EQ(paints, hidden);
    page->show({true, true, true}, true);
    EXPECT_TRUE(until([&] { return paints > hidden; }));
}

TEST_F(PageProcessChildTest, ATimerInAnIdleTurnIsPainted) {
    open(std::string(kHead) + "<canvas id=c width=100 height=100 style='position:absolute;left:0;top:0'></canvas><script>"
         "const x=c.getContext('2d');addEventListener('load',()=>setTimeout(()=>{console.log('waits');setTimeout(()=>{"
         "x.fillStyle='rgb(0,150,0)';x.fillRect(0,0,100,100);console.log('drawn')},1300)},300))</script>");
    ASSERT_TRUE(says("waits")) << trouble();
    // The process sleeps over the time of its next idle turn, and over the timer's
    settle(600ms);
    ::kill(pid, SIGSTOP);
    std::this_thread::sleep_for(1200ms);
    ::kill(pid, SIGCONT);
    ASSERT_TRUE(says("drawn")) << trouble();
    EXPECT_TRUE(pixelIs(50, 50, {0, 150, 0})) << shown.at(50, 50);
}

TEST_F(PageProcessChildTest, ADocumentThatCannotBeReadEndsIt) {
    PageEnds ends;
    launch(ends);
    Ipc::Channel events(std::move(ends.events), {Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web});
    Ipc::Channel rpc(std::move(ends.rpc), {Ipc::Side::Browser, Ipc::Pipe::Rpc, Ipc::LockKind::Web});
    PP::Commit commit;
    commit.url = kSite + "/";
    commit.mimeType = "text/html";
    commit.status = 200;
    commit.historyLength = 1;
    commit.bodyId = 7;
    commit.bodySize = 100'000;
    ASSERT_EQ(events.send(PP::Hello::kType, PP::encode(PP::Hello{programsBuild})), Ipc::SendResult::Sent);
    ASSERT_EQ(events.send(PP::Commit::kType, PP::encode(commit)), Ipc::SendResult::Sent);
    Ipc::RpcRequests requests(4);
    bool refused = false;
    std::optional<Ipc::ExitStatus> status;
    for (const auto limit = Clock::now() + 20s; !status && Clock::now() < limit;) {
        Ipc::Message message;
        while (rpc.receive(message) == Ipc::ReceiveResult::Message) {
            Ipc::RpcRequests::Request request;
            ASSERT_EQ(requests.accept(std::move(message), request), Ipc::RpcRequests::Accept::Ok);
            refused = refused || request.type == PP::BodyRead::kType;
            requests.answer(rpc, request.id, Ipc::RpcStatus::Refused, {});
        }
        while (events.receive(message) == Ipc::ReceiveResult::Message) {}
        status = ends.process.waitFor(5ms);
    }
    std::string output;
    readOutput(ends.output.get(), output);
    EXPECT_TRUE(refused);
    ASSERT_TRUE(status) << "it goes on\n" << output;
    EXPECT_TRUE(status->known && !status->signaled && status->code == 1) << output;
    EXPECT_NE(output.find("a document without its body"), std::string::npos) << output;
}

TEST_F(PageProcessChildTest, LeavingAndClosingEndIt) {
    open(std::string(kHead) + "<p>x</p><script>document.addEventListener('visibilitychange',()=>{"
         "navigator.sendBeacon('/left',document.visibilityState)})</script>");
    const pid_t left = pid;
    host->leave(std::move(page));
    const auto end = Clock::now() + 3s;
    while (Clock::now() < end && (::kill(left, 0) == 0 || asksFor(kSite + "/left") == 0)) {
        host->runMainThreadCalls();
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_NE(::kill(left, 0), 0) << "still there";
    EXPECT_EQ(asksFor(kSite + "/left"), 1);

    // Nobody kills this one: its pipes close
    PageEnds ends;
    launch(ends);
    Ipc::Channel events(std::move(ends.events), {Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web});
    Ipc::Message message;
    const auto limit = Clock::now() + 20s;
    while (events.receive(message) != Ipc::ReceiveResult::Message && Clock::now() < limit) std::this_thread::sleep_for(1ms);
    ASSERT_EQ(message.type, PP::Ready::kType);
    ASSERT_EQ(events.send(PP::Hello::kType, PP::encode(PP::Hello{programsBuild})), Ipc::SendResult::Sent);
    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(ends.process.tryReap());
    events.close();
    ends.rpc.reset();
    const auto status = ends.process.waitFor(3s);
    std::string output;
    readOutput(ends.output.get(), output);
    ASSERT_TRUE(status) << output;
    EXPECT_TRUE(status->known && !status->signaled && status->code == 0) << status->signaled << " " << status->code << output;
}

} // namespace
