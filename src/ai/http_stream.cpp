#include "runi/ai/http_stream.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <type_traits>
#include <utility>

#include "runi/core/json_codec.hpp"

namespace runi::ai {
namespace {

Result<void> stream_error(std::string code, std::string message) {
    return Result<void>::failure(make_error(
        ErrorCategory::ModelProtocol, std::move(code), std::move(message)));
}

std::uint64_t nonnegative_integer(const JsonValue* value) {
    if (value == nullptr || !value->is_number()) return 0;
    return static_cast<std::uint64_t>(std::max(0.0, value->as_number()));
}

Usage openai_stream_usage(const JsonValue* value) {
    Usage usage;
    if (value == nullptr || !value->is_object()) return usage;
    usage.input = nonnegative_integer(value->find("prompt_tokens"));
    usage.output = nonnegative_integer(value->find("completion_tokens"));
    usage.total_tokens = nonnegative_integer(value->find("total_tokens"));
    if (const auto* details = value->find("prompt_tokens_details"); details && details->is_object()) {
        usage.cache_read = nonnegative_integer(details->find("cached_tokens"));
    }
    return usage;
}

void update_anthropic_usage(Usage& usage, const JsonValue* value) {
    if (value == nullptr || !value->is_object()) return;
    if (value->find("input_tokens")) usage.input = nonnegative_integer(value->find("input_tokens"));
    if (value->find("output_tokens")) usage.output = nonnegative_integer(value->find("output_tokens"));
    if (value->find("cache_read_input_tokens")) {
        usage.cache_read = nonnegative_integer(value->find("cache_read_input_tokens"));
    }
    if (value->find("cache_creation_input_tokens")) {
        usage.cache_write = nonnegative_integer(value->find("cache_creation_input_tokens"));
    }
    usage.total_tokens = usage.input + usage.output + usage.cache_read + usage.cache_write;
}

class OpenAIAssembler {
public:
    OpenAIAssembler(ModelDescriptor model, AssistantDeltaSink sink)
        : sink_(std::move(sink)) {
        output_.api = std::move(model.api);
        output_.provider = std::move(model.provider);
        output_.model = std::move(model.id);
        output_.timestamp_ms = unix_time_ms();
    }

    Result<void> consume(const SseEvent& event) {
        saw_event_ = true;
        if (event.data == "[DONE]") return finalize();
        auto parsed = parse_json(event.data);
        if (!parsed) return Result<void>::failure(parsed.error());
        const auto& value = parsed.value();
        if (!value.is_object()) return stream_error("invalid_openai_sse", "OpenAI SSE data must be an object.");
        if (const auto* error = value.find("error"); error && !error->is_null()) {
            return stream_error("openai_stream_error", dump_json(*error));
        }
        auto started = ensure_started();
        if (!started) return started;
        if (const auto* usage = value.find("usage")) output_.usage = openai_stream_usage(usage);
        const auto* choices = value.find("choices");
        if (choices == nullptr || !choices->is_array() || choices->as_array().empty()) {
            return Result<void>::success();
        }
        const auto& choice = choices->as_array().front();
        if (!choice.is_object()) return stream_error("invalid_openai_sse", "OpenAI stream choice must be an object.");
        const auto* delta = choice.find("delta");
        if (delta && delta->is_object()) {
            if (const auto* content = delta->find("content"); content && content->is_string() && !content->as_string().empty()) {
                auto emitted = append_text(content->as_string());
                if (!emitted) return emitted;
            }
            if (const auto* reasoning = delta->find("reasoning_content");
                reasoning && reasoning->is_string() && !reasoning->as_string().empty()) {
                auto emitted = append_thinking(reasoning->as_string());
                if (!emitted) return emitted;
            }
            if (const auto* calls = delta->find("tool_calls"); calls && calls->is_array()) {
                for (const auto& raw : calls->as_array()) {
                    auto emitted = append_tool(raw);
                    if (!emitted) return emitted;
                }
            }
        }
        if (const auto* reason = choice.find("finish_reason"); reason && reason->is_string() && !reason->as_string().empty()) {
            const auto text = reason->as_string();
            if (text == "length") output_.stop_reason = StopReason::Length;
            else if (text == "tool_calls" || text == "function_call") output_.stop_reason = StopReason::ToolUse;
            else if (text == "content_filter") output_.stop_reason = StopReason::Error;
            else output_.stop_reason = StopReason::Stop;
            return finalize();
        }
        return Result<void>::success();
    }

    Result<AssistantMessage> finish() {
        auto finalized = finalize();
        if (!finalized) return Result<AssistantMessage>::failure(finalized.error());
        return Result<AssistantMessage>::success(output_);
    }

    bool saw_event() const noexcept { return saw_event_; }

private:
    struct ToolState {
        std::size_t content_index{0};
        std::string id;
        std::string name;
        std::string arguments;
        bool ended{false};
    };

    Result<void> ensure_started() {
        if (started_) return Result<void>::success();
        started_ = true;
        return emit(AssistantDeltaKind::Start, 0, {});
    }

    Result<void> emit(
        AssistantDeltaKind kind,
        std::size_t content_index,
        std::string delta,
        std::optional<ToolCall> call = std::nullopt) {
        if (!sink_) return Result<void>::success();
        return sink_(AssistantDelta{kind, output_, content_index, std::move(delta), std::move(call)});
    }

    Result<void> append_text(std::string delta) {
        if (!text_index_) {
            text_index_ = output_.content.size();
            output_.content.emplace_back(TextContent{});
            auto emitted = emit(AssistantDeltaKind::TextStart, *text_index_, {});
            if (!emitted) return emitted;
        }
        std::get<TextContent>(output_.content[*text_index_]).text += delta;
        return emit(AssistantDeltaKind::TextDelta, *text_index_, std::move(delta));
    }

    Result<void> append_thinking(std::string delta) {
        if (!thinking_index_) {
            thinking_index_ = output_.content.size();
            output_.content.emplace_back(ThinkingContent{});
            auto emitted = emit(AssistantDeltaKind::ThinkingStart, *thinking_index_, {});
            if (!emitted) return emitted;
        }
        std::get<ThinkingContent>(output_.content[*thinking_index_]).thinking += delta;
        return emit(AssistantDeltaKind::ThinkingDelta, *thinking_index_, std::move(delta));
    }

    Result<void> append_tool(const JsonValue& raw) {
        if (!raw.is_object()) return stream_error("invalid_openai_tool_delta", "Tool delta must be an object.");
        const auto index_value = raw.find("index") ? raw.find("index")->integer_or(-1) : -1;
        if (index_value < 0) return stream_error("invalid_openai_tool_delta", "Tool delta index is missing.");
        const auto index = static_cast<std::size_t>(index_value);
        auto iterator = tools_.find(index);
        if (iterator == tools_.end()) {
            ToolState state;
            state.content_index = output_.content.size();
            output_.content.emplace_back(ToolCall{state.id, state.name, {}});
            iterator = tools_.emplace(index, std::move(state)).first;
            auto emitted = emit(AssistantDeltaKind::ToolCallStart, iterator->second.content_index, {},
                std::get<ToolCall>(output_.content[iterator->second.content_index]));
            if (!emitted) return emitted;
        }
        auto& state = iterator->second;
        if (const auto* id = raw.find("id"); id && id->is_string()) state.id += id->as_string();
        std::string argument_delta;
        if (const auto* function = raw.find("function"); function && function->is_object()) {
            if (const auto* name = function->find("name"); name && name->is_string()) state.name += name->as_string();
            if (const auto* arguments = function->find("arguments"); arguments && arguments->is_string()) {
                argument_delta = arguments->as_string();
                state.arguments += argument_delta;
            }
        }
        auto& call = std::get<ToolCall>(output_.content[state.content_index]);
        call.id = state.id;
        call.name = state.name;
        if (!argument_delta.empty()) {
            return emit(AssistantDeltaKind::ToolCallDelta, state.content_index,
                std::move(argument_delta), call);
        }
        return Result<void>::success();
    }

    Result<void> finalize() {
        if (finalized_) return Result<void>::success();
        auto started = ensure_started();
        if (!started) return started;
        if (text_index_) {
            auto emitted = emit(AssistantDeltaKind::TextEnd, *text_index_, {});
            if (!emitted) return emitted;
        }
        if (thinking_index_) {
            auto emitted = emit(AssistantDeltaKind::ThinkingEnd, *thinking_index_, {});
            if (!emitted) return emitted;
        }
        for (auto& [index, state] : tools_) {
            static_cast<void>(index);
            if (state.ended) continue;
            JsonValue::Object arguments;
            if (!state.arguments.empty()) {
                auto parsed = parse_json(state.arguments);
                if (!parsed || !parsed.value().is_object()) {
                    return stream_error("invalid_streamed_tool_arguments",
                        "OpenAI streamed invalid JSON tool arguments for " + state.name + ".");
                }
                arguments = parsed.value().as_object();
            }
            auto& call = std::get<ToolCall>(output_.content[state.content_index]);
            call = ToolCall{state.id, state.name, std::move(arguments)};
            state.ended = true;
            auto emitted = emit(AssistantDeltaKind::ToolCallEnd, state.content_index, {}, call);
            if (!emitted) return emitted;
        }
        if (output_.stop_reason == StopReason::Pending) output_.stop_reason = StopReason::Stop;
        finalized_ = true;
        return Result<void>::success();
    }

    AssistantMessage output_;
    AssistantDeltaSink sink_;
    std::optional<std::size_t> text_index_;
    std::optional<std::size_t> thinking_index_;
    std::map<std::size_t, ToolState> tools_;
    bool started_{false};
    bool finalized_{false};
    bool saw_event_{false};
};

class AnthropicAssembler {
public:
    AnthropicAssembler(ModelDescriptor model, AssistantDeltaSink sink)
        : sink_(std::move(sink)) {
        output_.api = std::move(model.api);
        output_.provider = std::move(model.provider);
        output_.model = std::move(model.id);
        output_.timestamp_ms = unix_time_ms();
    }

    Result<void> consume(const SseEvent& event) {
        saw_event_ = true;
        auto parsed = parse_json(event.data);
        if (!parsed) return Result<void>::failure(parsed.error());
        const auto& value = parsed.value();
        if (!value.is_object()) return stream_error("invalid_anthropic_sse", "Anthropic SSE data must be an object.");
        const auto type = value.find("type") ? value.find("type")->string_or() : event.event;
        if (type == "error") return stream_error("anthropic_stream_error", dump_json(value));
        auto started = ensure_started();
        if (!started) return started;
        if (type == "message_start") {
            const auto* message = value.find("message");
            if (message && message->is_object()) {
                if (const auto* model = message->find("model"); model && model->is_string()) output_.model = model->as_string();
                update_anthropic_usage(output_.usage, message->find("usage"));
            }
            return Result<void>::success();
        }
        if (type == "content_block_start") return start_block(value);
        if (type == "content_block_delta") return delta_block(value);
        if (type == "content_block_stop") return stop_block(value);
        if (type == "message_delta") {
            if (const auto* delta = value.find("delta"); delta && delta->is_object()) {
                const auto reason = delta->find("stop_reason") ? delta->find("stop_reason")->string_or() : "";
                if (reason == "max_tokens") output_.stop_reason = StopReason::Length;
                else if (reason == "tool_use") output_.stop_reason = StopReason::ToolUse;
                else if (!reason.empty()) output_.stop_reason = StopReason::Stop;
            }
            update_anthropic_usage(output_.usage, value.find("usage"));
            return Result<void>::success();
        }
        if (type == "message_stop") return finalize();
        if (type == "ping") return Result<void>::success();
        return stream_error("unknown_anthropic_sse", "Unknown Anthropic stream event: " + type + ".");
    }

    Result<AssistantMessage> finish() {
        auto finalized = finalize();
        if (!finalized) return Result<AssistantMessage>::failure(finalized.error());
        return Result<AssistantMessage>::success(output_);
    }

    bool saw_event() const noexcept { return saw_event_; }

private:
    enum class BlockKind { Text, Thinking, Tool };
    struct BlockState {
        BlockKind kind{BlockKind::Text};
        std::string tool_json;
        JsonValue::Object initial_input;
        bool ended{false};
    };

    Result<void> ensure_started() {
        if (started_) return Result<void>::success();
        started_ = true;
        if (!sink_) return Result<void>::success();
        return sink_(AssistantDelta{AssistantDeltaKind::Start, output_, 0, {}, std::nullopt});
    }

    Result<void> emit(
        AssistantDeltaKind kind,
        std::size_t index,
        std::string delta,
        std::optional<ToolCall> call = std::nullopt) {
        if (!sink_) return Result<void>::success();
        return sink_(AssistantDelta{kind, output_, index, std::move(delta), std::move(call)});
    }

    Result<std::size_t> event_index(const JsonValue& value) {
        const auto raw = value.find("index") ? value.find("index")->integer_or(-1) : -1;
        if (raw < 0) return Result<std::size_t>::failure(make_error(
            ErrorCategory::ModelProtocol, "invalid_anthropic_index", "Anthropic content index is missing."));
        return Result<std::size_t>::success(static_cast<std::size_t>(raw));
    }

    Result<void> start_block(const JsonValue& value) {
        auto index = event_index(value);
        if (!index) return Result<void>::failure(index.error());
        if (index.value() != blocks_.size()) return stream_error(
            "invalid_anthropic_index", "Anthropic content blocks must start in source order.");
        const auto* block = value.find("content_block");
        if (block == nullptr || !block->is_object()) return stream_error(
            "invalid_anthropic_block", "Anthropic content_block_start has no block.");
        const auto type = block->find("type") ? block->find("type")->string_or() : "";
        BlockState state;
        if (type == "text") {
            state.kind = BlockKind::Text;
            output_.content.emplace_back(TextContent{
                block->find("text") ? block->find("text")->string_or() : ""});
            blocks_.push_back(std::move(state));
            return emit(AssistantDeltaKind::TextStart, index.value(), {});
        }
        if (type == "thinking") {
            state.kind = BlockKind::Thinking;
            output_.content.emplace_back(ThinkingContent{
                block->find("thinking") ? block->find("thinking")->string_or() : ""});
            blocks_.push_back(std::move(state));
            return emit(AssistantDeltaKind::ThinkingStart, index.value(), {});
        }
        if (type == "tool_use") {
            state.kind = BlockKind::Tool;
            if (const auto* input = block->find("input"); input && input->is_object()) state.initial_input = input->as_object();
            ToolCall call{
                block->find("id") ? block->find("id")->string_or() : "",
                block->find("name") ? block->find("name")->string_or() : "", {}};
            output_.content.emplace_back(call);
            blocks_.push_back(std::move(state));
            return emit(AssistantDeltaKind::ToolCallStart, index.value(), {}, std::move(call));
        }
        return stream_error("invalid_anthropic_block", "Unknown Anthropic content block type: " + type + ".");
    }

    Result<void> delta_block(const JsonValue& value) {
        auto index = event_index(value);
        if (!index) return Result<void>::failure(index.error());
        if (index.value() >= blocks_.size()) return stream_error(
            "invalid_anthropic_index", "Anthropic delta references an unknown block.");
        const auto* delta = value.find("delta");
        if (delta == nullptr || !delta->is_object()) return stream_error(
            "invalid_anthropic_delta", "Anthropic content delta is missing.");
        const auto type = delta->find("type") ? delta->find("type")->string_or() : "";
        auto& block = blocks_[index.value()];
        if (type == "text_delta" && block.kind == BlockKind::Text) {
            auto text = delta->find("text") ? delta->find("text")->string_or() : "";
            std::get<TextContent>(output_.content[index.value()]).text += text;
            return emit(AssistantDeltaKind::TextDelta, index.value(), std::move(text));
        }
        if (type == "thinking_delta" && block.kind == BlockKind::Thinking) {
            auto thinking = delta->find("thinking") ? delta->find("thinking")->string_or() : "";
            std::get<ThinkingContent>(output_.content[index.value()]).thinking += thinking;
            return emit(AssistantDeltaKind::ThinkingDelta, index.value(), std::move(thinking));
        }
        if (type == "input_json_delta" && block.kind == BlockKind::Tool) {
            auto partial = delta->find("partial_json") ? delta->find("partial_json")->string_or() : "";
            block.tool_json += partial;
            return emit(AssistantDeltaKind::ToolCallDelta, index.value(), std::move(partial),
                std::get<ToolCall>(output_.content[index.value()]));
        }
        if (type == "signature_delta") return Result<void>::success();
        return stream_error("invalid_anthropic_delta", "Delta type does not match its content block.");
    }

    Result<void> stop_block(const JsonValue& value) {
        auto index = event_index(value);
        if (!index) return Result<void>::failure(index.error());
        if (index.value() >= blocks_.size()) return stream_error(
            "invalid_anthropic_index", "Anthropic stop references an unknown block.");
        auto& block = blocks_[index.value()];
        if (block.ended) return Result<void>::success();
        block.ended = true;
        if (block.kind == BlockKind::Text) return emit(AssistantDeltaKind::TextEnd, index.value(), {});
        if (block.kind == BlockKind::Thinking) return emit(AssistantDeltaKind::ThinkingEnd, index.value(), {});
        JsonValue::Object arguments = block.initial_input;
        if (!block.tool_json.empty()) {
            auto parsed = parse_json(block.tool_json);
            if (!parsed || !parsed.value().is_object()) return stream_error(
                "invalid_streamed_tool_arguments", "Anthropic streamed invalid JSON tool arguments.");
            arguments = parsed.value().as_object();
        }
        auto& call = std::get<ToolCall>(output_.content[index.value()]);
        call.arguments = std::move(arguments);
        return emit(AssistantDeltaKind::ToolCallEnd, index.value(), {}, call);
    }

    Result<void> finalize() {
        if (finalized_) return Result<void>::success();
        auto started = ensure_started();
        if (!started) return started;
        for (std::size_t index = 0; index < blocks_.size(); ++index) {
            if (!blocks_[index].ended) {
                auto stopped = stop_block(JsonValue::Object{{"index", index}});
                if (!stopped) return stopped;
            }
        }
        if (output_.stop_reason == StopReason::Pending) output_.stop_reason = StopReason::Stop;
        output_.usage.total_tokens = output_.usage.input + output_.usage.output +
            output_.usage.cache_read + output_.usage.cache_write;
        finalized_ = true;
        return Result<void>::success();
    }

    AssistantMessage output_;
    AssistantDeltaSink sink_;
    std::vector<BlockState> blocks_;
    bool started_{false};
    bool finalized_{false};
    bool saw_event_{false};
};

}  // namespace

struct HttpAssistantStream::Impl {
    using Assembler = std::variant<OpenAIAssembler, AnthropicAssembler>;
    Impl(HttpStreamProtocol protocol, ModelDescriptor model, AssistantDeltaSink sink)
        : assembler(protocol == HttpStreamProtocol::OpenAI
              ? Assembler(OpenAIAssembler(std::move(model), std::move(sink)))
              : Assembler(AnthropicAssembler(std::move(model), std::move(sink)))) {}
    Assembler assembler;
};

HttpAssistantStream::HttpAssistantStream(
    HttpStreamProtocol protocol,
    ModelDescriptor model,
    AssistantDeltaSink sink)
    : impl_(std::make_unique<Impl>(protocol, std::move(model), std::move(sink))) {}

HttpAssistantStream::~HttpAssistantStream() = default;
HttpAssistantStream::HttpAssistantStream(HttpAssistantStream&&) noexcept = default;
HttpAssistantStream& HttpAssistantStream::operator=(HttpAssistantStream&&) noexcept = default;

Result<void> HttpAssistantStream::consume(const SseEvent& event) {
    return std::visit([&](auto& assembler) { return assembler.consume(event); }, impl_->assembler);
}

Result<AssistantMessage> HttpAssistantStream::finish() {
    return std::visit([](auto& assembler) { return assembler.finish(); }, impl_->assembler);
}

bool HttpAssistantStream::saw_event() const noexcept {
    return std::visit([](const auto& assembler) { return assembler.saw_event(); }, impl_->assembler);
}

}  // namespace runi::ai
