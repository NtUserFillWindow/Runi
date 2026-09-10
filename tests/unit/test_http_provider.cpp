#include <algorithm>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "runi/ai/http_provider.hpp"
#include "runi/core/json_codec.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class FakeHttpClient final : public runi::IHttpClient {
public:
    explicit FakeHttpClient(std::vector<runi::HttpResponse> responses)
        : responses_(responses.begin(), responses.end()) {}

    runi::Result<runi::HttpResponse> post(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds) const override {
        urls.push_back(url);
        request_headers.push_back(headers);
        bodies.emplace_back(body);
        if (responses_.empty()) return runi::Result<runi::HttpResponse>::failure(runi::make_error(
            runi::ErrorCategory::ModelTransport, "exhausted", "fake HTTP responses exhausted"));
        auto response = std::move(responses_.front());
        responses_.pop_front();
        return runi::Result<runi::HttpResponse>::success(std::move(response));
    }

    mutable std::vector<std::string> urls;
    mutable std::vector<std::map<std::string, std::string, std::less<>>> request_headers;
    mutable std::vector<std::string> bodies;

private:
    mutable std::deque<runi::HttpResponse> responses_;
};

class FakeStreamingHttpClient final : public runi::IHttpClient {
public:
    FakeStreamingHttpClient(
        std::vector<std::string> chunks,
        std::map<std::string, std::string, std::less<>> response_headers = {{"content-type", "text/event-stream"}})
        : chunks_(std::move(chunks)), response_headers_(std::move(response_headers)) {}

    runi::Result<runi::HttpResponse> post(
        const std::string&,
        const std::map<std::string, std::string, std::less<>>&,
        std::string_view,
        std::chrono::milliseconds) const override {
        return runi::Result<runi::HttpResponse>::failure(runi::make_error(
            runi::ErrorCategory::Internal, "unexpected_buffered_post", "streaming provider used buffered post"));
    }

    runi::Result<runi::HttpResponse> post_stream(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds,
        const runi::HttpStreamCallbacks& callbacks,
        std::stop_token stop_token) const override {
        urls.push_back(url);
        request_headers.push_back(headers);
        bodies.emplace_back(body);
        auto announced = callbacks.on_headers(200, response_headers_);
        if (!announced) return runi::Result<runi::HttpResponse>::failure(announced.error());
        runi::HttpResponse response{200, {}, response_headers_};
        for (const auto& chunk : chunks_) {
            if (stop_token.stop_requested()) return runi::Result<runi::HttpResponse>::failure(runi::make_error(
                runi::ErrorCategory::ModelTransport, "aborted", "stream aborted"));
            auto consumed = callbacks.on_chunk(chunk);
            if (!consumed) return runi::Result<runi::HttpResponse>::failure(consumed.error());
            response.body += chunk;
        }
        return runi::Result<runi::HttpResponse>::success(std::move(response));
    }

    mutable std::vector<std::string> urls;
    mutable std::vector<std::map<std::string, std::string, std::less<>>> request_headers;
    mutable std::vector<std::string> bodies;

private:
    std::vector<std::string> chunks_;
    std::map<std::string, std::string, std::less<>> response_headers_;
};

runi::ai::ModelDescriptor model(std::string provider, std::string api) {
    return runi::ai::ModelDescriptor{
        "model-a", "Model A", std::move(api), std::move(provider), "", true, true, true,
        100'000, 4'096, {},
    };
}

runi::ai::Context context() {
    runi::ai::Context result;
    result.system_prompt = "system";
    result.messages.emplace_back(runi::ai::UserMessage{
        {runi::ai::TextContent{"hello"}, runi::ai::ImageContent{"aGVsbG8=", "image/png"}}, 1});
    result.tools.push_back(runi::ai::ToolSpec{
        "read", "Read a file", runi::JsonValue::Object{{"type", "object"}},
    });
    return result;
}

void test_openai_tool_call_and_retry() {
    const auto response_body = runi::dump_json(runi::JsonValue::Object{
        {"choices", runi::JsonValue::Array{runi::JsonValue::Object{
            {"finish_reason", "tool_calls"},
            {"message", runi::JsonValue::Object{
                {"role", "assistant"}, {"content", nullptr},
                {"tool_calls", runi::JsonValue::Array{runi::JsonValue::Object{
                    {"id", "call-1"}, {"type", "function"},
                    {"function", runi::JsonValue::Object{
                        {"name", "read"}, {"arguments", "{\"path\":\"README.md\"}"}}},
                }}},
            }},
        }}},
        {"usage", runi::JsonValue::Object{
            {"prompt_tokens", 10}, {"completion_tokens", 3}, {"total_tokens", 13}}},
    });
    auto http = std::make_shared<FakeHttpClient>(std::vector<runi::HttpResponse>{
        {429, "busy", {}}, {200, response_body, {}},
    });
    runi::ai::HttpProviderOptions options;
    options.id = "openai";
    options.base_url = "https://example.test";
    options.api_key = "secret";
    runi::ai::HttpModelProvider provider(options, http);
    runi::ai::StreamOptions stream_options;
    stream_options.max_retries = 1;
    stream_options.max_retry_delay_ms = 1;
    std::vector<runi::ai::AssistantDeltaKind> events;
    auto response = provider.stream(model("openai", "openai-chat"), context(), stream_options,
        [&](const runi::ai::AssistantDelta& delta) {
            events.push_back(delta.kind);
            return runi::Result<void>::success();
        }, {});
    require(response.has_value(), response ? "" : response.error().message);
    require(http->urls.size() == 2 && http->urls.back().ends_with("/v1/chat/completions"), "retry or endpoint mismatch");
    require(http->request_headers.back().at("Authorization") == "Bearer secret", "OpenAI auth header missing");
    auto request = runi::parse_json(http->bodies.back());
    require(request.has_value() && request.value().find("tools") != nullptr, "OpenAI request lost tool schema");
    require(request.value().find("messages")->as_array().size() == 2, "OpenAI request lost system/user messages");
    const auto* call = std::get_if<runi::ai::ToolCall>(&response.value().content.front());
    require(call != nullptr && call->name == "read" && call->arguments.at("path").as_string() == "README.md",
        "OpenAI tool call parse mismatch");
    require(response.value().stop_reason == runi::ai::StopReason::ToolUse, "OpenAI stop reason mismatch");
    require(response.value().usage.total_tokens == 13, "OpenAI usage parse mismatch");
    require(events.size() == 3 && events.front() == runi::ai::AssistantDeltaKind::Start,
        "OpenAI synthetic stream events mismatch");
}

void test_anthropic_thinking_and_tool_call() {
    const auto body = runi::dump_json(runi::JsonValue::Object{
        {"content", runi::JsonValue::Array{
            runi::JsonValue::Object{{"type", "thinking"}, {"thinking", "reason"}},
            runi::JsonValue::Object{{"type", "text"}, {"text", "checking"}},
            runi::JsonValue::Object{{"type", "tool_use"}, {"id", "tool-1"}, {"name", "read"},
                {"input", runi::JsonValue::Object{{"path", "a.cpp"}}}},
        }},
        {"stop_reason", "tool_use"},
        {"usage", runi::JsonValue::Object{{"input_tokens", 20}, {"output_tokens", 7}}},
    });
    auto http = std::make_shared<FakeHttpClient>(std::vector<runi::HttpResponse>{{200, body, {}}});
    runi::ai::HttpProviderOptions options;
    options.id = "anthropic";
    options.protocol = runi::ai::HttpProviderProtocol::AnthropicMessages;
    options.base_url = "https://anthropic.test/v1";
    options.api_key = "key";
    runi::ai::HttpModelProvider provider(options, http);
    runi::ai::StreamOptions stream_options;
    stream_options.reasoning = runi::ai::ThinkingLevel::Medium;
    stream_options.max_retries = 0;
    auto response = provider.stream(model("anthropic", "anthropic-messages"), context(), stream_options, {}, {});
    require(response.has_value(), response ? "" : response.error().message);
    require(http->urls.front().ends_with("/v1/messages"), "Anthropic endpoint mismatch");
    require(http->request_headers.front().at("x-api-key") == "key", "Anthropic key header missing");
    auto request = runi::parse_json(http->bodies.front());
    require(request.has_value() && request.value().find("thinking") != nullptr, "Anthropic thinking config missing");
    require(response.value().content.size() == 3, "Anthropic content block parse mismatch");
    require(std::holds_alternative<runi::ai::ThinkingContent>(response.value().content[0]), "Anthropic thinking lost");
    require(std::holds_alternative<runi::ai::ToolCall>(response.value().content[2]), "Anthropic tool call lost");
    require(response.value().usage.total_tokens == 27, "Anthropic usage parse mismatch");
}

void test_tool_result_request_grouping() {
    for (const std::size_t count : {1U, 5U}) {
        auto input = context();
        runi::ai::AssistantMessage calls;
        calls.stop_reason = runi::ai::StopReason::ToolUse;
        for (std::size_t i = 0; i < count; ++i) {
            calls.content.emplace_back(runi::ai::ToolCall{
                "call-" + std::to_string(i), "read", {{"path", "file-" + std::to_string(i)}}});
        }
        input.messages.emplace_back(calls);
        for (std::size_t i = 0; i < count; ++i) {
            runi::ai::ToolResultMessage result;
            result.tool_call_id = "call-" + std::to_string(i);
            result.tool_name = "read";
            result.content.emplace_back(runi::ai::TextContent{"result-" + std::to_string(i)});
            result.is_error = i == count - 1;
            input.messages.emplace_back(result);
        }
        // Ordinary user messages and a later tool round must keep their boundaries.
        input.messages.emplace_back(runi::ai::UserMessage{{runi::ai::TextContent{"continue"}}, 0});
        runi::ai::AssistantMessage next;
        next.content.emplace_back(runi::ai::ToolCall{"next", "read", {}});
        input.messages.emplace_back(next);
        runi::ai::ToolResultMessage image;
        image.tool_call_id = "next";
        image.tool_name = "read";
        image.content.emplace_back(runi::ai::ImageContent{"aGVsbG8=", "image/png"});
        input.messages.emplace_back(image);

        const auto request = runi::ai::anthropic_messages_request(
            model("deepseek", "anthropic-messages"), input, {});
        const auto& messages = request.at("messages").as_array();
        require(messages.size() == 6, "Anthropic split one tool round across multiple user messages");
        require(messages[1].at("content").as_array().size() == count, "tool calls changed");
        require(messages[2].at("role").as_string() == "user", "tool results need user role");
        const auto& results = messages[2].at("content").as_array();
        require(results.size() == count, "next user message must contain every tool result");
        for (std::size_t i = 0; i < count; ++i) {
            require(results[i].at("type").as_string() == "tool_result" &&
                results[i].at("tool_use_id").as_string() == "call-" + std::to_string(i),
                "tool result ID/order changed");
            require(results[i].at("content").as_array()[0].at("text").as_string() ==
                "result-" + std::to_string(i), "tool result text changed");
            require(results[i].at("is_error").as_bool() == (i == count - 1), "error flag changed");
        }
        require(messages[3].at("content").as_array()[0].at("text").as_string() == "continue",
            "ordinary user message merged into tool results");
        const auto& image_result = messages[5].at("content").as_array();
        require(image_result.size() == 1 && image_result[0].at("tool_use_id").as_string() == "next",
            "separate tool rounds merged");
        require(image_result[0].at("content").as_array()[0].at("source").at("data").as_string() ==
            "aGVsbG8=", "image result lost");

        const auto openai = runi::ai::openai_chat_request(model("openai", "openai-completions"), input, {});
        const auto& openai_messages = openai.at("messages").as_array();
        require(openai_messages.size() == input.messages.size() + 1, "OpenAI tool messages were merged");
        for (std::size_t i = 0; i < count; ++i) {
            require(openai_messages[3 + i].at("role").as_string() == "tool" &&
                openai_messages[3 + i].at("tool_call_id").as_string() == "call-" + std::to_string(i),
                "OpenAI tool message format changed");
        }
    }
}

void test_provider_specific_compatibility_endpoints() {
    const auto response_body = runi::dump_json(runi::JsonValue::Object{
        {"choices", runi::JsonValue::Array{runi::JsonValue::Object{
            {"finish_reason", "stop"},
            {"message", runi::JsonValue::Object{{"role", "assistant"}, {"content", "ok"}}},
        }}},
    });
    for (const auto& [base, expected] : std::vector<std::pair<std::string, std::string>>{
             {"https://generativelanguage.googleapis.com/v1beta/openai",
              "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"},
             {"https://api.z.ai/api/coding/paas/v4",
              "https://api.z.ai/api/coding/paas/v4/chat/completions"}}) {
        auto http = std::make_shared<FakeHttpClient>(
            std::vector<runi::HttpResponse>{{200, response_body, {}}});
        runi::ai::HttpProviderOptions options;
        options.id = "compatible";
        options.base_url = base;
        runi::ai::HttpModelProvider provider(options, http);
        runi::ai::StreamOptions stream_options;
        stream_options.max_retries = 0;
        auto response = provider.stream(
            model("compatible", "openai-chat"), context(), stream_options, {}, {});
        require(response.has_value(), response ? "" : response.error().message);
        require(http->urls.size() == 1 && http->urls.front() == expected,
            "provider-specific compatibility endpoint mismatch");
    }
}

void test_openai_true_sse_streaming() {
    const std::vector<std::string> chunks{
        "data: {\"id\":\"chat-1\",\"model\":\"model-a\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\"}}]}\n\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hel\"}}]}\n",
        "\n"
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"lo\",\"tool_calls\":[{\"index\":0,\"id\":\"call-1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"pa\"}}]}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"th\\\":\\\"README.md\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}],\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":4,\"total_tokens\":14}}\n\n",
        "data: [DONE]\n\n",
    };
    auto http = std::make_shared<FakeStreamingHttpClient>(chunks);
    runi::ai::HttpProviderOptions options;
    options.id = "openai";
    options.base_url = "https://example.test";
    runi::ai::HttpModelProvider provider(options, http);
    runi::ai::StreamOptions stream_options;
    stream_options.max_retries = 0;
    std::vector<runi::ai::AssistantDeltaKind> kinds;
    std::vector<std::string> deltas;
    auto response = provider.stream(model("openai", "openai-chat"), context(), stream_options,
        [&](const runi::ai::AssistantDelta& event) {
            kinds.push_back(event.kind);
            if (!event.delta.empty()) deltas.push_back(event.delta);
            return runi::Result<void>::success();
        }, {});
    require(response.has_value(), response ? "" : response.error().message);
    require(http->bodies.size() == 1 && runi::parse_json(http->bodies.front()).value().at("stream").as_bool(),
        "OpenAI request did not enable streaming");
    require(response.value().content.size() == 2 &&
            std::get<runi::ai::TextContent>(response.value().content[0]).text == "hello",
        "OpenAI streamed text assembly mismatch");
    const auto* call = std::get_if<runi::ai::ToolCall>(&response.value().content[1]);
    require(call && call->id == "call-1" && call->name == "read" &&
            call->arguments.at("path").as_string() == "README.md",
        "OpenAI streamed tool arguments assembly mismatch");
    require(response.value().stop_reason == runi::ai::StopReason::ToolUse &&
            response.value().usage.total_tokens == 14,
        "OpenAI streamed completion metadata mismatch");
    require(kinds.front() == runi::ai::AssistantDeltaKind::Start &&
            std::count(kinds.begin(), kinds.end(), runi::ai::AssistantDeltaKind::TextDelta) == 2 &&
            std::count(kinds.begin(), kinds.end(), runi::ai::AssistantDeltaKind::ToolCallDelta) == 2,
        "OpenAI chunks were not emitted incrementally");
}

void test_anthropic_true_sse_streaming() {
    const std::vector<std::string> chunks{
        "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"model\":\"claude-test\",\"usage\":{\"input_tokens\":8,\"cache_read_input_tokens\":2}}}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"plan\"}}\n\n",
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"done\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n",
        "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tool-1\",\"name\":\"read\",\"input\":{}}}\n\n"
        "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"a.cpp\\\"}\"}}\n\n"
        "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
        "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":6}}\n\n"
        "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
    };
    auto http = std::make_shared<FakeStreamingHttpClient>(chunks);
    runi::ai::HttpProviderOptions options;
    options.id = "anthropic";
    options.protocol = runi::ai::HttpProviderProtocol::AnthropicMessages;
    options.base_url = "https://anthropic.test";
    runi::ai::HttpModelProvider provider(options, http);
    runi::ai::StreamOptions stream_options;
    stream_options.max_retries = 0;
    std::vector<runi::ai::AssistantDeltaKind> kinds;
    auto response = provider.stream(model("anthropic", "anthropic-messages"), context(), stream_options,
        [&](const runi::ai::AssistantDelta& event) {
            kinds.push_back(event.kind);
            return runi::Result<void>::success();
        }, {});
    require(response.has_value(), response ? "" : response.error().message);
    require(response.value().content.size() == 3 &&
            std::get<runi::ai::ThinkingContent>(response.value().content[0]).thinking == "plan" &&
            std::get<runi::ai::TextContent>(response.value().content[1]).text == "done",
        "Anthropic streamed thinking/text assembly mismatch");
    const auto* call = std::get_if<runi::ai::ToolCall>(&response.value().content[2]);
    require(call && call->arguments.at("path").as_string() == "a.cpp",
        "Anthropic streamed tool JSON assembly mismatch");
    require(response.value().usage.input == 8 && response.value().usage.cache_read == 2 &&
            response.value().usage.output == 6 && response.value().usage.total_tokens == 16 &&
            response.value().stop_reason == runi::ai::StopReason::ToolUse,
        "Anthropic streamed usage/stop metadata mismatch");
    require(kinds.front() == runi::ai::AssistantDeltaKind::Start &&
            std::find(kinds.begin(), kinds.end(), runi::ai::AssistantDeltaKind::ThinkingDelta) != kinds.end() &&
            std::find(kinds.begin(), kinds.end(), runi::ai::AssistantDeltaKind::ToolCallDelta) != kinds.end(),
        "Anthropic stream did not emit normalized incremental events");
}

}  // namespace

int main() {
    try {
        test_openai_tool_call_and_retry();
        test_anthropic_thinking_and_tool_call();
        test_tool_result_request_grouping();
        test_provider_specific_compatibility_endpoints();
        test_openai_true_sse_streaming();
        test_anthropic_true_sse_streaming();
        std::cout << "HTTP provider tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "HTTP provider test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
