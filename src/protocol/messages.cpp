#include "runi/protocol/messages.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <set>
#include <string_view>
#include <type_traits>
#include <utility>

#include "runi/core/error.hpp"

namespace runi::protocol {
namespace {

Result<void> invalid(std::string path, std::string message) {
    return Result<void>::failure(make_error(
        ErrorCategory::Validation,
        "protocol_validation",
        std::move(path) + ": " + std::move(message)));
}

bool includes(std::initializer_list<std::string_view> fields, std::string_view field) {
    return std::find(fields.begin(), fields.end(), field) != fields.end();
}

Result<void> exact_object(
    const JsonValue& value,
    std::initializer_list<std::string_view> allowed,
    std::initializer_list<std::string_view> required,
    std::string_view path) {
    if (!value.is_object()) return invalid(std::string(path), "expected object");
    for (const auto& [name, field] : value.as_object()) {
        static_cast<void>(field);
        if (!includes(allowed, name)) {
            return invalid(std::string(path) + "." + name, "unknown property");
        }
    }
    for (const auto name : required) {
        if (!value.contains(name)) {
            return invalid(std::string(path) + "." + std::string(name), "required property is missing");
        }
    }
    return Result<void>::success();
}

Result<std::string> nonempty_string(const JsonValue* value, std::string path) {
    if (value == nullptr || !value->is_string() || value->as_string().empty()) {
        return Result<std::string>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected non-empty string"));
    }
    return Result<std::string>::success(value->as_string());
}

Result<std::string> string_value(const JsonValue* value, std::string path) {
    if (value == nullptr || !value->is_string()) {
        return Result<std::string>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected string"));
    }
    return Result<std::string>::success(value->as_string());
}

Result<std::uint64_t> unsigned_integer(const JsonValue* value, std::string path) {
    if (value == nullptr || !value->is_number()) {
        return Result<std::uint64_t>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected integer"));
    }
    const auto number = value->as_number();
    if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number ||
        number > static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
        return Result<std::uint64_t>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected non-negative integer"));
    }
    return Result<std::uint64_t>::success(static_cast<std::uint64_t>(number));
}

Result<double> nonnegative_number(const JsonValue* value, std::string path) {
    if (value == nullptr || !value->is_number() || !std::isfinite(value->as_number()) || value->as_number() < 0.0) {
        return Result<double>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected non-negative number"));
    }
    return Result<double>::success(value->as_number());
}

Result<bool> bool_value(const JsonValue* value, std::string path) {
    if (value == nullptr || !value->is_bool()) {
        return Result<bool>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::move(path) + ": expected boolean"));
    }
    return Result<bool>::success(value->as_bool());
}

JsonValue uint_json(std::uint64_t value) {
    return JsonValue(static_cast<std::int64_t>(value));
}

Result<ai::ThinkingLevel> parse_thinking(const JsonValue* value, std::string path) {
    const auto text = nonempty_string(value, path);
    if (!text) return Result<ai::ThinkingLevel>::failure(text.error());
    const auto parsed = ai::parse_thinking_level(text.value());
    if (!parsed) return Result<ai::ThinkingLevel>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::move(path) + ": invalid thinking level"));
    return Result<ai::ThinkingLevel>::success(*parsed);
}

Result<SessionPhase> parse_phase(const JsonValue* value, std::string path) {
    const auto text = nonempty_string(value, path);
    if (!text) return Result<SessionPhase>::failure(text.error());
    if (text.value() == "idle") return Result<SessionPhase>::success(SessionPhase::Idle);
    if (text.value() == "turn") return Result<SessionPhase>::success(SessionPhase::Turn);
    if (text.value() == "compaction") return Result<SessionPhase>::success(SessionPhase::Compaction);
    if (text.value() == "branch_summary") return Result<SessionPhase>::success(SessionPhase::BranchSummary);
    if (text.value() == "retry") return Result<SessionPhase>::success(SessionPhase::Retry);
    return Result<SessionPhase>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::move(path) + ": invalid session phase"));
}

Result<ProtocolErrorCode> parse_error_code(const JsonValue* value, std::string path) {
    const auto text = nonempty_string(value, path);
    if (!text) return Result<ProtocolErrorCode>::failure(text.error());
    if (text.value() == "version") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::Version);
    if (text.value() == "busy") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::Busy);
    if (text.value() == "session_locked") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::SessionLocked);
    if (text.value() == "not_found") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::NotFound);
    if (text.value() == "invalid_request") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::InvalidRequest);
    if (text.value() == "not_implemented") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::NotImplemented);
    if (text.value() == "internal_error") return Result<ProtocolErrorCode>::success(ProtocolErrorCode::InternalError);
    return Result<ProtocolErrorCode>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::move(path) + ": invalid protocol error code"));
}

JsonValue model_ref_to_json(const ModelRef& value) {
    return JsonValue::Object{{"provider", value.provider}, {"id", value.id}};
}

Result<ModelRef> model_ref_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value, {"provider", "id"}, {"provider", "id"}, path);
    if (!valid) return Result<ModelRef>::failure(valid.error());
    auto provider = nonempty_string(value.find("provider"), std::string(path) + ".provider");
    if (!provider) return Result<ModelRef>::failure(provider.error());
    auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
    if (!id) return Result<ModelRef>::failure(id.error());
    return Result<ModelRef>::success({std::move(provider.value()), std::move(id.value())});
}

JsonValue metadata_to_json(const SessionMetadata& value) {
    JsonValue::Object result{{"id", value.id}, {"createdAt", uint_json(value.created_at)}};
    if (value.updated_at) result["updatedAt"] = uint_json(*value.updated_at);
    if (value.parent_session_id) result["parentSessionId"] = *value.parent_session_id;
    if (value.session_name) result["sessionName"] = *value.session_name;
    if (value.cwd) result["cwd"] = *value.cwd;
    return result;
}

Result<SessionMetadata> metadata_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value,
        {"id", "createdAt", "updatedAt", "parentSessionId", "sessionName", "cwd"},
        {"id", "createdAt"}, path);
    if (!valid) return Result<SessionMetadata>::failure(valid.error());
    auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
    auto created = unsigned_integer(value.find("createdAt"), std::string(path) + ".createdAt");
    if (!id) return Result<SessionMetadata>::failure(id.error());
    if (!created) return Result<SessionMetadata>::failure(created.error());
    SessionMetadata result;
    result.id = std::move(id.value());
    result.created_at = created.value();
    if (const auto* field = value.find("updatedAt")) {
        auto parsed = unsigned_integer(field, std::string(path) + ".updatedAt");
        if (!parsed) return Result<SessionMetadata>::failure(parsed.error());
        result.updated_at = parsed.value();
    }
    for (const auto& [name, target, require_nonempty] : std::vector<std::tuple<
             std::string_view, std::optional<std::string>*, bool>>{
             {"parentSessionId", &result.parent_session_id, true},
             {"sessionName", &result.session_name, false},
             {"cwd", &result.cwd, true}}) {
        if (const auto* field = value.find(name)) {
            auto parsed = require_nonempty
                ? nonempty_string(field, std::string(path) + "." + std::string(name))
                : string_value(field, std::string(path) + "." + std::string(name));
            if (!parsed) return Result<SessionMetadata>::failure(parsed.error());
            *target = std::move(parsed.value());
        }
    }
    return Result<SessionMetadata>::success(std::move(result));
}

JsonValue model_metadata_to_json(const ModelMetadata& value) {
    JsonValue::Array input;
    for (const auto& item : value.input) input.emplace_back(item);
    JsonValue::Array thinking;
    for (const auto item : value.supported_thinking_levels) {
        thinking.emplace_back(std::string(ai::to_string(item)));
    }
    return JsonValue::Object{
        {"provider", value.provider}, {"id", value.id}, {"name", value.name}, {"api", value.api},
        {"reasoning", value.reasoning}, {"input", std::move(input)},
        {"contextWindow", uint_json(value.context_window)}, {"maxTokens", uint_json(value.max_tokens)},
        {"cost", JsonValue::Object{
            {"input", value.cost.input}, {"output", value.cost.output},
            {"cacheRead", value.cost.cache_read}, {"cacheWrite", value.cost.cache_write}}},
        {"supportedThinkingLevels", std::move(thinking)}, {"authenticated", value.authenticated},
    };
}

Result<ModelMetadata> model_metadata_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value,
        {"provider", "id", "name", "api", "reasoning", "input", "contextWindow", "maxTokens",
         "cost", "supportedThinkingLevels", "authenticated"},
        {"provider", "id", "name", "api", "reasoning", "input", "contextWindow", "maxTokens",
         "cost", "supportedThinkingLevels", "authenticated"}, path);
    if (!valid) return Result<ModelMetadata>::failure(valid.error());
    ModelMetadata result;
    auto provider = nonempty_string(value.find("provider"), std::string(path) + ".provider");
    auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
    auto name = nonempty_string(value.find("name"), std::string(path) + ".name");
    auto api = nonempty_string(value.find("api"), std::string(path) + ".api");
    auto reasoning = bool_value(value.find("reasoning"), std::string(path) + ".reasoning");
    auto context = unsigned_integer(value.find("contextWindow"), std::string(path) + ".contextWindow");
    auto maximum = unsigned_integer(value.find("maxTokens"), std::string(path) + ".maxTokens");
    auto authenticated = bool_value(value.find("authenticated"), std::string(path) + ".authenticated");
    if (!provider) return Result<ModelMetadata>::failure(provider.error());
    if (!id) return Result<ModelMetadata>::failure(id.error());
    if (!name) return Result<ModelMetadata>::failure(name.error());
    if (!api) return Result<ModelMetadata>::failure(api.error());
    if (!reasoning) return Result<ModelMetadata>::failure(reasoning.error());
    if (!context || context.value() == 0) return Result<ModelMetadata>::failure(
        context ? make_error(ErrorCategory::Validation, "protocol_validation",
                      std::string(path) + ".contextWindow: expected positive integer") : context.error());
    if (!maximum || maximum.value() == 0) return Result<ModelMetadata>::failure(
        maximum ? make_error(ErrorCategory::Validation, "protocol_validation",
                      std::string(path) + ".maxTokens: expected positive integer") : maximum.error());
    if (!authenticated) return Result<ModelMetadata>::failure(authenticated.error());
    result.provider = std::move(provider.value());
    result.id = std::move(id.value());
    result.name = std::move(name.value());
    result.api = std::move(api.value());
    result.reasoning = reasoning.value();
    result.context_window = context.value();
    result.max_tokens = maximum.value();
    result.authenticated = authenticated.value();

    const auto* input = value.find("input");
    if (input == nullptr || !input->is_array()) return Result<ModelMetadata>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".input: expected array"));
    for (std::size_t index = 0; index < input->as_array().size(); ++index) {
        auto item = nonempty_string(&input->as_array()[index],
            std::string(path) + ".input[" + std::to_string(index) + "]");
        if (!item || (item.value() != "text" && item.value() != "image")) {
            return Result<ModelMetadata>::failure(item ? make_error(
                ErrorCategory::Validation, "protocol_validation", std::string(path) + ".input: invalid modality") : item.error());
        }
        result.input.push_back(std::move(item.value()));
    }
    const auto* cost = value.find("cost");
    valid = exact_object(*cost, {"input", "output", "cacheRead", "cacheWrite"},
        {"input", "output", "cacheRead", "cacheWrite"}, std::string(path) + ".cost");
    if (!valid) return Result<ModelMetadata>::failure(valid.error());
    auto cost_input = nonnegative_number(cost->find("input"), std::string(path) + ".cost.input");
    auto cost_output = nonnegative_number(cost->find("output"), std::string(path) + ".cost.output");
    auto cache_read = nonnegative_number(cost->find("cacheRead"), std::string(path) + ".cost.cacheRead");
    auto cache_write = nonnegative_number(cost->find("cacheWrite"), std::string(path) + ".cost.cacheWrite");
    if (!cost_input) return Result<ModelMetadata>::failure(cost_input.error());
    if (!cost_output) return Result<ModelMetadata>::failure(cost_output.error());
    if (!cache_read) return Result<ModelMetadata>::failure(cache_read.error());
    if (!cache_write) return Result<ModelMetadata>::failure(cache_write.error());
    result.cost = {cost_input.value(), cost_output.value(), cache_read.value(), cache_write.value()};

    const auto* levels = value.find("supportedThinkingLevels");
    if (levels == nullptr || !levels->is_array() || levels->as_array().empty()) {
        return Result<ModelMetadata>::failure(make_error(ErrorCategory::Validation, "protocol_validation",
            std::string(path) + ".supportedThinkingLevels: expected non-empty array"));
    }
    for (std::size_t index = 0; index < levels->as_array().size(); ++index) {
        auto level = parse_thinking(&levels->as_array()[index],
            std::string(path) + ".supportedThinkingLevels[" + std::to_string(index) + "]");
        if (!level) return Result<ModelMetadata>::failure(level.error());
        result.supported_thinking_levels.push_back(level.value());
    }
    return Result<ModelMetadata>::success(std::move(result));
}

Result<void> validate_usage(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value,
        {"input", "output", "cacheRead", "cacheWrite", "reasoning", "totalTokens", "cost"},
        {"input", "output", "cacheRead", "cacheWrite", "totalTokens", "cost"}, path);
    if (!valid) return valid;
    for (const auto field : {"input", "output", "cacheRead", "cacheWrite", "totalTokens"}) {
        auto number = unsigned_integer(value.find(field), std::string(path) + "." + field);
        if (!number) return Result<void>::failure(number.error());
    }
    if (const auto* reasoning = value.find("reasoning")) {
        auto number = unsigned_integer(reasoning, std::string(path) + ".reasoning");
        if (!number) return Result<void>::failure(number.error());
    }
    const auto* cost = value.find("cost");
    valid = exact_object(*cost, {"input", "output", "cacheRead", "cacheWrite", "total"},
        {"input", "output", "cacheRead", "cacheWrite", "total"}, std::string(path) + ".cost");
    if (!valid) return valid;
    for (const auto field : {"input", "output", "cacheRead", "cacheWrite", "total"}) {
        auto number = nonnegative_number(cost->find(field), std::string(path) + ".cost." + field);
        if (!number) return Result<void>::failure(number.error());
    }
    return Result<void>::success();
}

Result<void> validate_content(
    const JsonValue& value,
    std::string_view path,
    bool allow_thinking,
    bool allow_tool_call) {
    if (!value.is_object()) return invalid(std::string(path), "expected content object");
    auto type = nonempty_string(value.find("type"), std::string(path) + ".type");
    if (!type) return Result<void>::failure(type.error());
    if (type.value() == "text") {
        auto valid = exact_object(value, {"type", "text"}, {"type", "text"}, path);
        if (!valid) return valid;
        auto text = string_value(value.find("text"), std::string(path) + ".text");
        return text ? Result<void>::success() : Result<void>::failure(text.error());
    }
    if (type.value() == "image") {
        auto valid = exact_object(value, {"type", "data", "mimeType"}, {"type", "data", "mimeType"}, path);
        if (!valid) return valid;
        auto data = string_value(value.find("data"), std::string(path) + ".data");
        auto mime = nonempty_string(value.find("mimeType"), std::string(path) + ".mimeType");
        if (!data) return Result<void>::failure(data.error());
        return mime ? Result<void>::success() : Result<void>::failure(mime.error());
    }
    if (type.value() == "thinking" && allow_thinking) {
        auto valid = exact_object(value, {"type", "thinking", "redacted"}, {"type", "thinking"}, path);
        if (!valid) return valid;
        auto thinking = string_value(value.find("thinking"), std::string(path) + ".thinking");
        if (!thinking) return Result<void>::failure(thinking.error());
        if (const auto* redacted = value.find("redacted")) {
            auto parsed = bool_value(redacted, std::string(path) + ".redacted");
            if (!parsed) return Result<void>::failure(parsed.error());
        }
        return Result<void>::success();
    }
    if (type.value() == "toolCall" && allow_tool_call) {
        auto valid = exact_object(value, {"type", "toolCallId", "toolName", "input"},
            {"type", "toolCallId", "toolName", "input"}, path);
        if (!valid) return valid;
        auto id = nonempty_string(value.find("toolCallId"), std::string(path) + ".toolCallId");
        auto name = nonempty_string(value.find("toolName"), std::string(path) + ".toolName");
        if (!id) return Result<void>::failure(id.error());
        return name ? Result<void>::success() : Result<void>::failure(name.error());
    }
    return invalid(std::string(path) + ".type", "content type is not valid for this role");
}

Result<void> validate_transcript(const JsonValue& value, std::string_view path) {
    if (!value.is_object()) return invalid(std::string(path), "expected transcript object");
    auto role = nonempty_string(value.find("role"), std::string(path) + ".role");
    if (!role) return Result<void>::failure(role.error());
    if (role.value() == "user") {
        auto valid = exact_object(value, {"id", "role", "content", "timestamp"},
            {"id", "role", "content", "timestamp"}, path);
        if (!valid) return valid;
        auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
        auto timestamp = unsigned_integer(value.find("timestamp"), std::string(path) + ".timestamp");
        if (!id) return Result<void>::failure(id.error());
        if (!timestamp) return Result<void>::failure(timestamp.error());
        const auto* content = value.find("content");
        if (content == nullptr || !content->is_array()) return invalid(std::string(path) + ".content", "expected array");
        for (std::size_t index = 0; index < content->as_array().size(); ++index) {
            valid = validate_content(content->as_array()[index],
                std::string(path) + ".content[" + std::to_string(index) + "]", false, false);
            if (!valid) return valid;
        }
        return Result<void>::success();
    }
    if (role.value() == "assistant") {
        auto valid = exact_object(value,
            {"id", "role", "content", "model", "responseModel", "usage", "timestamp", "status",
             "stopReason", "errorMessage"},
            {"id", "role", "content", "model", "timestamp", "status"}, path);
        if (!valid) return valid;
        auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
        auto timestamp = unsigned_integer(value.find("timestamp"), std::string(path) + ".timestamp");
        auto status = nonempty_string(value.find("status"), std::string(path) + ".status");
        if (!id) return Result<void>::failure(id.error());
        if (!timestamp) return Result<void>::failure(timestamp.error());
        if (!status) return Result<void>::failure(status.error());
        if (status.value() != "streaming" && status.value() != "complete" &&
            status.value() != "error" && status.value() != "aborted") {
            return invalid(std::string(path) + ".status", "invalid assistant status");
        }
        auto model = model_ref_from_json(*value.find("model"), std::string(path) + ".model");
        if (!model) return Result<void>::failure(model.error());
        const auto* content = value.find("content");
        if (content == nullptr || !content->is_array()) return invalid(std::string(path) + ".content", "expected array");
        for (std::size_t index = 0; index < content->as_array().size(); ++index) {
            valid = validate_content(content->as_array()[index],
                std::string(path) + ".content[" + std::to_string(index) + "]", true, true);
            if (!valid) return valid;
        }
        if (const auto* response_model = value.find("responseModel")) {
            auto parsed = nonempty_string(response_model, std::string(path) + ".responseModel");
            if (!parsed) return Result<void>::failure(parsed.error());
        }
        if (const auto* usage = value.find("usage")) {
            valid = validate_usage(*usage, std::string(path) + ".usage");
            if (!valid) return valid;
        }
        const auto* stop = value.find("stopReason");
        if (status.value() == "complete") {
            auto reason = nonempty_string(stop, std::string(path) + ".stopReason");
            if (!reason || (reason.value() != "stop" && reason.value() != "length" && reason.value() != "toolUse")) {
                return reason ? invalid(std::string(path) + ".stopReason", "invalid complete stop reason")
                              : Result<void>::failure(reason.error());
            }
        } else if (status.value() == "error" || status.value() == "aborted") {
            auto reason = nonempty_string(stop, std::string(path) + ".stopReason");
            const auto expected = status.value() == "error" ? "error" : "aborted";
            if (!reason || reason.value() != expected) {
                return reason ? invalid(std::string(path) + ".stopReason", "status/stop reason mismatch")
                              : Result<void>::failure(reason.error());
            }
        } else if (stop != nullptr) {
            return invalid(std::string(path) + ".stopReason", "streaming item cannot have stop reason");
        }
        if (const auto* error = value.find("errorMessage")) {
            auto parsed = string_value(error, std::string(path) + ".errorMessage");
            if (!parsed) return Result<void>::failure(parsed.error());
        }
        return Result<void>::success();
    }
    if (role.value() == "tool") {
        auto valid = exact_object(value,
            {"id", "role", "toolCallId", "toolName", "input", "content", "details", "usage",
             "timestamp", "status", "isError"},
            {"id", "role", "toolCallId", "toolName", "input", "content", "timestamp", "status", "isError"}, path);
        if (!valid) return valid;
        for (const auto field : {"id", "toolCallId", "toolName"}) {
            auto parsed = nonempty_string(value.find(field), std::string(path) + "." + field);
            if (!parsed) return Result<void>::failure(parsed.error());
        }
        auto timestamp = unsigned_integer(value.find("timestamp"), std::string(path) + ".timestamp");
        auto status = nonempty_string(value.find("status"), std::string(path) + ".status");
        auto is_error = bool_value(value.find("isError"), std::string(path) + ".isError");
        if (!timestamp) return Result<void>::failure(timestamp.error());
        if (!status) return Result<void>::failure(status.error());
        if (!is_error) return Result<void>::failure(is_error.error());
        if ((status.value() != "running" && status.value() != "complete" && status.value() != "error") ||
            (status.value() == "error") != is_error.value()) {
            return invalid(std::string(path) + ".status", "invalid tool status/isError combination");
        }
        const auto* content = value.find("content");
        if (content == nullptr || !content->is_array()) return invalid(std::string(path) + ".content", "expected array");
        for (std::size_t index = 0; index < content->as_array().size(); ++index) {
            valid = validate_content(content->as_array()[index],
                std::string(path) + ".content[" + std::to_string(index) + "]", false, false);
            if (!valid) return valid;
        }
        if (const auto* usage = value.find("usage")) {
            valid = validate_usage(*usage, std::string(path) + ".usage");
            if (!valid) return valid;
        }
        return Result<void>::success();
    }
    return invalid(std::string(path) + ".role", "invalid transcript role");
}

Result<void> validate_progress(const JsonValue& value, std::string_view path) {
    if (!value.is_object()) return invalid(std::string(path), "expected progress object");
    auto type = nonempty_string(value.find("type"), std::string(path) + ".type");
    if (!type) return Result<void>::failure(type.error());
    if (type.value() == "item_started" || type.value() == "item_updated" || type.value() == "item_finished") {
        auto valid = exact_object(value, {"type", "item"}, {"type", "item"}, path);
        if (!valid) return valid;
        valid = validate_transcript(*value.find("item"), std::string(path) + ".item");
        if (!valid) return valid;
        const auto status = value.find("item")->find("status");
        if (type.value() == "item_updated" && value.find("item")->find("role")->string_or() == "user") {
            return invalid(std::string(path) + ".item", "updated item must be assistant or tool");
        }
        if (type.value() == "item_finished" && status != nullptr && status->string_or() == "streaming") {
            return invalid(std::string(path) + ".item.status", "finished item cannot be streaming");
        }
        return Result<void>::success();
    }
    if (type.value() == "assistant_delta") {
        auto valid = exact_object(value,
            {"type", "messageId", "contentIndex", "kind", "delta"},
            {"type", "messageId", "contentIndex", "kind", "delta"}, path);
        if (!valid) return valid;
        auto id = nonempty_string(value.find("messageId"), std::string(path) + ".messageId");
        auto index = unsigned_integer(value.find("contentIndex"), std::string(path) + ".contentIndex");
        auto kind = nonempty_string(value.find("kind"), std::string(path) + ".kind");
        auto delta = string_value(value.find("delta"), std::string(path) + ".delta");
        if (!id) return Result<void>::failure(id.error());
        if (!index) return Result<void>::failure(index.error());
        if (!kind || (kind.value() != "text" && kind.value() != "thinking" && kind.value() != "toolCall")) {
            return kind ? invalid(std::string(path) + ".kind", "invalid assistant delta kind")
                        : Result<void>::failure(kind.error());
        }
        return delta ? Result<void>::success() : Result<void>::failure(delta.error());
    }
    return invalid(std::string(path) + ".type", "invalid transcript progress type");
}

JsonValue snapshot_to_json(const SessionSnapshot& value) {
    JsonValue::Array transcript(value.transcript.begin(), value.transcript.end());
    JsonValue::Array queued(value.queued_steer.begin(), value.queued_steer.end());
    JsonValue::Object result{
        {"id", value.id}, {"cwd", value.cwd}, {"createdAt", uint_json(value.created_at)},
        {"updatedAt", uint_json(value.updated_at)}, {"phase", std::string(to_string(value.phase))},
        {"model", model_ref_to_json(value.model)},
        {"thinkingLevel", std::string(ai::to_string(value.thinking_level))},
        {"attached", value.attached}, {"locked", value.locked}, {"revision", uint_json(value.revision)},
        {"transcript", std::move(transcript)}, {"queuedSteer", std::move(queued)},
        {"queuedSteerCount", uint_json(value.queued_steer_count)},
    };
    if (value.name) result["name"] = *value.name;
    return result;
}

Result<SessionSnapshot> snapshot_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value,
        {"id", "name", "cwd", "createdAt", "updatedAt", "phase", "model", "thinkingLevel",
         "attached", "locked", "revision", "transcript", "queuedSteer", "queuedSteerCount"},
        {"id", "cwd", "createdAt", "updatedAt", "phase", "model", "thinkingLevel",
         "attached", "locked", "revision", "transcript", "queuedSteer", "queuedSteerCount"}, path);
    if (!valid) return Result<SessionSnapshot>::failure(valid.error());
    SessionSnapshot result;
    auto id = nonempty_string(value.find("id"), std::string(path) + ".id");
    auto cwd = nonempty_string(value.find("cwd"), std::string(path) + ".cwd");
    auto created = unsigned_integer(value.find("createdAt"), std::string(path) + ".createdAt");
    auto updated = unsigned_integer(value.find("updatedAt"), std::string(path) + ".updatedAt");
    auto phase = parse_phase(value.find("phase"), std::string(path) + ".phase");
    auto model = model_ref_from_json(*value.find("model"), std::string(path) + ".model");
    auto thinking = parse_thinking(value.find("thinkingLevel"), std::string(path) + ".thinkingLevel");
    auto attached = bool_value(value.find("attached"), std::string(path) + ".attached");
    auto locked = bool_value(value.find("locked"), std::string(path) + ".locked");
    auto revision = unsigned_integer(value.find("revision"), std::string(path) + ".revision");
    auto queued_count = unsigned_integer(value.find("queuedSteerCount"), std::string(path) + ".queuedSteerCount");
    if (!id) return Result<SessionSnapshot>::failure(id.error());
    if (!cwd) return Result<SessionSnapshot>::failure(cwd.error());
    if (!created) return Result<SessionSnapshot>::failure(created.error());
    if (!updated) return Result<SessionSnapshot>::failure(updated.error());
    if (!phase) return Result<SessionSnapshot>::failure(phase.error());
    if (!model) return Result<SessionSnapshot>::failure(model.error());
    if (!thinking) return Result<SessionSnapshot>::failure(thinking.error());
    if (!attached) return Result<SessionSnapshot>::failure(attached.error());
    if (!locked) return Result<SessionSnapshot>::failure(locked.error());
    if (!revision) return Result<SessionSnapshot>::failure(revision.error());
    if (!queued_count) return Result<SessionSnapshot>::failure(queued_count.error());
    result.id = std::move(id.value());
    result.cwd = std::move(cwd.value());
    result.created_at = created.value();
    result.updated_at = updated.value();
    result.phase = phase.value();
    result.model = std::move(model.value());
    result.thinking_level = thinking.value();
    result.attached = attached.value();
    result.locked = locked.value();
    result.revision = revision.value();
    result.queued_steer_count = queued_count.value();
    if (const auto* name = value.find("name")) {
        auto parsed = string_value(name, std::string(path) + ".name");
        if (!parsed) return Result<SessionSnapshot>::failure(parsed.error());
        result.name = std::move(parsed.value());
    }
    const auto* transcript = value.find("transcript");
    if (transcript == nullptr || !transcript->is_array()) return Result<SessionSnapshot>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".transcript: expected array"));
    for (std::size_t index = 0; index < transcript->as_array().size(); ++index) {
        valid = validate_transcript(transcript->as_array()[index],
            std::string(path) + ".transcript[" + std::to_string(index) + "]");
        if (!valid) return Result<SessionSnapshot>::failure(valid.error());
        result.transcript.push_back(transcript->as_array()[index]);
    }
    const auto* queued = value.find("queuedSteer");
    if (queued == nullptr || !queued->is_array()) return Result<SessionSnapshot>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".queuedSteer: expected array"));
    for (std::size_t index = 0; index < queued->as_array().size(); ++index) {
        valid = validate_transcript(queued->as_array()[index],
            std::string(path) + ".queuedSteer[" + std::to_string(index) + "]");
        if (!valid || queued->as_array()[index].find("role")->string_or() != "user") {
            return Result<SessionSnapshot>::failure(valid ? make_error(
                ErrorCategory::Validation, "protocol_validation", std::string(path) + ".queuedSteer: expected user items")
                : valid.error());
        }
        result.queued_steer.push_back(queued->as_array()[index]);
    }
    if (result.queued_steer_count < result.queued_steer.size()) {
        return Result<SessionSnapshot>::failure(make_error(ErrorCategory::Validation, "protocol_validation",
            std::string(path) + ".queuedSteerCount: cannot be smaller than queuedSteer length"));
    }
    return Result<SessionSnapshot>::success(std::move(result));
}

JsonValue server_snapshot_to_json(const ServerSnapshot& value) {
    JsonValue::Array sessions;
    for (const auto& item : value.sessions) sessions.push_back(metadata_to_json(item));
    JsonValue::Array models;
    for (const auto& item : value.models) models.push_back(model_metadata_to_json(item));
    return JsonValue::Object{
        {"serverId", value.server_id}, {"protocolVersion", uint_json(value.protocol_version)},
        {"revision", uint_json(value.revision)}, {"sessions", std::move(sessions)}, {"models", std::move(models)},
    };
}

Result<ServerSnapshot> server_snapshot_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value, {"serverId", "protocolVersion", "revision", "sessions", "models"},
        {"serverId", "protocolVersion", "revision", "sessions", "models"}, path);
    if (!valid) return Result<ServerSnapshot>::failure(valid.error());
    ServerSnapshot result;
    auto id = nonempty_string(value.find("serverId"), std::string(path) + ".serverId");
    auto version = unsigned_integer(value.find("protocolVersion"), std::string(path) + ".protocolVersion");
    auto revision = unsigned_integer(value.find("revision"), std::string(path) + ".revision");
    if (!id) return Result<ServerSnapshot>::failure(id.error());
    if (!version || version.value() != kProtocolVersion) return Result<ServerSnapshot>::failure(
        version ? make_error(ErrorCategory::Validation, "protocol_validation",
                      std::string(path) + ".protocolVersion: unsupported version") : version.error());
    if (!revision) return Result<ServerSnapshot>::failure(revision.error());
    result.server_id = std::move(id.value());
    result.protocol_version = version.value();
    result.revision = revision.value();
    const auto* sessions = value.find("sessions");
    if (sessions == nullptr || !sessions->is_array()) return Result<ServerSnapshot>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".sessions: expected array"));
    for (std::size_t index = 0; index < sessions->as_array().size(); ++index) {
        auto item = metadata_from_json(sessions->as_array()[index],
            std::string(path) + ".sessions[" + std::to_string(index) + "]");
        if (!item) return Result<ServerSnapshot>::failure(item.error());
        result.sessions.push_back(std::move(item.value()));
    }
    const auto* models = value.find("models");
    if (models == nullptr || !models->is_array()) return Result<ServerSnapshot>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".models: expected array"));
    for (std::size_t index = 0; index < models->as_array().size(); ++index) {
        auto item = model_metadata_from_json(models->as_array()[index],
            std::string(path) + ".models[" + std::to_string(index) + "]");
        if (!item) return Result<ServerSnapshot>::failure(item.error());
        result.models.push_back(std::move(item.value()));
    }
    return Result<ServerSnapshot>::success(std::move(result));
}

JsonValue protocol_error_to_json(const ProtocolError& value) {
    JsonValue::Object result{{"code", std::string(to_string(value.code))}, {"message", value.message}};
    if (!value.details.is_null()) result["details"] = value.details;
    return result;
}

Result<ProtocolError> protocol_error_from_json(const JsonValue& value, std::string_view path) {
    auto valid = exact_object(value, {"code", "message", "details"}, {"code", "message"}, path);
    if (!valid) return Result<ProtocolError>::failure(valid.error());
    auto code = parse_error_code(value.find("code"), std::string(path) + ".code");
    auto message = string_value(value.find("message"), std::string(path) + ".message");
    if (!code) return Result<ProtocolError>::failure(code.error());
    if (!message) return Result<ProtocolError>::failure(message.error());
    return Result<ProtocolError>::success({code.value(), std::move(message.value()),
        value.find("details") ? *value.find("details") : JsonValue(nullptr)});
}

JsonValue command_to_json(const Command& command) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ListCommand>) {
            return JsonValue::Object{{"command", "list"}};
        } else if constexpr (std::is_same_v<T, CreateCommand>) {
            JsonValue::Object result{{"command", "create"}};
            if (value.cwd) result["cwd"] = *value.cwd;
            if (value.name) result["name"] = *value.name;
            if (value.model) result["model"] = model_ref_to_json(*value.model);
            if (value.thinking_level) result["thinkingLevel"] = std::string(ai::to_string(*value.thinking_level));
            return result;
        } else if constexpr (std::is_same_v<T, AttachCommand>) {
            return JsonValue::Object{{"command", "attach"}, {"sessionId", value.session_id}};
        } else if constexpr (std::is_same_v<T, DetachCommand>) {
            return JsonValue::Object{{"command", "detach"}, {"sessionId", value.session_id}};
        } else if constexpr (std::is_same_v<T, PromptCommand>) {
            return JsonValue::Object{{"command", "prompt"}, {"sessionId", value.session_id}, {"text", value.text}};
        } else if constexpr (std::is_same_v<T, SteerCommand>) {
            return JsonValue::Object{{"command", "steer"}, {"sessionId", value.session_id}, {"text", value.text}};
        } else if constexpr (std::is_same_v<T, AbortCommand>) {
            return JsonValue::Object{{"command", "abort"}, {"sessionId", value.session_id}};
        } else if constexpr (std::is_same_v<T, SetModelCommand>) {
            return JsonValue::Object{{"command", "set_model"}, {"sessionId", value.session_id},
                {"model", model_ref_to_json(value.model)}};
        } else {
            return JsonValue::Object{{"command", "set_thinking"}, {"sessionId", value.session_id},
                {"thinkingLevel", std::string(ai::to_string(value.thinking_level))}};
        }
    }, command);
}

Result<Command> command_from_json(const JsonValue& value, std::string_view path) {
    if (!value.is_object()) return Result<Command>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ": expected object"));
    auto name = nonempty_string(value.find("command"), std::string(path) + ".command");
    if (!name) return Result<Command>::failure(name.error());
    if (name.value() == "list") {
        auto valid = exact_object(value, {"command"}, {"command"}, path);
        return valid ? Result<Command>::success(ListCommand{}) : Result<Command>::failure(valid.error());
    }
    if (name.value() == "create") {
        auto valid = exact_object(value, {"command", "cwd", "name", "model", "thinkingLevel"}, {"command"}, path);
        if (!valid) return Result<Command>::failure(valid.error());
        CreateCommand result;
        if (const auto* cwd = value.find("cwd")) {
            auto parsed = nonempty_string(cwd, std::string(path) + ".cwd");
            if (!parsed) return Result<Command>::failure(parsed.error());
            result.cwd = std::move(parsed.value());
        }
        if (const auto* display = value.find("name")) {
            auto parsed = string_value(display, std::string(path) + ".name");
            if (!parsed) return Result<Command>::failure(parsed.error());
            result.name = std::move(parsed.value());
        }
        if (const auto* model = value.find("model")) {
            auto parsed = model_ref_from_json(*model, std::string(path) + ".model");
            if (!parsed) return Result<Command>::failure(parsed.error());
            result.model = std::move(parsed.value());
        }
        if (const auto* thinking = value.find("thinkingLevel")) {
            auto parsed = parse_thinking(thinking, std::string(path) + ".thinkingLevel");
            if (!parsed) return Result<Command>::failure(parsed.error());
            result.thinking_level = parsed.value();
        }
        return Result<Command>::success(std::move(result));
    }
    const auto parse_session = [&]() { return nonempty_string(value.find("sessionId"), std::string(path) + ".sessionId"); };
    if (name.value() == "attach" || name.value() == "detach" || name.value() == "abort") {
        auto valid = exact_object(value, {"command", "sessionId"}, {"command", "sessionId"}, path);
        if (!valid) return Result<Command>::failure(valid.error());
        auto session = parse_session();
        if (!session) return Result<Command>::failure(session.error());
        if (name.value() == "attach") return Result<Command>::success(AttachCommand{std::move(session.value())});
        if (name.value() == "detach") return Result<Command>::success(DetachCommand{std::move(session.value())});
        return Result<Command>::success(AbortCommand{std::move(session.value())});
    }
    if (name.value() == "prompt" || name.value() == "steer") {
        auto valid = exact_object(value, {"command", "sessionId", "text"}, {"command", "sessionId", "text"}, path);
        if (!valid) return Result<Command>::failure(valid.error());
        auto session = parse_session();
        auto text = string_value(value.find("text"), std::string(path) + ".text");
        if (!session) return Result<Command>::failure(session.error());
        if (!text) return Result<Command>::failure(text.error());
        if (name.value() == "prompt") return Result<Command>::success(PromptCommand{
            std::move(session.value()), std::move(text.value())});
        return Result<Command>::success(SteerCommand{std::move(session.value()), std::move(text.value())});
    }
    if (name.value() == "set_model") {
        auto valid = exact_object(value, {"command", "sessionId", "model"}, {"command", "sessionId", "model"}, path);
        if (!valid) return Result<Command>::failure(valid.error());
        auto session = parse_session();
        auto model = model_ref_from_json(*value.find("model"), std::string(path) + ".model");
        if (!session) return Result<Command>::failure(session.error());
        if (!model) return Result<Command>::failure(model.error());
        return Result<Command>::success(SetModelCommand{std::move(session.value()), std::move(model.value())});
    }
    if (name.value() == "set_thinking") {
        auto valid = exact_object(value, {"command", "sessionId", "thinkingLevel"},
            {"command", "sessionId", "thinkingLevel"}, path);
        if (!valid) return Result<Command>::failure(valid.error());
        auto session = parse_session();
        auto thinking = parse_thinking(value.find("thinkingLevel"), std::string(path) + ".thinkingLevel");
        if (!session) return Result<Command>::failure(session.error());
        if (!thinking) return Result<Command>::failure(thinking.error());
        return Result<Command>::success(SetThinkingCommand{std::move(session.value()), thinking.value()});
    }
    return Result<Command>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".command: invalid command"));
}

std::optional<CommandName> parse_command_name(std::string_view value) {
    if (value == "list") return CommandName::List;
    if (value == "create") return CommandName::Create;
    if (value == "attach") return CommandName::Attach;
    if (value == "detach") return CommandName::Detach;
    if (value == "prompt") return CommandName::Prompt;
    if (value == "steer") return CommandName::Steer;
    if (value == "abort") return CommandName::Abort;
    if (value == "set_model") return CommandName::SetModel;
    if (value == "set_thinking") return CommandName::SetThinking;
    return std::nullopt;
}

JsonValue result_to_json(const CommandResult& result) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ListResult>) {
            JsonValue::Array sessions;
            for (const auto& item : value.sessions) sessions.push_back(metadata_to_json(item));
            return JsonValue::Object{{"command", "list"}, {"sessions", std::move(sessions)}};
        } else if constexpr (std::is_same_v<T, DetachResult>) {
            return JsonValue::Object{{"command", "detach"}, {"sessionId", value.session_id}};
        } else {
            return JsonValue::Object{{"command", std::string(to_string(value.command))},
                {"session", snapshot_to_json(value.session)}};
        }
    }, result);
}

Result<CommandResult> result_from_json(const JsonValue& value, std::string_view path) {
    if (!value.is_object()) return Result<CommandResult>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ": expected object"));
    auto name = nonempty_string(value.find("command"), std::string(path) + ".command");
    if (!name) return Result<CommandResult>::failure(name.error());
    const auto parsed_name = parse_command_name(name.value());
    if (!parsed_name) return Result<CommandResult>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".command: invalid result command"));
    if (*parsed_name == CommandName::List) {
        auto valid = exact_object(value, {"command", "sessions"}, {"command", "sessions"}, path);
        if (!valid) return Result<CommandResult>::failure(valid.error());
        if (!value.find("sessions")->is_array()) return Result<CommandResult>::failure(make_error(
            ErrorCategory::Validation, "protocol_validation", std::string(path) + ".sessions: expected array"));
        ListResult result;
        for (std::size_t index = 0; index < value.find("sessions")->as_array().size(); ++index) {
            auto item = metadata_from_json(value.find("sessions")->as_array()[index],
                std::string(path) + ".sessions[" + std::to_string(index) + "]");
            if (!item) return Result<CommandResult>::failure(item.error());
            result.sessions.push_back(std::move(item.value()));
        }
        return Result<CommandResult>::success(std::move(result));
    }
    if (*parsed_name == CommandName::Detach) {
        auto valid = exact_object(value, {"command", "sessionId"}, {"command", "sessionId"}, path);
        if (!valid) return Result<CommandResult>::failure(valid.error());
        auto session = nonempty_string(value.find("sessionId"), std::string(path) + ".sessionId");
        return session ? Result<CommandResult>::success(DetachResult{std::move(session.value())})
                       : Result<CommandResult>::failure(session.error());
    }
    if (*parsed_name == CommandName::Create || *parsed_name == CommandName::Attach ||
        *parsed_name == CommandName::Prompt || *parsed_name == CommandName::Steer ||
        *parsed_name == CommandName::Abort || *parsed_name == CommandName::SetModel ||
        *parsed_name == CommandName::SetThinking) {
        auto valid = exact_object(value, {"command", "session"}, {"command", "session"}, path);
        if (!valid) return Result<CommandResult>::failure(valid.error());
        auto session = snapshot_from_json(*value.find("session"), std::string(path) + ".session");
        return session ? Result<CommandResult>::success(SessionResult{*parsed_name, std::move(session.value())})
                       : Result<CommandResult>::failure(session.error());
    }
    return Result<CommandResult>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ": invalid result"));
}

JsonValue event_to_json(const ServerEvent& event) {
    return std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ServerSnapshotEvent>) {
            return JsonValue::Object{{"type", "server_snapshot"}, {"snapshot", server_snapshot_to_json(value.snapshot)}};
        } else if constexpr (std::is_same_v<T, SessionSnapshotEvent>) {
            return JsonValue::Object{{"type", "session_snapshot"}, {"snapshot", snapshot_to_json(value.snapshot)}};
        } else if constexpr (std::is_same_v<T, SessionProgressEvent>) {
            return JsonValue::Object{{"type", "session_progress"}, {"sessionId", value.session_id},
                {"progress", value.progress}};
        } else {
            return JsonValue::Object{{"type", "session_removed"}, {"sessionId", value.session_id}};
        }
    }, event);
}

Result<ServerEvent> event_from_json(const JsonValue& value, std::string_view path) {
    if (!value.is_object()) return Result<ServerEvent>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ": expected object"));
    auto type = nonempty_string(value.find("type"), std::string(path) + ".type");
    if (!type) return Result<ServerEvent>::failure(type.error());
    if (type.value() == "server_snapshot") {
        auto valid = exact_object(value, {"type", "snapshot"}, {"type", "snapshot"}, path);
        if (!valid) return Result<ServerEvent>::failure(valid.error());
        auto snapshot = server_snapshot_from_json(*value.find("snapshot"), std::string(path) + ".snapshot");
        return snapshot ? Result<ServerEvent>::success(ServerSnapshotEvent{std::move(snapshot.value())})
                        : Result<ServerEvent>::failure(snapshot.error());
    }
    if (type.value() == "session_snapshot") {
        auto valid = exact_object(value, {"type", "snapshot"}, {"type", "snapshot"}, path);
        if (!valid) return Result<ServerEvent>::failure(valid.error());
        auto snapshot = snapshot_from_json(*value.find("snapshot"), std::string(path) + ".snapshot");
        return snapshot ? Result<ServerEvent>::success(SessionSnapshotEvent{std::move(snapshot.value())})
                        : Result<ServerEvent>::failure(snapshot.error());
    }
    if (type.value() == "session_progress") {
        auto valid = exact_object(value, {"type", "sessionId", "progress"},
            {"type", "sessionId", "progress"}, path);
        if (!valid) return Result<ServerEvent>::failure(valid.error());
        auto session = nonempty_string(value.find("sessionId"), std::string(path) + ".sessionId");
        if (!session) return Result<ServerEvent>::failure(session.error());
        valid = validate_progress(*value.find("progress"), std::string(path) + ".progress");
        return valid ? Result<ServerEvent>::success(SessionProgressEvent{
                           std::move(session.value()), *value.find("progress")})
                     : Result<ServerEvent>::failure(valid.error());
    }
    if (type.value() == "session_removed") {
        auto valid = exact_object(value, {"type", "sessionId"}, {"type", "sessionId"}, path);
        if (!valid) return Result<ServerEvent>::failure(valid.error());
        auto session = nonempty_string(value.find("sessionId"), std::string(path) + ".sessionId");
        return session ? Result<ServerEvent>::success(SessionRemovedEvent{std::move(session.value())})
                       : Result<ServerEvent>::failure(session.error());
    }
    return Result<ServerEvent>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", std::string(path) + ".type: invalid server event"));
}

}  // namespace

std::string_view to_string(SessionPhase phase) noexcept {
    switch (phase) {
        case SessionPhase::Idle: return "idle";
        case SessionPhase::Turn: return "turn";
        case SessionPhase::Compaction: return "compaction";
        case SessionPhase::BranchSummary: return "branch_summary";
        case SessionPhase::Retry: return "retry";
    }
    return "idle";
}

std::string_view to_string(ProtocolErrorCode code) noexcept {
    switch (code) {
        case ProtocolErrorCode::Version: return "version";
        case ProtocolErrorCode::Busy: return "busy";
        case ProtocolErrorCode::SessionLocked: return "session_locked";
        case ProtocolErrorCode::NotFound: return "not_found";
        case ProtocolErrorCode::InvalidRequest: return "invalid_request";
        case ProtocolErrorCode::NotImplemented: return "not_implemented";
        case ProtocolErrorCode::InternalError: return "internal_error";
    }
    return "internal_error";
}

std::string_view to_string(CommandName command) noexcept {
    switch (command) {
        case CommandName::List: return "list";
        case CommandName::Create: return "create";
        case CommandName::Attach: return "attach";
        case CommandName::Detach: return "detach";
        case CommandName::Prompt: return "prompt";
        case CommandName::Steer: return "steer";
        case CommandName::Abort: return "abort";
        case CommandName::SetModel: return "set_model";
        case CommandName::SetThinking: return "set_thinking";
    }
    return "list";
}

Result<JsonValue> client_message_to_json(const ClientMessage& message) {
    JsonValue result = std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ClientHello>) {
            return JsonValue::Object{{"type", "hello"}, {"version", uint_json(value.version)}};
        } else {
            return JsonValue::Object{{"type", "request"}, {"id", value.id},
                {"request", command_to_json(value.request)}};
        }
    }, message);
    auto checked = client_message_from_json(result);
    return checked ? Result<JsonValue>::success(std::move(result)) : Result<JsonValue>::failure(checked.error());
}

Result<ClientMessage> client_message_from_json(const JsonValue& value) {
    if (!value.is_object()) return Result<ClientMessage>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", "$: expected client message object"));
    auto type = nonempty_string(value.find("type"), "$.type");
    if (!type) return Result<ClientMessage>::failure(type.error());
    if (type.value() == "hello") {
        auto valid = exact_object(value, {"type", "version"}, {"type", "version"}, "$client");
        if (!valid) return Result<ClientMessage>::failure(valid.error());
        auto version = unsigned_integer(value.find("version"), "$client.version");
        return version ? Result<ClientMessage>::success(ClientHello{version.value()})
                       : Result<ClientMessage>::failure(version.error());
    }
    if (type.value() == "request") {
        auto valid = exact_object(value, {"type", "id", "request"}, {"type", "id", "request"}, "$client");
        if (!valid) return Result<ClientMessage>::failure(valid.error());
        auto id = nonempty_string(value.find("id"), "$client.id");
        if (!id) return Result<ClientMessage>::failure(id.error());
        auto command = command_from_json(*value.find("request"), "$client.request");
        return command ? Result<ClientMessage>::success(RequestEnvelope{
                             std::move(id.value()), std::move(command.value())})
                       : Result<ClientMessage>::failure(command.error());
    }
    return Result<ClientMessage>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", "$client.type: invalid client message type"));
}

Result<JsonValue> server_message_to_json(const ServerMessage& message) {
    JsonValue result = std::visit([](const auto& value) -> JsonValue {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ServerHello>) {
            return JsonValue::Object{{"type", "hello"}, {"version", uint_json(value.version)},
                {"connectionId", value.connection_id}, {"snapshot", server_snapshot_to_json(value.snapshot)}};
        } else if constexpr (std::is_same_v<T, ServerHelloError>) {
            return JsonValue::Object{{"type", "hello_error"}, {"error", protocol_error_to_json(value.error)}};
        } else if constexpr (std::is_same_v<T, SuccessResponse>) {
            return JsonValue::Object{{"type", "response"}, {"id", value.id}, {"ok", true},
                {"result", result_to_json(value.result)}};
        } else if constexpr (std::is_same_v<T, ErrorResponse>) {
            return JsonValue::Object{{"type", "response"}, {"id", value.id}, {"ok", false},
                {"error", protocol_error_to_json(value.error)}};
        } else {
            return JsonValue::Object{{"type", "event"}, {"event", event_to_json(value.event)}};
        }
    }, message);
    auto checked = server_message_from_json(result);
    return checked ? Result<JsonValue>::success(std::move(result)) : Result<JsonValue>::failure(checked.error());
}

Result<ServerMessage> server_message_from_json(const JsonValue& value) {
    if (!value.is_object()) return Result<ServerMessage>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", "$: expected server message object"));
    auto type = nonempty_string(value.find("type"), "$.type");
    if (!type) return Result<ServerMessage>::failure(type.error());
    if (type.value() == "hello") {
        auto valid = exact_object(value, {"type", "version", "connectionId", "snapshot"},
            {"type", "version", "connectionId", "snapshot"}, "$server");
        if (!valid) return Result<ServerMessage>::failure(valid.error());
        auto version = unsigned_integer(value.find("version"), "$server.version");
        auto connection = nonempty_string(value.find("connectionId"), "$server.connectionId");
        if (!version || version.value() != kProtocolVersion) return Result<ServerMessage>::failure(
            version ? make_error(ErrorCategory::Validation, "protocol_validation", "$server.version: unsupported version")
                    : version.error());
        if (!connection) return Result<ServerMessage>::failure(connection.error());
        auto snapshot = server_snapshot_from_json(*value.find("snapshot"), "$server.snapshot");
        return snapshot ? Result<ServerMessage>::success(ServerHello{
                              version.value(), std::move(connection.value()), std::move(snapshot.value())})
                        : Result<ServerMessage>::failure(snapshot.error());
    }
    if (type.value() == "hello_error") {
        auto valid = exact_object(value, {"type", "error"}, {"type", "error"}, "$server");
        if (!valid) return Result<ServerMessage>::failure(valid.error());
        auto error = protocol_error_from_json(*value.find("error"), "$server.error");
        return error ? Result<ServerMessage>::success(ServerHelloError{std::move(error.value())})
                     : Result<ServerMessage>::failure(error.error());
    }
    if (type.value() == "response") {
        const auto* ok_field = value.find("ok");
        auto ok = bool_value(ok_field, "$server.ok");
        if (!ok) return Result<ServerMessage>::failure(ok.error());
        auto valid = ok.value()
            ? exact_object(value, {"type", "id", "ok", "result"}, {"type", "id", "ok", "result"}, "$server")
            : exact_object(value, {"type", "id", "ok", "error"}, {"type", "id", "ok", "error"}, "$server");
        if (!valid) return Result<ServerMessage>::failure(valid.error());
        auto id = nonempty_string(value.find("id"), "$server.id");
        if (!id) return Result<ServerMessage>::failure(id.error());
        if (ok.value()) {
            auto result = result_from_json(*value.find("result"), "$server.result");
            return result ? Result<ServerMessage>::success(SuccessResponse{
                                std::move(id.value()), std::move(result.value())})
                          : Result<ServerMessage>::failure(result.error());
        }
        auto error = protocol_error_from_json(*value.find("error"), "$server.error");
        return error ? Result<ServerMessage>::success(ErrorResponse{
                           std::move(id.value()), std::move(error.value())})
                     : Result<ServerMessage>::failure(error.error());
    }
    if (type.value() == "event") {
        auto valid = exact_object(value, {"type", "event"}, {"type", "event"}, "$server");
        if (!valid) return Result<ServerMessage>::failure(valid.error());
        auto event = event_from_json(*value.find("event"), "$server.event");
        return event ? Result<ServerMessage>::success(EventEnvelope{std::move(event.value())})
                     : Result<ServerMessage>::failure(event.error());
    }
    return Result<ServerMessage>::failure(make_error(
        ErrorCategory::Validation, "protocol_validation", "$server.type: invalid server message type"));
}

Result<std::vector<std::uint8_t>> encode_client_message(const ClientMessage& message, CborLimits limits) {
    auto json = client_message_to_json(message);
    return json ? encode_frame(json.value(), limits) : Result<std::vector<std::uint8_t>>::failure(json.error());
}

Result<std::vector<std::uint8_t>> encode_server_message(const ServerMessage& message, CborLimits limits) {
    auto json = server_message_to_json(message);
    return json ? encode_frame(json.value(), limits) : Result<std::vector<std::uint8_t>>::failure(json.error());
}

ClientMessageDecoder::ClientMessageDecoder(CborLimits limits) : decoder_(limits) {}

Result<std::vector<ClientMessage>> ClientMessageDecoder::push(std::span<const std::uint8_t> chunk) {
    auto frames = decoder_.push(chunk);
    if (!frames) return Result<std::vector<ClientMessage>>::failure(frames.error());
    std::vector<ClientMessage> result;
    for (const auto& frame : frames.value()) {
        auto parsed = client_message_from_json(frame);
        if (!parsed) return Result<std::vector<ClientMessage>>::failure(parsed.error());
        result.push_back(std::move(parsed.value()));
    }
    return Result<std::vector<ClientMessage>>::success(std::move(result));
}

Result<void> ClientMessageDecoder::finish() const { return decoder_.finish(); }
void ClientMessageDecoder::reset() { decoder_.reset(); }

ServerMessageDecoder::ServerMessageDecoder(CborLimits limits) : decoder_(limits) {}

Result<std::vector<ServerMessage>> ServerMessageDecoder::push(std::span<const std::uint8_t> chunk) {
    auto frames = decoder_.push(chunk);
    if (!frames) return Result<std::vector<ServerMessage>>::failure(frames.error());
    std::vector<ServerMessage> result;
    for (const auto& frame : frames.value()) {
        auto parsed = server_message_from_json(frame);
        if (!parsed) return Result<std::vector<ServerMessage>>::failure(parsed.error());
        result.push_back(std::move(parsed.value()));
    }
    return Result<std::vector<ServerMessage>>::success(std::move(result));
}

Result<void> ServerMessageDecoder::finish() const { return decoder_.finish(); }
void ServerMessageDecoder::reset() { decoder_.reset(); }

}  // namespace runi::protocol
