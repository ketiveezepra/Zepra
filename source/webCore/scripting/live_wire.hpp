// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file live_wire.hpp
 * @brief The socket under a WebSocket or an EventSource, plain or under TLS.
 *        Only for their .cpp files.
 *
 * It never waits by itself: whoever uses it says how long, and stops when the
 * connection is not wanted any more. So no server can hold the thread, however
 * slowly it answers. Every system call is in zepra::os (zepra/os/net.h).
 */

#pragma once

#include "ssl_context.hpp"

#include "zepra/os/net.h"
#include "zepra/os/os.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace Zepra::WebCore {

struct LiveWire {
    using TlsSocket = Zepra::Networking::SSLContext::SSLSocket;
    /// Returns once the socket can be read (or written); false: give up
    using Wait = std::function<bool(bool forWrite)>;

    ::zepra::os::Socket socket = ::zepra::os::kNoSocket;
    std::unique_ptr<TlsSocket> tls;
    /// The last read() can only go on once the peer takes something (TLS has
    /// an answer to give): wait for that, as there may be plenty to read
    bool readNeedsWrite = false;

    LiveWire() = default;
    ~LiveWire() { shut(); }
    LiveWire(const LiveWire&) = delete;
    LiveWire& operator=(const LiveWire&) = delete;

    /// Takes over a connected socket
    void take(::zepra::os::Socket connected) {
        socket = connected;
        ::zepra::os::setBlocking(socket, false);
    }

    bool startTls(const std::string& host, int port, const Wait& wait) {
        // NXNet takes the descriptor as an int; zepra::os keeps its sockets in that range
        tls = Zepra::Networking::getSSLContext().createSocket(static_cast<int>(socket));
        return tls && tls->connect(host, host + ":" + std::to_string(port), wait);
    }

    /// Decrypted bytes that waitSocket() cannot see
    bool hasBuffered() const { return tls && tls->pending() > 0; }

    /// Bytes read; 0 when nothing (or not a whole TLS record) is there yet; -1
    /// when the peer closed or the read failed
    int read(char* buffer, size_t size) {
        if (tls) {
#if ZEPRA_OS_WINDOWS
            // NXNet's TLS read tells an end of stream from a failure by errno,
            // which Winsock never sets: a value some earlier call left there
            // must not count
            errno = 0;
#endif
            const int n = tls->read(buffer, size);
            readNeedsWrite = tls->waitsFor() == TlsSocket::WaitsFor::Write;
            if (n > 0) return n;
            return n == 0 && tls->waitsFor() != TlsSocket::WaitsFor::Nothing ? 0 : -1;
        }
        const long n = ::zepra::os::recv(socket, buffer, size);
        if (n > 0) return static_cast<int>(n);
        return n == -2 ? 0 : -1;
    }

    /// `wait` is asked whenever the peer takes no more for now
    bool writeAll(const char* data, size_t size, const Wait& wait) {
        size_t sent = 0;
        while (sent < size) {
            bool later = false, forWrite = true;
            long n = 0;
            if (tls) {
                n = tls->write(data + sent, std::min<size_t>(size - sent, 16 * 1024));
                later = tls->waitsFor() != TlsSocket::WaitsFor::Nothing;
                forWrite = tls->waitsFor() != TlsSocket::WaitsFor::Read;
            } else {
                n = ::zepra::os::send(socket, data + sent, size - sent);
                later = n == -2;
            }
            if (n > 0) sent += static_cast<size_t>(n);
            else if (!later || !wait(forWrite)) return false;
        }
        return true;
    }

    void shut() {
        if (tls) {
            tls->close();
            tls.reset();
            readNeedsWrite = false;
        }
        if (socket >= 0) {
            ::zepra::os::shutdown(socket);
            ::zepra::os::close(socket);
            socket = ::zepra::os::kNoSocket;
        }
    }
};

} // namespace Zepra::WebCore
