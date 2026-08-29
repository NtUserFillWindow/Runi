#include "runi/ai/sse.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <utility>

namespace runi::ai {
namespace {

Error too_large() {
    return make_error(
        ErrorCategory::ModelProtocol,
        "sse_event_too_large",
        "SSE event exceeded the configured byte limit.");
}

}  // namespace

SseDecoder::SseDecoder(std::size_t max_event_bytes) : max_event_bytes_(max_event_bytes) {}

Result<std::vector<SseEvent>> SseDecoder::push(std::string_view chunk) {
    if (failed_) return Result<std::vector<SseEvent>>::failure(make_error(
        ErrorCategory::ModelProtocol, "sse_decoder_failed", "SSE decoder must be reset after an error."));
    buffer_.append(chunk);
    std::vector<SseEvent> output;
    while (true) {
        const auto newline = buffer_.find('\n');
        if (newline == std::string::npos) break;
        auto line = buffer_.substr(0, newline);
        buffer_.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto processed = process_line(std::move(line), output);
        if (!processed) {
            failed_ = true;
            return Result<std::vector<SseEvent>>::failure(processed.error());
        }
    }
    if (buffer_.size() > max_event_bytes_ + 6 || data_.size() > max_event_bytes_) {
        failed_ = true;
        return Result<std::vector<SseEvent>>::failure(too_large());
    }
    return Result<std::vector<SseEvent>>::success(std::move(output));
}

Result<std::vector<SseEvent>> SseDecoder::finish() {
    if (failed_) return Result<std::vector<SseEvent>>::failure(make_error(
        ErrorCategory::ModelProtocol, "sse_decoder_failed", "SSE decoder must be reset after an error."));
    std::vector<SseEvent> output;
    if (!buffer_.empty()) {
        auto line = std::move(buffer_);
        buffer_.clear();
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto processed = process_line(std::move(line), output);
        if (!processed) {
            failed_ = true;
            return Result<std::vector<SseEvent>>::failure(processed.error());
        }
    }
    dispatch(output);
    return Result<std::vector<SseEvent>>::success(std::move(output));
}

void SseDecoder::reset() {
    buffer_.clear();
    event_.clear();
    data_.clear();
    last_event_id_.clear();
    retry_ms_.reset();
    failed_ = false;
}

Result<void> SseDecoder::process_line(std::string line, std::vector<SseEvent>& output) {
    if (line.empty()) {
        dispatch(output);
        return Result<void>::success();
    }
    if (line.starts_with(':')) return Result<void>::success();
    const auto colon = line.find(':');
    const auto field = line.substr(0, colon);
    auto value = colon == std::string::npos ? std::string{} : line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') value.erase(value.begin());
    if (field == "event") {
        event_ = std::move(value);
    } else if (field == "data") {
        const auto added = value.size() + (data_.empty() ? 0U : 1U);
        if (added > max_event_bytes_ || data_.size() > max_event_bytes_ - added) {
            return Result<void>::failure(too_large());
        }
        if (!data_.empty()) data_.push_back('\n');
        data_ += value;
    } else if (field == "id") {
        if (value.find('\0') == std::string::npos) last_event_id_ = std::move(value);
    } else if (field == "retry") {
        if (!value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char character) {
                return character >= static_cast<unsigned char>('0') &&
                       character <= static_cast<unsigned char>('9');
            })) {
            std::uint64_t parsed = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (result.ec == std::errc{} && result.ptr == value.data() + value.size()) retry_ms_ = parsed;
        }
    }
    return Result<void>::success();
}

void SseDecoder::dispatch(std::vector<SseEvent>& output) {
    if (!data_.empty()) output.push_back(SseEvent{
        std::move(event_), std::move(data_), last_event_id_, retry_ms_});
    event_.clear();
    data_.clear();
    retry_ms_.reset();
}

}  // namespace runi::ai
