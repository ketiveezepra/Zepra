// Copyright (c) 2025 KetiveeAI. All rights reserved.
// Licensed under KPL-2.0. See LICENSE file for details.
/**
 * @file source_code.cpp
 * @brief Source file implementation
 */

#include "frontend/source_code.hpp"
#include <fstream>
#include <sstream>
#include <algorithm>
#include <functional>
#include <mutex>
#include <unordered_map>

namespace Zepra::Frontend {

namespace {

/// The texts in use, by hash. Holds none of them: each goes with the last
/// script or function that has it. Workers compile on their own threads.
class SharedTexts {
public:
    std::shared_ptr<const std::string> share(std::string&& text) {
        const size_t hash = std::hash<std::string>{}(text);
        std::lock_guard<std::mutex> lock(mutex_);
        const auto [first, last] = texts_.equal_range(hash);
        for (auto it = first; it != last; ++it) {
            if (auto live = it->second.lock(); live && *live == text) return live;
        }
        if (texts_.size() >= sweepAt_) {
            std::erase_if(texts_, [](const auto& entry) { return entry.second.expired(); });
            sweepAt_ = std::max<size_t>(kSweepFrom, texts_.size() * 2);
        }
        auto made = std::make_shared<const std::string>(std::move(text));
        texts_.emplace(hash, made);
        return made;
    }

private:
    static constexpr size_t kSweepFrom = 256;
    std::mutex mutex_;
    std::unordered_multimap<size_t, std::weak_ptr<const std::string>> texts_;
    size_t sweepAt_ = kSweepFrom;
};

SharedTexts& sharedTexts() {
    static auto* texts = new SharedTexts;   // never destroyed: a worker may outlive static storage
    return *texts;
}

} // namespace

SourceCode::SourceCode(std::shared_ptr<const std::string> content, std::string filename)
    : content_(std::move(content))
    , filename_(std::move(filename))
{
    // Line index is built lazily on first lineAt()/getLine()/columnAt() call.
    // During normal parse+execute, these are never called — only error paths.
}

std::unique_ptr<SourceCode> SourceCode::fromString(std::string source,
                                                    std::string filename) {
    auto text = source.size() >= kSharedBytes ? sharedTexts().share(std::move(source))
                                              : std::make_shared<const std::string>(std::move(source));
    return std::unique_ptr<SourceCode>(new SourceCode(std::move(text), std::move(filename)));
}

std::unique_ptr<SourceCode> SourceCode::fromShared(std::shared_ptr<const std::string> source,
                                                    std::string filename) {
    if (!source) source = std::make_shared<const std::string>();
    return std::unique_ptr<SourceCode>(new SourceCode(std::move(source), std::move(filename)));
}

std::unique_ptr<SourceCode> SourceCode::fromFile(const std::string& filepath) {
    std::ifstream file(filepath);
    if (!file.is_open()) {
        return nullptr;
    }
    
    std::stringstream buffer;
    buffer << file.rdbuf();
    
    return fromString(buffer.str(), filepath);
}

char SourceCode::at(size_t offset) const {
    if (offset >= content_->length()) {
        return '\0';
    }
    return (*content_)[offset];
}

std::string_view SourceCode::substring(size_t start, size_t length) const {
    if (start >= content_->length()) {
        return {};
    }
    return std::string_view(*content_).substr(start, length);
}

std::string_view SourceCode::getLine(uint32_t lineNumber) const {
    ensureLineIndex();
    if (lineNumber == 0 || lineNumber > lineOffsets_.size()) {
        return {};
    }
    
    size_t start = lineOffsets_[lineNumber - 1];
    size_t end;
    
    if (lineNumber < lineOffsets_.size()) {
        end = lineOffsets_[lineNumber];
        // Remove trailing newline
        if (end > start && (*content_)[end - 1] == '\n') {
            end--;
        }
        if (end > start && (*content_)[end - 1] == '\r') {
            end--;
        }
    } else {
        end = content_->length();
    }
    
    return std::string_view(*content_).substr(start, end - start);
}

uint32_t SourceCode::lineAt(size_t offset) const {
    ensureLineIndex();
    auto it = std::upper_bound(lineOffsets_.begin(), lineOffsets_.end(), offset);
    return static_cast<uint32_t>(it - lineOffsets_.begin());
}

uint32_t SourceCode::columnAt(size_t offset) const {
    ensureLineIndex();
    uint32_t line = lineAt(offset);
    if (line == 0) return 1;
    
    size_t lineStart = lineOffsets_[line - 1];
    return static_cast<uint32_t>(offset - lineStart + 1);
}

uint32_t SourceCode::lineCount() const {
    ensureLineIndex();
    return static_cast<uint32_t>(lineOffsets_.size());
}

void SourceCode::ensureLineIndex() const {
    if (lineIndexBuilt_) return;
    lineIndexBuilt_ = true;
    
    lineOffsets_.clear();
    lineOffsets_.push_back(0);  // First line starts at offset 0
    
    for (size_t i = 0; i < content_->length(); i++) {
        if ((*content_)[i] == '\n') {
            lineOffsets_.push_back(i + 1);
        }
    }
}

} // namespace Zepra::Frontend
