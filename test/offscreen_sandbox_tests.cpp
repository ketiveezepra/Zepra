// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file offscreen_sandbox_tests.cpp
 * @brief Painting inside the page process sandbox, frames in shared memory
 *
 * Each test starts this program again as a real child (see runChild()). The
 * child makes its offscreen context, enters the sandbox and only then draws,
 * always things it has not drawn before: what Mesa would load, open or start
 * late shows here. The test plays the browser: it makes the memory for every
 * frame and checks the pixels. Nothing in the browser uses this yet.
 *
 * Needs Mesa's EGL and llvmpipe (Ubuntu: libegl1, libegl-mesa0,
 * libgl1-mesa-dri) and the DejaVu Sans font. Where Mesa is missing the tests
 * are skipped with the reason; with CI set they fail instead.
 */

#include "platform/linux_offscreen.h"
#include "nxgfx/context.h"
#include "nxgfx/render_target.h"
#include "nxgfx/shader.h"
#include "nxgfx/text.h"
#include "nxgfx/webgl/webgl_context.h"

#include "channel.hpp"
#include "page_process_sandbox.hpp"
#include "process_launcher.hpp"
#include "shared_memory.hpp"

#include <gtest/gtest.h>

#include <GL/gl.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace NXRender;
using namespace std::chrono_literals;
namespace Ipc = Zepra::Ipc;
namespace PageSandbox = Zepra::PageSandbox;
using Ipc::Channel;
using Ipc::MessageType;
using Ipc::UniqueFd;
using PageSandbox::Failure;

namespace {

constexpr Ipc::ChannelOptions kBrowserEvents{Ipc::Side::Browser, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr Ipc::ChannelOptions kPageEvents{Ipc::Side::Page, Ipc::Pipe::Events, Ipc::LockKind::Web};
constexpr int kEvents = 3;   // the child's channel

/// What the child is asked to paint. Each uses a part of the renderer, or of
/// Mesa, that nothing used before the sandbox.
enum class Scene : uint32_t { Corners, Shader, ManyShaders, WebGL1, WebGL2, SmallText, LargeText, Smooth, Stencil, Copy, Page, OtherContext };

// ---------------------------------------------------------------------------
// The child: drawing
// ---------------------------------------------------------------------------

void require(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

void fillWithShader(const std::string& expression) {
    const std::string fragment = "#version 120\nvarying vec2 at; void main() { gl_FragColor = vec4(" + expression + ", 1.0); }";
    ShaderProgram shader;
    require(shader.compile("#version 120\nvarying vec2 at; void main() { gl_Position = gl_Vertex; at = gl_Vertex.xy; }", fragment.c_str()),
            "shader");
    shader.bind();
    glRectf(-1, -1, 1, 1);
    ShaderProgram::unbind();
}

// A green triangle over the lower left half of a blue canvas that fills the frame
void drawWebGL(GpuContext& gpu, int version) {
    const bool newer = version == 2;
    const char* vertex = newer ? "#version 300 es\nin vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }"
                               : "attribute vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }";
    const char* fragment = newer ? "#version 300 es\nprecision highp float; out vec4 color; void main() { color = vec4(0, 1, 0, 1); }"
                                 : "precision mediump float; void main() { gl_FragColor = vec4(0.0, 1.0, 0.0, 1.0); }";
    require(WebGLRenderingContext::glAvailable(), "WebGL is not available");
    WebGLRenderingContext gl(gpu.width(), gpu.height(), {}, version);
    const auto add = [&](WebGLOp op, uint32_t a = 0, uint32_t b = 0, std::string text = "") {
        gl.record({op, {a, b}, {}, std::move(text), {}});
    };
    const uint32_t program = gl.newHandle(), buffer = gl.newHandle();
    add(WebGLOp::CreateProgram, program);
    for (const auto& [type, source] : {std::pair{uint32_t(GL::VERTEX_SHADER), vertex}, std::pair{uint32_t(0x8B30), fragment}}) {
        const uint32_t shader = gl.newHandle();
        add(WebGLOp::CreateShader, shader, type);
        add(WebGLOp::ShaderSource, shader, 0, source);
        add(WebGLOp::CompileShader, shader);
        add(WebGLOp::AttachShader, program, shader);
    }
    add(WebGLOp::BindAttribLocation, program, 0, "position");
    add(WebGLOp::LinkProgram, program);
    add(WebGLOp::UseProgram, program);
    add(WebGLOp::CreateBuffer, buffer);
    add(WebGLOp::BindBuffer, GL::ARRAY_BUFFER, buffer);
    const float corners[] = {-1, -1, 1, -1, -1, 1};
    WebGLCommand data{WebGLOp::BufferData, {GL::ARRAY_BUFFER, GL::STATIC_DRAW, sizeof corners}, {}, {}, {}};
    data.data.resize(sizeof corners);
    std::memcpy(data.data.data(), corners, sizeof corners);
    gl.record(std::move(data));
    add(WebGLOp::EnableVertexAttribArray, 0);
    gl.record({WebGLOp::VertexAttribPointer, {0, 2, GL::FLOAT, 0, 0, 0}, {}, {}, {}});
    gl.record({WebGLOp::Viewport, {0, 0, uint32_t(gpu.width()), uint32_t(gpu.height())}, {}, {}, {}});
    gl.record({WebGLOp::ClearColor, {}, {0, 0, 1, 1}, {}, {}});
    add(WebGLOp::Clear, GL::COLOR_BUFFER_BIT);
    gl.record({WebGLOp::DrawArrays, {GL::TRIANGLES, 0, 3}, {}, {}, {}});
    require(gl.flush(), "WebGL flush");
    require(gl.programResult(program).ok, "WebGL program: " + gl.programResult(program).log);
    require(gl.takeError() == 0, "WebGL error");
    gpu.drawRenderTarget(gl.texture(), Rect(0, 0, float(gpu.width()), float(gpu.height())), true, true);
}

void paint(Scene scene, GpuContext& gpu) {
    const auto w = static_cast<float>(gpu.width()), h = static_cast<float>(gpu.height());
    const Rect all(0, 0, w, h);
    const Color red(255, 0, 0), green(0, 255, 0), blue(0, 0, 255), black(0, 0, 0), white(255, 255, 255);
    gpu.clear(black);
    switch (scene) {
        case Scene::Corners:   // red | green over blue | white
            gpu.fillRect(Rect(0, 0, w / 2, h / 2), red);
            gpu.fillRect(Rect(w / 2, 0, w / 2, h / 2), green);
            gpu.fillRect(Rect(0, h / 2, w / 2, h / 2), blue);
            gpu.fillRect(Rect(w / 2, h / 2, w / 2, h / 2), white);
            return;
        case Scene::Shader:
            fillWithShader("step(0.0, at.x), pow(0.5, 2.0), 1.0 - step(0.0, at.x)");
            return;
        case Scene::ManyShaders:   // each is compiled to machine code of its own
            for (int i = 0; i < 64; ++i) fillWithShader("fract(at.x * " + std::to_string(i) + ".5), sin(at.y), " + (i == 63 ? "1.0" : "0.0"));
            return;
        case Scene::WebGL1: drawWebGL(gpu, 1); return;
        case Scene::WebGL2: drawWebGL(gpu, 2); return;
        case Scene::SmallText: gpu.drawText("Sandboxed", 4, 20, white, 17); return;
        case Scene::LargeText: gpu.drawText("Bg\xC3\xA9", 4, 60, white, 53); return;
        case Scene::Smooth: {
            RenderTargetDesc description(gpu.width(), gpu.height());
            description.msaaSamples = 4;
            RenderTarget target;
            require(target.create(description), "multisampled target");
            target.bind();
            target.clear(0, 0, 0, 1);
            fillWithShader("step(at.x, 0.0), 0.0, 0.0");
            glColor4f(1, 1, 1, 1);
            glMatrixMode(GL_PROJECTION);
            glPushMatrix();
            glLoadIdentity();
            glBegin(GL_TRIANGLES);
            glVertex2f(-1, -1);
            glVertex2f(1, -1);
            glVertex2f(-1, 0.7f);
            glEnd();
            glPopMatrix();
            glMatrixMode(GL_MODELVIEW);
            target.resolve();
            target.unbind();
            gpu.drawRenderTarget(target.resolvedTexture(), all, false, true);
            return;
        }
        case Scene::Stencil:   // a ring, by the even-odd rule
            gpu.fillComplexPath({{Point(4, 4), Point(w - 4, 4), Point(w - 4, h - 4), Point(4, h - 4)},
                                 {Point(16, 16), Point(w - 16, 16), Point(w - 16, h - 16), Point(16, h - 16)}},
                                green, "evenodd");
            return;
        case Scene::Copy: {   // what is drawn, copied and drawn again over itself: groups with opacity
            gpu.fillRect(Rect(0, 0, w / 2, h), white);
            const GpuContext::TextureId copy = gpu.copyPixels(0, 0, gpu.width(), gpu.height());
            require(copy != 0, "copyPixels");
            gpu.clear(black);
            gpu.drawCopy(copy, all, 0.5f);
            gpu.destroyTexture(copy);
            return;
        }
        case Scene::Page:
            gpu.clear(white);
            for (int i = 0; i < 40; ++i) {
                const float y = 10 + 25.0f * static_cast<float>(i);
                gpu.fillRoundedRect(Rect(20, y, w - 40, 20), Color(uint8_t(6 * i), 100, 200), 8);
                gpu.drawText("Line " + std::to_string(i) + " of a page with some words in it", 30, y + 15, white, 13);
            }
            gpu.fillRectGradient(Rect(w / 2, 0, w / 4, h), Color(255, 0, 0, 128), Color(0, 0, 255, 128), false);
            gpu.drawShadow(Rect(100, 100, 300, 200), Color(0, 0, 0, 128), 12, 4, 4);
            return;
        case Scene::OtherContext: return;   // see runChild()
    }
}

std::string nameOfFile(int fd) {
    std::error_code failed;
    return std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd), failed).string();
}

// ---------------------------------------------------------------------------
// The child: main
// ---------------------------------------------------------------------------

class Reporter {
public:
    explicit Reporter(Channel& channel) : channel_(channel) {}
    void line(const std::string& name, const std::string& value) {
        Ipc::Writer writer;
        writer.string(name).string(value.substr(0, 3000));
        if (channel_.sendWaiting(MessageType::Console, writer.payload(), 20s) != Ipc::SendResult::Sent) _exit(90);
    }

private:
    Channel& channel_;
};

void paintInto(Ipc::Message& message, OffscreenContext& context, GpuContext& gpu) {
    Ipc::Reader reader(message.payload);
    const auto scene = static_cast<Scene>(reader.u32());
    const auto width = static_cast<int>(reader.u32()), height = static_cast<int>(reader.u32());
    const size_t stride = reader.u32(), size = reader.u32();
    require(reader.finished(), "request");
    const auto memory = Ipc::SharedMemory::map(std::move(message.descriptor), size, Ipc::SharedMemory::Access::ReadWrite);
    require(memory.has_value(), "map");

    if (scene == Scene::OtherContext) {   // made after the sandbox, next to the first
        std::string error;
        {
            const auto other = OffscreenContext::create(width, height, error);
            require(other != nullptr, error);
            glClearColor(0, 1, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            require(other->readFrame(memory->data(), stride, size), "readFrame");
        }
        require(context.makeCurrent(), "makeCurrent");
        return;
    }
    require(context.resize(width, height), "resize");
    gpu.setViewport(0, 0, width, height);
    gpu.beginFrame();
    paint(scene, gpu);
    const GLenum error = glGetError();
    require(error == GL_NO_ERROR, "OpenGL error " + std::to_string(error));
    require(context.readFrame(memory->data(), stride, size), "readFrame");
}

/// Modes: "sandbox"; "open", the same without the sandbox; "keeps files", with
/// the sandbox but without giving up Mesa's files first; "number used again",
/// where one of those files was closed and its number is another file's;
/// "again", where the only context goes and another is made in the sandbox
int runChild(const std::string& mode) {
    Channel events(UniqueFd(kEvents), kPageEvents);
    Reporter report(events);

    // Open before the context, or not Mesa's: must stay what it is
    const UniqueFd before(::open("/etc/passwd", O_RDONLY | O_CLOEXEC));
    std::string error;
    auto context = OffscreenContext::create(32, 32, error);
    if (!context) {
        report.line("no context", error);
        return 1;
    }
    const UniqueFd after(::open("/etc/passwd", O_RDONLY | O_CLOEXEC));
    GpuContext gpu;
    gpu.init(32, 32);
    TextRenderer::instance();   // opens the font; its sizes come later

    std::vector<int> released, again;
    if (mode == "number used again") {
        int number = -1;
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
            const int fd = std::stoi(entry.path().filename());
            if (nameOfFile(fd).starts_with("/memfd:")) number = fd;
        }
        if (number < 0) report.line("no file of Mesa's", "");
        else dup2(before.get(), number);
        const bool done = context->releaseDriverFiles(released);
        report.line("the new file stays", done && nameOfFile(number) == "/etc/passwd" &&
                                                  std::find(released.begin(), released.end(), number) == released.end() ? "yes" : "no");
        return 0;
    }
    if (mode != "keeps files") {
        std::string names;
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) names += nameOfFile(std::stoi(entry.path().filename())) + " ";
        report.line("files", names);
        if (!context->releaseDriverFiles(released)) return 1;
        report.line("released twice alike", context->releaseDriverFiles(again) && again == released ? "yes" : "no");
        bool null = true;
        for (int fd : released) null = null && nameOfFile(fd) == "/dev/null" && (fcntl(fd, F_GETFD) & FD_CLOEXEC);
        report.line("released are null", null ? "yes" : "no");
    }
    report.line("others kept", nameOfFile(before.get()) == "/etc/passwd" && nameOfFile(after.get()) == "/etc/passwd" ? "yes" : "no");
    int drawing = 0, caching = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task")) {
        std::string name;
        std::getline(std::ifstream(entry.path() / "comm"), name);
        drawing += name.starts_with("llvmpipe-");
        caching += name.find("disk$") != std::string::npos;
    }
    report.line("drawing threads", std::to_string(drawing));
    report.line("cache threads", std::to_string(caching));

    if (mode != "open") {
        PageSandbox::Options options;
        options.descriptors = {2, kEvents, before.get(), after.get()};
        options.descriptors.insert(options.descriptors.end(), released.begin(), released.end());
        const PageSandbox::State state = PageSandbox::enterPageProcessSandbox(options);
        report.line("failure", std::to_string(static_cast<int>(state.failure)));
        report.line("detail", state.detail);
        if (!state.active()) return 1;
        // The wall is really there
        report.line("open", ::open("/etc/passwd", O_RDONLY) < 0 && errno == EPERM ? "refused" : "allowed");
    }
    if (mode == "again") {
        for (int size : {20, 30}) {
            context.reset();
            context = OffscreenContext::create(size, size, error);
            if (!context) break;
            glClearColor(0, 1, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            fillWithShader("0.0, step(-2.0, at.x), " + std::to_string(size) + ".0 - 30.0");
            std::vector<uint8_t> pixels(context->frameBytes(static_cast<size_t>(size) * 4));
            const bool read = context->readFrame(pixels.data(), static_cast<size_t>(size) * 4, pixels.size());
            report.line("again " + std::to_string(size), read && pixels[1] == 255 && pixels[2] == 0 ? "green" : "wrong");
        }
        report.line("ready", error);
        return 0;
    }
    report.line("ready", "");
    for (;;) {
        pollfd wait{events.fd(), POLLIN, 0};
        ::poll(&wait, 1, 30'000);
        Ipc::Message message;
        const Ipc::ReceiveResult result = events.receive(message);
        if (result != Ipc::ReceiveResult::Message) return result == Ipc::ReceiveResult::Closed ? 0 : 1;
        if (message.type != MessageType::SurfaceBuffer) return 1;
        try {
            paintInto(message, *context, gpu);
        } catch (const std::exception& problem) {
            report.line("problem", problem.what());
            continue;
        }
        events.sendWaiting(MessageType::FrameReady, {}, 20s);
    }
}

// ---------------------------------------------------------------------------
// The browser's side
// ---------------------------------------------------------------------------

using Pixel = std::array<int, 3>;
const Pixel kRed{255, 0, 0}, kGreen{0, 255, 0}, kBlue{0, 0, 255}, kBlack{0, 0, 0}, kWhite{255, 255, 255};

struct Frame {
    int width = 0, height = 0;
    std::vector<uint8_t> bytes;   // no padding
    std::string problem;
    Pixel at(int x, int y) const {
        const uint8_t* p = bytes.data() + (static_cast<size_t>(y) * width + x) * 4;
        return {p[0], p[1], p[2]};
    }
    /// Pixels whose red is between these
    long count(int low, int high) const {
        long found = 0;
        for (size_t i = 0; i < bytes.size(); i += 4) found += bytes[i] >= low && bytes[i] <= high;
        return found;
    }
};

class Painter {
public:
    explicit Painter(const std::string& mode) {
        static const UniqueFd program = Ipc::openOwnProgram();
        UniqueFd ends[2];
        int errors[2] = {-1, -1};
        EXPECT_TRUE(Channel::makePair(ends[0], ends[1]));
        EXPECT_EQ(pipe2(errors, O_CLOEXEC | O_NONBLOCK), 0);
        errors_.reset(errors[0]);
        const UniqueFd writing(errors[1]);
        events_ = std::make_unique<Channel>(std::move(ends[0]), kBrowserEvents);
        Ipc::LaunchOptions options;
        options.program = program.get();
        options.arguments = {"zepra-painting-child", "--child", mode};
        options.environment = OffscreenContext::sandboxEnvironment();
        // Leak checks at exit start a tracer process, which the sandbox refuses
        options.environment.push_back("ASAN_OPTIONS=detect_leaks=0");
        options.environment.push_back("UBSAN_OPTIONS=halt_on_error=1");   // nobody reads its messages
        options.descriptors = {{writing.get(), 2}, {ends[1].get(), kEvents}};
        Ipc::LaunchResult result = Ipc::launch(options);
        EXPECT_EQ(result.error, Ipc::LaunchError::None) << describe(result.error);
        process_ = std::move(result.process);
        ends[1].reset();   // or a child that ends would not close the channel
        Ipc::Message message;
        while (next(message) && message.type == MessageType::Console && !note(message)) {}
    }

    std::string said(const std::string& name) const {
        for (const auto& [key, value] : report_)
            if (key == name) return value;
        return "not reported";
    }

    /// Fresh memory for each frame, with room after every row and a mark in it
    Frame frame(Scene scene, int width, int height) {
        Frame frame{width, height, {}, "the child ended"};
        const size_t row = static_cast<size_t>(width) * 4, stride = row + 64, size = stride * height;
        auto memory = Ipc::SharedMemory::create(size);
        if (!memory) return frame;
        std::memset(memory->data(), 0x5A, size);
        Ipc::Writer request;
        request.u32(uint32_t(scene)).u32(uint32_t(width)).u32(uint32_t(height)).u32(uint32_t(stride)).u32(uint32_t(size));
        EXPECT_EQ(events_->send(MessageType::SurfaceBuffer, request.payload(), memory->fd()), Ipc::SendResult::Sent);
        Ipc::Message message;
        if (!next(message)) {
            frame.problem += ": " + errorOutput();
            return frame;
        }
        if (message.type != MessageType::FrameReady) {
            note(message);
            frame.problem = report_.empty() ? "?" : report_.back().first + ": " + report_.back().second;
            return frame;
        }
        frame.problem.clear();
        for (int y = 0; y < height; ++y) {
            const uint8_t* from = memory->data() + static_cast<size_t>(y) * stride;
            frame.bytes.insert(frame.bytes.end(), from, from + row);
            if (std::any_of(from + row, from + stride, [](uint8_t b) { return b != 0x5A; })) frame.problem = "wrote between rows";
        }
        return frame;
    }

    std::string errorOutput() {
        std::string text(16'384, '\0');
        const ssize_t size = ::read(errors_.get(), text.data(), text.size());
        text.resize(size > 0 ? static_cast<size_t>(size) : 0);
        return text;
    }

private:
    bool next(Ipc::Message& message) {
        const auto end = std::chrono::steady_clock::now() + 60s;
        while (std::chrono::steady_clock::now() < end) {
            const Ipc::ReceiveResult result = events_->receive(message);
            if (result == Ipc::ReceiveResult::Message) return true;
            if (result != Ipc::ReceiveResult::Empty) return false;
            pollfd wait{events_->fd(), POLLIN, 0};
            ::poll(&wait, 1, 100);
        }
        return false;
    }
    /// Keeps a line of the child's; true for the last one before it waits
    bool note(const Ipc::Message& message) {
        Ipc::Reader reader(message.payload);
        std::string name = reader.string(1000), value = reader.string(4000);
        EXPECT_TRUE(reader.finished());
        report_.emplace_back(std::move(name), std::move(value));
        return report_.back().first == "ready";
    }

    Ipc::ChildProcess process_;
    std::unique_ptr<Channel> events_;
    UniqueFd errors_;
    std::vector<std::pair<std::string, std::string>> report_;
};

/// Whether it is this machine that lacks Mesa, not our code that fails
bool notInstalled(const std::string& reason) {
    return reason.starts_with("no EGL library") || reason.starts_with("EGL cannot choose a device") ||
           reason == "EGL has no software renderer";
}

// In CI a missing library is a failure, or the tests would pass by not running
#define NEED_CONTEXT(painter)                                                  \
    do {                                                                       \
        const std::string why = (painter).said("no context");                  \
        if (why == "not reported") break;                                      \
        if (std::getenv("CI")) FAIL() << "must run in CI: " << why;            \
        if (!notInstalled(why)) FAIL() << why;                                 \
        GTEST_SKIP() << why;                                                   \
    } while (0)

struct Request {
    const char* name;
    Scene scene;
    int width, height;
};
// The size changes nearly every time: a new frame is a new allocation
const Request kRequests[] = {
    {"corners", Scene::Corners, 64, 48},        {"shader", Scene::Shader, 200, 100},
    {"many shaders", Scene::ManyShaders, 64, 64}, {"WebGL 1", Scene::WebGL1, 120, 80},
    {"WebGL 2", Scene::WebGL2, 80, 120},        {"small text", Scene::SmallText, 160, 40},
    {"large text", Scene::LargeText, 160, 80},  {"smooth edges", Scene::Smooth, 64, 64},
    {"stencil", Scene::Stencil, 100, 100},      {"copy", Scene::Copy, 64, 64},
    {"page", Scene::Page, 1280, 800},           {"larger page", Scene::Page, 1920, 1080},
    {"other context", Scene::OtherContext, 50, 50}, {"back to the first", Scene::Corners, 1, 1},
    {"huge", Scene::Corners, 8192, 4096},
};

} // namespace

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST(OffscreenSandbox, PaintsWhatItNeverPaintedBefore) {
    Painter painter("sandbox");
    NEED_CONTEXT(painter);
    ASSERT_EQ(painter.said("failure"), "0") << painter.said("detail");
    ASSERT_EQ(painter.said("open"), "refused");

    std::map<std::string, Frame> frames;
    for (const Request& request : kRequests) {
        Frame frame = painter.frame(request.scene, request.width, request.height);
        ASSERT_EQ(frame.problem, "") << request.name;
        frames[request.name] = std::move(frame);
    }
    for (const auto& [name, w, h] : {std::tuple{"corners", 64, 48}, std::tuple{"huge", 8192, 4096}}) {
        const Frame& corners = frames[name];
        EXPECT_EQ(corners.at(0, 0), kRed) << name;
        EXPECT_EQ(corners.at(w - 1, 0), kGreen) << name;
        EXPECT_EQ(corners.at(0, h - 1), kBlue) << name;
        EXPECT_EQ(corners.at(w - 1, h - 1), kWhite) << name;
    }
    EXPECT_EQ(frames["shader"].at(50, 50), (Pixel{0, 64, 255}));
    EXPECT_EQ(frames["shader"].at(150, 50), (Pixel{255, 64, 0}));
    EXPECT_EQ(frames["many shaders"].at(10, 10)[2], 255);
    for (const char* name : {"WebGL 1", "WebGL 2"}) {   // the lower left half is green
        const Frame& canvas = frames[name];
        EXPECT_EQ(canvas.at(4, canvas.height - 5), kGreen) << name;
        EXPECT_EQ(canvas.at(canvas.width - 5, 4), kBlue) << name;
    }
    EXPECT_GT(frames["small text"].count(128, 255), 100) << "no glyphs: is DejaVu Sans installed?";
    EXPECT_GT(frames["large text"].count(128, 255), 1000);
    EXPECT_GT(frames["smooth edges"].count(1, 254), 20) << "the slanted edge is not smooth";
    EXPECT_EQ(frames["stencil"].at(8, 50), kGreen);
    EXPECT_EQ(frames["stencil"].at(50, 50), kBlack);
    EXPECT_EQ(frames["stencil"].at(1, 1), kBlack);
    EXPECT_NEAR(frames["copy"].at(10, 30)[0], 128, 1);
    EXPECT_EQ(frames["copy"].at(50, 30), kBlack);
    EXPECT_EQ(frames["other context"].at(25, 25), kGreen);
}

// The sandbox changes no pixel: a refused call that Mesa works around with
// another way of drawing would show here
TEST(OffscreenSandbox, SamePixelsAsWithoutTheSandbox) {
    Painter sandboxed("sandbox");
    NEED_CONTEXT(sandboxed);
    Painter open("open");
    ASSERT_EQ(open.said("failure"), "not reported");
    for (const Request& request : kRequests) {
        const Frame inside = sandboxed.frame(request.scene, request.width, request.height);
        const Frame outside = open.frame(request.scene, request.width, request.height);
        ASSERT_EQ(inside.problem, "") << request.name;
        ASSERT_EQ(outside.problem, "") << request.name;
        EXPECT_TRUE(inside.bytes == outside.bytes) << request.name;
    }
}

TEST(OffscreenSandbox, MesasFilesAreGivenUpAndNoOthers) {
    Painter painter("sandbox");
    NEED_CONTEXT(painter);
    EXPECT_EQ(painter.said("released are null"), "yes") << painter.said("files");
    EXPECT_EQ(painter.said("released twice alike"), "yes");
    EXPECT_EQ(painter.said("others kept"), "yes");

    // Without that step the sandbox does not start, wherever Mesa keeps a file open
    if (painter.said("files").find("memfd:") == std::string::npos && painter.said("files").find("/dev/udmabuf") == std::string::npos)
        GTEST_SKIP() << "this Mesa keeps no files open";
    Painter careless("keeps files");
    EXPECT_EQ(careless.said("failure"), std::to_string(int(Failure::UnexpectedDescriptor))) << careless.said("detail");
    EXPECT_EQ(careless.said("ready"), "not reported");
}

TEST(OffscreenSandbox, ANumberThatIsUsedAgainIsNotMesas) {
    Painter painter("number used again");
    NEED_CONTEXT(painter);
    if (painter.said("no file of Mesa's").empty()) GTEST_SKIP() << "this Mesa keeps no shared memory open";
    EXPECT_EQ(painter.said("the new file stays"), "yes");
}

// EGL cannot be opened there, so it must not close with the last context
TEST(OffscreenSandbox, AContextAfterTheLastOne) {
    Painter painter("again");
    NEED_CONTEXT(painter);
    ASSERT_EQ(painter.said("failure"), "0") << painter.said("detail");
    EXPECT_EQ(painter.said("again 20"), "green") << painter.said("ready") << painter.errorOutput();
    EXPECT_EQ(painter.said("again 30"), "green") << painter.said("ready");
}

// Its files and its thread are made with the context, and it would write to the user's home
TEST(OffscreenSandbox, NoShaderCache) {
    Painter painter("sandbox");
    NEED_CONTEXT(painter);
    EXPECT_EQ(painter.said("files").find("shader_cache"), std::string::npos) << painter.said("files");
    EXPECT_EQ(painter.said("cache threads"), "0");
}

TEST(OffscreenSandbox, FewDrawingThreads) {
    Painter painter("sandbox");
    NEED_CONTEXT(painter);
    EXPECT_GE(std::stoi(painter.said("drawing threads")), 1);
    EXPECT_LE(std::stoi(painter.said("drawing threads")), 4);
}

int main(int argc, char** argv) {
    if (argc > 2 && std::string_view(argv[1]) == "--child") _exit(runChild(argv[2]));
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
