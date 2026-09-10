#include "runi/agent/agent.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <stdexcept>
#include <thread>
#include <type_traits>

#include "runi/core/error.hpp"

namespace runi::agent {
namespace {

template <typename T>
bool is_event(const AgentEvent& event) {
    return std::holds_alternative<T>(event);
}

bool is_assistant(const ai::AgentMessage& message) {
    return std::holds_alternative<ai::AssistantMessage>(message);
}

ToolResult error_tool_result(std::string message, bool terminate = false) {
    ToolResult result;
    result.content.emplace_back(ai::TextContent{std::move(message)});
    result.terminate = terminate;
    return result;
}

ai::AssistantMessage failure_message(
    const ai::ModelDescriptor& model,
    std::string message,
    bool aborted) {
    ai::AssistantMessage result;
    result.content.emplace_back(ai::TextContent{});
    result.api = model.api;
    result.provider = model.provider;
    result.model = model.id;
    result.stop_reason = aborted ? ai::StopReason::Aborted : ai::StopReason::Error;
    result.error_message = std::move(message);
    result.timestamp_ms = ai::unix_time_ms();
    return result;
}

std::vector<ai::ToolCall> tool_calls(const ai::AssistantMessage& message) {
    std::vector<ai::ToolCall> result;
    for (const auto& content : message.content) {
        if (const auto* call = std::get_if<ai::ToolCall>(&content)) result.push_back(*call);
    }
    return result;
}

}  // namespace

class Agent::PendingMessageQueue {
public:
    explicit PendingMessageQueue(QueueMode mode) : mode_(mode) {}

    void enqueue(ai::AgentMessage message) {
        messages_.push_back(std::move(message));
    }

    std::vector<ai::AgentMessage> drain() {
        if (mode_ == QueueMode::All) {
            auto result = std::move(messages_);
            messages_.clear();
            return result;
        }
        if (messages_.empty()) return {};
        std::vector<ai::AgentMessage> result;
        result.push_back(std::move(messages_.front()));
        messages_.erase(messages_.begin());
        return result;
    }

    void clear() { messages_.clear(); }
    [[nodiscard]] bool empty() const noexcept { return messages_.empty(); }
    void set_mode(QueueMode mode) noexcept { mode_ = mode; }

private:
    QueueMode mode_;
    std::vector<ai::AgentMessage> messages_;
};

struct Agent::Impl {
    explicit Impl(AgentOptions options)
        : provider(std::move(options.provider)),
          tool_execution(options.tool_execution),
          steering_queue(options.steering_mode),
          follow_up_queue(options.follow_up_mode),
          convert_to_llm(std::move(options.convert_to_llm)),
          transform_context(std::move(options.transform_context)),
          before_model_request(std::move(options.before_model_request)),
          before_tool_call(std::move(options.before_tool_call)),
          after_tool_call(std::move(options.after_tool_call)),
          should_stop_after_turn(std::move(options.should_stop_after_turn)),
          stream_options(std::move(options.stream_options)) {
        state.system_prompt = std::move(options.system_prompt);
        state.model = std::move(options.model);
        state.thinking_level = options.thinking_level;
        state.tools = std::move(options.tools);
        state.messages = std::move(options.messages);
        if (!convert_to_llm) convert_to_llm = ai::default_convert_to_llm;
    }

    struct FinalizedToolCall {
        ai::ToolCall call;
        ToolResult result;
        bool is_error{false};
    };

    struct PreparedToolCall {
        ai::ToolCall call;
        ToolPtr tool;
        JsonValue::Object arguments;
        std::optional<FinalizedToolCall> immediate;
    };

    struct ToolBatch {
        std::vector<ai::ToolResultMessage> messages;
        bool terminate{false};
    };

    mutable std::mutex mutex;
    std::mutex emit_mutex;
    std::condition_variable idle_condition;
    AgentState state;
    std::shared_ptr<ai::IModelProvider> provider;
    ToolExecutionMode tool_execution;
    PendingMessageQueue steering_queue;
    PendingMessageQueue follow_up_queue;
    ConvertToLlm convert_to_llm;
    TransformContext transform_context;
    BeforeModelRequest before_model_request;
    BeforeToolCall before_tool_call;
    AfterToolCall after_tool_call;
    ShouldStopAfterTurn should_stop_after_turn;
    ai::StreamOptions stream_options;
    std::map<std::size_t, EventListener> listeners;
    std::size_t next_listener_id{1};
    bool active{false};
    std::stop_source stop_source;
    AgentRun async_run;

    Result<void> emit(const AgentEvent& event) {
        std::lock_guard event_lock(emit_mutex);
        std::vector<EventListener> listeners_copy;
        std::stop_token token;
        {
            std::lock_guard lock(mutex);
            reduce(event);
            token = stop_source.get_token();
            listeners_copy.reserve(listeners.size());
            for (const auto& [_, listener] : listeners) listeners_copy.push_back(listener);
        }
        for (const auto& listener : listeners_copy) {
            if (!listener) continue;
            auto result = listener(event, token);
            if (!result) return result;
        }
        return Result<void>::success();
    }

    void reduce(const AgentEvent& event) {
        std::visit([&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, MessageStartEvent>) {
                state.streaming_message = value.message;
            } else if constexpr (std::is_same_v<T, MessageUpdateEvent>) {
                state.streaming_message = ai::AgentMessage(value.message);
            } else if constexpr (std::is_same_v<T, MessageEndEvent>) {
                state.streaming_message.reset();
                state.messages.push_back(value.message);
            } else if constexpr (std::is_same_v<T, ToolExecutionStartEvent>) {
                state.pending_tool_calls.insert(value.tool_call_id);
            } else if constexpr (std::is_same_v<T, ToolExecutionEndEvent>) {
                state.pending_tool_calls.erase(value.tool_call_id);
            } else if constexpr (std::is_same_v<T, TurnEndEvent>) {
                if (value.message.error_message) state.error_message = value.message.error_message;
            } else if constexpr (std::is_same_v<T, AgentEndEvent>) {
                state.streaming_message.reset();
            }
        }, event);
    }

    std::vector<ai::AgentMessage> drain_steering() {
        std::lock_guard lock(mutex);
        return steering_queue.drain();
    }

    std::vector<ai::AgentMessage> drain_follow_up() {
        std::lock_guard lock(mutex);
        return follow_up_queue.drain();
    }

    ToolPtr find_tool(std::string_view name) const {
        std::lock_guard lock(mutex);
        const auto iterator = std::find_if(state.tools.begin(), state.tools.end(), [&](const ToolPtr& tool) {
            return tool && tool->descriptor().name == name;
        });
        return iterator == state.tools.end() ? nullptr : *iterator;
    }

    PreparedToolCall prepare_tool_call(
        const ai::AssistantMessage& assistant,
        const ai::ToolCall& call,
        std::stop_token token) {
        PreparedToolCall prepared;
        prepared.call = call;
        prepared.tool = find_tool(call.name);
        if (!prepared.tool) {
            prepared.immediate = FinalizedToolCall{call, error_tool_result("Tool " + call.name + " not found"), true};
            return prepared;
        }
        auto validated = prepared.tool->validate(call.arguments);
        if (!validated) {
            prepared.immediate = FinalizedToolCall{call, error_tool_result(validated.error().message), true};
            return prepared;
        }
        prepared.arguments = std::move(validated.value());
        if (before_tool_call) {
            auto before = before_tool_call(BeforeToolCallContext{assistant, call, prepared.arguments}, token);
            if (!before) {
                prepared.immediate = FinalizedToolCall{call, error_tool_result(before.error().message), true};
                return prepared;
            }
            if (before.value().block) {
                prepared.immediate = FinalizedToolCall{
                    call,
                    error_tool_result(
                        before.value().reason.empty() ? "Tool execution was blocked" : before.value().reason,
                        before.value().terminate),
                    true,
                };
                return prepared;
            }
        }
        if (token.stop_requested()) {
            prepared.immediate = FinalizedToolCall{call, error_tool_result("Operation aborted"), true};
        }
        return prepared;
    }

    FinalizedToolCall execute_prepared(
        const ai::AssistantMessage& assistant,
        const PreparedToolCall& prepared,
        std::stop_token token) {
        if (prepared.immediate) return *prepared.immediate;
        auto accepting_updates = std::make_shared<std::atomic_bool>(true);
        auto executed = prepared.tool->execute(
            prepared.call.id,
            prepared.arguments,
            token,
            [this, accepting_updates, call = prepared.call](const ToolResult& update) {
                if (!accepting_updates->load()) return;
                static_cast<void>(emit(ToolExecutionUpdateEvent{
                    call.id, call.name, call.arguments, update,
                }));
            });
        accepting_updates->store(false);

        FinalizedToolCall finalized;
        finalized.call = prepared.call;
        if (!executed) {
            finalized.result = error_tool_result(executed.error().message);
            finalized.is_error = true;
        } else {
            finalized.result = std::move(executed.value());
        }

        if (after_tool_call) {
            auto after = after_tool_call(AfterToolCallContext{
                assistant, prepared.call, prepared.arguments, finalized.result, finalized.is_error,
            }, token);
            if (!after) {
                finalized.result = error_tool_result(after.error().message);
                finalized.is_error = true;
            } else {
                if (after.value().content) finalized.result.content = std::move(*after.value().content);
                if (after.value().details) finalized.result.details = std::move(*after.value().details);
                if (after.value().usage) finalized.result.usage = std::move(*after.value().usage);
                if (after.value().terminate) finalized.result.terminate = *after.value().terminate;
                if (after.value().is_error) finalized.is_error = *after.value().is_error;
            }
        }
        return finalized;
    }

    Result<void> emit_tool_end(const FinalizedToolCall& finalized) {
        return emit(ToolExecutionEndEvent{
            finalized.call.id,
            finalized.call.name,
            finalized.result,
            finalized.is_error,
        });
    }

    Result<ai::ToolResultMessage> emit_tool_result_message(const FinalizedToolCall& finalized) {
        ai::ToolResultMessage message;
        message.tool_call_id = finalized.call.id;
        message.tool_name = finalized.call.name;
        message.content = finalized.result.content;
        message.details = finalized.result.details;
        message.usage = finalized.result.usage;
        message.added_tool_names = finalized.result.added_tool_names;
        message.is_error = finalized.is_error;
        message.timestamp_ms = ai::unix_time_ms();
        auto emitted = emit(MessageStartEvent{ai::AgentMessage(message)});
        if (!emitted) return Result<ai::ToolResultMessage>::failure(emitted.error());
        emitted = emit(MessageEndEvent{ai::AgentMessage(message)});
        if (!emitted) return Result<ai::ToolResultMessage>::failure(emitted.error());
        return Result<ai::ToolResultMessage>::success(std::move(message));
    }

    static bool terminate_batch(const std::vector<FinalizedToolCall>& calls) {
        return !calls.empty() && std::all_of(calls.begin(), calls.end(), [](const auto& call) {
            return call.result.terminate;
        });
    }

    Result<ToolBatch> fail_truncated_calls(const std::vector<ai::ToolCall>& calls) {
        ToolBatch batch;
        for (const auto& call : calls) {
            auto emitted = emit(ToolExecutionStartEvent{call.id, call.name, call.arguments});
            if (!emitted) return Result<ToolBatch>::failure(emitted.error());
            FinalizedToolCall finalized{
                call,
                error_tool_result(
                    "Tool call \"" + call.name +
                    "\" was not executed: the response hit the output token limit, so its arguments may be truncated."),
                true,
            };
            emitted = emit_tool_end(finalized);
            if (!emitted) return Result<ToolBatch>::failure(emitted.error());
            auto message = emit_tool_result_message(finalized);
            if (!message) return Result<ToolBatch>::failure(message.error());
            batch.messages.push_back(std::move(message.value()));
        }
        return Result<ToolBatch>::success(std::move(batch));
    }

    Result<ToolBatch> execute_tools(
        const ai::AssistantMessage& assistant,
        const std::vector<ai::ToolCall>& calls,
        std::stop_token token) {
        bool sequential = tool_execution == ToolExecutionMode::Sequential;
        if (!sequential) {
            for (const auto& call : calls) {
                const auto tool = find_tool(call.name);
                if (tool && tool->descriptor().execution_mode == ToolExecutionMode::Sequential) {
                    sequential = true;
                    break;
                }
            }
        }

        std::vector<PreparedToolCall> prepared_calls;
        prepared_calls.reserve(calls.size());
        for (const auto& call : calls) {
            auto emitted = emit(ToolExecutionStartEvent{call.id, call.name, call.arguments});
            if (!emitted) return Result<ToolBatch>::failure(emitted.error());
            prepared_calls.push_back(prepare_tool_call(assistant, call, token));
            if (token.stop_requested()) break;
        }

        std::vector<FinalizedToolCall> finalized;
        finalized.reserve(prepared_calls.size());
        if (sequential) {
            for (const auto& prepared : prepared_calls) {
                auto outcome = execute_prepared(assistant, prepared, token);
                auto emitted = emit_tool_end(outcome);
                if (!emitted) return Result<ToolBatch>::failure(emitted.error());
                finalized.push_back(std::move(outcome));
                if (token.stop_requested()) break;
            }
        } else {
            std::vector<std::future<FinalizedToolCall>> futures;
            futures.reserve(prepared_calls.size());
            for (const auto& prepared : prepared_calls) {
                if (prepared.immediate) {
                    auto emitted = emit_tool_end(*prepared.immediate);
                    if (!emitted) return Result<ToolBatch>::failure(emitted.error());
                    std::promise<FinalizedToolCall> promise;
                    promise.set_value(*prepared.immediate);
                    futures.push_back(promise.get_future());
                } else {
                    futures.push_back(std::async(std::launch::async, [this, assistant, prepared, token]() {
                        auto outcome = execute_prepared(assistant, prepared, token);
                        static_cast<void>(emit_tool_end(outcome));
                        return outcome;
                    }));
                }
            }
            for (auto& future : futures) finalized.push_back(future.get());
        }

        ToolBatch batch;
        batch.terminate = terminate_batch(finalized);
        for (const auto& outcome : finalized) {
            auto message = emit_tool_result_message(outcome);
            if (!message) return Result<ToolBatch>::failure(message.error());
            batch.messages.push_back(std::move(message.value()));
        }
        return Result<ToolBatch>::success(std::move(batch));
    }

    Result<ai::AssistantMessage> stream_assistant(
        const std::vector<ai::AgentMessage>& context_messages,
        std::stop_token token) {
        if (!provider) return Result<ai::AssistantMessage>::failure(make_error(
            ErrorCategory::Configuration, "missing_provider", "no model provider is configured"));

        std::vector<ai::AgentMessage> transformed = context_messages;
        if (transform_context) transformed = transform_context(context_messages, token);

        ai::Context context;
        AgentState snapshot;
        {
            std::lock_guard lock(mutex);
            snapshot = state;
        }
        context.system_prompt = snapshot.system_prompt;
        context.messages = convert_to_llm(transformed);
        for (const auto& tool : snapshot.tools) {
            if (!tool) continue;
            const auto& descriptor = tool->descriptor();
            context.tools.push_back(ai::ToolSpec{descriptor.name, descriptor.description, descriptor.parameters});
        }

        bool saw_start = false;
        auto result = provider->stream(
            snapshot.model,
            context,
            stream_options,
            [&](const ai::AssistantDelta& delta) -> Result<void> {
                if (delta.kind == ai::AssistantDeltaKind::Start) {
                    saw_start = true;
                    return emit(MessageStartEvent{ai::AgentMessage(delta.partial)});
                }
                return emit(MessageUpdateEvent{delta.partial, delta});
            },
            token);
        if (!result) return result;
        if (!saw_start) {
            auto emitted = emit(MessageStartEvent{ai::AgentMessage(result.value())});
            if (!emitted) return Result<ai::AssistantMessage>::failure(emitted.error());
        }
        auto emitted = emit(MessageEndEvent{ai::AgentMessage(result.value())});
        if (!emitted) return Result<ai::AssistantMessage>::failure(emitted.error());
        return result;
    }

    Result<void> reserve_run() {
        {
            std::lock_guard lock(mutex);
            if (active) return Result<void>::failure(make_error(
                ErrorCategory::Validation, "agent_busy", "agent is already processing"));
            active = true;
            stop_source = std::stop_source{};
            state.is_streaming = true;
            state.streaming_message.reset();
            state.error_message.reset();
        }
        return Result<void>::success();
    }

    void finish_run() {
        std::lock_guard lock(mutex);
        state.is_streaming = false;
        state.streaming_message.reset();
        state.pending_tool_calls.clear();
        active = false;
        idle_condition.notify_all();
    }

    Result<void> run_reserved(std::vector<ai::AgentMessage> prompts, bool continuation) {

        struct Finish {
            Impl& impl;
            ~Finish() { impl.finish_run(); }
        } finish{*this};

        try {
            const auto token = stop_source.get_token();
            std::vector<ai::AgentMessage> context_messages;
            {
                std::lock_guard lock(mutex);
                context_messages = state.messages;
            }
            std::vector<ai::AgentMessage> new_messages;
            auto emitted = emit(AgentStartEvent{});
            if (!emitted) return emitted;
            emitted = emit(TurnStartEvent{});
            if (!emitted) return emitted;
            if (!continuation) {
                for (const auto& prompt_message : prompts) {
                    emitted = emit(MessageStartEvent{prompt_message});
                    if (!emitted) return emitted;
                    emitted = emit(MessageEndEvent{prompt_message});
                    if (!emitted) return emitted;
                    context_messages.push_back(prompt_message);
                    new_messages.push_back(prompt_message);
                }
            }

            bool first_turn = true;
            auto pending = drain_steering();
            while (true) {
                bool has_more_tool_calls = true;
                while (has_more_tool_calls || !pending.empty()) {
                    if (!first_turn) {
                        emitted = emit(TurnStartEvent{});
                        if (!emitted) return emitted;
                    }
                    first_turn = false;
                    for (const auto& pending_message : pending) {
                        emitted = emit(MessageStartEvent{pending_message});
                        if (!emitted) return emitted;
                        emitted = emit(MessageEndEvent{pending_message});
                        if (!emitted) return emitted;
                        context_messages.push_back(pending_message);
                        new_messages.push_back(pending_message);
                    }
                    pending.clear();

                    // Safe point before every model request: the hook may
                    // replace the active context (e.g. after compaction);
                    // the loop copy and AgentState must stay in sync.
                    if (before_model_request) {
                        auto checked = before_model_request(context_messages, token);
                        if (!checked) return Result<void>::failure(checked.error());
                        if (checked.value()) {
                            context_messages = std::move(*checked.value());
                            std::lock_guard lock(mutex);
                            state.messages = context_messages;
                        }
                    }

                    auto assistant = stream_assistant(context_messages, token);
                    if (!assistant) {
                        auto failed = failure_message(state.model, assistant.error().message, token.stop_requested());
                        emitted = emit(MessageStartEvent{ai::AgentMessage(failed)});
                        if (!emitted) return emitted;
                        emitted = emit(MessageEndEvent{ai::AgentMessage(failed)});
                        if (!emitted) return emitted;
                        assistant = Result<ai::AssistantMessage>::success(std::move(failed));
                    }
                    context_messages.emplace_back(assistant.value());
                    new_messages.emplace_back(assistant.value());

                    if (assistant.value().stop_reason == ai::StopReason::Error ||
                        assistant.value().stop_reason == ai::StopReason::Aborted) {
                        emitted = emit(TurnEndEvent{assistant.value(), {}});
                        if (!emitted) return emitted;
                        return emit(AgentEndEvent{new_messages});
                    }

                    const auto calls = tool_calls(assistant.value());
                    std::vector<ai::ToolResultMessage> tool_results;
                    has_more_tool_calls = false;
                    if (!calls.empty()) {
                        auto batch = assistant.value().stop_reason == ai::StopReason::Length
                            ? fail_truncated_calls(calls)
                            : execute_tools(assistant.value(), calls, token);
                        if (!batch) return Result<void>::failure(batch.error());
                        tool_results = std::move(batch.value().messages);
                        has_more_tool_calls = !batch.value().terminate;
                        for (const auto& tool_result : tool_results) {
                            context_messages.emplace_back(tool_result);
                            new_messages.emplace_back(tool_result);
                        }
                    }
                    emitted = emit(TurnEndEvent{assistant.value(), tool_results});
                    if (!emitted) return emitted;

                    if (should_stop_after_turn && should_stop_after_turn(
                        TurnResultContext{assistant.value(), tool_results, context_messages}, token)) {
                        return emit(AgentEndEvent{new_messages});
                    }
                    pending = drain_steering();
                }
                auto follow_ups = drain_follow_up();
                if (!follow_ups.empty()) {
                    pending = std::move(follow_ups);
                    continue;
                }
                break;
            }
            return emit(AgentEndEvent{new_messages});
        } catch (const std::exception& error) {
            return Result<void>::failure(make_error(ErrorCategory::Internal, "agent_exception", error.what()));
        }
    }

    Result<void> run(std::vector<ai::AgentMessage> prompts, bool continuation) {
        auto reserved = reserve_run();
        if (!reserved) return reserved;
        return run_reserved(std::move(prompts), continuation);
    }

    Result<AgentRun> run_async(std::vector<ai::AgentMessage> prompts, bool continuation) {
        auto reserved = reserve_run();
        if (!reserved) return Result<AgentRun>::failure(reserved.error());
        try {
            auto future = std::async(std::launch::async,
                [this, prompts = std::move(prompts), continuation]() mutable {
                    return run_reserved(std::move(prompts), continuation);
                }).share();
            {
                std::lock_guard lock(mutex);
                async_run = future;
            }
            return Result<AgentRun>::success(std::move(future));
        } catch (const std::exception& error) {
            finish_run();
            return Result<AgentRun>::failure(make_error(
                ErrorCategory::Internal, "async_launch_failed", error.what()));
        }
    }
};

Agent::Agent(AgentOptions options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Agent::~Agent() {
    abort();
    wait_for_idle();
}

Result<void> Agent::prompt(std::string text, std::vector<ai::ImageContent> images) {
    ai::UserMessage message;
    message.content.emplace_back(ai::TextContent{std::move(text)});
    for (auto& image : images) message.content.emplace_back(std::move(image));
    message.timestamp_ms = ai::unix_time_ms();
    return prompt({ai::AgentMessage(std::move(message))});
}

Result<void> Agent::prompt(std::vector<ai::AgentMessage> messages) {
    return impl_->run(std::move(messages), false);
}

Result<AgentRun> Agent::prompt_async(std::string text, std::vector<ai::ImageContent> images) {
    ai::UserMessage message;
    message.content.emplace_back(ai::TextContent{std::move(text)});
    for (auto& image : images) message.content.emplace_back(std::move(image));
    message.timestamp_ms = ai::unix_time_ms();
    return prompt_async({ai::AgentMessage(std::move(message))});
}

Result<AgentRun> Agent::prompt_async(std::vector<ai::AgentMessage> messages) {
    return impl_->run_async(std::move(messages), false);
}

Result<void> Agent::continue_run() {
    std::vector<ai::AgentMessage> queued;
    bool assistant_tail = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->state.messages.empty()) return Result<void>::failure(make_error(
            ErrorCategory::Validation, "empty_context", "cannot continue without messages"));
        assistant_tail = is_assistant(impl_->state.messages.back());
        if (assistant_tail) {
            queued = impl_->steering_queue.drain();
            if (queued.empty()) queued = impl_->follow_up_queue.drain();
            if (queued.empty()) return Result<void>::failure(make_error(
                ErrorCategory::Validation, "assistant_tail", "cannot continue from an assistant message"));
        }
    }
    if (assistant_tail) return impl_->run(std::move(queued), false);
    return impl_->run({}, true);
}

void Agent::abort() {
    std::lock_guard lock(impl_->mutex);
    impl_->stop_source.request_stop();
}

void Agent::wait_for_idle() {
    std::unique_lock lock(impl_->mutex);
    impl_->idle_condition.wait(lock, [&] { return !impl_->active; });
}

void Agent::reset() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active) throw std::logic_error("agent is active");
    impl_->state.messages.clear();
    impl_->state.streaming_message.reset();
    impl_->state.pending_tool_calls.clear();
    impl_->state.error_message.reset();
    impl_->steering_queue.clear();
    impl_->follow_up_queue.clear();
}

void Agent::steer(ai::AgentMessage message) {
    std::lock_guard lock(impl_->mutex);
    impl_->steering_queue.enqueue(std::move(message));
}

void Agent::follow_up(ai::AgentMessage message) {
    std::lock_guard lock(impl_->mutex);
    impl_->follow_up_queue.enqueue(std::move(message));
}

void Agent::clear_steering_queue() {
    std::lock_guard lock(impl_->mutex);
    impl_->steering_queue.clear();
}

void Agent::clear_follow_up_queue() {
    std::lock_guard lock(impl_->mutex);
    impl_->follow_up_queue.clear();
}

void Agent::clear_all_queues() {
    std::lock_guard lock(impl_->mutex);
    impl_->steering_queue.clear();
    impl_->follow_up_queue.clear();
}

bool Agent::has_queued_messages() const {
    std::lock_guard lock(impl_->mutex);
    return !impl_->steering_queue.empty() || !impl_->follow_up_queue.empty();
}

std::size_t Agent::add_listener(EventListener listener) {
    std::lock_guard lock(impl_->mutex);
    const auto id = impl_->next_listener_id++;
    impl_->listeners.emplace(id, std::move(listener));
    return id;
}

void Agent::remove_listener(std::size_t id) {
    std::lock_guard lock(impl_->mutex);
    impl_->listeners.erase(id);
}

AgentState Agent::state() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}

void Agent::set_model(ai::ModelDescriptor model, std::shared_ptr<ai::IModelProvider> provider) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active) throw std::logic_error("cannot change model while agent is active");
    impl_->state.model = std::move(model);
    impl_->provider = std::move(provider);
}

void Agent::set_thinking_level(ai::ThinkingLevel level) {
    std::lock_guard lock(impl_->mutex);
    impl_->state.thinking_level = level;
    impl_->stream_options.reasoning = level == ai::ThinkingLevel::Off ? std::nullopt : std::optional(level);
}

void Agent::set_tools(std::vector<ToolPtr> tools) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->active) throw std::logic_error("cannot change tools while agent is active");
    impl_->state.tools = std::move(tools);
}

void Agent::set_tool_execution(ToolExecutionMode mode) {
    std::lock_guard lock(impl_->mutex);
    impl_->tool_execution = mode;
}

void Agent::replace_messages(std::vector<ai::AgentMessage> messages) {
    std::lock_guard lock(impl_->mutex);
    impl_->state.messages = std::move(messages);
}

std::string event_name(const AgentEvent& event) {
    return std::visit([](const auto& value) -> std::string {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, AgentStartEvent>) return "agent_start";
        if constexpr (std::is_same_v<T, AgentEndEvent>) return "agent_end";
        if constexpr (std::is_same_v<T, TurnStartEvent>) return "turn_start";
        if constexpr (std::is_same_v<T, TurnEndEvent>) return "turn_end";
        if constexpr (std::is_same_v<T, MessageStartEvent>) return "message_start";
        if constexpr (std::is_same_v<T, MessageUpdateEvent>) return "message_update";
        if constexpr (std::is_same_v<T, MessageEndEvent>) return "message_end";
        if constexpr (std::is_same_v<T, ToolExecutionStartEvent>) return "tool_execution_start";
        if constexpr (std::is_same_v<T, ToolExecutionUpdateEvent>) return "tool_execution_update";
        return "tool_execution_end";
    }, event);
}

}  // namespace runi::agent
