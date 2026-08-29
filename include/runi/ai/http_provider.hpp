#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "runi/ai/provider.hpp"
#include "runi/model/http_client.hpp"

namespace runi::ai {

enum class HttpProviderProtocol {
    OpenAIChatCompletions,
    AnthropicMessages,
};

struct HttpProviderOptions {
    std::string id;
    HttpProviderProtocol protocol{HttpProviderProtocol::OpenAIChatCompletions};
    std::string base_url;
    std::string api_key;
    std::map<std::string, std::string, std::less<>> headers;
    std::chrono::milliseconds timeout{120'000};
};

class HttpModelProvider final : public IModelProvider {
public:
    explicit HttpModelProvider(
        HttpProviderOptions options,
        std::shared_ptr<IHttpClient> http = std::make_shared<HttpClient>());

    [[nodiscard]] std::string_view id() const noexcept override;
    [[nodiscard]] Result<AssistantMessage> stream(
        const ModelDescriptor& model,
        const Context& context,
        const StreamOptions& options,
        const AssistantDeltaSink& sink,
        std::stop_token stop_token) override;

private:
    HttpProviderOptions options_;
    std::shared_ptr<IHttpClient> http_;
};

[[nodiscard]] JsonValue openai_chat_request(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions& options);
[[nodiscard]] Result<AssistantMessage> parse_openai_chat_response(
    const JsonValue& response,
    const ModelDescriptor& model);
[[nodiscard]] JsonValue anthropic_messages_request(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions& options);
[[nodiscard]] Result<AssistantMessage> parse_anthropic_messages_response(
    const JsonValue& response,
    const ModelDescriptor& model);

}  // namespace runi::ai
