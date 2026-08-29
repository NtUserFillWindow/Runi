#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "runi/core/json_value.hpp"
#include "runi/core/result.hpp"

namespace runi::ai {

enum class StopReason {
    Pending,
    Stop,
    Length,
    ToolUse,
    Error,
    Aborted,
    Deferred,
};

enum class ThinkingLevel {
    Off,
    Minimal,
    Low,
    Medium,
    High,
    XHigh,
    Max,
};

enum class Transport {
    Sse,
    WebSocket,
    WebSocketCached,
    Auto,
};

struct Cost {
    double input{0.0};
    double output{0.0};
    double cache_read{0.0};
    double cache_write{0.0};
    double total{0.0};

};

struct Usage {
    std::uint64_t input{0};
    std::uint64_t output{0};
    std::uint64_t cache_read{0};
    std::uint64_t cache_write{0};
    std::uint64_t total_tokens{0};
    Cost cost;

};

struct TextContent {
    std::string text;
};

struct ThinkingContent {
    std::string thinking;
};

struct ImageContent {
    std::string data;
    std::string mime_type;
};

struct ToolCall {
    std::string id;
    std::string name;
    JsonValue::Object arguments;
};

using UserContent = std::variant<TextContent, ImageContent>;
using AssistantContent = std::variant<TextContent, ThinkingContent, ToolCall>;
using ToolContent = std::variant<TextContent, ImageContent>;

struct UserMessage {
    std::vector<UserContent> content;
    std::int64_t timestamp_ms{0};
};

struct AssistantMessage {
    std::vector<AssistantContent> content;
    std::string api;
    std::string provider;
    std::string model;
    Usage usage;
    StopReason stop_reason{StopReason::Pending};
    std::optional<std::string> error_message;
    std::int64_t timestamp_ms{0};
};

struct ToolResultMessage {
    std::string tool_call_id;
    std::string tool_name;
    std::vector<ToolContent> content;
    JsonValue details{JsonValue::Object{}};
    std::optional<Usage> usage;
    std::vector<std::string> added_tool_names;
    bool is_error{false};
    std::int64_t timestamp_ms{0};
};

using LlmMessage = std::variant<UserMessage, AssistantMessage, ToolResultMessage>;

struct BashExecutionMessage {
    std::string command;
    std::string output;
    std::optional<int> exit_code;
    bool cancelled{false};
    bool truncated{false};
    std::optional<std::string> full_output_path;
    bool exclude_from_context{false};
    std::int64_t timestamp_ms{0};
};

struct CustomMessage {
    std::string custom_type;
    std::vector<UserContent> content;
    bool display{true};
    JsonValue details{JsonValue::Object{}};
    std::int64_t timestamp_ms{0};
};

struct BranchSummaryMessage {
    std::string summary;
    std::string from_id;
    std::int64_t timestamp_ms{0};
};

struct CompactionSummaryMessage {
    std::string summary;
    std::uint64_t tokens_before{0};
    std::int64_t timestamp_ms{0};
};

using AgentMessage = std::variant<
    UserMessage,
    AssistantMessage,
    ToolResultMessage,
    BashExecutionMessage,
    CustomMessage,
    BranchSummaryMessage,
    CompactionSummaryMessage>;

struct ModelCostRates {
    double input{0.0};
    double output{0.0};
    double cache_read{0.0};
    double cache_write{0.0};
};

struct ModelDescriptor {
    std::string id;
    std::string name;
    std::string api;
    std::string provider;
    std::string base_url;
    bool reasoning{false};
    bool image_input{false};
    bool tool_calling{true};
    std::uint64_t context_window{0};
    std::uint64_t max_tokens{0};
    ModelCostRates cost;

};

struct ToolSpec {
    std::string name;
    std::string description;
    JsonValue parameters{JsonValue::Object{}};
};

struct Context {
    std::string system_prompt;
    std::vector<LlmMessage> messages;
    std::vector<ToolSpec> tools;
};

[[nodiscard]] std::int64_t unix_time_ms();
[[nodiscard]] std::string_view to_string(StopReason reason) noexcept;
[[nodiscard]] std::string_view to_string(ThinkingLevel level) noexcept;
[[nodiscard]] std::optional<ThinkingLevel> parse_thinking_level(std::string_view text) noexcept;
[[nodiscard]] JsonValue to_json(const Usage& usage);
[[nodiscard]] JsonValue to_json(const AgentMessage& message);
[[nodiscard]] Result<AgentMessage> agent_message_from_json(const JsonValue& value);
[[nodiscard]] std::vector<LlmMessage> default_convert_to_llm(const std::vector<AgentMessage>& messages);
[[nodiscard]] std::string message_text(const AgentMessage& message);

}  // namespace runi::ai
