// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "download_fetch.hpp"

#include "http_client.hpp"

#include <exception>

namespace ZepraBrowser::Downloads {

namespace Net = Zepra::Networking;

/// Whether these are the bytes of the whole file, though a range was asked for
static bool isWholeFile(const RangeResponse& head, int64_t to) {
    if (head.status != 206) return head.status >= 200 && head.status < 300;
    int64_t first, last, total;
    return parseContentRange(head.contentRange, first, last, total) && first == 0 && last > to && last + 1 == total;
}

RangeResponse fetchOverHttp(const std::string& url, int64_t from, int64_t to, const Receiver& receiver,
                            const std::string& cookieInitiator) {
    RangeResponse out;
    try {
        Net::HttpClientConfig config;
        config.connectTimeoutMs = 15000;
        config.readTimeoutMs = 60000;
        config.followRedirects = true;
        config.maxRedirects = 10;
        config.verifySsl = true;
        config.userAgent = "ZepraBrowser/1.0 (NeolyxOS)";
        config.useCookies = true;
        config.cookieContext.initiator = cookieInitiator;
        Net::HttpClient client(config);
        Net::HttpRequest request(Net::HttpMethod::GET, url);
        request.setHeader("Accept-Encoding", "identity");   // byte ranges of the file itself
        if (from >= 0) request.setHeader("Range", "bytes=" + std::to_string(from) + "-" + std::to_string(to));

        const uint64_t mayHold = (uint64_t)(from >= 0 ? to - from + 1 : kMaxHeldAnswer);
        bool gaveUp = false;
        request.setBodyProgress([&](const Net::BodyProgress& body) {
            gaveUp = receiver.wanted && !receiver.wanted();
            return !gaveUp && body.held <= mayHold;
        });
        bool streamed = false;
        if (receiver.wholeFile) {
            request.setBodySink([&](const Net::BodyHead& answer) -> Net::BodyReceiver {
                Net::HttpResponse named;   // (header names in any case)
                for (const auto& [name, value] : answer.headers) named.setHeader(name, value);
                RangeResponse head;
                head.status = answer.status;
                head.contentType = named.header("Content-Type");
                head.contentDisposition = named.header("Content-Disposition");
                head.contentRange = named.header("Content-Range");
                head.finalUrl = answer.url;
                if (!isWholeFile(head, to)) return {};
                streamed = true;
                if (!receiver.wholeFile(head, answer.length)) return [](const uint8_t*, size_t) { return false; };
                return [&](const uint8_t* data, size_t size) {
                    return receiver.write(reinterpret_cast<const char*>(data), size);
                };
            });
        }

        auto response = client.send(request);
        out.status = response.statusCode();
        if (response.errorKind() == Net::NetErrorKind::Stopped && !gaveUp && !streamed &&
            (out.status >= 400 || (out.status == 200 && from >= 0))) {
            // Its status says enough: a long error page, or a server that takes no ranges after all
        } else if (response.hasError()) {
            const bool tooLarge = response.errorKind() == Net::NetErrorKind::Stopped && !gaveUp && !streamed;
            out.status = 0;
            out.error = tooLarge ? "Server sent more than was asked for" : response.error();
            return out;
        } else if (!response.bodyComplete() &&
                   (response.hasHeader("Content-Length") || response.hasHeader("Transfer-Encoding"))) {
            // (a body without either ends when the connection does, however it does)
            out.status = 0;
            out.error = "The connection was lost";
            return out;
        }
        out.contentType = response.header("Content-Type");
        out.contentDisposition = response.header("Content-Disposition");
        out.contentRange = response.header("Content-Range");
        out.finalUrl = response.url().empty() ? url : response.url();
        const auto& body = response.body();
        out.body.assign(body.begin(), body.end());
    } catch (const std::exception& e) {
        out.status = 0;
        out.error = e.what();
    }
    return out;
}

}  // namespace ZepraBrowser::Downloads
