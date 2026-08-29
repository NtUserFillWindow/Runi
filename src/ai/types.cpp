#include "runi/ai/types.hpp"

#include <chrono>
#include <limits>
#include <type_traits>

#include "runi/core/error.hpp"

namespace runi::ai {
namespace {

JsonValue content_to_json(const UserContent& content) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, TextContent>) {
            return JsonValue::Object{{"type", "text"}, {"text", value.text}};
        } else {
            return JsonValue::Object{{"type", "image"}, {"data", value.data}, {"mimeType", value.mime_type}};
        }
    }, content);
}

JsonValue content_to_json(const AssistantContent& content) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, TextContent>) {
            return JsonValue::Object{{"type", "text"}, {"text", value.text}};
        } else if constexpr (std::is_same_v<T, ThinkingContent>) {
            return JsonValue::Object{{"type", "thinking"}, {"thinking", value.thinking}};
        } else {
            return JsonValue::Object{
                {"type", "toolCall"},
                {"id", value.id},
                {"name", value.name},
                {"arguments", JsonValue(value.arguments)},
            };
        }
    }, content);
}

JsonValue::Array user_content_json(const std::vector<UserContent>& content) {
    JsonValue::Array result;
    result.reserve(content.size());
    for (const auto& item : content) result.push_back(content_to_json(item));
    return result;
}

JsonValue::Array tool_content_json(const std::vector<ToolContent>& content) {
    JsonValue::Array result;
    result.reserve(content.size());
    for (const auto& item : content) result.push_back(content_to_json(item));
    return result;
}

JsonValue::Array assistant_content_json(const std::vector<AssistantContent>& content) {
    JsonValue::Array result;
    result.reserve(content.size());
    for (const auto& item : content) result.push_back(content_to_json(item));
    return result;
}

Result<std::vector<UserContent>> parse_user_content(const JsonValue& value) {
    if (!value.is_array()) {
        if (value.is_string()) {
            return Result<std::vector<UserContent>>::success({TextContent{value.as_string()}});
        }
        return Result<std::vector<UserContent>>::failure(make_error(
            ErrorCategory::Parse, "invalid_user_content", "user content must be a string or array"));
    }
    std::vector<UserContent> result;
    for (const auto& item : value.as_array()) {
        if (!item.is_object() || item.find("type") == nullptr || !item.find("type")->is_string()) {
            return Result<std::vector<UserContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_content", "message content requires a type"));
        }
        const auto type = item.find("type")->as_string();
        if (type == "text") {
            const auto* text = item.find("text");
            if (text == nullptr || !text->is_string()) {
                return Result<std::vector<UserContent>>::failure(make_error(
                    ErrorCategory::Parse, "invalid_text_content", "text content requires text"));
            }
            result.emplace_back(TextContent{text->as_string()});
        } else if (type == "image") {
            const auto* data = item.find("data");
            const auto* mime = item.find("mimeType");
            if (data == nullptr || mime == nullptr || !data->is_string() || !mime->is_string()) {
                return Result<std::vector<UserContent>>::failure(make_error(
                    ErrorCategory::Parse, "invalid_image_content", "image content requires data and mimeType"));
            }
            result.emplace_back(ImageContent{data->as_string(), mime->as_string()});
        } else {
            return Result<std::vector<UserContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_user_content_type", "unsupported user content type"));
        }
    }
    return Result<std::vector<UserContent>>::success(std::move(result));
}

Result<std::vector<AssistantContent>> parse_assistant_content(const JsonValue& value) {
    if (!value.is_array()) return Result<std::vector<AssistantContent>>::failure(make_error(
        ErrorCategory::Parse, "invalid_assistant_content", "assistant content must be an array"));
    std::vector<AssistantContent> result;
    for (const auto& item : value.as_array()) {
        if (!item.is_object() || item.find("type") == nullptr || !item.find("type")->is_string()) {
            return Result<std::vector<AssistantContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_content", "message content requires a type"));
        }
        const auto type = item.find("type")->as_string();
        if (type == "text") {
            const auto* text = item.find("text");
            if (text == nullptr || !text->is_string()) return Result<std::vector<AssistantContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_text_content", "text content requires text"));
            result.emplace_back(TextContent{text->as_string()});
        } else if (type == "thinking") {
            const auto* thinking = item.find("thinking");
            if (thinking == nullptr || !thinking->is_string()) return Result<std::vector<AssistantContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_thinking_content", "thinking content requires thinking"));
            result.emplace_back(ThinkingContent{thinking->as_string()});
        } else if (type == "toolCall") {
            const auto* id = item.find("id");
            const auto* name = item.find("name");
            const auto* arguments = item.find("arguments");
            if (id == nullptr || name == nullptr || arguments == nullptr ||
                !id->is_string() || !name->is_string() || !arguments->is_object()) {
                return Result<std::vector<AssistantContent>>::failure(make_error(
                    ErrorCategory::Parse, "invalid_tool_call", "toolCall requires id, name and object arguments"));
            }
            result.emplace_back(ToolCall{id->as_string(), name->as_string(), arguments->as_object()});
        } else {
            return Result<std::vector<AssistantContent>>::failure(make_error(
                ErrorCategory::Parse, "invalid_assistant_content_type", "unsupported assistant content type"));
        }
    }
    return Result<std::vector<AssistantContent>>::success(std::move(result));
}

Result<std::vector<ToolContent>> parse_tool_content(const JsonValue& value) {
    const auto parsed = parse_user_content(value);
    if (!parsed) return Result<std::vector<ToolContent>>::failure(parsed.error());
    std::vector<ToolContent> result;
    result.reserve(parsed.value().size());
    for (const auto& item : parsed.value()) {
        std::visit([&](const auto& content) { result.emplace_back(content); }, item);
    }
    return Result<std::vector<ToolContent>>::success(std::move(result));
}

Usage usage_from_json(const JsonValue* value) {
    Usage result;
    if (value == nullptr || !value->is_object()) return result;
    const auto get_u64 = [&](std::string_view key) -> std::uint64_t {
        const auto* field = value->find(key);
        if (field == nullptr || !field->is_integer() || field->integer_or() < 0) return 0;
        return static_cast<std::uint64_t>(field->integer_or());
    };
    result.input = get_u64("input");
    result.output = get_u64("output");
    result.cache_read = get_u64("cacheRead");
    result.cache_write = get_u64("cacheWrite");
    result.total_tokens = get_u64("totalTokens");
    if (const auto* cost = value->find("cost"); cost != nullptr && cost->is_object()) {
        const auto number = [&](std::string_view key) {
            const auto* field = cost->find(key);
            return field != nullptr && field->is_number() ? field->as_number() : 0.0;
        };
        result.cost = Cost{number("input"), number("output"), number("cacheRead"), number("cacheWrite"), number("total")};
    }
    return result;
}

std::optional<StopReason> parse_stop_reason(std::string_view value) {
    if (value == "pending") return StopReason::Pending;
    if (value == "stop") return StopReason::Stop;
    if (value == "length") return StopReason::Length;
    if (value == "toolUse") return StopReason::ToolUse;
    if (value == "error") return StopReason::Error;
    if (value == "aborted") return StopReason::Aborted;
    if (value == "deferred") return StopReason::Deferred;
    return std::nullopt;
}

std::int64_t timestamp_from(const JsonValue& value) {
    const auto* timestamp = value.find("timestamp");
    return timestamp != nullptr && timestamp->is_integer() ? timestamp->integer_or() : 0;
}

}  // namespace

std::int64_t unix_time_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string_view to_string(StopReason reason) noexcept {
    switch (reason) {
        case StopReason::Pending: return "pending";
        case StopReason::Stop: return "stop";
        case StopReason::Length: return "length";
        case StopReason::ToolUse: return "toolUse";
        case StopReason::Error: return "error";
        case StopReason::Aborted: return "aborted";
        case StopReason::Deferred: return "deferred";
    }
    return "error";
}

std::string_view to_string(ThinkingLevel level) noexcept {
    switch (level) {
        case ThinkingLevel::Off: return "off";
        case ThinkingLevel::Minimal: return "minimal";
        case ThinkingLevel::Low: return "low";
        case ThinkingLevel::Medium: return "medium";
        case ThinkingLevel::High: return "high";
        case ThinkingLevel::XHigh: return "xhigh";
        case ThinkingLevel::Max: return "max";
    }
    return "off";
}

std::optional<ThinkingLevel> parse_thinking_level(std::string_view text) noexcept {
    if (text == "off") return ThinkingLevel::Off;
    if (text == "minimal") return ThinkingLevel::Minimal;
    if (text == "low") return ThinkingLevel::Low;
    if (text == "medium") return ThinkingLevel::Medium;
    if (text == "high") return ThinkingLevel::High;
    if (text == "xhigh") return ThinkingLevel::XHigh;
    if (text == "max") return ThinkingLevel::Max;
    return std::nullopt;
}

JsonValue to_json(const Usage& usage) {
    return JsonValue::Object{
        {"input", JsonValue(static_cast<std::int64_t>(usage.input))},
        {"output", JsonValue(static_cast<std::int64_t>(usage.output))},
        {"cacheRead", JsonValue(static_cast<std::int64_t>(usage.cache_read))},
        {"cacheWrite", JsonValue(static_cast<std::int64_t>(usage.cache_write))},
        {"totalTokens", JsonValue(static_cast<std::int64_t>(usage.total_tokens))},
        {"cost", JsonValue::Object{
            {"input", usage.cost.input}, {"output", usage.cost.output},
            {"cacheRead", usage.cost.cache_read}, {"cacheWrite", usage.cost.cache_write},
            {"total", usage.cost.total},
        }},
    };
}

JsonValue to_json(const AgentMessage& message) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserMessage>) {
            return JsonValue::Object{{"role", "user"}, {"content", user_content_json(value.content)}, {"timestamp", value.timestamp_ms}};
        } else if constexpr (std::is_same_v<T, AssistantMessage>) {
            JsonValue::Object object{
                {"role", "assistant"}, {"content", assistant_content_json(value.content)},
                {"api", value.api}, {"provider", value.provider}, {"model", value.model},
                {"usage", to_json(value.usage)}, {"stopReason", std::string(to_string(value.stop_reason))},
                {"timestamp", value.timestamp_ms},
            };
            if (value.error_message) object["errorMessage"] = *value.error_message;
            return object;
        } else if constexpr (std::is_same_v<T, ToolResultMessage>) {
            JsonValue::Object object{
                {"role", "toolResult"}, {"toolCallId", value.tool_call_id}, {"toolName", value.tool_name},
                {"content", tool_content_json(value.content)}, {"details", value.details},
                {"isError", value.is_error}, {"timestamp", value.timestamp_ms},
            };
            if (value.usage) object["usage"] = to_json(*value.usage);
            if (!value.added_tool_names.empty()) {
                JsonValue::Array names;
                for (const auto& name : value.added_tool_names) names.emplace_back(name);
                object["addedToolNames"] = JsonValue(std::move(names));
            }
            return object;
        } else if constexpr (std::is_same_v<T, BashExecutionMessage>) {
            JsonValue::Object object{
                {"role", "bashExecution"}, {"command", value.command}, {"output", value.output},
                {"cancelled", value.cancelled}, {"truncated", value.truncated},
                {"excludeFromContext", value.exclude_from_context}, {"timestamp", value.timestamp_ms},
            };
            object["exitCode"] = value.exit_code ? JsonValue(*value.exit_code) : JsonValue(nullptr);
            if (value.full_output_path) object["fullOutputPath"] = *value.full_output_path;
            return object;
        } else if constexpr (std::is_same_v<T, CustomMessage>) {
            return JsonValue::Object{
                {"role", "custom"}, {"customType", value.custom_type},
                {"content", user_content_json(value.content)}, {"display", value.display},
                {"details", value.details}, {"timestamp", value.timestamp_ms},
            };
        } else if constexpr (std::is_same_v<T, BranchSummaryMessage>) {
            return JsonValue::Object{
                {"role", "branchSummary"}, {"summary", value.summary},
                {"fromId", value.from_id}, {"timestamp", value.timestamp_ms},
            };
        } else {
            return JsonValue::Object{
                {"role", "compactionSummary"}, {"summary", value.summary},
                {"tokensBefore", JsonValue(static_cast<std::int64_t>(value.tokens_before))},
                {"timestamp", value.timestamp_ms},
            };
        }
    }, message);
}

Result<AgentMessage> agent_message_from_json(const JsonValue& value) {
    if (!value.is_object() || value.find("role") == nullptr || !value.find("role")->is_string()) {
        return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "missing_role", "message requires a role"));
    }
    const auto role = value.find("role")->as_string();
    if (role == "user") {
        const auto* content = value.find("content");
        if (content == nullptr) return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "missing_content", "user message requires content"));
        auto parsed = parse_user_content(*content);
        if (!parsed) return Result<AgentMessage>::failure(parsed.error());
        return Result<AgentMessage>::success(UserMessage{std::move(parsed.value()), timestamp_from(value)});
    }
    if (role == "assistant") {
        const auto* content = value.find("content");
        if (content == nullptr) return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "missing_content", "assistant message requires content"));
        auto parsed = parse_assistant_content(*content);
        if (!parsed) return Result<AgentMessage>::failure(parsed.error());
        const auto* stop = value.find("stopReason");
        const auto reason = stop != nullptr && stop->is_string() ? parse_stop_reason(stop->as_string()) : std::nullopt;
        if (!reason) return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "invalid_stop_reason", "assistant message has invalid stopReason"));
        AssistantMessage message;
        message.content = std::move(parsed.value());
        message.api = value.find("api") ? value.find("api")->string_or() : "";
        message.provider = value.find("provider") ? value.find("provider")->string_or() : "";
        message.model = value.find("model") ? value.find("model")->string_or() : "";
        message.usage = usage_from_json(value.find("usage"));
        message.stop_reason = *reason;
        if (const auto* error = value.find("errorMessage"); error != nullptr && error->is_string()) message.error_message = error->as_string();
        message.timestamp_ms = timestamp_from(value);
        return Result<AgentMessage>::success(std::move(message));
    }
    if (role == "toolResult") {
        const auto* content = value.find("content");
        if (content == nullptr) return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "missing_content", "tool result requires content"));
        auto parsed = parse_tool_content(*content);
        if (!parsed) return Result<AgentMessage>::failure(parsed.error());
        ToolResultMessage message;
        message.tool_call_id = value.find("toolCallId") ? value.find("toolCallId")->string_or() : "";
        message.tool_name = value.find("toolName") ? value.find("toolName")->string_or() : "";
        message.content = std::move(parsed.value());
        if (const auto* details = value.find("details")) message.details = *details;
        if (const auto* usage = value.find("usage"); usage != nullptr && usage->is_object()) {
            message.usage = usage_from_json(usage);
        }
        if (const auto* names = value.find("addedToolNames"); names != nullptr && names->is_array()) {
            for (const auto& name : names->as_array()) {
                if (name.is_string()) message.added_tool_names.push_back(name.as_string());
            }
        }
        message.is_error = value.find("isError") ? value.find("isError")->bool_or() : false;
        message.timestamp_ms = timestamp_from(value);
        return Result<AgentMessage>::success(std::move(message));
    }
    if (role == "bashExecution") {
        BashExecutionMessage message;
        message.command = value.find("command") ? value.find("command")->string_or() : "";
        message.output = value.find("output") ? value.find("output")->string_or() : "";
        if (const auto* exit_code = value.find("exitCode"); exit_code != nullptr && exit_code->is_integer()) {
            message.exit_code = static_cast<int>(exit_code->integer_or());
        }
        message.cancelled = value.find("cancelled") ? value.find("cancelled")->bool_or() : false;
        message.truncated = value.find("truncated") ? value.find("truncated")->bool_or() : false;
        if (const auto* path = value.find("fullOutputPath"); path != nullptr && path->is_string()) {
            message.full_output_path = path->as_string();
        }
        message.exclude_from_context = value.find("excludeFromContext")
            ? value.find("excludeFromContext")->bool_or()
            : false;
        message.timestamp_ms = timestamp_from(value);
        return Result<AgentMessage>::success(std::move(message));
    }
    if (role == "custom") {
        const auto* content = value.find("content");
        if (content == nullptr) return Result<AgentMessage>::failure(make_error(
            ErrorCategory::Parse, "missing_content", "custom message requires content"));
        auto parsed = parse_user_content(*content);
        if (!parsed) return Result<AgentMessage>::failure(parsed.error());
        CustomMessage message;
        message.custom_type = value.find("customType") ? value.find("customType")->string_or() : "";
        message.content = std::move(parsed.value());
        message.display = value.find("display") ? value.find("display")->bool_or(true) : true;
        if (const auto* details = value.find("details")) message.details = *details;
        message.timestamp_ms = timestamp_from(value);
        return Result<AgentMessage>::success(std::move(message));
    }
    if (role == "branchSummary" || role == "compactionSummary") {
        const auto summary = value.find("summary") ? value.find("summary")->string_or() : "";
        if (role == "branchSummary") return Result<AgentMessage>::success(BranchSummaryMessage{
            summary, value.find("fromId") ? value.find("fromId")->string_or() : "", timestamp_from(value)});
        const auto before = value.find("tokensBefore") ? value.find("tokensBefore")->integer_or() : 0;
        return Result<AgentMessage>::success(CompactionSummaryMessage{
            summary, static_cast<std::uint64_t>(before < 0 ? 0 : before), timestamp_from(value)});
    }
    return Result<AgentMessage>::failure(make_error(ErrorCategory::Parse, "unsupported_role", "unsupported message role: " + role));
}

std::vector<LlmMessage> default_convert_to_llm(const std::vector<AgentMessage>& messages) {
    std::vector<LlmMessage> result;
    for (const auto& message : messages) {
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, UserMessage> || std::is_same_v<T, AssistantMessage> || std::is_same_v<T, ToolResultMessage>) {
                result.emplace_back(value);
            } else if constexpr (std::is_same_v<T, BashExecutionMessage>) {
                if (value.exclude_from_context) return;
                std::string text = "Ran `" + value.command + "`\n";
                text += value.output.empty() ? "(no output)" : "```\n" + value.output + "\n```";
                if (value.cancelled) text += "\n\n(command cancelled)";
                else if (value.exit_code && *value.exit_code != 0) {
                    text += "\n\nCommand exited with code " + std::to_string(*value.exit_code);
                }
                if (value.truncated && value.full_output_path) {
                    text += "\n\n[Output truncated. Full output: " + *value.full_output_path + "]";
                }
                result.emplace_back(UserMessage{{TextContent{std::move(text)}}, value.timestamp_ms});
            } else if constexpr (std::is_same_v<T, CustomMessage>) {
                result.emplace_back(UserMessage{value.content, value.timestamp_ms});
            } else if constexpr (std::is_same_v<T, BranchSummaryMessage>) {
                result.emplace_back(UserMessage{{TextContent{
                    "The following is a summary of a branch that this conversation came back from:\n\n<summary>\n" +
                    value.summary + "</summary>"}}, value.timestamp_ms});
            } else if constexpr (std::is_same_v<T, CompactionSummaryMessage>) {
                result.emplace_back(UserMessage{{TextContent{
                    "The conversation history before this point was compacted into the following summary:\n\n<summary>\n" +
                    value.summary + "\n</summary>"}}, value.timestamp_ms});
            }
        }, message);
    }
    return result;
}

std::string message_text(const AgentMessage& message) {
    return std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        std::string result;
        if constexpr (std::is_same_v<T, UserMessage>) {
            for (const auto& content : value.content) if (const auto* text = std::get_if<TextContent>(&content)) result += text->text;
        } else if constexpr (std::is_same_v<T, AssistantMessage>) {
            for (const auto& content : value.content) if (const auto* text = std::get_if<TextContent>(&content)) result += text->text;
        } else if constexpr (std::is_same_v<T, ToolResultMessage>) {
            for (const auto& content : value.content) if (const auto* text = std::get_if<TextContent>(&content)) result += text->text;
        } else if constexpr (std::is_same_v<T, BashExecutionMessage>) {
            result = value.output;
        } else if constexpr (std::is_same_v<T, CustomMessage>) {
            for (const auto& content : value.content) if (const auto* text = std::get_if<TextContent>(&content)) result += text->text;
        } else {
            result = value.summary;
        }
        return result;
    }, message);
}

}  // namespace runi::ai
