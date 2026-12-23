// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
#include "favicons.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "browser/svg_raster.h"
#include "stb_image.h"
#include "text_fit.hpp"

namespace ZepraBrowser::Favicons {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool startsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

std::vector<std::string> splitSpaces(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
            if (!cur.empty()) out.push_back(std::move(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
int32_t les32(const uint8_t* p) { return (int32_t)le32(p); }

bool isPng(const uint8_t* d, size_t n) { return n >= 8 && std::memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0; }

/// The image decoded by stb_image (PNG, JPEG, GIF's first frame, BMP), as RGBA
bool decodeWithStb(const uint8_t* data, size_t len, Image& out) {
    if (len == 0 || len > kMaxIconBytes) return false;
    int w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(data, (int)len, &w, &h, &comp)) return false;
    if (w <= 0 || h <= 0 || w > kMaxDecodeDimension || h > kMaxDecodeDimension) return false;
    stbi_uc* px = stbi_load_from_memory(data, (int)len, &w, &h, &comp, 4);
    if (!px) return false;
    out.width = w;
    out.height = h;
    out.rgba.assign(px, px + (size_t)w * h * 4);
    stbi_image_free(px);
    return true;
}

bool looksLikeSvg(const std::string& bytes, const std::string& contentType) {
    if (lower(contentType).find("svg") != std::string::npos) return true;
    size_t i = 0;
    if (bytes.compare(0, 3, "\xEF\xBB\xBF") == 0) i = 3;
    while (i < bytes.size() && std::isspace((unsigned char)bytes[i])) ++i;
    if (bytes.compare(i, 4, "<svg") == 0) return true;
    if (bytes.compare(i, 5, "<?xml") == 0 || bytes.compare(i, 4, "<!--") == 0 || bytes.compare(i, 9, "<!DOCTYPE") == 0) {
        return bytes.find("<svg", i) != std::string::npos && bytes.find("<svg", i) < 4096;
    }
    return false;
}

double steadyNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

void putBe32(std::string& out, uint32_t v) {
    out += (char)(v >> 24);
    out += (char)(v >> 16);
    out += (char)(v >> 8);
    out += (char)v;
}

uint32_t crc32Of(const std::string& data) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[n] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void putChunk(std::string& out, const char type[4], const std::string& data) {
    putBe32(out, (uint32_t)data.size());
    std::string body(type, 4);
    body += data;
    out += body;
    putBe32(out, crc32Of(body));
}

/// A zlib stream of `raw` in stored (uncompressed) deflate blocks: icons are
/// 4 KiB, so this costs little and needs no compression library
std::string zlibStored(const std::string& raw) {
    std::string out;
    out += (char)0x78;   // deflate, 32K window
    out += (char)0x01;   // no preset dictionary, check bits for 0x7801
    size_t pos = 0;
    do {
        const size_t n = std::min<size_t>(raw.size() - pos, 65535);
        const bool last = pos + n >= raw.size();
        out += (char)(last ? 1 : 0);   // BFINAL, BTYPE=00
        out += (char)(n & 0xFF);
        out += (char)(n >> 8);
        out += (char)(~n & 0xFF);
        out += (char)((~n >> 8) & 0xFF);
        out.append(raw, pos, n);
        pos += n;
    } while (pos < raw.size());
    uint32_t a = 1, b = 0;
    for (unsigned char c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    putBe32(out, (b << 16) | a);
    return out;
}

/// Reads a whole small file, or false when it is missing or bigger than `limit`
bool readSmallFile(const std::string& path, size_t limit, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    std::streamoff size = in.tellg();
    if (size <= 0 || (size_t)size > limit) return false;
    in.seekg(0);
    out.resize((size_t)size);
    return (bool)in.read(&out[0], size);
}

/// Writes `data` to `path` through a temporary file (readable by the user only)
bool writeFileAtomically(const std::string& path, const std::string& data) {
    std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(data.data(), (std::streamsize)data.size());
        if (!out) return false;
    }
    std::error_code ec;
    std::filesystem::permissions(tmp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace

// -- Choosing -------------------------------------------------------------------

bool relIsIcon(const std::string& rel) {
    for (const std::string& token : splitSpaces(lower(rel))) {
        if (token == "icon" || token == "apple-touch-icon" || token == "apple-touch-icon-precomposed") return true;
    }
    return false;
}

int largestSize(const std::string& sizes) {
    int best = 0;
    for (const std::string& token : splitSpaces(lower(sizes))) {
        if (token == "any") return kAnySize;
        size_t x = token.find('x');
        if (x == std::string::npos || x == 0 || x + 1 >= token.size() || x > 5 || token.size() - x - 1 > 5) continue;
        bool digits = true;
        for (size_t i = 0; i < token.size(); ++i) {
            if (i != x && !std::isdigit((unsigned char)token[i])) digits = false;
        }
        if (!digits) continue;
        int w = std::atoi(token.substr(0, x).c_str());
        int h = std::atoi(token.substr(x + 1).c_str());
        best = std::max(best, std::min(w, h));
    }
    return best;
}

std::string pickIconUrl(const std::vector<IconLink>& links, int desiredPx) {
    std::string bestUrl;
    long bestScore = 0;
    for (size_t i = 0; i < links.size(); ++i) {
        const IconLink& link = links[i];
        if (link.href.empty() || !relIsIcon(link.rel)) continue;
        const std::string href = lower(link.href.substr(0, 8));
        if (!startsWith(href, "https://") && !startsWith(href, "http://") && !startsWith(href, "data:")) continue;
        const std::string type = lower(link.type);
        const bool svg = type.find("svg") != std::string::npos;
        int size = largestSize(link.sizes);
        const bool touch = lower(link.rel).find("apple-touch-icon") != std::string::npos;
        if (size == 0) size = svg ? kAnySize : touch ? 180 : 16;
        // Lower is better: SVG fits any size; a bigger icon scales down cleanly,
        // a smaller one up badly; earlier links win ties
        long score;
        if (size == kAnySize) score = 1;
        else if (size >= desiredPx) score = 10 + (long)(size - desiredPx);
        else score = 100000 + (long)(desiredPx - size) * 100;
        score = score * 64 + (long)std::min<size_t>(i, 63);
        if (bestUrl.empty() || score < bestScore) {
            bestUrl = link.href;
            bestScore = score;
        }
    }
    return bestUrl;
}

static bool splitHttpUrl(const std::string& url, std::string& scheme, std::string& authority) {
    size_t colon = url.find("://");
    if (colon == std::string::npos) return false;
    scheme = lower(url.substr(0, colon));
    if (scheme != "http" && scheme != "https") return false;
    size_t start = colon + 3;
    size_t end = url.find_first_of("/?#", start);
    authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    return !authority.empty();
}

std::string fallbackIconUrl(const std::string& pageUrl) {
    std::string scheme, authority;
    if (!splitHttpUrl(pageUrl, scheme, authority)) return {};
    return scheme + "://" + lower(authority) + "/favicon.ico";
}

std::string hostKey(const std::string& url) {
    std::string scheme, authority;
    if (!splitHttpUrl(url, scheme, authority)) return {};
    std::string host = lower(authority);
    if (!host.empty() && host[0] == '[') {
        size_t close = host.find(']');
        host = close == std::string::npos ? host : host.substr(0, close + 1);
    } else if (size_t c = host.find(':'); c != std::string::npos) {
        host = host.substr(0, c);
    }
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (startsWith(host, "www.") && host.size() > 4) host = host.substr(4);
    return host;
}

std::vector<IconLink> scanHtmlForIconLinks(const std::string& html) {
    std::vector<IconLink> out;
    const size_t limit = std::min<size_t>(html.size(), 256u * 1024);
    size_t i = 0;
    auto ieq = [&](size_t at, const char* word) {
        size_t n = std::strlen(word);
        if (at + n > limit) return false;
        for (size_t k = 0; k < n; ++k) {
            if (std::tolower((unsigned char)html[at + k]) != word[k]) return false;
        }
        return true;
    };
    while (i < limit && out.size() < 64) {
        size_t lt = html.find('<', i);
        if (lt == std::string::npos || lt >= limit) break;
        if (html.compare(lt, 4, "<!--") == 0) {
            size_t end = html.find("-->", lt + 4);
            if (end == std::string::npos) break;
            i = end + 3;
            continue;
        }
        if (ieq(lt + 1, "body")) break;
        // Script and style bodies may hold "<link" text
        if (ieq(lt + 1, "script") || ieq(lt + 1, "style")) {
            const char* closer = ieq(lt + 1, "script") ? "</script" : "</style";
            size_t end = lt + 1;
            while (true) {
                end = html.find("</", end);
                if (end == std::string::npos || end >= limit) return out;
                if (ieq(end, closer)) break;
                end += 2;
            }
            i = end + 2;
            continue;
        }
        if (!ieq(lt + 1, "link") || lt + 5 >= limit ||
            !(std::isspace((unsigned char)html[lt + 5]) || html[lt + 5] == '/' || html[lt + 5] == '>')) {
            i = lt + 1;
            continue;
        }
        // Attributes up to the closing '>' (quotes may hold '>')
        IconLink link;
        size_t p = lt + 5;
        while (p < limit && html[p] != '>') {
            while (p < limit && (std::isspace((unsigned char)html[p]) || html[p] == '/')) ++p;
            if (p >= limit || html[p] == '>') break;
            size_t nameStart = p;
            while (p < limit && !std::isspace((unsigned char)html[p]) && html[p] != '=' && html[p] != '>' && html[p] != '/') ++p;
            std::string name = lower(html.substr(nameStart, p - nameStart));
            while (p < limit && std::isspace((unsigned char)html[p])) ++p;
            std::string value;
            if (p < limit && html[p] == '=') {
                ++p;
                while (p < limit && std::isspace((unsigned char)html[p])) ++p;
                if (p < limit && (html[p] == '"' || html[p] == '\'')) {
                    char q = html[p++];
                    size_t end = html.find(q, p);
                    if (end == std::string::npos || end >= limit) return out;
                    value = html.substr(p, end - p);
                    p = end + 1;
                } else {
                    size_t vs = p;
                    while (p < limit && !std::isspace((unsigned char)html[p]) && html[p] != '>') ++p;
                    value = html.substr(vs, p - vs);
                }
            }
            if (name.empty()) { ++p; continue; }
            value = TextFit::decodeBasicEntities(value);
            if (name == "href") {
                // Leading and trailing whitespace is not part of a URL
                size_t a = value.find_first_not_of(" \t\r\n\f");
                size_t b = value.find_last_not_of(" \t\r\n\f");
                link.href = a == std::string::npos ? std::string() : value.substr(a, b - a + 1);
            } else if (name == "rel") link.rel = value;
            else if (name == "sizes") link.sizes = value;
            else if (name == "type") link.type = value;
        }
        if (relIsIcon(link.rel) && !link.href.empty()) out.push_back(std::move(link));
        i = p + 1;
    }
    return out;
}

// -- Decoding -------------------------------------------------------------------

bool parseIcoDirectory(const uint8_t* data, size_t len, std::vector<IcoEntry>& out) {
    out.clear();
    if (!data || len < 6) return false;
    uint16_t reserved = le16(data), type = le16(data + 2), count = le16(data + 4);
    if (reserved != 0 || (type != 1 && type != 2) || count == 0 || count > 256) return false;
    if (6 + (size_t)count * 16 > len) return false;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = data + 6 + (size_t)i * 16;
        IcoEntry entry;
        entry.width = e[0] ? e[0] : 256;
        entry.height = e[1] ? e[1] : 256;
        entry.bitCount = type == 1 ? le16(e + 6) : 0;
        entry.size = le32(e + 8);
        entry.offset = le32(e + 12);
        if (entry.size == 0 || entry.offset < 6 + (size_t)count * 16) continue;
        if ((uint64_t)entry.offset + entry.size > len) continue;
        entry.png = isPng(data + entry.offset, entry.size);
        if (!entry.png && entry.size >= 16 && le32(data + entry.offset) >= 40) {
            // The DIB's own header knows the depth when the directory says 0
            if (entry.bitCount == 0) entry.bitCount = le16(data + entry.offset + 14);
        }
        out.push_back(entry);
    }
    return !out.empty();
}

int chooseIcoEntry(const std::vector<IcoEntry>& entries, int targetPx) {
    int best = -1;
    for (int i = 0; i < (int)entries.size(); ++i) {
        const IcoEntry& e = entries[i];
        if (best < 0) { best = i; continue; }
        const IcoEntry& b = entries[best];
        int es = std::min(e.width, e.height), bs = std::min(b.width, b.height);
        bool eBig = es >= targetPx, bBig = bs >= targetPx;
        bool better;
        if (eBig != bBig) better = eBig;
        else if (es != bs) better = eBig ? es < bs : es > bs;
        else better = e.bitCount > b.bitCount || (e.bitCount == b.bitCount && e.png && !b.png);
        if (better) best = i;
    }
    return best;
}

bool decodeDib(const uint8_t* data, size_t len, Image& out) {
    if (!data || len < 40) return false;
    uint32_t headerSize = le32(data);
    if (headerSize < 40 || headerSize > len) return false;
    int32_t width = les32(data + 4);
    int32_t fullHeight = les32(data + 8);
    uint16_t planes = le16(data + 12);
    uint16_t bpp = le16(data + 14);
    uint32_t compression = le32(data + 16);
    uint32_t colorsUsed = le32(data + 32);
    (void)planes;
    if (width <= 0 || width > 256 || fullHeight == 0) return false;
    // Icons are stored bottom-up at twice their height (colour bitmap, then mask)
    bool topDown = fullHeight < 0;
    int32_t absHeight = fullHeight < 0 ? -fullHeight : fullHeight;
    int32_t height = absHeight / 2;
    if (height <= 0 || height > 256) return false;
    if (compression != 0 && !(compression == 3 && bpp == 32)) return false;   // BI_RGB, or BI_BITFIELDS at 32 bits
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 24 && bpp != 32) return false;

    size_t offset = headerSize;
    if (compression == 3 && headerSize == 40) offset += 12;   // the three masks follow a v1 header
    std::vector<uint32_t> palette;
    if (bpp <= 8) {
        size_t colors = colorsUsed ? colorsUsed : (1u << bpp);
        if (colors > 256) return false;
        if (offset + colors * 4 > len) return false;
        palette.resize(colors);
        for (size_t c = 0; c < colors; ++c) {
            const uint8_t* p = data + offset + c * 4;
            palette[c] = (uint32_t)p[2] | ((uint32_t)p[1] << 8) | ((uint32_t)p[0] << 16);   // stored B, G, R
        }
        offset += colors * 4;
    }
    const size_t stride = (((size_t)width * bpp + 31) / 32) * 4;
    const size_t maskStride = (((size_t)width + 31) / 32) * 4;
    if (offset + stride * height > len) return false;
    const uint8_t* pixels = data + offset;
    const uint8_t* mask = data + offset + stride * height;
    const bool hasMask = offset + stride * height + maskStride * height <= len;

    out.width = width;
    out.height = height;
    out.rgba.assign((size_t)width * height * 4, 0);
    bool anyAlpha = false;
    for (int32_t row = 0; row < height; ++row) {
        const int32_t y = topDown ? row : height - 1 - row;   // the image row this stored row holds
        const uint8_t* src = pixels + stride * row;
        uint8_t* dst = &out.rgba[(size_t)y * width * 4];
        for (int32_t x = 0; x < width; ++x) {
            uint8_t r, g, b, a = 255;
            if (bpp == 32) {
                b = src[x * 4]; g = src[x * 4 + 1]; r = src[x * 4 + 2]; a = src[x * 4 + 3];
                if (a) anyAlpha = true;
            } else if (bpp == 24) {
                b = src[x * 3]; g = src[x * 3 + 1]; r = src[x * 3 + 2];
            } else {
                size_t bit = (size_t)x * bpp;
                uint8_t byte = src[bit / 8];
                unsigned index = (byte >> (8 - bpp - (bit % 8))) & ((1u << bpp) - 1);
                uint32_t c = index < palette.size() ? palette[index] : 0;
                r = (uint8_t)c; g = (uint8_t)(c >> 8); b = (uint8_t)(c >> 16);
            }
            dst[x * 4] = r; dst[x * 4 + 1] = g; dst[x * 4 + 2] = b; dst[x * 4 + 3] = a;
        }
    }
    // The AND mask makes pixels transparent, except where a 32-bit image has
    // its own alpha
    if (hasMask && !(bpp == 32 && anyAlpha)) {
        for (int32_t row = 0; row < height; ++row) {
            const int32_t y = topDown ? row : height - 1 - row;
            const uint8_t* m = mask + maskStride * row;
            uint8_t* dst = &out.rgba[(size_t)y * width * 4];
            for (int32_t x = 0; x < width; ++x) {
                bool transparent = (m[x / 8] >> (7 - (x % 8))) & 1;
                dst[x * 4 + 3] = transparent ? 0 : 255;
            }
        }
    } else if (bpp == 32 && !anyAlpha) {
        for (size_t p = 3; p < out.rgba.size(); p += 4) out.rgba[p] = 255;
    }
    return true;
}

bool decodeIco(const uint8_t* data, size_t len, int targetPx, Image& out) {
    std::vector<IcoEntry> entries;
    if (!parseIcoDirectory(data, len, entries)) return false;
    // The best entry first; when it does not decode, the others by preference
    while (!entries.empty()) {
        int pick = chooseIcoEntry(entries, targetPx);
        if (pick < 0) return false;
        const IcoEntry e = entries[pick];
        entries.erase(entries.begin() + pick);
        const uint8_t* bytes = data + e.offset;
        bool ok = e.png ? decodeWithStb(bytes, e.size, out) : decodeDib(bytes, e.size, out);
        if (ok && !out.empty()) return true;
    }
    return false;
}

Image scaleToSquare(const Image& in, int px) {
    Image out;
    if (in.empty() || px <= 0) return out;
    out.width = out.height = px;
    out.rgba.assign((size_t)px * px * 4, 0);
    // The image fitted into the square, centred
    const double scale = std::min((double)px / in.width, (double)px / in.height);
    const int dw = std::max(1, (int)std::lround(in.width * scale));
    const int dh = std::max(1, (int)std::lround(in.height * scale));
    const int ox = (px - dw) / 2, oy = (px - dh) / 2;
    const double sx = (double)in.width / dw, sy = (double)in.height / dh;

    auto premul = [&](int x, int y, double* acc, double w) {
        const uint8_t* p = &in.rgba[((size_t)y * in.width + x) * 4];
        double a = p[3] / 255.0;
        acc[0] += p[0] * a * w; acc[1] += p[1] * a * w; acc[2] += p[2] * a * w; acc[3] += p[3] * w;
    };
    for (int y = 0; y < dh; ++y) {
        for (int x = 0; x < dw; ++x) {
            double acc[4] = {0, 0, 0, 0};
            double total = 0;
            if (sx >= 1.0 && sy >= 1.0) {
                // Down: the average over the source area this pixel covers
                double x0 = x * sx, x1 = x0 + sx, y0 = y * sy, y1 = y0 + sy;
                for (int yy = (int)y0; yy < (int)std::ceil(y1) && yy < in.height; ++yy) {
                    double wy = std::min<double>(yy + 1, y1) - std::max<double>(yy, y0);
                    if (wy <= 0) continue;
                    for (int xx = (int)x0; xx < (int)std::ceil(x1) && xx < in.width; ++xx) {
                        double wx = std::min<double>(xx + 1, x1) - std::max<double>(xx, x0);
                        if (wx <= 0) continue;
                        premul(xx, yy, acc, wx * wy);
                        total += wx * wy;
                    }
                }
            } else {
                // Up: bilinear between the four nearest source pixels
                double fx = std::clamp((x + 0.5) * sx - 0.5, 0.0, (double)in.width - 1);
                double fy = std::clamp((y + 0.5) * sy - 0.5, 0.0, (double)in.height - 1);
                int x0 = (int)fx, y0 = (int)fy;
                int x1 = std::min(x0 + 1, in.width - 1), y1 = std::min(y0 + 1, in.height - 1);
                double tx = fx - x0, ty = fy - y0;
                premul(x0, y0, acc, (1 - tx) * (1 - ty));
                premul(x1, y0, acc, tx * (1 - ty));
                premul(x0, y1, acc, (1 - tx) * ty);
                premul(x1, y1, acc, tx * ty);
                total = 1;
            }
            if (total <= 0) continue;
            double a = acc[3] / total;
            uint8_t* d = &out.rgba[((size_t)(y + oy) * px + (x + ox)) * 4];
            if (a > 0.0) {
                double ua = a / 255.0;
                for (int c = 0; c < 3; ++c) d[c] = (uint8_t)std::clamp(std::lround(acc[c] / total / ua), 0L, 255L);
            }
            d[3] = (uint8_t)std::clamp(std::lround(a), 0L, 255L);
        }
    }
    return out;
}

bool decodeIcon(const std::string& bytes, const std::string& contentType, int targetPx, Image& out) {
    out = Image();
    if (bytes.empty() || bytes.size() > kMaxIconBytes || targetPx <= 0 || targetPx > 512) return false;
    const auto* d = reinterpret_cast<const uint8_t*>(bytes.data());
    const size_t n = bytes.size();
    Image decoded;
    bool ok = false;
    if (n >= 4 && d[0] == 0 && d[1] == 0 && (d[2] == 1 || d[2] == 2) && d[3] == 0) {
        ok = decodeIco(d, n, targetPx, decoded);
    } else if (isPng(d, n) || (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) ||
               (n >= 6 && (std::memcmp(d, "GIF87a", 6) == 0 || std::memcmp(d, "GIF89a", 6) == 0)) ||
               (n >= 2 && d[0] == 'B' && d[1] == 'M')) {
        ok = decodeWithStb(d, n, decoded);
    } else if (looksLikeSvg(bytes, contentType) && n <= 512u * 1024) {
        SvgRaster::Options options;
        std::vector<uint8_t> rgba;
        if (SvgRaster::rasterize(bytes, targetPx, targetPx, options, rgba) &&
            rgba.size() == (size_t)targetPx * targetPx * 4) {
            decoded.width = decoded.height = targetPx;
            decoded.rgba = std::move(rgba);
            ok = true;
        }
    }
    if (!ok || decoded.empty()) return false;
    out = (decoded.width == targetPx && decoded.height == targetPx) ? std::move(decoded) : scaleToSquare(decoded, targetPx);
    // A fully transparent icon draws nothing: treat it as none
    for (size_t p = 3; p < out.rgba.size(); p += 4) {
        if (out.rgba[p]) return true;
    }
    out = Image();
    return false;
}

std::string encodePng(const Image& image) {
    if (image.empty()) return {};
    // Each row: filter type 0 (none), then the pixels
    std::string raw;
    raw.reserve((size_t)(image.width * 4 + 1) * image.height);
    for (int y = 0; y < image.height; ++y) {
        raw += '\0';
        raw.append(reinterpret_cast<const char*>(&image.rgba[(size_t)y * image.width * 4]), (size_t)image.width * 4);
    }
    const std::string packed = zlibStored(raw);

    std::string png("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    putBe32(ihdr, (uint32_t)image.width);
    putBe32(ihdr, (uint32_t)image.height);
    ihdr += (char)8;    // bit depth
    ihdr += (char)6;    // colour type: RGBA
    ihdr += (char)0;    // deflate
    ihdr += (char)0;    // adaptive filtering
    ihdr += (char)0;    // no interlace
    putChunk(png, "IHDR", ihdr);
    putChunk(png, "IDAT", packed);
    putChunk(png, "IEND", std::string());
    return png;
}

std::string diskFileName(const std::string& host) {
    std::string name;
    for (char c : lower(host)) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        name += ok ? c : '_';
    }
    if (name.empty() || name[0] == '.') name = "_" + name;
    if (name.size() > 200) name.resize(200);
    return name + ".png";
}

// -- The service ------------------------------------------------------------------

Service::Service() : clock_(steadyNowMs), inbox_(std::make_shared<Inbox>()) {}

void Service::configure(Fetcher fetcher, Poster poster, const std::string& diskDir) {
    fetcher_ = std::move(fetcher);
    poster_ = std::move(poster);
    diskDir_ = diskDir;
    if (!diskDir_.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(diskDir_, ec);
        std::filesystem::permissions(diskDir_, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
    }
}

Service::Entry& Service::entry(const std::string& host) {
    auto it = entries_.find(host);
    if (it == entries_.end()) {
        evictIfNeeded();
        it = entries_.emplace(host, Entry()).first;
        loadFromDisk(host, it->second);
    }
    it->second.lastUse = ++useClock_;
    return it->second;
}

void Service::loadFromDisk(const std::string& host, Entry& e) {
    if (diskDir_.empty()) return;
    std::string bytes;
    if (!readSmallFile(diskDir_ + "/" + diskFileName(host), 256u * 1024, bytes)) return;
    Image image;
    const auto* d = reinterpret_cast<const uint8_t*>(bytes.data());
    if (!isPng(d, bytes.size()) || !decodeWithStb(d, bytes.size(), image)) return;
    if (image.width != kIconPx || image.height != kIconPx) return;
    e.image = std::move(image);
    e.version = nextVersion_++;
}

void Service::evictIfNeeded() {
    while (entries_.size() >= kMaxEntries) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (it->second.fetching) continue;
            if (oldest == entries_.end() || it->second.lastUse < oldest->second.lastUse) oldest = it;
        }
        if (oldest == entries_.end()) return;
        entries_.erase(oldest);
    }
}

void Service::onPageCommitted(const std::string& pageUrl, const std::vector<IconLink>& links, int tabId) {
    const std::string host = hostKey(pageUrl);
    if (host.empty() || !fetcher_ || !poster_) return;
    std::string url = pickIconUrl(links);
    const std::string fallback = fallbackIconUrl(pageUrl);
    if (url.empty()) url = fallback;
    if (url.empty()) return;

    Entry& e = entry(host);
    const double now = clock_();
    if (e.fetching) return;
    if (e.sourceUrl == url && !e.image.empty() && now - e.fetchedAtMs < kRefreshMs) return;
    if (e.failedUrl == url && now - e.failedAtMs < kRetryFailedMs) return;
    if (now - e.attemptAtMs < kMinIntervalMs) return;
    e.fetching = true;
    e.attemptAtMs = now;

    std::weak_ptr<Inbox> inbox = inbox_;
    Fetcher fetcher = fetcher_;
    const std::string diskPath = diskDir_.empty() ? std::string() : diskDir_ + "/" + diskFileName(host);
    poster_(url, [inbox, fetcher, url, fallback, pageUrl, tabId, host, diskPath]() {
        Done done;
        done.host = host;
        done.url = url;
        auto attempt = [&](const std::string& u) {
            FetchResult r = fetcher(u, pageUrl, tabId);
            return r.ok && r.data.size() <= kMaxIconBytes && decodeIcon(r.data, r.contentType, kIconPx, done.image);
        };
        done.ok = attempt(url);
        // A <link>ed icon that is gone or undecodable: the site's /favicon.ico
        if (!done.ok && !fallback.empty() && fallback != url) done.ok = attempt(fallback);
        if (done.ok && !diskPath.empty()) writeFileAtomically(diskPath, encodePng(done.image));
        if (std::shared_ptr<Inbox> box = inbox.lock()) {
            std::lock_guard<std::mutex> lock(box->mutex);
            box->done.push_back(std::move(done));
        }
    });
}

const Image* Service::lookup(const std::string& host, uint64_t* version) {
    if (host.empty()) return nullptr;
    Entry& e = entry(host);
    if (version) *version = e.version;
    return e.image.empty() ? nullptr : &e.image;
}

bool Service::pump() {
    std::vector<Done> done;
    {
        std::lock_guard<std::mutex> lock(inbox_->mutex);
        done.swap(inbox_->done);
    }
    bool changed = false;
    const double now = clock_();
    for (Done& d : done) {
        auto it = entries_.find(d.host);
        if (it == entries_.end()) continue;   // evicted meanwhile (it was not fetching then)
        Entry& e = it->second;
        e.fetching = false;
        if (d.ok) {
            e.image = std::move(d.image);
            e.version = nextVersion_++;
            e.sourceUrl = d.url;
            e.fetchedAtMs = now;
            e.failedUrl.clear();
            changed = true;
        } else {
            e.failedUrl = d.url;
            e.failedAtMs = now;
        }
    }
    return changed;
}

bool Service::fetching(const std::string& host) const {
    auto it = entries_.find(host);
    return it != entries_.end() && it->second.fetching;
}

Service& service() {
    static Service s;
    return s;
}

} // namespace ZepraBrowser::Favicons
