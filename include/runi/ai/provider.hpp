#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "runi/ai/types.hpp"
#include "runi/core/result.hpp"

namespace runi::ai {

enum class AssistantDeltaKind {
    Start,
    TextStart,
    TextDelta,
    TextEnd,
    ThinkingStart,
    ThinkingDelta,
    ThinkingEnd,
    ToolCallStart,
    ToolCallDelta,
    ToolCallEnd,
};

struct AssistantDelta {
    AssistantDeltaKind kind{AssistantDeltaKind::Start};
    AssistantMessage partial;
    std::size_t content_index{0};
    std::string delta;
    std::optional<ToolCall> tool_call;
};

using AssistantDeltaSink = std::function<Result<void>(const AssistantDelta&)>;

struct StreamOptions {
    std::optional<std::string> api_key;
    std::optional<ThinkingLevel> reasoning;
    std::optional<std::string> session_id;
    Transport transport{Transport::Auto};
    std::size_t max_retries{3};
    std::uint64_t max_retry_delay_ms{60'000};
};

class IModelProvider {
public:
    virtual ~IModelProvider() = default;
    [[nodiscard]] virtual std::string_view id() const noexcept = 0;
    [[nodiscard]] virtual Result<AssistantMessage> stream(
        const ModelDescriptor& model,
        const Context& context,
        const StreamOptions& options,
        const AssistantDeltaSink& sink,
        std::stop_token stop_token) = 0;
};

class FauxProvider final : public IModelProvider {
public:
    explicit FauxProvider(std::vector<AssistantMessage> outputs);

    [[nodiscard]] std::string_view id() const noexcept override;
    [[nodiscard]] Result<AssistantMessage> stream(
        const ModelDescriptor& model,
        const Context& context,
        const StreamOptions& options,
        const AssistantDeltaSink& sink,
        std::stop_token stop_token) override;

    [[nodiscard]] const std::vector<Context>& requests() const noexcept;

private:
    std::deque<AssistantMessage> outputs_;
    std::vector<Context> requests_;
    mutable std::mutex mutex_;
};

class ModelRegistry {
public:
    [[nodiscard]] Result<void> register_provider(std::shared_ptr<IModelProvider> provider);
    [[nodiscard]] Result<void> register_model(ModelDescriptor model);
    [[nodiscard]] std::shared_ptr<IModelProvider> provider(std::string_view id) const;
    [[nodiscard]] std::optional<ModelDescriptor> model(std::string_view provider, std::string_view id) const;
    [[nodiscard]] std::vector<ModelDescriptor> models() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<IModelProvider>, std::less<>> providers_;
    std::map<std::string, ModelDescriptor, std::less<>> models_;
};

}  // namespace runi::ai
