// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.

#include "platform/linux_offscreen.h"
#include "nxgfx/gl_includes.h"
#include "nxgfx/gl_lookup.h"

#include <GL/glx.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <optional>
#include <string_view>

namespace NXRender {

namespace {

// From EGL/egl.h and eglext.h, written here so that building needs no EGL headers
using EGLint = int32_t;
using EGLBoolean = unsigned;
constexpr EGLint kEglNone = 0x3038, kEglExtensions = 0x3055;
constexpr EGLint kEglSurfaceType = 0x3033, kEglPbufferBit = 1, kEglRenderableType = 0x3040, kEglOpenGlBit = 8;
constexpr EGLint kEglAlphaSize = 0x3021, kEglBlueSize = 0x3022, kEglGreenSize = 0x3023, kEglRedSize = 0x3024;
constexpr EGLint kEglDepthSize = 0x3025, kEglStencilSize = 0x3026, kEglSamples = 0x3031;
constexpr EGLint kEglWidth = 0x3057, kEglHeight = 0x3056;
constexpr EGLint kEglDraw = 0x3059, kEglRead = 0x305A;
constexpr unsigned kEglOpenGlApi = 0x30A2, kEglPlatformDevice = 0x313F;

constexpr size_t kDrawingRoom = size_t(64) << 20;

constexpr GLenum kReadFramebuffer = 0x8CA8, kReadFramebufferBinding = 0x8CAA;
constexpr GLenum kPixelPackBuffer = 0x88EB, kPixelPackBufferBinding = 0x88ED;

bool hasWord(const char* list, std::string_view word) {
    std::string_view rest = list ? list : "";
    while (!rest.empty()) {
        const size_t end = std::min(rest.find(' '), rest.size());
        if (rest.substr(0, end) == word) return true;
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return false;
}

/// An environment variable with another value, or none, for a while
class ScopedVariable {
public:
    ScopedVariable(const char* name, const std::optional<std::string>& value) : name_(name) {
        if (const char* now = std::getenv(name)) before_ = now;
        set(value);
    }
    ~ScopedVariable() { set(before_); }
    ScopedVariable(const ScopedVariable&) = delete;
    ScopedVariable& operator=(const ScopedVariable&) = delete;

private:
    void set(const std::optional<std::string>& value) {
        if (value) ::setenv(name_, value->c_str(), 1);
        else ::unsetenv(name_);
    }
    const char* name_;
    std::optional<std::string> before_;
};

std::vector<std::string> splitPaths(const char* list) {
    std::vector<std::string> paths;
    std::string_view rest = list ? list : "";
    while (!rest.empty()) {
        const size_t end = std::min(rest.find(':'), rest.size());
        if (end > 0) paths.emplace_back(rest.substr(0, end));
        rest.remove_prefix(std::min(end + 1, rest.size()));
    }
    return paths;
}

bool namesMesa(const std::string& file) {
    std::ifstream in(file, std::ios::binary);
    char text[4096];
    in.read(text, sizeof text);
    return std::string_view(text, static_cast<size_t>(in.gcount())).find("libEGL_mesa") != std::string_view::npos;
}

/// The file that tells libglvnd of Mesa's EGL. Looked for where libglvnd
/// looks; "" when Mesa's EGL is not installed.
std::string mesaVendorFile() {
    for (const std::string& file : splitPaths(std::getenv("__EGL_VENDOR_LIBRARY_FILENAMES"))) {
        if (namesMesa(file)) return file;
    }
    std::vector<std::string> folders = splitPaths(std::getenv("__EGL_VENDOR_LIBRARY_DIRS"));
    folders.insert(folders.end(), {"/etc/glvnd/egl_vendor.d", "/usr/share/glvnd/egl_vendor.d"});
    for (const std::string& folder : folders) {
        std::error_code failed;
        for (std::filesystem::directory_iterator it(folder, failed), end; !failed && it != end; it.increment(failed)) {
            if (it->path().extension() == ".json" && namesMesa(it->path().string())) return it->path().string();
        }
    }
    return "";
}

/// Another maker's EGL in this process ("" when there is none): libglvnd has
/// chosen its vendors already then, and would ask that one for graphics cards
std::string otherVendorLoaded() {
    std::string found;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) {
        std::string_view name = info->dlpi_name ? info->dlpi_name : "";
        name.remove_prefix(std::min(name.rfind('/') + 1, name.size()));
        if (!name.starts_with("libEGL_") || name.starts_with("libEGL_mesa")) return 0;
        *static_cast<std::string*>(out) = std::string(name);
        return 1;
    }, &found);
    return found;
}

struct OpenFile {
    int number;
    dev_t device;
    ino_t inode;
    bool operator==(const OpenFile&) const = default;
};

/// The open files of this process; nothing when they cannot be listed
std::optional<std::vector<OpenFile>> openFiles() {
    DIR* folder = ::opendir("/proc/self/fd");
    if (!folder) return std::nullopt;
    std::vector<OpenFile> files;
    while (const dirent* entry = ::readdir(folder)) {
        if (entry->d_name[0] == '.') continue;
        const int number = std::atoi(entry->d_name);
        struct stat facts {};
        if (number != ::dirfd(folder) && ::fstat(number, &facts) == 0)
            files.push_back({number, facts.st_dev, facts.st_ino});
    }
    ::closedir(folder);
    return files;
}

} // namespace

/// libEGL and its display, open while there is a context
struct OffscreenContext::Egl {
    void* (*GetProcAddress)(const char*) = nullptr;
    EGLint (*GetError)() = nullptr;
    const char* (*QueryString)(void*, EGLint) = nullptr;
    EGLBoolean (*Initialize)(void*, EGLint*, EGLint*) = nullptr;
    EGLBoolean (*Terminate)(void*) = nullptr;
    EGLBoolean (*BindAPI)(unsigned) = nullptr;
    EGLBoolean (*ChooseConfig)(void*, const EGLint*, void**, EGLint, EGLint*) = nullptr;
    EGLBoolean (*GetConfigAttrib)(void*, void*, EGLint, EGLint*) = nullptr;
    void* (*CreateContext)(void*, void*, void*, const EGLint*) = nullptr;
    EGLBoolean (*DestroyContext)(void*, void*) = nullptr;
    void* (*CreatePbufferSurface)(void*, void*, const EGLint*) = nullptr;
    EGLBoolean (*DestroySurface)(void*, void*) = nullptr;
    EGLBoolean (*MakeCurrent)(void*, void*, void*, void*) = nullptr;
    void* (*GetCurrentContext)() = nullptr;
    void* (*GetCurrentSurface)(EGLint) = nullptr;

    const GLubyte* (*GetString)(GLenum) = nullptr;
    GLenum (*GetGlError)() = nullptr;
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;
    void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*BindBuffer)(GLenum, GLuint) = nullptr;

    void* display = nullptr;
    bool initialized = false;
    std::optional<std::vector<OpenFile>> driverFiles;   // opened with EGL and still open

    ~Egl() {
        // The library stays loaded: functions the renderer looked up live in it
        if (GetProcAddress) setOffscreenGl(nullptr, nullptr);
        if (initialized) Terminate(display);
    }

    std::string lastError() const {
        char text[32];
        std::snprintf(text, sizeof text, " (EGL error 0x%x)", static_cast<unsigned>(GetError()));
        return text;
    }
    /// Reads the OpenGL errors so far away. Bounded: some drivers repeat one for ever
    void forgetGlErrors() const {
        for (int i = 0; i < 16 && GetGlError() != GL_NO_ERROR; ++i) {}
    }

    bool open(const char* library, std::string& error);
    bool openSoftwareDevice(std::string& error);
};

bool OffscreenContext::Egl::open(const char* library, std::string& error) {
    if (const std::string other = otherVendorLoaded(); !other.empty()) {
        error = other + " is already loaded, and may use a graphics card";
        return false;
    }
    // Set for as long as EGL chooses its libraries and its driver. Without Mesa's
    // file libglvnd must find no vendor at all, rather than another one.
    const std::string vendor = mesaVendorFile();
    ScopedVariable vendors("__EGL_VENDOR_LIBRARY_FILENAMES", vendor.empty() ? "/nonexistent" : vendor);
    ScopedVariable driver("GALLIUM_DRIVER", "llvmpipe");
    // "zink" here would win over both: software through Vulkan, which opens every card
    ScopedVariable loader("MESA_LOADER_DRIVER_OVERRIDE", std::nullopt);

    void* handle = ::dlopen(library, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char* why = ::dlerror();
        error = std::string("no EGL library: ") + (why ? why : library);
        return false;
    }
    bool complete = true;
    const auto find = [&](auto& function, const char* name) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(::dlsym(handle, name));
        if (function || !complete) return;
        complete = false;
        error = std::string(library) + " has no " + name;
    };
    find(GetError, "eglGetError");
    find(QueryString, "eglQueryString");
    find(Initialize, "eglInitialize");
    find(Terminate, "eglTerminate");
    find(BindAPI, "eglBindAPI");
    find(ChooseConfig, "eglChooseConfig");
    find(GetConfigAttrib, "eglGetConfigAttrib");
    find(CreateContext, "eglCreateContext");
    find(DestroyContext, "eglDestroyContext");
    find(CreatePbufferSurface, "eglCreatePbufferSurface");
    find(DestroySurface, "eglDestroySurface");
    find(MakeCurrent, "eglMakeCurrent");
    find(GetCurrentContext, "eglGetCurrentContext");
    find(GetCurrentSurface, "eglGetCurrentSurface");
    find(GetProcAddress, "eglGetProcAddress");
    if (!complete) {
        ::dlclose(handle);
        GetProcAddress = nullptr;
        return false;
    }
    if (!openSoftwareDevice(error)) return false;
    const auto findGl = [&](auto& function, const char* name) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(name));
        if (!function) error = std::string("EGL does not know ") + name;
        return function != nullptr;
    };
    if (!findGl(GetString, "glGetString") || !findGl(GetGlError, "glGetError") || !findGl(ReadPixels, "glReadPixels") ||
        !findGl(BindFramebuffer, "glBindFramebuffer") || !findGl(BindBuffer, "glBindBuffer")) return false;
    setOffscreenGl(GetProcAddress, GetCurrentContext);
    return true;
}

// Mesa's software renderer has a device of its own, and a display of that device
// opens nothing else. The surfaceless platform is no way to it: it tries every
// graphics card first, even with LIBGL_ALWAYS_SOFTWARE set.
bool OffscreenContext::Egl::openSoftwareDevice(std::string& error) {
    const char* client = QueryString(nullptr, kEglExtensions);
    using QueryDevices = EGLBoolean (*)(EGLint, void**, EGLint*);
    using QueryDeviceString = const char* (*)(void*, EGLint);
    using GetPlatformDisplay = void* (*)(unsigned, void*, const EGLint*);
    const auto queryDevices = reinterpret_cast<QueryDevices>(GetProcAddress("eglQueryDevicesEXT"));
    const auto deviceString = reinterpret_cast<QueryDeviceString>(GetProcAddress("eglQueryDeviceStringEXT"));
    const auto platformDisplay = reinterpret_cast<GetPlatformDisplay>(GetProcAddress("eglGetPlatformDisplayEXT"));
    if (!hasWord(client, "EGL_EXT_platform_device") || !queryDevices || !deviceString || !platformDisplay) {
        error = "EGL cannot choose a device: Mesa's EGL is missing or too old";
        return false;
    }
    void* devices[32] = {};
    EGLint count = 0;
    if (!queryDevices(static_cast<EGLint>(std::size(devices)), devices, &count)) count = 0;
    void* software = nullptr;
    for (EGLint i = 0; i < count && !software; ++i) {
        if (hasWord(deviceString(devices[i], kEglExtensions), "EGL_MESA_device_software")) software = devices[i];
    }
    if (!software) {
        error = "EGL has no software renderer";
        return false;
    }
    display = platformDisplay(kEglPlatformDevice, software, nullptr);
    EGLint major = 0, minor = 0;
    if (!display || !Initialize(display, &major, &minor)) {
        error = "EGL's software renderer does not start" + lastError();
        return false;
    }
    initialized = true;
    // Before EGL 1.5 a lookup may know extension functions only
    if (major == 1 && minor < 5 && !hasWord(client, "EGL_KHR_client_get_all_proc_addresses") &&
        !hasWord(QueryString(display, kEglExtensions), "EGL_KHR_get_all_proc_addresses")) {
        error = "EGL is too old: it does not look up every OpenGL function";
        return false;
    }
    return true;
}

bool OffscreenContext::validSize(int width, int height) {
    return width > 0 && height > 0 && width <= kMaxSide && height <= kMaxSide &&
           int64_t(width) * height <= kMaxPixels;
}

bool OffscreenContext::isSoftwareRenderer(const std::string& renderer) {
    return renderer.starts_with("llvmpipe") || renderer.starts_with("softpipe");
}

std::unique_ptr<OffscreenContext> OffscreenContext::create(int width, int height, std::string& error,
                                                           const char* library) {
    error.clear();
    if (!validSize(width, height)) {
        error = "no frame can be " + std::to_string(width) + "x" + std::to_string(height);
        return nullptr;
    }
    if (glXGetCurrentContext()) {
        error = "this process draws in a window";
        return nullptr;
    }
    static std::weak_ptr<Egl> shared;
    std::unique_ptr<OffscreenContext> made(new OffscreenContext);
    made->egl_ = shared.lock();
    if (!made->egl_) {
        made->egl_ = std::make_shared<Egl>();
        const auto before = openFiles();
        if (!made->egl_->open(library, error)) return nullptr;
        auto files = openFiles();
        if (before && files) {
            std::erase_if(*files, [&](const OpenFile& one) {
                return std::find(before->begin(), before->end(), one) != before->end();
            });
            // Mesa leaves some open for the programs this one starts
            for (const OpenFile& file : *files) ::fcntl(file.number, F_SETFD, FD_CLOEXEC);
            made->egl_->driverFiles = std::move(files);
        }
        shared = made->egl_;
    }
    Egl& egl = *made->egl_;
    // OpenGL, not OpenGL ES; also what "current" means on this thread
    if (!egl.BindAPI(kEglOpenGlApi)) {
        error = "EGL has no desktop OpenGL" + egl.lastError();
        return nullptr;
    }
    void* const context = egl.GetCurrentContext();
    void* const draw = egl.GetCurrentSurface(kEglDraw);
    void* const read = egl.GetCurrentSurface(kEglRead);
    if (made->start(width, height, error)) return made;
    if (context) egl.MakeCurrent(egl.display, draw, read, context);
    return nullptr;
}

bool OffscreenContext::start(int width, int height, std::string& error) {
    // The window's format (linux_x11.cpp): 24 bits of colour and no alpha, depth 24,
    // stencil 8, one sample. Asking gives the least, so that deeper ones come too.
    const EGLint wanted[] = {kEglSurfaceType, kEglPbufferBit, kEglRenderableType, kEglOpenGlBit,
                             kEglRedSize, 8, kEglGreenSize, 8, kEglBlueSize, 8, kEglAlphaSize, 0,
                             kEglDepthSize, 24, kEglStencilSize, 8, kEglNone};
    void* configs[256] = {};
    EGLint count = 0;
    if (!egl_->ChooseConfig(egl_->display, wanted, configs, static_cast<EGLint>(std::size(configs)), &count)) count = 0;
    const auto is = [&](void* config, EGLint attribute, EGLint value) {
        EGLint found = -1;
        return egl_->GetConfigAttrib(egl_->display, config, attribute, &found) && found == value;
    };
    for (EGLint i = 0; i < count && !config_; ++i) {
        void* c = configs[i];
        if (is(c, kEglRedSize, 8) && is(c, kEglGreenSize, 8) && is(c, kEglBlueSize, 8) && is(c, kEglAlphaSize, 0) &&
            is(c, kEglDepthSize, 24) && is(c, kEglStencilSize, 8) && is(c, kEglSamples, 0)) config_ = c;
    }
    if (!config_) {
        error = "EGL has no pixel format like the window's";
        return false;
    }
    // No version and no profile asked, as for the window: the newest with the
    // old functions still in it, which the renderer draws with
    context_ = egl_->CreateContext(egl_->display, config_, nullptr, nullptr);
    if (!context_) {
        error = "no OpenGL context" + egl_->lastError();
        return false;
    }
    if (!resize(width, height)) {
        error = "no memory for the frame";
        return false;
    }
    const GLubyte* name = egl_->GetString(GL_RENDERER);
    renderer_ = name ? reinterpret_cast<const char*>(name) : "";
    if (!isSoftwareRenderer(renderer_)) {
        error = "not a software renderer: " + (renderer_.empty() ? std::string("(no name)") : renderer_);
        return false;
    }
    return true;
}

OffscreenContext::~OffscreenContext() {
    if (!context_) return;
    // Destroyed while current they would live on
    if (isCurrent()) egl_->MakeCurrent(egl_->display, nullptr, nullptr, nullptr);
    if (surface_) egl_->DestroySurface(egl_->display, surface_);
    egl_->DestroyContext(egl_->display, context_);
}

bool OffscreenContext::makeCurrent() {
    return onOwnThread() && egl_->MakeCurrent(egl_->display, surface_, surface_, context_);
}

bool OffscreenContext::isCurrent() const {
    return context_ && egl_->GetCurrentContext() == context_;
}

bool OffscreenContext::resize(int width, int height) {
    if (!validSize(width, height)) return false;
    if (surface_) {
        if (!makeCurrent()) return false;   // also on another thread
        if (width == width_ && height == height_) return true;
        egl_->forgetGlErrors();   // or an old one would be taken for the new frame's
    }
    std::vector<uint8_t> rows;
    try {
        rows.resize(static_cast<size_t>(width) * kBytesPerPixel * static_cast<size_t>(height));
    } catch (const std::bad_alloc&) {
        return false;
    }
    // Held while Mesa takes the frame's memory, then left to it: with a frame but
    // next to nothing to draw with, Mesa crashes or draws nothing
    void* const room = ::mmap(nullptr, kDrawingRoom, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (room == MAP_FAILED) return false;
    const EGLint size[] = {kEglWidth, width, kEglHeight, height, kEglNone};
    void* surface = egl_->CreatePbufferSurface(egl_->display, config_, size);
    // Mesa takes the frame's memory only when it becomes current, and EGL does not
    // tell when there is none. Without depth and stencil there is an OpenGL error (and
    // drawing would crash); without colour the frame cannot be read.
    const bool taken = surface && egl_->MakeCurrent(egl_->display, surface, surface, context_) &&
                       egl_->GetGlError() == GL_NO_ERROR;
    ::munmap(room, kDrawingRoom);
    const bool made = taken && copyFrame(1, 1, rows.data());
    if (made) {
        std::swap(surface_, surface);
        width_ = width;
        height_ = height;
        rows_ = std::move(rows);
    }
    // The other one goes. Mesa frees its memory with the first drawing after a context
    // became current again, and without that not before the next resize.
    egl_->MakeCurrent(egl_->display, nullptr, nullptr, nullptr);
    if (surface) egl_->DestroySurface(egl_->display, surface);
    if (!surface_) return false;
    return makeCurrent() && made;
}

std::vector<std::string> OffscreenContext::sandboxEnvironment() {
    // Without the setting Mesa starts one drawing thread for each processor, in
    // every page process. Each thread is ready for work the page may never have.
    return {"MESA_SHADER_CACHE_DISABLE=true", "LP_NUM_THREADS=4"};
}

bool OffscreenContext::releaseDriverFiles(std::vector<int>& numbers) {
    numbers.clear();
    if (!egl_->driverFiles) return false;
    // Never destroyed, so that nothing closes EGL when the process ends either
    static const auto* const kept = new std::shared_ptr<Egl>(egl_);
    (void)kept;
    const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null < 0) return false;
    bool all = true;
    for (OpenFile& file : *egl_->driverFiles) {
        struct stat facts {};
        // Closed since, or closed and the number used again: not Mesa's any more
        if (::fstat(file.number, &facts) != 0 || facts.st_dev != file.device || facts.st_ino != file.inode) continue;
        if (::dup3(null, file.number, O_CLOEXEC) < 0 || ::fstat(file.number, &facts) != 0) {
            all = false;
            continue;
        }
        file = {file.number, facts.st_dev, facts.st_ino};   // a second call finds it again
        numbers.push_back(file.number);
    }
    ::close(null);
    return all;
}

size_t OffscreenContext::frameBytes(size_t stride) const {
    const size_t row = static_cast<size_t>(width_) * kBytesPerPixel;
    const size_t above = static_cast<size_t>(height_) - 1;
    if (stride < row || (above > 0 && stride > (SIZE_MAX - row) / above)) return 0;
    return stride * above + row;
}

/// The lower left corner of the frame, bottom row first, without padding
bool OffscreenContext::copyFrame(int width, int height, uint8_t* to) {
    // Whatever a page's WebGL left bound must not redirect the copy
    struct Setting { GLenum name; GLint wanted; GLint before; };
    Setting settings[] = {{GL_PACK_ALIGNMENT, 1, 0}, {GL_PACK_ROW_LENGTH, 0, 0}, {GL_PACK_SKIP_ROWS, 0, 0},
                          {GL_PACK_SKIP_PIXELS, 0, 0}, {GL_PACK_SWAP_BYTES, 0, 0}};
    GLint framebuffer = 0, buffer = 0;
    glGetIntegerv(kReadFramebufferBinding, &framebuffer);
    glGetIntegerv(kPixelPackBufferBinding, &buffer);
    egl_->BindFramebuffer(kReadFramebuffer, 0);
    egl_->BindBuffer(kPixelPackBuffer, 0);
    for (Setting& s : settings) {
        glGetIntegerv(s.name, &s.before);
        glPixelStorei(s.name, s.wanted);
    }
    egl_->forgetGlErrors();   // those of earlier drawing are not about this copy
    egl_->ReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, to);
    const bool read = egl_->GetGlError() == GL_NO_ERROR;
    for (const Setting& s : settings) glPixelStorei(s.name, s.before);
    egl_->BindBuffer(kPixelPackBuffer, static_cast<GLuint>(buffer));
    egl_->BindFramebuffer(kReadFramebuffer, static_cast<GLuint>(framebuffer));
    return read;
}

bool OffscreenContext::readFrame(void* pixels, size_t stride, size_t size) {
    const size_t needed = frameBytes(stride);
    if (!pixels || needed == 0 || size < needed || !onOwnThread() || !isCurrent()) return false;
    // GL writes to memory of our own, and only finished rows go to the
    // caller's: a driver may use its target as working space
    if (!copyFrame(width_, height_, rows_.data())) return false;

    const size_t row = static_cast<size_t>(width_) * kBytesPerPixel;
    uint8_t* out = static_cast<uint8_t*>(pixels);
    for (int y = 0; y < height_; ++y) {
        std::memcpy(out + static_cast<size_t>(y) * stride, rows_.data() + static_cast<size_t>(height_ - 1 - y) * row, row);
    }
    return true;
}

} // namespace NXRender
