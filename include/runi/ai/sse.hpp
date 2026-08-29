#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "runi/core/result.hpp"

namespace runi::ai {

struct SseEvent {
    std::string event;
    std::string data;
    std::string id;
    std::optional<std::uint64_t> retry_ms;
};

class SseDecoder {
public:
    explicit SseDecoder(std::size_t max_event_bytes = 1024 * 1024);
    [[nodiscard]] Result<std::vector<SseEvent>> push(std::string_view chunk);
    [[nodiscard]] Result<std::vector<SseEvent>> finish();
    void reset();

private:
    [[nodiscard]] Result<void> process_line(std::string line, std::vector<SseEvent>& output);
    void dispatch(std::vector<SseEvent>& output);

    std::size_t max_event_bytes_{0};
    std::string buffer_;
    std::string event_;
    std::string data_;
    std::string last_event_id_;
    std::optional<std::uint64_t> retry_ms_;
    bool failed_{false};
};

}  // namespace runi::ai
