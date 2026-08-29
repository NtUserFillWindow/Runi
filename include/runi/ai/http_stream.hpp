#pragma once

#include <memory>

#include "runi/ai/provider.hpp"
#include "runi/ai/sse.hpp"

namespace runi::ai {

enum class HttpStreamProtocol { OpenAI, Anthropic };

class HttpAssistantStream {
public:
    HttpAssistantStream(
        HttpStreamProtocol protocol,
        ModelDescriptor model,
        AssistantDeltaSink sink);
    ~HttpAssistantStream();
    HttpAssistantStream(HttpAssistantStream&&) noexcept;
    HttpAssistantStream& operator=(HttpAssistantStream&&) noexcept;
    HttpAssistantStream(const HttpAssistantStream&) = delete;
    HttpAssistantStream& operator=(const HttpAssistantStream&) = delete;

    [[nodiscard]] Result<void> consume(const SseEvent& event);
    [[nodiscard]] Result<AssistantMessage> finish();
    [[nodiscard]] bool saw_event() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace runi::ai
