#pragma once

// The system's own file window, for a pack's folder or a picture: zenity or
// kdialog on Linux, AppleScript's on macOS, the common dialog on Windows. It
// runs on a thread of its own, so the browser goes on; the answer comes back
// on the main thread (fileChooserTick, once a frame). On a system with none
// (NeolyxOS so far) `missing` is true and the caller asks for a typed path.
// Included once into zepra_browser.cpp, after browser_panels.hpp.

#ifdef _WIN32
#include <commdlg.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace FileChooser {

enum class Kind { PackFolder, Picture };

struct Answer {
    std::string path;       // "": the user closed the window
    bool missing = false;   // this system has no file window
};

/// Shared with the thread; never freed, as the window may outlive the browser's
struct Shared {
    std::mutex mutex;
    bool done = false;
    Answer answer;
};
static Shared& shared() {
    static Shared* s = new Shared;
    return *s;
}
static bool g_open = false;
static std::function<void(const Answer&)> g_then;

#ifdef _WIN32

/// A folder is picked by its pack.zepra file: this window has no folder mode
static Answer ask(Kind kind) {
    Answer answer;
    HMODULE library = LoadLibraryA("comdlg32.dll");
    using Open = BOOL(WINAPI*)(LPOPENFILENAMEW);
    Open open = library ? reinterpret_cast<Open>(reinterpret_cast<void*>(GetProcAddress(library, "GetOpenFileNameW"))) : nullptr;
    if (!open) {
        answer.missing = true;
        return answer;
    }
    std::vector<wchar_t> file(4096, L'\0');
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof ofn;
    ofn.lpstrFile = file.data();
    ofn.nMaxFile = (DWORD)file.size();
    ofn.lpstrFilter = kind == Kind::PackFolder ? L"Zepra pack (pack.zepra)\0pack.zepra\0"
                                               : L"Pictures\0*.jpg;*.jpeg;*.png\0";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    if (!open(&ofn)) return answer;
    std::filesystem::path chosen(file.data());
    if (kind == Kind::PackFolder) chosen = chosen.parent_path();
    answer.path = chosen.string();
    return answer;
}

#else

/// Runs a program and reads what it prints; false when it is not installed
static bool readProgram(const std::vector<std::string>& args, std::string& out) {
    int ends[2];
    if (pipe(ends) != 0) return false;
    // The program gets the writing end as its output and nothing else
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    fcntl(ends[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    std::vector<char*> argv;
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int failed = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    if (failed) {
        close(ends[0]);
        return false;
    }
    char part[1024];
    for (;;) {
        const ssize_t n = read(ends[0], part, sizeof part);
        if (n > 0) out.append(part, (size_t)n);
        else if (n == 0 || errno != EINTR) break;
    }
    close(ends[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) return false;   // not found, as some systems report it
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) out.clear();      // closed without a choice
    return true;
}

static Answer ask(Kind kind) {
    Answer answer;
    const bool folder = kind == Kind::PackFolder;
#ifdef __APPLE__
    const char* script = folder ? "POSIX path of (choose folder with prompt \"Choose the pack's folder\")"
                                : "POSIX path of (choose file with prompt \"Choose a picture\" of type {\"public.jpeg\", \"public.png\"})";
    answer.missing = !readProgram({"osascript", "-e", script}, answer.path);
#else
    std::vector<std::string> zenity = {"zenity", "--file-selection"}, kdialog = {"kdialog"};
    if (folder) {
        zenity.insert(zenity.end(), {"--directory", "--title=Choose the pack's folder"});
        kdialog.insert(kdialog.end(), {"--getexistingdirectory", "."});
    } else {
        zenity.insert(zenity.end(), {"--title=Choose a picture", "--file-filter=Pictures | *.jpg *.jpeg *.png *.JPG *.PNG"});
        kdialog.insert(kdialog.end(), {"--getopenfilename", ".", "*.jpg *.jpeg *.png"});
    }
    answer.missing = !readProgram(zenity, answer.path) && !readProgram(kdialog, answer.path);
#endif
    return answer;
}

#endif

/// Opens the window; `then` gets the answer. One at a time.
static void open(Kind kind, std::function<void(const Answer&)> then) {
    if (g_open) return;
    g_open = true;
    g_then = std::move(then);
    std::thread([kind]() {
        Answer answer = ask(kind);
        Shared& s = shared();
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.answer = std::move(answer);
            s.done = true;
        }
        NXRender::wake();
    }).detach();
}

} // namespace FileChooser

/// Once a frame: hands over an answer that arrived
static void fileChooserTick() {
    if (!FileChooser::g_open) return;
    FileChooser::Answer answer;
    {
        FileChooser::Shared& s = FileChooser::shared();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.done) return;
        s.done = false;
        answer = std::move(s.answer);
        s.answer = {};
    }
    FileChooser::g_open = false;
    auto then = std::move(FileChooser::g_then);
    FileChooser::g_then = nullptr;
    if (then) then(answer);
}
