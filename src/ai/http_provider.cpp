#include "runi/ai/http_provider.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <thread>
#include <type_traits>

#include "runi/ai/http_stream.hpp"
#include "runi/ai/sse.hpp"
#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"

namespace runi::ai {
namespace {

std::string endpoint(std::string base, HttpProviderProtocol protocol) {
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (protocol == HttpProviderProtocol::OpenAIChatCompletions) {
        if (base.ends_with("/chat/completions")) return base;
        // Some OpenAI-compatible APIs expose the compatibility root below a
        // provider-specific version instead of below `/v1`.
        if (base.ends_with("/v4") || base.find("/v1beta/openai") != std::string::npos) {
            return base + "/chat/completions";
        }
        if (!base.ends_with("/v1")) base += "/v1";
        return base + "/chat/completions";
    }
    if (base.ends_with("/messages")) return base;
    if (!base.ends_with("/v1")) base += "/v1";
    return base + "/messages";
}

JsonValue openai_user_content(const std::vector<UserContent>& content) {
    JsonValue::Array result;
    for (const auto& block : content) {
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, TextContent>) {
                result.emplace_back(JsonValue::Object{{"type", "text"}, {"text", value.text}});
            } else {
                result.emplace_back(JsonValue::Object{
                    {"type", "image_url"},
                    {"image_url", JsonValue::Object{{"url", "data:" + value.mime_type + ";base64," + value.data}}},
                });
            }
        }, block);
    }
    return result;
}

JsonValue openai_message(const LlmMessage& message) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserMessage>) {
            return JsonValue::Object{{"role", "user"}, {"content", openai_user_content(value.content)}};
        } else if constexpr (std::is_same_v<T, AssistantMessage>) {
            std::string text;
            JsonValue::Array calls;
            for (const auto& block : value.content) {
                if (const auto* item = std::get_if<TextContent>(&block)) text += item->text;
                if (const auto* call = std::get_if<ToolCall>(&block)) {
                    calls.emplace_back(JsonValue::Object{
                        {"id", call->id}, {"type", "function"},
                        {"function", JsonValue::Object{
                            {"name", call->name}, {"arguments", dump_json(JsonValue(call->arguments))},
                        }},
                    });
                }
            }
            JsonValue::Object result{{"role", "assistant"}, {"content", text.empty() ? JsonValue(nullptr) : JsonValue(text)}};
            if (!calls.empty()) result["tool_calls"] = std::move(calls);
            return result;
        } else {
            std::string text;
            for (const auto& block : value.content) {
                if (const auto* item = std::get_if<TextContent>(&block)) text += item->text;
                else text += "[image result omitted]";
            }
            return JsonValue::Object{
                {"role", "tool"}, {"tool_call_id", value.tool_call_id}, {"content", text},
            };
        }
    }, message);
}

JsonValue anthropic_user_content(const std::vector<UserContent>& content) {
    JsonValue::Array result;
    for (const auto& block : content) {
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, TextContent>) {
                result.emplace_back(JsonValue::Object{{"type", "text"}, {"text", value.text}});
            } else {
                result.emplace_back(JsonValue::Object{
                    {"type", "image"},
                    {"source", JsonValue::Object{
                        {"type", "base64"}, {"media_type", value.mime_type}, {"data", value.data},
                    }},
                });
            }
        }, block);
    }
    return result;
}

JsonValue anthropic_message(const LlmMessage& message) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserMessage>) {
            return JsonValue::Object{{"role", "user"}, {"content", anthropic_user_content(value.content)}};
        } else if constexpr (std::is_same_v<T, AssistantMessage>) {
            JsonValue::Array content;
            for (const auto& block : value.content) {
                if (const auto* text = std::get_if<TextContent>(&block)) {
                    content.emplace_back(JsonValue::Object{{"type", "text"}, {"text", text->text}});
                } else if (const auto* thinking = std::get_if<ThinkingContent>(&block)) {
                    content.emplace_back(JsonValue::Object{{"type", "thinking"}, {"thinking", thinking->thinking}});
                } else if (const auto* call = std::get_if<ToolCall>(&block)) {
                    content.emplace_back(JsonValue::Object{
                        {"type", "tool_use"}, {"id", call->id}, {"name", call->name},
                        {"input", JsonValue(call->arguments)},
                    });
                }
            }
            return JsonValue::Object{{"role", "assistant"}, {"content", std::move(content)}};
        } else {
            JsonValue::Array inner;
            for (const auto& block : value.content) {
                if (const auto* text = std::get_if<TextContent>(&block)) {
                    inner.emplace_back(JsonValue::Object{{"type", "text"}, {"text", text->text}});
                } else if (const auto* image = std::get_if<ImageContent>(&block)) {
                    inner.emplace_back(JsonValue::Object{
                        {"type", "image"}, {"source", JsonValue::Object{
                            {"type", "base64"}, {"media_type", image->mime_type}, {"data", image->data}}},
                    });
                }
            }
            return JsonValue::Object{{"role", "user"}, {"content", JsonValue::Array{JsonValue::Object{
                {"type", "tool_result"}, {"tool_use_id", value.tool_call_id},
                {"content", std::move(inner)}, {"is_error", value.is_error},
            }}}};
        }
    }, message);
}

Usage openai_usage(const JsonValue* value) {
    Usage usage;
    if (value == nullptr || !value->is_object()) return usage;
    const auto nonnegative = [&](std::string_view key) {
        const auto* field = value->find(key);
        const auto number = field == nullptr ? 0 : field->integer_or();
        return static_cast<std::uint64_t>(std::max<std::int64_t>(0, number));
    };
    usage.input = nonnegative("prompt_tokens");
    usage.output = nonnegative("completion_tokens");
    usage.total_tokens = nonnegative("total_tokens");
    if (const auto* details = value->find("prompt_tokens_details"); details != nullptr && details->is_object()) {
        const auto cached = details->find("cached_tokens") ? details->find("cached_tokens")->integer_or() : 0;
        usage.cache_read = static_cast<std::uint64_t>(std::max<std::int64_t>(0, cached));
    }
    return usage;
}

Usage anthropic_usage(const JsonValue* value) {
    Usage usage;
    if (value == nullptr || !value->is_object()) return usage;
    const auto nonnegative = [&](std::string_view key) {
        const auto* field = value->find(key);
        const auto number = field == nullptr ? 0 : field->integer_or();
        return static_cast<std::uint64_t>(std::max<std::int64_t>(0, number));
    };
    usage.input = nonnegative("input_tokens");
    usage.output = nonnegative("output_tokens");
    usage.cache_read = nonnegative("cache_read_input_tokens");
    usage.cache_write = nonnegative("cache_creation_input_tokens");
    usage.total_tokens = usage.input + usage.output + usage.cache_read + usage.cache_write;
    return usage;
}

Result<void> emit_complete(const AssistantMessage& output, const AssistantDeltaSink& sink) {
    if (!sink) return Result<void>::success();
    AssistantMessage partial = output;
    partial.content.clear();
    partial.stop_reason = StopReason::Pending;
    auto emitted = sink(AssistantDelta{AssistantDeltaKind::Start, partial, 0, {}, std::nullopt});
    if (!emitted) return emitted;
    for (std::size_t index = 0; index < output.content.size(); ++index) {
        const auto& block = output.content[index];
        if (const auto* text = std::get_if<TextContent>(&block)) {
            partial.content.emplace_back(TextContent{});
            emitted = sink(AssistantDelta{AssistantDeltaKind::TextStart, partial, index, {}, std::nullopt});
            if (!emitted) return emitted;
            std::get<TextContent>(partial.content.back()).text = text->text;
            emitted = sink(AssistantDelta{AssistantDeltaKind::TextDelta, partial, index, text->text, std::nullopt});
            if (!emitted) return emitted;
            emitted = sink(AssistantDelta{AssistantDeltaKind::TextEnd, partial, index, {}, std::nullopt});
        } else if (const auto* thinking = std::get_if<ThinkingContent>(&block)) {
            partial.content.emplace_back(ThinkingContent{});
            emitted = sink(AssistantDelta{AssistantDeltaKind::ThinkingStart, partial, index, {}, std::nullopt});
            if (!emitted) return emitted;
            std::get<ThinkingContent>(partial.content.back()).thinking = thinking->thinking;
            emitted = sink(AssistantDelta{
                AssistantDeltaKind::ThinkingDelta, partial, index, thinking->thinking, std::nullopt});
            if (!emitted) return emitted;
            emitted = sink(AssistantDelta{AssistantDeltaKind::ThinkingEnd, partial, index, {}, std::nullopt});
        } else {
            const auto& call = std::get<ToolCall>(block);
            partial.content.emplace_back(call);
            emitted = sink(AssistantDelta{AssistantDeltaKind::ToolCallStart, partial, index, {}, call});
            if (!emitted) return emitted;
            emitted = sink(AssistantDelta{AssistantDeltaKind::ToolCallEnd, partial, index, {}, call});
        }
        if (!emitted) return emitted;
    }
    return Result<void>::success();
}

}  // namespace

JsonValue openai_chat_request(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions& options) {
    JsonValue::Array messages;
    if (!context.system_prompt.empty()) messages.emplace_back(JsonValue::Object{
        {"role", "system"}, {"content", context.system_prompt}});
    for (const auto& message : context.messages) messages.push_back(openai_message(message));
    JsonValue::Object request{
        {"model", model.id}, {"messages", std::move(messages)},
        {"stream", true}, {"max_tokens", model.max_tokens},
        {"stream_options", JsonValue::Object{{"include_usage", true}}},
    };
    if (!context.tools.empty()) {
        JsonValue::Array tools;
        for (const auto& tool : context.tools) tools.emplace_back(JsonValue::Object{
            {"type", "function"}, {"function", JsonValue::Object{
                {"name", tool.name}, {"description", tool.description}, {"parameters", tool.parameters},
            }},
        });
        request["tools"] = std::move(tools);
    }
    if (options.reasoning && *options.reasoning != ThinkingLevel::Off) {
        request["reasoning_effort"] = std::string(to_string(*options.reasoning));
    }
    return request;
}

Result<AssistantMessage> parse_openai_chat_response(const JsonValue& response, const ModelDescriptor& model) {
    if (!response.is_object()) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::ModelProtocol, "invalid_openai_response", "OpenAI response must be an object"));
    if (const auto* error = response.find("error"); error != nullptr && !error->is_null()) {
        return Result<AssistantMessage>::failure(make_error(
            ErrorCategory::ModelProtocol, "openai_error", dump_json(*error)));
    }
    const auto* choices = response.find("choices");
    if (choices == nullptr || !choices->is_array() || choices->as_array().empty()) {
        return Result<AssistantMessage>::failure(make_error(
            ErrorCategory::ModelProtocol, "missing_choices", "OpenAI response has no choices"));
    }
    const auto& choice = choices->as_array().front();
    const auto* message = choice.is_object() ? choice.find("message") : nullptr;
    if (message == nullptr || !message->is_object()) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::ModelProtocol, "missing_message", "OpenAI choice has no assistant message"));
    AssistantMessage result;
    result.api = model.api;
    result.provider = model.provider;
    result.model = model.id;
    result.usage = openai_usage(response.find("usage"));
    result.timestamp_ms = unix_time_ms();
    if (const auto* content = message->find("content"); content != nullptr && content->is_string() &&
        !content->as_string().empty()) result.content.emplace_back(TextContent{content->as_string()});
    if (const auto* reasoning = message->find("reasoning_content"); reasoning != nullptr && reasoning->is_string() &&
        !reasoning->as_string().empty()) result.content.emplace_back(ThinkingContent{reasoning->as_string()});
    if (const auto* calls = message->find("tool_calls"); calls != nullptr && calls->is_array()) {
        for (const auto& raw : calls->as_array()) {
            const auto* function = raw.is_object() ? raw.find("function") : nullptr;
            if (function == nullptr || !function->is_object()) continue;
            const auto id = raw.find("id") ? raw.find("id")->string_or() : "";
            const auto name = function->find("name") ? function->find("name")->string_or() : "";
            JsonValue::Object arguments;
            if (const auto* encoded = function->find("arguments"); encoded != nullptr && encoded->is_string()) {
                auto parsed = parse_json(encoded->as_string());
                if (!parsed || !parsed.value().is_object()) return Result<AssistantMessage>::failure(make_error(
                    ErrorCategory::ModelProtocol, "invalid_tool_arguments",
                    "OpenAI returned invalid JSON tool arguments for " + name));
                arguments = parsed.value().as_object();
            }
            result.content.emplace_back(ToolCall{id, name, std::move(arguments)});
        }
    }
    const auto reason = choice.find("finish_reason") ? choice.find("finish_reason")->string_or() : "stop";
    if (reason == "length") result.stop_reason = StopReason::Length;
    else if (reason == "tool_calls" || reason == "function_call") result.stop_reason = StopReason::ToolUse;
    else if (reason == "content_filter") result.stop_reason = StopReason::Error;
    else result.stop_reason = StopReason::Stop;
    return Result<AssistantMessage>::success(std::move(result));
}

JsonValue anthropic_messages_request(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions& options) {
    JsonValue::Array messages;
    bool previous_was_tool_result = false;
    for (const auto& message : context.messages) {
        auto encoded = anthropic_message(message);
        const bool is_tool_result = std::holds_alternative<ToolResultMessage>(message);
        // Anthropic requires all results for a tool-call batch in the single
        // user message immediately following the assistant's tool_use blocks.
        if (is_tool_result && previous_was_tool_result) {
            auto& content = messages.back()["content"].as_array();
            for (auto& block : encoded["content"].as_array()) {
                content.push_back(std::move(block));
            }
        } else {
            messages.push_back(std::move(encoded));
        }
        previous_was_tool_result = is_tool_result;
    }
    JsonValue::Object request{
        {"model", model.id}, {"max_tokens", model.max_tokens},
        {"messages", std::move(messages)}, {"stream", true},
    };
    if (!context.system_prompt.empty()) request["system"] = context.system_prompt;
    if (!context.tools.empty()) {
        JsonValue::Array tools;
        for (const auto& tool : context.tools) tools.emplace_back(JsonValue::Object{
            {"name", tool.name}, {"description", tool.description}, {"input_schema", tool.parameters},
        });
        request["tools"] = std::move(tools);
    }
    if (options.reasoning && *options.reasoning != ThinkingLevel::Off) {
        std::int64_t budget = 1'024;
        if (*options.reasoning == ThinkingLevel::High) budget = 8'192;
        else if (*options.reasoning == ThinkingLevel::Medium) budget = 4'096;
        else if (*options.reasoning == ThinkingLevel::Low) budget = 2'048;
        request["thinking"] = JsonValue::Object{{"type", "enabled"}, {"budget_tokens", budget}};
    }
    return request;
}

Result<AssistantMessage> parse_anthropic_messages_response(const JsonValue& response, const ModelDescriptor& model) {
    if (!response.is_object()) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::ModelProtocol, "invalid_anthropic_response", "Anthropic response must be an object"));
    if (const auto* error = response.find("error"); error != nullptr && !error->is_null()) {
        return Result<AssistantMessage>::failure(make_error(
            ErrorCategory::ModelProtocol, "anthropic_error", dump_json(*error)));
    }
    const auto* content = response.find("content");
    if (content == nullptr || !content->is_array()) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::ModelProtocol, "missing_content", "Anthropic response has no content"));
    AssistantMessage result;
    result.api = model.api;
    result.provider = model.provider;
    result.model = model.id;
    result.usage = anthropic_usage(response.find("usage"));
    result.timestamp_ms = unix_time_ms();
    for (const auto& block : content->as_array()) {
        if (!block.is_object()) continue;
        const auto type = block.find("type") ? block.find("type")->string_or() : "";
        if (type == "text") result.content.emplace_back(TextContent{
            block.find("text") ? block.find("text")->string_or() : ""});
        else if (type == "thinking") result.content.emplace_back(ThinkingContent{
            block.find("thinking") ? block.find("thinking")->string_or() : ""});
        else if (type == "tool_use") {
            JsonValue::Object input;
            if (const auto* raw = block.find("input"); raw != nullptr && raw->is_object()) input = raw->as_object();
            result.content.emplace_back(ToolCall{
                block.find("id") ? block.find("id")->string_or() : "",
                block.find("name") ? block.find("name")->string_or() : "", std::move(input)});
        }
    }
    const auto reason = response.find("stop_reason") ? response.find("stop_reason")->string_or() : "end_turn";
    if (reason == "max_tokens") result.stop_reason = StopReason::Length;
    else if (reason == "tool_use") result.stop_reason = StopReason::ToolUse;
    else result.stop_reason = StopReason::Stop;
    return Result<AssistantMessage>::success(std::move(result));
}

HttpModelProvider::HttpModelProvider(HttpProviderOptions options, std::shared_ptr<IHttpClient> http)
    : options_(std::move(options)), http_(std::move(http)) {}

std::string_view HttpModelProvider::id() const noexcept { return options_.id; }

Result<AssistantMessage> HttpModelProvider::stream(
    const ModelDescriptor& model,
    const Context& context,
    const StreamOptions& stream_options,
    const AssistantDeltaSink& sink,
    std::stop_token stop_token) {
    if (!http_) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::Configuration, "missing_http_client", "HTTP provider has no client"));
    const auto request = options_.protocol == HttpProviderProtocol::OpenAIChatCompletions
        ? openai_chat_request(model, context, stream_options)
        : anthropic_messages_request(model, context, stream_options);
    auto headers = options_.headers;
    headers["Content-Type"] = "application/json";
    headers["Accept"] = "text/event-stream";
    const auto key = stream_options.api_key.value_or(options_.api_key);
    if (options_.protocol == HttpProviderProtocol::AnthropicMessages) {
        if (!key.empty()) headers["x-api-key"] = key;
        if (!headers.contains("anthropic-version")) headers["anthropic-version"] = "2023-06-01";
    } else if (!key.empty()) {
        headers["Authorization"] = "Bearer " + key;
    }

    enum class ResponseMode { Unknown, EventStream, Json };
    const auto protocol = options_.protocol == HttpProviderProtocol::OpenAIChatCompletions
        ? HttpStreamProtocol::OpenAI
        : HttpStreamProtocol::Anthropic;
    const auto dispatch_events = [](HttpAssistantStream& stream, Result<std::vector<SseEvent>> events) {
        if (!events) return Result<void>::failure(events.error());
        for (const auto& event : events.value()) {
            auto consumed = stream.consume(event);
            if (!consumed) return consumed;
        }
        return Result<void>::success();
    };

    Result<HttpResponse> response = Result<HttpResponse>::failure(make_error(
        ErrorCategory::ModelTransport, "not_attempted", "request was not attempted"));
    const auto attempts = std::max<std::size_t>(1, stream_options.max_retries + 1);
    for (std::size_t attempt = 0; attempt < attempts; ++attempt) {
        if (stop_token.stop_requested()) return Result<AssistantMessage>::failure(make_error(
            ErrorCategory::ModelTransport, "aborted", "Operation aborted"));

        HttpAssistantStream stream(protocol, model, sink);
        SseDecoder decoder;
        ResponseMode mode = ResponseMode::Unknown;
        std::string undecided;
        std::string response_body;
        int response_status = 0;

        const auto consume_chunk = [&](std::string_view chunk) -> Result<void> {
            response_body.append(chunk);
            if (response_status >= 400 || mode == ResponseMode::Json) {
                return Result<void>::success();
            }
            if (mode == ResponseMode::EventStream) {
                return dispatch_events(stream, decoder.push(chunk));
            }

            undecided.append(chunk);
            const auto first = undecided.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) return Result<void>::success();
            const char lead = undecided[first];
            if (lead == '{' || lead == '[') {
                mode = ResponseMode::Json;
                undecided.clear();
                return Result<void>::success();
            }
            const auto candidate = std::string_view(undecided).substr(first);
            if (candidate.size() < 5 && candidate.find('\n') == std::string_view::npos) {
                return Result<void>::success();
            }
            mode = ResponseMode::EventStream;
            auto pending = std::move(undecided);
            undecided.clear();
            return dispatch_events(stream, decoder.push(pending));
        };

        HttpStreamCallbacks callbacks;
        callbacks.on_headers = [&](
            int status,
            const std::map<std::string, std::string, std::less<>>& response_headers) -> Result<void> {
            response_status = status;
            for (const auto& [raw_name, raw_value] : response_headers) {
                auto name = raw_name;
                auto value = raw_value;
                std::transform(name.begin(), name.end(), name.begin(), [](unsigned char character) {
                    return static_cast<char>(std::tolower(character));
                });
                std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
                    return static_cast<char>(std::tolower(character));
                });
                if (name != "content-type") continue;
                if (value.find("text/event-stream") != std::string::npos) {
                    mode = ResponseMode::EventStream;
                } else if (value.find("json") != std::string::npos) {
                    mode = ResponseMode::Json;
                }
            }
            return Result<void>::success();
        };
        callbacks.on_chunk = consume_chunk;

        response = http_->post_stream(endpoint(options_.base_url, options_.protocol), headers,
            dump_json(request), options_.timeout, callbacks, stop_token);
        const bool started_stream = stream.saw_event();
        const bool retryable_status = response &&
            (response.value().status == 429 || response.value().status >= 500);
        if (response && !retryable_status) {
            if (response.value().status >= 400) return Result<AssistantMessage>::failure(make_error(
                ErrorCategory::ModelTransport, "http_error",
                "Provider request failed with HTTP " + std::to_string(response.value().status) + ": " +
                    response_body,
                response.value().status == 429 || response.value().status >= 500));

            if (mode == ResponseMode::EventStream) {
                auto finished_decoder = dispatch_events(stream, decoder.finish());
                if (!finished_decoder) return Result<AssistantMessage>::failure(finished_decoder.error());
                return stream.finish();
            }

            auto parsed = parse_json(response_body);
            if (!parsed) return Result<AssistantMessage>::failure(parsed.error());
            auto output = options_.protocol == HttpProviderProtocol::OpenAIChatCompletions
                ? parse_openai_chat_response(parsed.value(), model)
                : parse_anthropic_messages_response(parsed.value(), model);
            if (!output) return output;
            auto emitted = emit_complete(output.value(), sink);
            if (!emitted) return Result<AssistantMessage>::failure(emitted.error());
            return output;
        }
        if (!response && started_stream) return Result<AssistantMessage>::failure(response.error());
        if (attempt + 1 < attempts) {
            const auto delay = std::min<std::uint64_t>(
                stream_options.max_retry_delay_ms, 250ULL << std::min<std::size_t>(attempt, 8));
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
    }
    if (!response) return Result<AssistantMessage>::failure(response.error());
    if (response.value().status >= 400) return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::ModelTransport, "http_error",
        "Provider request failed with HTTP " + std::to_string(response.value().status) + ": " +
            response.value().body,
        response.value().status == 429 || response.value().status >= 500));
    return Result<AssistantMessage>::failure(make_error(
        ErrorCategory::Internal, "unreachable_provider_state", "Provider request ended without a response."));
}

}  // namespace runi::ai
