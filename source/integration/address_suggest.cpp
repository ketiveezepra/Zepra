// Copyright (c) 2026 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file address_suggest.cpp
 * @brief The address bar's drop-down rows and inline completion.
 */
#include "address_suggest.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <sstream>

namespace ZepraBrowser::AddressSuggest {

namespace {

std::string lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> words(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(lower(s));
    std::string w;
    while (in >> w) out.push_back(w);
    return out;
}

/// The URL as compared: stripped, lower case, without a trailing "/"
std::string key(const std::string& url) {
    std::string k = lower(stripForDisplay(url));
    if (!k.empty() && k.back() == '/') k.pop_back();
    return k;
}

struct Scored {
    const Page* page;
    bool prefix;
    size_t order;
};

}  // namespace

std::string stripForDisplay(const std::string& url) {
    std::string s = url;
    std::string l = lower(s);
    if (startsWith(l, "https://")) s.erase(0, 8);
    else if (startsWith(l, "http://")) s.erase(0, 7);
    if (startsWith(lower(s), "www.")) s.erase(0, 4);
    return s;
}

std::vector<Row> build(const std::string& typedIn, const std::vector<Page>& history,
                       const std::vector<Page>& bookmarks, size_t maxPages) {
    std::vector<Row> rows;
    const std::string typed = trim(typedIn);
    if (typed.empty()) return rows;
    const std::vector<std::string> ws = words(typed);
    const std::string prefix = lower(stripForDisplay(typed));

    auto matches = [&](const Page& p) {
        if (p.url.empty()) return false;
        std::string hay = lower(p.url) + " " + lower(p.title);
        return std::all_of(ws.begin(), ws.end(), [&](const std::string& w) { return hay.find(w) != std::string::npos; });
    };

    std::set<std::string> seen;
    auto pick = [&](const std::vector<Page>& pages, size_t limit, Row::Kind kind) {
        std::vector<Scored> found;
        for (size_t i = 0; i < pages.size(); ++i) {
            if (!matches(pages[i])) continue;
            found.push_back({&pages[i], startsWith(lower(stripForDisplay(pages[i].url)), prefix), i});
        }
        std::stable_sort(found.begin(), found.end(), [](const Scored& a, const Scored& b) {
            if (a.prefix != b.prefix) return a.prefix;
            if (a.page->visits != b.page->visits) return a.page->visits > b.page->visits;
            return a.order < b.order;
        });
        size_t added = 0;
        for (const Scored& s : found) {
            if (added >= limit || rows.size() >= maxPages) break;
            if (!seen.insert(key(s.page->url)).second) continue;
            rows.push_back({kind, s.page->url, s.page->title});
            ++added;
        }
    };
    // History first; bookmarks fill up to half the rows (and what history left)
    size_t bookmarkHits = (size_t)std::count_if(bookmarks.begin(), bookmarks.end(), matches);
    pick(history, maxPages - std::min(maxPages / 2, bookmarkHits), Row::Kind::History);
    pick(bookmarks, maxPages, Row::Kind::Bookmark);
    rows.push_back({Row::Kind::Search, typed, typed});
    return rows;
}

std::string inlineCompletion(const std::string& typed, const std::vector<Page>& history,
                             const std::vector<Page>& bookmarks) {
    if (typed.empty() || typed.find_first_of(" \t") != std::string::npos) return {};
    const std::string want = lower(typed);
    // What is typed may itself start with a scheme or "www."
    std::string typedPrefix;
    {
        std::string l = want;
        if (startsWith(l, "https://")) typedPrefix = typed.substr(0, 8);
        else if (startsWith(l, "http://")) typedPrefix = typed.substr(0, 7);
        if (startsWith(lower(typed.substr(typedPrefix.size())), "www."))
            typedPrefix += typed.substr(typedPrefix.size(), 4);
    }
    const std::string body = lower(typed.substr(typedPrefix.size()));
    if (body.empty()) return {};
    const bool hasPath = body.find('/') != std::string::npos;

    const Page* best = nullptr;
    auto consider = [&](const Page& p) {
        std::string s = lower(stripForDisplay(p.url));
        if (!startsWith(s, body)) return;
        if (!best || p.visits > best->visits) best = &p;
    };
    for (const Page& p : history) consider(p);
    for (const Page& p : bookmarks) consider(p);
    if (!best) return {};

    std::string stripped = stripForDisplay(best->url);
    std::string target;
    if (hasPath) {
        target = stripped;
        if (!target.empty() && target.back() == '/' && target.size() > body.size()) target.pop_back();
    } else {
        size_t end = stripped.find_first_of("/?#");
        target = stripped.substr(0, end);
    }
    if (target.size() <= body.size()) return {};
    // Keep what was typed (its case), add the rest
    return typed + target.substr(body.size());
}

}  // namespace ZepraBrowser::AddressSuggest
