// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file linux_x11.cpp
 * @brief X11 Platform implementation for Linux
 */

#include "platform.h"
#include "input/events.h"
#include "nxrender_cpp.h"
#include "floating_layout.h"
#include "linux_offscreen_platform.h"

#include <cstdio>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/XKBlib.h>
#include <X11/cursorfont.h> // Required for XC_* cursors
#include <GL/glx.h>

// X11 defines 'None' as 0L, which conflicts with our enums
#ifdef None
#undef None
#endif
#ifdef Always
#undef Always
#endif
#include <algorithm>
#include <memory>
#include <clocale>
#include <cmath>
#include <vector>
#include <bitset>
#include <string>
#include <cstdlib>
#include <iostream>
#include <cstring>
#include <sstream>
#include <cerrno>
#include <cstdint>
#include <poll.h>
#include <unistd.h>

// Internal event dispatcher function defined in nxrender.cpp
namespace NXRender {
    void dispatchEvent(const Event& event);
}

namespace NXRender {

// A window's title in UTF-8: _NET_WM_NAME for current window managers, and
// WM_NAME in the old encoding (XStoreName would show UTF-8 bytes as Latin-1)
static void storeWindowTitle(Display* display, ::Window window, const std::string& title) {
    if (!display || !window) return;
    XChangeProperty(display, window, XInternAtom(display, "_NET_WM_NAME", False),
                    XInternAtom(display, "UTF8_STRING", False), 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(title.data()), static_cast<int>(title.size()));
    XTextProperty property{};
    char* list[] = {const_cast<char*>(title.c_str())};
    if (Xutf8TextListToTextProperty(display, list, 1, XStdICCTextStyle, &property) >= Success) {
        XSetWMName(display, window, &property);
        if (property.value) XFree(property.value);
    } else {
        XStoreName(display, window, title.c_str());
    }
}

class LinuxX11Platform : public Platform {
public:
    LinuxX11Platform() = default;
    
    ~LinuxX11Platform() {
        shutdown();
    }
    
    bool init(int width, int height, const std::string& title) override {
        // Xlib calls exit() when the connection to the display ends (the user
        // logged out), from inside whatever drew last: static destructors then
        // ran on pages in use and crashed. The session file is already saved.
        XSetIOErrorHandler([](Display*) -> int {
            std::fputs("[X11] The display closed; exiting\n", stderr);
            std::fflush(nullptr);
            std::_Exit(0);
        });
        display_ = XOpenDisplay(nullptr);
        if (!display_) {
            std::cerr << "[Platform] Failed to open X display" << std::endl;
            return false;
        }
        
        int screen = DefaultScreen(display_);

        // A held key: KeyPress after KeyPress, no release between them (the
        // presses after the first are repeats). Without it, see KeyRelease.
        Bool detectable = False;
        XkbSetDetectableAutoRepeat(display_, True, &detectable);
        detectableRepeat_ = detectable == True;
        
        // Try RGBA with multisampling
        int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 24, GLX_STENCIL_SIZE, 8, 0 };
        XVisualInfo* vi = glXChooseVisual(display_, screen, attribs);
        
        if (!vi) {
             std::cerr << "[Platform] Failed to choose visual" << std::endl;
             return false;
        }
        
        Colormap cmap = XCreateColormap(display_, RootWindow(display_, screen), vi->visual, AllocNone);
        XSetWindowAttributes swa = {};  // Zero-init all fields
        swa.colormap = cmap;
        swa.border_pixel = 0;  // Required for non-default visuals
        swa.event_mask = ExposureMask | KeyPressMask | KeyReleaseMask | 
                         ButtonPressMask | ButtonReleaseMask | 
                         PointerMotionMask | StructureNotifyMask | PropertyChangeMask | VisibilityChangeMask |
                         FocusChangeMask;
        
        window_ = XCreateWindow(display_, RootWindow(display_, screen), 0, 0, width, height, 0,
                                vi->depth, InputOutput, vi->visual, 
                                CWColormap | CWBorderPixel | CWEventMask, &swa);

        // Docks match the window to zepra-browser.desktop by this class
        // (StartupWMClass there), and take its name and icon from it
        char wmClass[] = "zepra-browser";
        XClassHint classHint{wmClass, wmClass};
        XSetClassHint(display_, window_, &classHint);

        XMapWindow(display_, window_);
        storeWindowTitle(display_, window_, title);
        
        // Handle close button
        wmDeleteMessage_ = XInternAtom(display_, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(display_, window_, &wmDeleteMessage_, 1);
        
        netWmState_ = XInternAtom(display_, "_NET_WM_STATE", False);
        netWmFullscreen_ = XInternAtom(display_, "_NET_WM_STATE_FULLSCREEN", False);

        // XDnd atoms for drag-and-drop
        XdndAware_ = XInternAtom(display_, "XdndAware", False);
        XdndEnter_ = XInternAtom(display_, "XdndEnter", False);
        XdndLeave_ = XInternAtom(display_, "XdndLeave", False);
        XdndDrop_ = XInternAtom(display_, "XdndDrop", False);
        XdndPosition_ = XInternAtom(display_, "XdndPosition", False);
        XdndStatus_ = XInternAtom(display_, "XdndStatus", False);
        XdndFinished_ = XInternAtom(display_, "XdndFinished", False);
        XdndSelection_ = XInternAtom(display_, "XdndSelection", False);
        XdndActionCopy_ = XInternAtom(display_, "XdndActionCopy", False);
        XdndTypeList_ = XInternAtom(display_, "XdndTypeList", False);
        textUriList_ = XInternAtom(display_, "text/uri-list", False);
        
        // Declare XDnd support (version 5)
        Atom xdndVersion = 5;
        XChangeProperty(display_, window_, XdndAware_, XA_ATOM, 32, 
                        PropModeReplace, (unsigned char*)&xdndVersion, 1);
        
        // Create GL context
        glContext_ = glXCreateContext(display_, vi, nullptr, GL_TRUE);
        glXMakeCurrent(display_, window_, glContext_);
        XFree(vi);
        unthrottleSwapsIfAsked();
        
        // Explicitly re-apply event mask after GLX context binding
        // Required on some X11/GLX implementations where CWEventMask alone
        // is insufficient with non-default visuals
        XSelectInput(display_, window_, ExposureMask | KeyPressMask | KeyReleaseMask |
                     ButtonPressMask | ButtonReleaseMask |
                     PointerMotionMask | StructureNotifyMask | PropertyChangeMask | VisibilityChangeMask |
                     FocusChangeMask);
        
        openInputMethod();

        // Create Cursors
        cursorArrow_ = XCreateFontCursor(display_, XC_left_ptr);
        cursorHand_ = XCreateFontCursor(display_, XC_hand2);
        cursorText_ = XCreateFontCursor(display_, XC_xterm);
        XDefineCursor(display_, window_, cursorArrow_);
        
        std::cout << "[Platform] X11 Window created (" << width << "x" << height << ")" << std::endl;
        return true;
    }
    
    void shutdown() override {
        if (display_) {
            if (inputContext_) XDestroyIC(inputContext_);
            if (inputMethod_) XCloseIM(inputMethod_);
            inputContext_ = nullptr;
            inputMethod_ = nullptr;
            while (!floats_.empty()) closeFloatingWindow(floats_.back()->id);
            glXMakeCurrent(display_, 0, nullptr);
            if (glContext_) glXDestroyContext(display_, glContext_);
            if (window_) XDestroyWindow(display_, window_);
            XCloseDisplay(display_);
            display_ = nullptr;
        }
    }
    
    bool canWaitForEvents() const override { return display_ != nullptr; }

    bool waitForEvents(int timeoutMs, int wakeFd) override {
        if (!display_) return false;
        // Requests still in Xlib's buffer go out first; events it already
        // read need no wait
        if (XPending(display_) > 0) return true;
        pollfd fds[2];
        nfds_t count = 0;
        fds[count++] = pollfd{ConnectionNumber(display_), POLLIN, 0};
        if (wakeFd >= 0) fds[count++] = pollfd{wakeFd, POLLIN, 0};
        int rc;
        do {
            rc = ::poll(fds, count, timeoutMs < 0 ? -1 : timeoutMs);
        } while (rc < 0 && errno == EINTR);
        if (wakeFd >= 0 && count > 1 && (fds[1].revents & POLLIN)) {
            uint64_t counter;
            ssize_t got = ::read(wakeFd, &counter, sizeof counter);
            (void)got;
        }
        return true;
    }

    bool windowVisible() const override { return mapped_ && !obscured_; }
    bool floatingWindowOpen() const override { return !floats_.empty(); }

    void pollEvents() override {
        while (XPending(display_) > 0) {
            XEvent ev;
            XNextEvent(display_, &ev);
            // Every event may change what is on screen (Expose, a map, input)
            NXRender::requestFrame();
            if (ev.xany.window == window_) {   // not the picture-in-picture window's
                if (ev.type == MapNotify) mapped_ = true;
                else if (ev.type == UnmapNotify) mapped_ = false;
                else if (ev.type == VisibilityNotify) obscured_ = ev.xvisibility.state == VisibilityFullyObscured;
            }
            // The input method takes the keys of dead-key and compose
            // sequences, and sends back the character they make
            if (XFilterEvent(&ev, 0)) continue;
            if (FloatWin* fw = floatOf(ev.xany.window)) {
                floatingEvent(*fw, ev);
                continue;
            }
            
            if (ev.type == ClientMessage) {
                if ((Atom)ev.xclient.data.l[0] == wmDeleteMessage_) {
                    Event event;
                    event.type = EventType::Close;
                    NXRender::dispatchEvent(event);
                } else if (ev.xclient.message_type == XdndEnter_) {
                    // File drag entered - store source window
                    xdndSourceWindow_ = ev.xclient.data.l[0];
                } else if (ev.xclient.message_type == XdndPosition_) {
                    // Send XdndStatus to accept the drop
                    XClientMessageEvent m = {};
                    m.type = ClientMessage;
                    m.display = display_;
                    m.window = xdndSourceWindow_;
                    m.message_type = XdndStatus_;
                    m.format = 32;
                    m.data.l[0] = window_;  // Target window
                    m.data.l[1] = 1;        // Accept drop
                    m.data.l[2] = 0;        // Rectangle
                    m.data.l[3] = 0;
                    m.data.l[4] = XdndActionCopy_;
                    XSendEvent(display_, xdndSourceWindow_, False, NoEventMask, (XEvent*)&m);
                    XFlush(display_);
                } else if (ev.xclient.message_type == XdndDrop_) {
                    // Request the file list
                    XConvertSelection(display_, XdndSelection_, textUriList_, 
                                     XdndSelection_, window_, ev.xclient.data.l[2]);
                }
            } else if (ev.type == ConfigureNotify) {
                // Window resize
                Event event;
                event.type = EventType::Resize;
                event.window.width = ev.xconfigure.width;
                event.window.height = ev.xconfigure.height;
                NXRender::dispatchEvent(event);
            } else if (ev.type == FocusIn || ev.type == FocusOut) {
                if (ev.type == FocusOut) keysDown_.reset();   // their releases go to another window
                // Not while a menu or the window manager grabs the keyboard
                // for a moment, nor for the pointer coming over the window
                const int mode = ev.xfocus.mode, detail = ev.xfocus.detail;
                if (ev.xfocus.window == window_ && mode != NotifyGrab && mode != NotifyUngrab &&
                    detail != NotifyInferior && detail != NotifyPointer) {
                    Event event;
                    event.type = ev.type == FocusIn ? EventType::Focus : EventType::Blur;
                    NXRender::dispatchEvent(event);
                }
            } else if (ev.type == PropertyNotify) {
                if (ev.xproperty.atom == netWmState_) readFullscreen();
            } else if (ev.type == MotionNotify) {
                Event event;
                event.type = EventType::MouseMove;
                event.mouse.x = (float)ev.xmotion.x;
                event.mouse.y = (float)ev.xmotion.y;
                event.mouse.modifiers = getModifiers(ev.xmotion.state);
                NXRender::dispatchEvent(event);
            } else if (ev.type == ButtonPress) {
                if (ev.xbutton.button == 6 || ev.xbutton.button == 7) continue;  // horizontal wheel
                Event event;
                event.type = EventType::MouseDown;
                event.mouse.x = (float)ev.xbutton.x;
                event.mouse.y = (float)ev.xbutton.y;
                event.mouse.button = mapButton(ev.xbutton.button);
                event.mouse.modifiers = getModifiers(ev.xbutton.state);
                
                // Scroll wheel acts as button 4/5
                if (ev.xbutton.button == 4) {
                    event.type = EventType::MouseWheel;
                    event.mouse.wheelDelta = 1.0f;
                } else if (ev.xbutton.button == 5) {
                    event.type = EventType::MouseWheel;
                    event.mouse.wheelDelta = -1.0f;
                }
                
                NXRender::dispatchEvent(event);
            } else if (ev.type == ButtonRelease) {
                if (ev.xbutton.button >= 4 && ev.xbutton.button <= 7) continue; // Ignore wheel release
                
                Event event;
                event.type = EventType::MouseUp;
                event.mouse.x = (float)ev.xbutton.x;
                event.mouse.y = (float)ev.xbutton.y;
                event.mouse.button = mapButton(ev.xbutton.button);
                event.mouse.modifiers = getModifiers(ev.xbutton.state);
                NXRender::dispatchEvent(event);
            } else if (ev.type == KeyPress) {
                // The key and the text it types, as UTF-8: through the input
                // method when there is one (any layout, compose and dead
                // keys), else Latin-1 from XLookupString
                char textBuffer[64];
                KeySym keysym = NoSymbol;
                std::string typed;
                if (inputContext_) {
                    Status status = 0;
                    int count = Xutf8LookupString(inputContext_, &ev.xkey, textBuffer, sizeof(textBuffer) - 1,
                                                  &keysym, &status);
                    if (status != XLookupKeySym && status != XLookupBoth) keysym = NoSymbol;
                    if ((status == XLookupChars || status == XLookupBoth) && count > 0) typed.assign(textBuffer, count);
                } else {
                    int count = XLookupString(&ev.xkey, textBuffer, sizeof(textBuffer), &keysym, nullptr);
                    for (int i = 0; i < count; i++) {
                        unsigned char c = static_cast<unsigned char>(textBuffer[i]);
                        if (c < 0x80) {
                            typed += static_cast<char>(c);
                        } else {
                            typed += static_cast<char>(0xC0 | (c >> 6));
                            typed += static_cast<char>(0x80 | (c & 0x3F));
                        }
                    }
                }
                if (keysym == NoSymbol) keysym = XLookupKeysym(&ev.xkey, 0);
                
                // Dispatch KeyDown event with the KeySym
                Event keyEvent;
                keyEvent.type = EventType::KeyDown;
                keyEvent.key.key = mapKey(keysym);
                keyEvent.key.modifiers = getModifiers(ev.xkey.state);
                // Still down since its last press: the key repeats
                const unsigned keycode = ev.xkey.keycode & 0xFF;
                keyEvent.key.repeat = keysDown_.test(keycode);
                keysDown_.set(keycode);
                
                // Printable text only: Ctrl+letter gives control characters
                if (!typed.empty() && static_cast<unsigned char>(typed[0]) >= 32 && typed[0] != 0x7F) {
                    keyEvent.textInput = typed;
                }
                
                NXRender::dispatchEvent(keyEvent);
                
            } else if (ev.type == KeyRelease) {
                const unsigned keycode = ev.xkey.keycode & 0xFF;
                if (!detectableRepeat_ && XEventsQueued(display_, QueuedAfterReading) > 0) {
                    // No detectable repeat: a repeat is a release and a press
                    // of the same key at the same time. The key stays down.
                    XEvent next;
                    XPeekEvent(display_, &next);
                    if (next.type == KeyPress && next.xkey.window == ev.xkey.window &&
                        next.xkey.keycode == ev.xkey.keycode && next.xkey.time == ev.xkey.time) {
                        continue;
                    }
                }
                keysDown_.reset(keycode);

                KeySym key = XLookupKeysym(&ev.xkey, 0);
                Event event;
                event.type = EventType::KeyUp;
                event.key.key = mapKey(key);
                event.key.modifiers = getModifiers(ev.xkey.state);
                NXRender::dispatchEvent(event);
            } else if (ev.type == SelectionNotify) {
                // XDnd file list received
                if (ev.xselection.property == XdndSelection_) {
                    Atom type;
                    int format;
                    unsigned long numItems, bytesLeft;
                    unsigned char* data = nullptr;
                    
                    XGetWindowProperty(display_, window_, XdndSelection_, 0, 65536, False,
                                      AnyPropertyType, &type, &format, &numItems, &bytesLeft, &data);
                    
                    if (data && numItems > 0) {
                        std::string uriList((char*)data, numItems);
                        Event event;
                        event.type = EventType::FileDrop;
                        
                        // Parse URI list (one file per line)
                        std::istringstream iss(uriList);
                        std::string line;
                        while (std::getline(iss, line)) {
                            if (line.empty() || line[0] == '#') continue;  // Skip comments
                            // Remove trailing \r if present
                            if (!line.empty() && line.back() == '\r') line.pop_back();
                            // Remove file:// prefix
                            if (line.substr(0, 7) == "file://") {
                                std::string path = line.substr(7);
                                // URL decode %XX sequences
                                std::string decoded;
                                for (size_t i = 0; i < path.length(); i++) {
                                    if (path[i] == '%' && i + 2 < path.length()) {
                                        int hex = std::stoi(path.substr(i+1, 2), nullptr, 16);
                                        decoded += (char)hex;
                                        i += 2;
                                    } else {
                                        decoded += path[i];
                                    }
                                }
                                event.droppedFiles.push_back(decoded);
                            }
                        }
                        
                        if (!event.droppedFiles.empty()) {
                            NXRender::dispatchEvent(event);
                        }
                        XFree(data);
                    }
                    
                    // Send XdndFinished
                    XClientMessageEvent m = {};
                    m.type = ClientMessage;
                    m.display = display_;
                    m.window = xdndSourceWindow_;
                    m.message_type = XdndFinished_;
                    m.format = 32;
                    m.data.l[0] = window_;
                    m.data.l[1] = 1;  // Accepted
                    m.data.l[2] = XdndActionCopy_;
                    XSendEvent(display_, xdndSourceWindow_, False, NoEventMask, (XEvent*)&m);
                    XFlush(display_);
                }
            } else if (ev.type == SelectionRequest) {
                // Another client wants a selection we own (clipboard copy)
                if (nativeEventHook_) nativeEventHook_(&ev);
            }
        }
    }

    // A window the compositor finds covered gets its buffer swaps paced at
    // about one a second (vsync'd glXSwapBuffers blocks that long). Page
    // captures (ZEPRA_CAPTURE) and ZEPRA_NO_VSYNC=1 turn the swap interval
    // to 0, so animation timing does not depend on what covers the window;
    // the run loop paces frames at 60 a second itself.
    void unthrottleSwapsIfAsked() {
        const char* capture = std::getenv("ZEPRA_CAPTURE");
        const char* noVsync = std::getenv("ZEPRA_NO_VSYNC");
        bool wanted = (capture && *capture) || (noVsync && std::string(noVsync) == "1");
        if (!wanted || !display_ || !window_) return;
        unthrottled_ = setSwapInterval(window_, 0);
        if (unthrottled_) std::cout << "[Platform] vsync off" << std::endl;
        else std::cerr << "[Platform] vsync could not be turned off: no swap control extension" << std::endl;
    }

    /// `window` must be the one drawn to now
    bool setSwapInterval(Window window, int interval) {
        using SwapIntervalEXT = void (*)(Display*, GLXDrawable, int);
        using SwapIntervalMESA = int (*)(unsigned int);
        auto ext = reinterpret_cast<SwapIntervalEXT>(
            glXGetProcAddress(reinterpret_cast<const GLubyte*>("glXSwapIntervalEXT")));
        auto mesa = reinterpret_cast<SwapIntervalMESA>(
            glXGetProcAddress(reinterpret_cast<const GLubyte*>("glXSwapIntervalMESA")));
        const char* list = glXQueryExtensionsString(display_, DefaultScreen(display_));
        const std::string extensions = list ? list : "";
        if (ext && extensions.find("GLX_EXT_swap_control") != std::string::npos) {
            ext(display_, window, interval);
            return true;
        }
        return mesa && extensions.find("GLX_MESA_swap_control") != std::string::npos && mesa(interval) == 0;
    }

    int openFloatingWindow(const std::string& title, float aspect, FloatingInput input) override {
        if (!display_ || !window_) return 0;
        if (!(aspect > 0.2f && aspect < 5.0f)) aspect = 16.0f / 9.0f;
        Window root = DefaultRootWindow(display_), child;
        XWindowAttributes main;
        if (!XGetWindowAttributes(display_, window_, &main)) return 0;
        const FloatingLayout::Box screen = screenBox();
        FloatingLayout::Box browser{0, 0, main.width, main.height};
        XTranslateCoordinates(display_, window_, root, 0, 0, &browser.x, &browser.y, &child);
        // The size the last one had (the first: a third of the browser)
        const int w = std::min(lastFloatW_ > 0 ? lastFloatW_ : std::clamp(main.width / 3, 320, 640),
                               std::max(kFloatMinWidth, screen.w - 48));
        const int h = std::max(1, (int)std::lround(w / aspect));
        FloatingLayout::Box at = FloatingLayout::place(screen, browser, w, h, floatBoxes(nullptr));

        auto fw = std::make_unique<FloatWin>();
        fw->id = nextFloatId_++;
        fw->at = FloatRect{at.x, at.y, at.w, at.h};
        fw->aspect = aspect;

        // The page's context draws every window, so they need its visual
        XSetWindowAttributes swa = {};
        swa.colormap = main.colormap;
        swa.border_pixel = 0;
        swa.background_pixel = 0;
        swa.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                         LeaveWindowMask | StructureNotifyMask;
        fw->win = XCreateWindow(display_, root, at.x, at.y, at.w, at.h, 0, main.depth, InputOutput, main.visual,
                                CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &swa);
        if (!fw->win) return 0;
        char wmClass[] = "zepra-browser";
        XClassHint classHint{wmClass, wmClass};
        XSetClassHint(display_, fw->win, &classHint);
        storeWindowTitle(display_, fw->win, title);
        XSetWMProtocols(display_, fw->win, &wmDeleteMessage_, 1);
        XSizeHints hints = {};
        hints.flags = USPosition | USSize | PMinSize;
        hints.x = at.x; hints.y = at.y; hints.width = at.w; hints.height = at.h;
        hints.min_width = kFloatMinWidth;
        hints.min_height = std::max(1, (int)(kFloatMinWidth / aspect));
        XSetWMNormalHints(display_, fw->win, &hints);
        // No title bar; above other windows, on every workspace, not in the dock
        long motif[5] = {2, 0, 0, 0, 0};
        Atom motifHints = XInternAtom(display_, "_MOTIF_WM_HINTS", False);
        XChangeProperty(display_, fw->win, motifHints, motifHints, 32, PropModeReplace, (unsigned char*)motif, 5);
        Atom states[] = {XInternAtom(display_, "_NET_WM_STATE_ABOVE", False),
                         XInternAtom(display_, "_NET_WM_STATE_STICKY", False),
                         XInternAtom(display_, "_NET_WM_STATE_SKIP_TASKBAR", False),
                         XInternAtom(display_, "_NET_WM_STATE_SKIP_PAGER", False)};
        XChangeProperty(display_, fw->win, netWmState_, XA_ATOM, 32, PropModeReplace, (unsigned char*)states, 4);
        Atom type = XInternAtom(display_, "_NET_WM_WINDOW_TYPE_UTILITY", False);
        XChangeProperty(display_, fw->win, XInternAtom(display_, "_NET_WM_WINDOW_TYPE", False), XA_ATOM, 32,
                        PropModeReplace, (unsigned char*)&type, 1);
        XMapRaised(display_, fw->win);
        fw->input = std::move(input);
        // Waiting for the display once per window a frame would divide the
        // frame rate, and a hidden browser window would hold up the video
        glXMakeCurrent(display_, fw->win, glContext_);
        setSwapInterval(fw->win, 0);
        glXMakeCurrent(display_, window_, glContext_);
        if (!unthrottled_ && floats_.empty()) setSwapInterval(window_, 0);
        const int id = fw->id;
        floats_.push_back(std::move(fw));
        return id;
    }

    void closeFloatingWindow(int id) override {
        auto it = std::find_if(floats_.begin(), floats_.end(), [id](const auto& f) { return f->id == id; });
        if (it == floats_.end()) return;
        glXMakeCurrent(display_, window_, glContext_);
        lastFloatW_ = (*it)->at.w;
        XDestroyWindow(display_, (*it)->win);
        floats_.erase(it);
        if (!unthrottled_ && floats_.empty()) setSwapInterval(window_, 1);
    }

    bool beginFloatingFrame(int id, int& width, int& height) override {
        FloatWin* fw = floatById(id);
        if (!fw) return false;
        glXMakeCurrent(display_, fw->win, glContext_);
        width = fw->at.w;
        height = fw->at.h;
        return true;
    }

    void endFloatingFrame(int id) override {
        FloatWin* fw = floatById(id);
        if (!fw) return;
        glXSwapBuffers(display_, fw->win);
        glXMakeCurrent(display_, window_, glContext_);
    }

    void* nativeDisplay() const override { return display_; }
    unsigned long nativeWindow() const override { return window_; }
    
    void swapBuffers() override {
        if (display_ && window_) {
            glXSwapBuffers(display_, window_);
        }
    }
    
    bool setFullscreen(bool enabled) override {
        if (!display_ || !window_) return false;
        Window root = DefaultRootWindow(display_);
        if (windowManagerHas(netWmFullscreen_)) {
            // The window manager does it (EWMH), and tells through _NET_WM_STATE
            XEvent ask = {};
            ask.xclient.type = ClientMessage;
            ask.xclient.window = window_;
            ask.xclient.message_type = netWmState_;
            ask.xclient.format = 32;
            ask.xclient.data.l[0] = enabled ? 1 : 0;   // _NET_WM_STATE_ADD / _REMOVE
            ask.xclient.data.l[1] = (long)netWmFullscreen_;
            ask.xclient.data.l[3] = 1;                 // from an application
            XSendEvent(display_, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ask);
        } else {
            // No window manager: the window takes the screen's size itself
            XWindowAttributes now;
            if (enabled && !fullscreen_ && XGetWindowAttributes(display_, window_, &now)) {
                before_[0] = now.x; before_[1] = now.y; before_[2] = now.width; before_[3] = now.height;
            }
            int screen = DefaultScreen(display_);
            if (enabled) XMoveResizeWindow(display_, window_, 0, 0, DisplayWidth(display_, screen), DisplayHeight(display_, screen));
            else if (before_[2] > 0) XMoveResizeWindow(display_, window_, before_[0], before_[1], before_[2], before_[3]);
            fullscreen_ = enabled;
        }
        XFlush(display_);
        return true;
    }

    bool isFullscreen() const override { return fullscreen_; }

    void setTitle(const std::string& title) override {
        if (display_ && window_) {
            storeWindowTitle(display_, window_, title);
        }
    }
    
    void setCursor(CursorType type) override {
        if (!display_ || !window_) return;
        Cursor c = cursorArrow_;
        switch (type) {
            case CursorType::Arrow: c = cursorArrow_; break;
            case CursorType::Hand:  c = cursorHand_;  break;
            case CursorType::Text:  c = cursorText_;  break;
            default: break;
        }
        XDefineCursor(display_, window_, c);
        XFlush(display_);
    }

private:
    /// The atoms in a window's list property
    std::vector<Atom> atomsOf(Window window, Atom property) const {
        std::vector<Atom> atoms;
        Atom type = 0;
        int format = 0;
        unsigned long count = 0, left = 0;
        unsigned char* data = nullptr;
        if (XGetWindowProperty(display_, window, property, 0, 1024, False, XA_ATOM, &type, &format, &count, &left, &data) ==
                Success && data && type == XA_ATOM && format == 32) {
            const Atom* list = reinterpret_cast<const Atom*>(data);
            atoms.assign(list, list + count);
        }
        if (data) XFree(data);
        return atoms;
    }
    bool windowManagerHas(Atom feature) const {
        std::vector<Atom> supported = atomsOf(DefaultRootWindow(display_), XInternAtom(display_, "_NET_SUPPORTED", False));
        return std::find(supported.begin(), supported.end(), feature) != supported.end();
    }
    void readFullscreen() {
        std::vector<Atom> states = atomsOf(window_, netWmState_);
        fullscreen_ = std::find(states.begin(), states.end(), netWmFullscreen_) != states.end();
    }

    Atom netWmState_ = 0, netWmFullscreen_ = 0;
    bool fullscreen_ = false;
    bool detectableRepeat_ = false;   // XkbSetDetectableAutoRepeat took
    std::bitset<256> keysDown_;       // keycodes pressed and not released (repeat detection)
    int before_[4] = {};   // x, y, width, height before full screen, without a window manager

    Display* display_ = nullptr;
    Window window_ = 0;
    bool mapped_ = true;     // MapNotify/UnmapNotify (minimised windows are unmapped)
    bool obscured_ = false;  // VisibilityNotify: fully covered by other windows
    XIM inputMethod_ = nullptr;
    XIC inputContext_ = nullptr;
    GLXContext glContext_ = nullptr;
    Atom wmDeleteMessage_ = 0;
    Cursor cursorArrow_, cursorHand_, cursorText_;
    
    // XDnd atoms
    Atom XdndAware_ = 0, XdndEnter_ = 0, XdndLeave_ = 0, XdndDrop_ = 0;
    Atom XdndPosition_ = 0, XdndStatus_ = 0, XdndFinished_ = 0, XdndSelection_ = 0;
    Atom XdndActionCopy_ = 0, XdndTypeList_ = 0, textUriList_ = 0;
    Window xdndSourceWindow_ = 0;
    
    Modifiers getModifiers(unsigned int state) {
        Modifiers m;
        m.shift = (state & ShiftMask);
        m.ctrl = (state & ControlMask);
        m.alt = (state & Mod1Mask);
        m.meta = (state & Mod4Mask);
        return m;
    }
    
    MouseButton mapButton(unsigned int button) {
        switch (button) {
            case 1: return MouseButton::Left;
            case 2: return MouseButton::Middle;
            case 3: return MouseButton::Right;
            case 8: return MouseButton::X1;   // back
            case 9: return MouseButton::X2;   // forward
            default: return MouseButton::None;
        }
    }
    
    /// An input method for typing text in the user's layout and locale;
    /// without one, keys type Latin-1 only
    void openInputMethod() {
        if (!std::setlocale(LC_CTYPE, "")) std::setlocale(LC_CTYPE, "C.UTF-8");
        XSetLocaleModifiers("");
        inputMethod_ = XOpenIM(display_, nullptr, nullptr, nullptr);
        if (!inputMethod_) {
            XSetLocaleModifiers("@im=none");
            inputMethod_ = XOpenIM(display_, nullptr, nullptr, nullptr);
        }
        if (!inputMethod_) return;
        inputContext_ = XCreateIC(inputMethod_, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                  XNClientWindow, window_, XNFocusWindow, window_, nullptr);
        if (inputContext_) XSetICFocus(inputContext_);
    }

    // -- The floating windows: moved and resized here, so that it works the
    //    same with and without a window manager
    enum { kLeft = 1, kRight = 2, kTop = 4, kBottom = 8 };
    static constexpr int kFloatMinWidth = 200, kFloatEdge = 9;
    struct FloatRect { int x = 0, y = 0, w = 0, h = 0; };
    struct FloatWin {
        int id = 0;
        Window win = 0;
        FloatingInput input;
        FloatRect at, start;          // now, and when a drag began
        float aspect = 16.0f / 9.0f;
        int pressX = 0, pressY = 0;   // on the screen
        int drag = 0;                 // the edges being dragged
        int edges = 0;                // the edges the cursor shows
        bool moving = false;
        bool moved = false;           // the pointer moved it since the press
    };

    FloatWin* floatOf(Window w) {
        for (auto& f : floats_) if (w && f->win == w) return f.get();
        return nullptr;
    }
    FloatWin* floatById(int id) {
        for (auto& f : floats_) if (f->id == id) return f.get();
        return nullptr;
    }
    FloatingLayout::Box screenBox() const {
        const int screen = DefaultScreen(display_);
        return FloatingLayout::Box{0, 0, DisplayWidth(display_, screen), DisplayHeight(display_, screen)};
    }
    /// Every floating window's place but `except`'s
    std::vector<FloatingLayout::Box> floatBoxes(const FloatWin* except) const {
        std::vector<FloatingLayout::Box> boxes;
        for (const auto& f : floats_) {
            if (f.get() != except) boxes.push_back(FloatingLayout::Box{f->at.x, f->at.y, f->at.w, f->at.h});
        }
        return boxes;
    }

    static int edgesAt(const FloatWin& fw, int x, int y) {
        const int corner = kFloatEdge * 2;
        const bool l = x < kFloatEdge, t = y < kFloatEdge;
        const bool rt = x >= fw.at.w - kFloatEdge, b = y >= fw.at.h - kFloatEdge;
        if (!(l || t || rt || b)) return 0;
        return (x < corner ? kLeft : x >= fw.at.w - corner ? kRight : 0) |
               (y < corner ? kTop : y >= fw.at.h - corner ? kBottom : 0);
    }

    void showFloatCursor(FloatWin& fw, int edges) {
        if (edges == fw.edges) return;
        fw.edges = edges;
        unsigned shape = edges == (kLeft | kTop) ? XC_top_left_corner : edges == (kRight | kTop) ? XC_top_right_corner
                       : edges == (kLeft | kBottom) ? XC_bottom_left_corner
                       : edges == (kRight | kBottom) ? XC_bottom_right_corner
                       : edges & (kLeft | kRight) ? XC_sb_h_double_arrow : XC_sb_v_double_arrow;
        if (!edges) { XDefineCursor(display_, fw.win, cursorArrow_); return; }
        Cursor c = XCreateFontCursor(display_, shape);
        XDefineCursor(display_, fw.win, c);
        XFreeCursor(display_, c);   // the window keeps it while it shows
    }

    /// The window resized by a pointer moved (dx, dy) since the press: it
    /// keeps its shape, and the edges not dragged stay where they are
    FloatRect resizedFloat(const FloatWin& fw, int dx, int dy) const {
        const FloatRect& s = fw.start;
        float wanted = 0;
        if (fw.drag & (kLeft | kRight)) wanted = s.w + ((fw.drag & kLeft) ? -dx : dx);
        if (fw.drag & (kTop | kBottom))
            wanted = std::max(wanted, (s.h + ((fw.drag & kTop) ? -dy : dy)) * fw.aspect);
        const int screen = DefaultScreen(display_);
        const float most = std::min((float)DisplayWidth(display_, screen), DisplayHeight(display_, screen) * fw.aspect);
        FloatRect out;
        out.w = (int)std::lround(std::clamp(wanted, std::min((float)kFloatMinWidth, most), most));
        out.h = std::max(1, (int)std::lround(out.w / fw.aspect));
        out.x = (fw.drag & kLeft) ? s.x + s.w - out.w : s.x;
        out.y = (fw.drag & kTop) ? s.y + s.h - out.h : s.y;
        return out;
    }

    void floatingEvent(FloatWin& fw, XEvent& ev) {
        FloatingInput input = fw.input;   // it may close the window: fw is not used after a call
        if (!input) return;
        FloatingEvent out;
        switch (ev.type) {
        case ConfigureNotify: {
            Window child;
            fw.at.w = ev.xconfigure.width;
            fw.at.h = ev.xconfigure.height;
            XTranslateCoordinates(display_, fw.win, DefaultRootWindow(display_), 0, 0, &fw.at.x, &fw.at.y, &child);
            break;
        }
        case MotionNotify: {
            // Only where the pointer is now matters
            while (XCheckTypedWindowEvent(display_, fw.win, MotionNotify, &ev)) {}
            const int dx = ev.xmotion.x_root - fw.pressX, dy = ev.xmotion.y_root - fw.pressY;
            if (fw.drag) {
                FloatRect to = resizedFloat(fw, dx, dy);
                XMoveResizeWindow(display_, fw.win, to.x, to.y, to.w, to.h);
                break;
            }
            if (fw.moving) {
                if (std::abs(dx) + std::abs(dy) > 3) fw.moved = true;
                XMoveWindow(display_, fw.win, fw.start.x + dx, fw.start.y + dy);
                break;
            }
            showFloatCursor(fw, edgesAt(fw, ev.xmotion.x, ev.xmotion.y));
            out.type = FloatingEvent::Type::Move;
            out.x = (float)ev.xmotion.x;
            out.y = (float)ev.xmotion.y;
            input(out);
            break;
        }
        case ButtonPress:
            if (ev.xbutton.button != 1) break;
            fw.start = fw.at;
            fw.pressX = ev.xbutton.x_root;
            fw.pressY = ev.xbutton.y_root;
            fw.drag = edgesAt(fw, ev.xbutton.x, ev.xbutton.y);
            fw.moved = false;
            if (fw.drag) break;
            out.type = FloatingEvent::Type::Press;
            out.x = (float)ev.xbutton.x;
            out.y = (float)ev.xbutton.y;
            {
                const int id = fw.id;
                const bool control = input(out);
                if (FloatWin* still = floatById(id)) still->moving = !control;
            }
            break;
        case ButtonRelease: {
            if (ev.xbutton.button != 1) break;
            const bool wasMoved = fw.moving && fw.moved;
            const bool plain = !fw.drag && !fw.moving;
            fw.drag = 0;
            fw.moving = false;
            fw.moved = false;
            if (wasMoved) {
                // Let go after a move: into the nearest corner, next to the others there
                const int dx = ev.xbutton.x_root - fw.pressX, dy = ev.xbutton.y_root - fw.pressY;
                FloatingLayout::Box dropped{fw.start.x + dx, fw.start.y + dy, fw.at.w, fw.at.h};
                FloatingLayout::Box to = FloatingLayout::snap(screenBox(), dropped, floatBoxes(&fw));
                XMoveWindow(display_, fw.win, to.x, to.y);
            }
            if (plain) {
                out.type = FloatingEvent::Type::Release;
                out.x = (float)ev.xbutton.x;
                out.y = (float)ev.xbutton.y;
                input(out);
            }
            break;
        }
        case LeaveNotify:
            if (fw.drag || fw.moving || ev.xcrossing.mode != NotifyNormal) break;
            out.type = FloatingEvent::Type::Leave;
            input(out);
            break;
        case KeyPress:
            out.type = FloatingEvent::Type::Key;
            out.key = mapKey(XLookupKeysym(&ev.xkey, 0));
            input(out);
            break;
        case ClientMessage:
            if ((Atom)ev.xclient.data.l[0] != wmDeleteMessage_) break;
            out.type = FloatingEvent::Type::Close;
            input(out);
            break;
        default:
            break;
        }
    }

    std::vector<std::unique_ptr<FloatWin>> floats_;
    int nextFloatId_ = 1;
    int lastFloatW_ = 0;                        // the size the last one closed at
    bool unthrottled_ = false;                  // vsync is off for the main window

    KeyCode mapKey(KeySym key) {
        // Simplified mapping for common keys
        if (key >= XK_a && key <= XK_z) return (KeyCode)((int)KeyCode::A + (key - XK_a));
        if (key >= XK_A && key <= XK_Z) return (KeyCode)((int)KeyCode::A + (key - XK_A)); // Normalize
        if (key >= XK_KP_0 && key <= XK_KP_9) return (KeyCode)((int)KeyCode::Num0 + (key - XK_KP_0));
        if (key >= XK_0 && key <= XK_9) return (KeyCode)((int)KeyCode::Num0 + (key - XK_0));
        
        switch (key) {
            case XK_Return: return KeyCode::Enter;
            case XK_BackSpace: return KeyCode::Backspace;
            case XK_Tab: return KeyCode::Tab;
            case XK_Escape: return KeyCode::Escape;
            case XK_space: return KeyCode::Space;
            case XK_Left: return KeyCode::Left;
            case XK_Right: return KeyCode::Right;
            case XK_Up: return KeyCode::Up;
            case XK_Down: return KeyCode::Down;
            case XK_Shift_L: case XK_Shift_R: return KeyCode::Shift;
            case XK_Control_L: case XK_Control_R: return KeyCode::Ctrl;
            case XK_Alt_L: case XK_Alt_R: return KeyCode::Alt;
            case XK_Home: case XK_KP_Home: return KeyCode::Home;
            case XK_End: case XK_KP_End: return KeyCode::End;
            case XK_Page_Up: case XK_KP_Page_Up: return KeyCode::PageUp;
            case XK_Page_Down: case XK_KP_Page_Down: return KeyCode::PageDown;
            case XK_Delete: case XK_KP_Delete: return KeyCode::Delete;
            case XK_Insert: case XK_KP_Insert: return KeyCode::Insert;
            case XK_KP_Left: return KeyCode::Left;
            case XK_KP_Right: return KeyCode::Right;
            case XK_KP_Up: return KeyCode::Up;
            case XK_KP_Down: return KeyCode::Down;
            case XK_KP_Enter: return KeyCode::Enter;
            case XK_ISO_Left_Tab: return KeyCode::Tab;   // Shift+Tab
            case XK_Super_L: case XK_Super_R: case XK_Meta_L: case XK_Meta_R: return KeyCode::Meta;
            case XK_Caps_Lock: return KeyCode::CapsLock;
            case XK_F1: return KeyCode::F1;
            case XK_F2: return KeyCode::F2;
            case XK_F3: return KeyCode::F3;
            case XK_F4: return KeyCode::F4;
            case XK_F5: return KeyCode::F5;
            case XK_F6: return KeyCode::F6;
            case XK_F7: return KeyCode::F7;
            case XK_F8: return KeyCode::F8;
            case XK_F9: return KeyCode::F9;
            case XK_F10: return KeyCode::F10;
            case XK_Menu: return KeyCode::ContextMenu;
            case XK_F11: return KeyCode::F11;
            case XK_F12: return KeyCode::F12;
            // Punctuation, shifted or not (XLookupString gives the shifted keysym)
            case XK_comma: case XK_less: return KeyCode::Comma;
            case XK_period: case XK_greater: return KeyCode::Period;
            case XK_slash: case XK_question: return KeyCode::Slash;
            case XK_backslash: case XK_bar: return KeyCode::Backslash;
            case XK_semicolon: case XK_colon: return KeyCode::Semicolon;
            case XK_apostrophe: case XK_quotedbl: return KeyCode::Quote;
            case XK_bracketleft: case XK_braceleft: return KeyCode::LeftBracket;
            case XK_bracketright: case XK_braceright: return KeyCode::RightBracket;
            case XK_minus: case XK_underscore: case XK_KP_Subtract: return KeyCode::Minus;
            case XK_equal: case XK_plus: case XK_KP_Add: return KeyCode::Equals;
            case XK_grave: case XK_asciitilde: return KeyCode::Backtick;
            default:
                return KeyCode::Unknown;
        }
    }
};

// Factory
Platform* createPlatform() {
    if (offscreenScreen().asked) return createOffscreenPlatform();   // a test hook
    return new LinuxX11Platform();
}

} // namespace NXRender
