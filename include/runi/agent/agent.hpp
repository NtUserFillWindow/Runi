#pragma once

#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

#include "runi/agent/tool.hpp"
#include "runi/ai/provider.hpp"

namespace runi::agent {

enum class QueueMode {
    All,
    OneAtATime,
};

struct AgentStartEvent {};
struct AgentEndEvent { 
    std::vector<ai::AgentMessage> messages; 
};
struct TurnStartEvent {};
struct TurnEndEvent {
    ai::AssistantMessage message;
    std::vector<ai::ToolResultMessage> tool_results;
};
struct MessageStartEvent { 
    ai::AgentMessage message; 
};
struct MessageUpdateEvent { 
    ai::AssistantMessage message; 
    ai::AssistantDelta delta; 
};
struct MessageEndEvent { 
    ai::AgentMessage message; 
};
struct ToolExecutionStartEvent { 
    std::string tool_call_id; 
    std::string tool_name; 
    JsonValue::Object arguments; 
};
struct ToolExecutionUpdateEvent {
    std::string tool_call_id;
    std::string tool_name;
    JsonValue::Object arguments;
    ToolResult partial_result;
};
struct ToolExecutionEndEvent {
    std::string tool_call_id;
    std::string tool_name;
    ToolResult result;
    bool is_error{false};
};

using AgentEvent = std::variant<
    AgentStartEvent,
    AgentEndEvent,
    TurnStartEvent,
    TurnEndEvent,
    MessageStartEvent,
    MessageUpdateEvent,
    MessageEndEvent,
    ToolExecutionStartEvent,
    ToolExecutionUpdateEvent,
    ToolExecutionEndEvent>;

struct BeforeToolCallContext {
    ai::AssistantMessage assistant_message;
    ai::ToolCall tool_call;
    JsonValue::Object arguments;
};

struct BeforeToolCallResult {
    bool block{false};
    std::string reason;
    bool terminate{false};
};

struct AfterToolCallContext {
    ai::AssistantMessage assistant_message;
    ai::ToolCall tool_call;
    JsonValue::Object arguments;
    ToolResult result;
    bool is_error{false};
};

struct AfterToolCallResult {
    std::optional<std::vector<ai::ToolContent>> content;
    std::optional<JsonValue> details;
    std::optional<ai::Usage> usage;
    std::optional<bool> is_error;
    std::optional<bool> terminate;
};

struct TurnResultContext {
    ai::AssistantMessage message;
    std::vector<ai::ToolResultMessage> tool_results;
    std::vector<ai::AgentMessage> messages;
};

using ConvertToLlm = std::function<std::vector<ai::LlmMessage>(const std::vector<ai::AgentMessage>&)>;
using TransformContext = std::function<std::vector<ai::AgentMessage>(
    const std::vector<ai::AgentMessage>&, std::stop_token)>;
using BeforeModelRequest = std::function<Result<std::optional<std::vector<ai::AgentMessage>>>(
    const std::vector<ai::AgentMessage>&, std::stop_token)>;
using BeforeToolCall = std::function<Result<BeforeToolCallResult>(
    const BeforeToolCallContext&, std::stop_token)>;
using AfterToolCall = std::function<Result<AfterToolCallResult>(
    const AfterToolCallContext&, std::stop_token)>;
using ShouldStopAfterTurn = std::function<bool(const TurnResultContext&, std::stop_token)>;
using EventListener = std::function<Result<void>(const AgentEvent&, std::stop_token)>;

struct AgentOptions {
    ai::ModelDescriptor model;
    std::shared_ptr<ai::IModelProvider> provider;
    std::string system_prompt;
    ai::ThinkingLevel thinking_level{ai::ThinkingLevel::Off};
    std::vector<ToolPtr> tools;
    std::vector<ai::AgentMessage> messages;
    ToolExecutionMode tool_execution{ToolExecutionMode::Parallel};
    QueueMode steering_mode{QueueMode::OneAtATime};
    QueueMode follow_up_mode{QueueMode::OneAtATime};
    ConvertToLlm convert_to_llm;
    TransformContext transform_context;
    BeforeModelRequest before_model_request;
    BeforeToolCall before_tool_call;
    AfterToolCall after_tool_call;
    ShouldStopAfterTurn should_stop_after_turn;
    ai::StreamOptions stream_options;
};

struct AgentState {
    std::string system_prompt;
    ai::ModelDescriptor model;
    ai::ThinkingLevel thinking_level{ai::ThinkingLevel::Off};
    std::vector<ToolPtr> tools;
    std::vector<ai::AgentMessage> messages;
    bool is_streaming{false};
    std::optional<ai::AgentMessage> streaming_message;
    std::unordered_set<std::string> pending_tool_calls;
    std::optional<std::string> error_message;
};

using AgentRun = std::shared_future<Result<void>>;

class Agent {
public:
    explicit Agent(AgentOptions options);
    ~Agent();

    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;

    [[nodiscard]] Result<void> prompt(std::string text, std::vector<ai::ImageContent> images = {});
    [[nodiscard]] Result<void> prompt(std::vector<ai::AgentMessage> messages);
    [[nodiscard]] Result<AgentRun> prompt_async(
        std::string text,
        std::vector<ai::ImageContent> images = {});
    [[nodiscard]] Result<AgentRun> prompt_async(std::vector<ai::AgentMessage> messages);
    [[nodiscard]] Result<void> continue_run();
    void abort();
    void wait_for_idle();
    void reset();

    void steer(ai::AgentMessage message);
    void follow_up(ai::AgentMessage message);
    void clear_steering_queue();
    void clear_follow_up_queue();
    void clear_all_queues();
    [[nodiscard]] bool has_queued_messages() const;

    [[nodiscard]] std::size_t add_listener(EventListener listener);
    void remove_listener(std::size_t id);

    [[nodiscard]] AgentState state() const;
    void set_model(ai::ModelDescriptor model, std::shared_ptr<ai::IModelProvider> provider);
    void set_thinking_level(ai::ThinkingLevel level);
    void set_tools(std::vector<ToolPtr> tools);
    void set_tool_execution(ToolExecutionMode mode);
    // Replaces the active message list in place. Safe when called from the
    // agent's own run thread at a before_model_request safe point, or from any
    // thread while the agent is idle.
    void replace_messages(std::vector<ai::AgentMessage> messages);

private:
    class PendingMessageQueue;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::string event_name(const AgentEvent& event);

}  // namespace runi::agent
