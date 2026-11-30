// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

// zepra-soft-smoke: the first Zepra program for NeolyxOS. It opens a window
// (or, headless, writes frames), draws the start-page scene with the
// software renderer, checks the frame and prints
//   RESULT: PASS            or
//   RESULT: FAIL <why>
// which NeolyxOS's scripts/qemu_run.sh looks for on the serial log.
//
// It does not load HTML: the full browser draws pages through GpuContext,
// which still needs to be split into an interface with SoftContext behind it
// (docs/neolyxos/PORTING.md). This program proves the toolchain, the window
// backend, the renderer and the event loop on the target first.
//
// Options (NeolyxOS passes at most 16 arguments of 255 bytes):
//   --backend=headless|neolyx   default: neolyx on NeolyxOS, headless elsewhere
//   --frames-dir=<dir>          headless: write frame-NNNN.ppm there
//   --events=<file>             headless: event script (platform/headless_soft.h)
//   --exit-after-ms=<n>         interactive: quit after n ms (0: on close only)
//   --smoke                     draw one frame, check it, print RESULT, exit
//   --profile= --font-dir= --user=   paths (zepra/os/paths.h)
//   <url>                       shown in the footer

#include "start_scene.h"

#include "nxgfx/soft/soft_context.h"
#include "platform/headless_soft.h"
#include "zepra/os/log.h"
#include "zepra/os/os.h"
#include "zepra/os/paths.h"
#include "zepra/os/time.h"

#if defined(ZEPRA_TARGET_NEOLYXOS)
#include "platform/neolyx/neolyx_platform.h"
#endif

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace {

struct Args {
    std::string backend;
    std::string framesDir;
    std::string events;
    std::string url = "file:///apps/Zepra/resources/start.html";
    long exitAfterMs = 0;
    bool smoke = false;
};

bool startsWith(const char* s, const char* prefix, const char** rest) {
    size_t n = std::strlen(prefix);
    if (std::strncmp(s, prefix, n) != 0) return false;
    *rest = s + n;
    return true;
}

Args parseArgs(int argc, char** argv) {
    Args a;
    zepra::os::applyPathArguments(argc, argv);
    for (int i = 1; i < argc; i++) {
        const char* v = nullptr;
        if (startsWith(argv[i], "--backend=", &v)) a.backend = v;
        else if (startsWith(argv[i], "--frames-dir=", &v)) a.framesDir = v;
        else if (startsWith(argv[i], "--events=", &v)) a.events = v;
        else if (startsWith(argv[i], "--exit-after-ms=", &v)) a.exitAfterMs = std::strtol(v, nullptr, 10);
        else if (std::strcmp(argv[i], "--smoke") == 0) a.smoke = true;
        else if (argv[i][0] != '-') a.url = argv[i];
    }
    if (a.backend.empty()) a.backend = ZEPRA_OS_NEOLYX ? "neolyx" : "headless";
#if ZEPRA_OS_NEOLYX
    // The app drawer starts programs with no arguments: until the owner
    // decides how a smoke run is requested, no arguments means smoke mode
    if (argc <= 1) a.smoke = true;
#endif
    return a;
}

int fail(const std::string& why) {
    zepra::os::printLine("RESULT: FAIL " + why);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    Args args = parseArgs(argc, argv);

    bool running = true;
    bool dirty = true;
    int width = Zepra::Neolyx::kSceneWidth, height = Zepra::Neolyx::kSceneHeight;
    auto onEvent = [&](const NXRender::Event& e) {
        switch (e.type) {
            case NXRender::EventType::Close: running = false; break;
            case NXRender::EventType::Resize:
                width = e.window.width;
                height = e.window.height;
                dirty = true;
                break;
            case NXRender::EventType::Focus:
            case NXRender::EventType::Blur: dirty = true; break;
            default: break;
        }
    };

    std::unique_ptr<NXRender::Platform> platform;
    NXRender::SoftwarePresenter* presenter = nullptr;
    NXRender::HeadlessPlatform* headless = nullptr;
    if (args.backend == "headless") {
        NXRender::HeadlessPlatform::Options opts;
        opts.framesDir = args.framesDir;
        auto p = std::make_unique<NXRender::HeadlessPlatform>(onEvent, opts);
        headless = p.get();
        presenter = p.get();
        platform = std::move(p);
#if defined(ZEPRA_TARGET_NEOLYXOS)
    } else if (args.backend == "neolyx") {
        auto p = std::make_unique<NXRender::NeolyxPlatform>(onEvent);
        presenter = p.get();
        platform = std::move(p);
#endif
    } else {
        return fail("backend '" + args.backend + "' is not built in");
    }

    if (!platform->init(width, height, "Zepra")) return fail("could not open the window");
    if (headless && !args.events.empty()) {
        std::string error;
        if (!headless->loadScriptFile(args.events, &error)) return fail("events: " + error);
    }
#if defined(ZEPRA_TARGET_NEOLYXOS)
    if (args.backend == "neolyx") {
        auto* nx = static_cast<NXRender::NeolyxPlatform*>(platform.get());
        width = nx->width();
        height = nx->height();
    }
#endif

    NXRender::SoftContext ctx;
    if (!ctx.init(width, height)) return fail("could not allocate the framebuffer");

    zepra::os::logLine(std::string("[zepra] software renderer, backend ") + args.backend + ", " +
                       std::to_string(width) + "x" + std::to_string(height) + ", profile " +
                       zepra::os::profileDir());

    // The pixel check runs on a 640x400 surface of its own: the window may
    // have been given another size by the window server
    {
        NXRender::SoftContext check;
        if (!check.init(Zepra::Neolyx::kSceneWidth, Zepra::Neolyx::kSceneHeight)) {
            return fail("could not allocate the check surface");
        }
        Zepra::Neolyx::drawStartScene(check, args.url);
        std::string why = Zepra::Neolyx::verifyStartScene(check.framebuffer());
        if (!why.empty()) return fail(why);
    }

    const uint64_t start = zepra::os::monotonicMs();
    std::vector<NXRender::Soft::IntRect> damage;
    while (running) {
        if (dirty) {
            ctx.resize(width, height);
            Zepra::Neolyx::drawStartScene(ctx, args.url);
            ctx.takeDamage(damage);
            if (!presenter->presentSoftware(ctx.framebuffer(), damage.data(), static_cast<int>(damage.size()))) {
                return fail("present failed");
            }
            dirty = false;
            if (args.smoke) {
                // Let the window server show the frame before exiting
                if (args.backend != "headless") {
                    for (int i = 0; i < 50; i++) presenter->waitForEventsEx(20);
                }
                zepra::os::printLine("RESULT: PASS");
                return 0;
            }
        }
        if (headless && headless->scriptDone() && args.exitAfterMs == 0 && !dirty) break;
        if (args.exitAfterMs > 0 && zepra::os::monotonicMs() - start >= static_cast<uint64_t>(args.exitAfterMs)) break;
        presenter->waitForEventsEx(100);
    }
    zepra::os::printLine("RESULT: PASS");
    return 0;
}
