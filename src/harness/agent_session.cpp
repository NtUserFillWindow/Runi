#include "runi/harness/agent_session.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/harness/compaction.hpp"

namespace runi::harness {
namespace {

using CompactionResult = Result<std::optional<std::vector<ai::AgentMessage>>>;

CompactionResult compaction_failure(ErrorCategory category, std::string code, std::string message) {
    return CompactionResult::failure(make_error(category, std::move(code), std::move(message)));
}

}  // namespace

AgentSession::AgentSession(AgentSessionOptions options)
    : model_(std::move(options.model)), provider_(std::move(options.provider)),
      session_(std::move(options.session)), resources_(std::move(options.resources)),
      tools_(std::move(options.tools)), thinking_level_(options.thinking_level),
      stream_options_(options.stream_options),
      compaction_reserve_tokens_(options.compaction_reserve_tokens),
      compaction_keep_tokens_(options.compaction_keep_tokens),
      compaction_summary_tokens_(options.compaction_summary_tokens),
      compaction_threshold_ratio_(options.compaction_threshold_ratio),
      auto_compaction_(options.auto_compaction) {
    if (model_.context_window > 0 && compaction_reserve_tokens_ >= model_.context_window) {
        throw std::invalid_argument(
            "compaction reserve tokens must be smaller than the model context window");
    }
    if (compaction_summary_tokens_ == 0) {
        throw std::invalid_argument("compaction summary tokens must be greater than zero");
    }
    if (!std::isfinite(compaction_threshold_ratio_) || compaction_threshold_ratio_ <= 0.0 || compaction_threshold_ratio_ > 1.0) {
        throw std::invalid_argument("compaction threshold ratio must be in the range (0, 1]");
    }
    const auto context = session_.build_context();
    if (context.thinking_level) thinking_level_ = *context.thinking_level;
    system_prompt_ = build_system_prompt(session_.cwd(), tools_, resources_);
    rebuild_agent();
}

AgentSession::~AgentSession() = default;

void AgentSession::rebuild_agent() {
    agent::AgentOptions options;
    options.model = model_;
    options.provider = provider_;
    options.system_prompt = system_prompt_;
    options.thinking_level = thinking_level_;
    options.tools = tools_;
    options.messages = session_.build_context().messages;
    options.convert_to_llm = ai::default_convert_to_llm;
    options.before_model_request =
        [this](const std::vector<ai::AgentMessage>& upcoming, std::stop_token token) {
            return run_before_model_request(upcoming, token);
        };
    options.stream_options = stream_options_;
    agent_ = std::make_unique<agent::Agent>(std::move(options));
    subscribe_to_agent();
}

void AgentSession::subscribe_to_agent() {
    internal_subscription_ = agent_->add_listener([this](const auto& event, std::stop_token token) {
        return handle_event(event, token);
    });
}

Result<void> AgentSession::handle_event(const agent::AgentEvent& event, std::stop_token token) {
    if (const auto* ended = std::get_if<agent::MessageEndEvent>(&event)) {
        auto appended = session_.append_message(ended->message);
        if (!appended) return Result<void>::failure(appended.error());
    } else if (std::holds_alternative<agent::AgentEndEvent>(event)) {
        // The run just finished: execute a queued manual compaction at this
        // safe point instead of interrupting the run earlier.
        std::lock_guard lock(compaction_mutex_);
        if (pending_compaction_) {
            auto custom = std::move(*pending_compaction_);
            pending_compaction_.reset();
            auto flushed = compact_internal(custom, true, token);
            if (!flushed) return Result<void>::failure(flushed.error());
        }
    }
    std::vector<agent::EventListener> listeners;
    {
        std::lock_guard lock(listener_mutex_);
        listeners.reserve(listeners_.size());
        for (const auto& [_, listener] : listeners_) listeners.push_back(listener);
    }
    for (const auto& listener : listeners) {
        if (!listener) continue;
        auto result = listener(event, token);
        if (!result) return result;
    }
    return Result<void>::success();
}

Result<void> AgentSession::prompt(std::string text, std::vector<ai::ImageContent> images) {
    if (const auto expanded = expand_prompt_template(resources_, text)) text = *expanded;
    return agent_->prompt(std::move(text), std::move(images));
}

Result<agent::AgentRun> AgentSession::prompt_async(
    std::string text,
    std::vector<ai::ImageContent> images) {
    if (const auto expanded = expand_prompt_template(resources_, text)) text = *expanded;
    return agent_->prompt_async(std::move(text), std::move(images));
}

Result<void> AgentSession::continue_run() { return agent_->continue_run(); }
void AgentSession::steer(ai::AgentMessage message) { agent_->steer(std::move(message)); }
void AgentSession::follow_up(ai::AgentMessage message) { agent_->follow_up(std::move(message)); }
void AgentSession::abort() { agent_->abort(); }
void AgentSession::wait_for_idle() { agent_->wait_for_idle(); }

Result<void> AgentSession::set_model(
    ai::ModelDescriptor model,
    std::shared_ptr<ai::IModelProvider> provider) {
    if (!provider) return Result<void>::failure(make_error(
        ErrorCategory::Validation, "missing_provider", "model provider must not be null"));
    auto persisted = session_.append_model_change(model.provider, model.id);
    if (!persisted) return Result<void>::failure(persisted.error());
    model_ = std::move(model);
    provider_ = std::move(provider);
    agent_->set_model(model_, provider_);
    return Result<void>::success();
}

Result<void> AgentSession::set_thinking_level(ai::ThinkingLevel level) {
    auto persisted = session_.append_thinking_level_change(level);
    if (!persisted) return Result<void>::failure(persisted.error());
    thinking_level_ = level;
    agent_->set_thinking_level(level);
    return Result<void>::success();
}

void AgentSession::set_tools(std::vector<agent::ToolPtr> tools) {
    tools_ = std::move(tools);
    system_prompt_ = build_system_prompt(session_.cwd(), tools_, resources_);
    rebuild_agent();
}

Result<void> AgentSession::branch(const std::optional<std::string>& entry_id) {
    auto result = session_.branch(entry_id);
    if (!result) return result;
    {
        std::lock_guard lock(compaction_mutex_);
        last_compaction_leaf_.reset();
    }
    rebuild_agent();
    return Result<void>::success();
}

Result<std::string> AgentSession::branch_with_summary(
    const std::optional<std::string>& entry_id,
    std::string from_id,
    std::string summary) {
    auto result = session_.branch_with_summary(entry_id, std::move(from_id), std::move(summary));
    if (!result) return result;
    {
        std::lock_guard lock(compaction_mutex_);
        last_compaction_leaf_.reset();
    }
    rebuild_agent();
    return result;
}

Result<std::filesystem::path> AgentSession::clone_active_branch(
    std::optional<std::filesystem::path> target_dir) {
    return session_.clone_active_branch(std::move(target_dir));
}

std::uint64_t AgentSession::estimated_context_tokens() const {
    return compaction::estimate_request_tokens(
        system_prompt_, tools_, session_.build_context().messages);
}

Result<void> AgentSession::auto_compact_if_needed() {
    if (!auto_compaction_) return Result<void>::success();
    if (agent_ && agent_->state().is_streaming) return Result<void>::success();
    std::lock_guard lock(compaction_mutex_);
    auto guarded = context_guard_locked(session_.build_context().messages, {});
    if (!guarded) return Result<void>::failure(guarded.error());
    return Result<void>::success();
}

Result<void> AgentSession::compact(std::optional<std::string> custom_instructions) {
    std::lock_guard lock(compaction_mutex_);
    if (agent_ && agent_->state().is_streaming) {
        if (custom_instructions && !custom_instructions->empty()) {
            if (pending_compaction_ && !pending_compaction_->empty()) {
                *pending_compaction_ += "\n" + *custom_instructions;
            } else {
                pending_compaction_ = std::move(custom_instructions);
            }
        } else if (!pending_compaction_) {
            pending_compaction_ = std::string{};
        }
        return Result<void>::success();
    }
    auto done = compact_internal(custom_instructions, false, {});
    if (!done) return Result<void>::failure(done.error());
    return Result<void>::success();
}

CompactionResult AgentSession::run_before_model_request(
    const std::vector<ai::AgentMessage>& upcoming,
    std::stop_token token) {
    std::lock_guard lock(compaction_mutex_);
    if (pending_compaction_) {
        auto custom = std::move(*pending_compaction_);
        pending_compaction_.reset();
        auto flushed = compact_internal(custom, true, token);
        if (!flushed) return flushed;
        if (flushed.value()) return flushed;
    }
    return context_guard_locked(upcoming, token);
}

CompactionResult AgentSession::context_guard_locked(
    const std::vector<ai::AgentMessage>& upcoming,
    std::stop_token token) {
    if (model_.context_window == 0) {
        return CompactionResult::success(std::nullopt);
    }
    const std::uint64_t input_budget = model_.context_window - compaction_reserve_tokens_;
    const std::uint64_t threshold = std::min(
        static_cast<std::uint64_t>(
            compaction_threshold_ratio_ * static_cast<double>(model_.context_window)),
        input_budget);
    const std::uint64_t estimate =
        compaction::estimate_request_tokens(system_prompt_, tools_, upcoming);
    const bool over_budget = estimate > input_budget;
    const bool over_threshold = auto_compaction_ && estimate >= threshold;
    if (!over_budget && !over_threshold) return CompactionResult::success(std::nullopt);
    const std::string over_budget_message =
        "estimated request of " + std::to_string(estimate) +
        " tokens exceeds the model input budget of " + std::to_string(input_budget) +
        " tokens; protected content (system prompt, tools, current task and recent messages) is too large";
    if (!auto_compaction_) {
        return compaction_failure(
            ErrorCategory::Validation, "context_over_budget", over_budget_message);
    }
    if (last_compaction_leaf_ == session_.leaf_id()) {
        // No new history entered the compressible zone since the last attempt.
        if (over_budget) {
            return compaction_failure(
                ErrorCategory::Validation, "protected_content_too_large", over_budget_message);
        }
        return CompactionResult::success(std::nullopt);
    }
    auto attempt = compact_internal(std::nullopt, true, token);
    if (!attempt) return attempt;
    if (!attempt.value() && over_budget) {
        return compaction_failure(
            ErrorCategory::Validation, "protected_content_too_large", over_budget_message);
    }
    return attempt;
}

CompactionResult AgentSession::compact_internal(
    const std::optional<std::string>& custom_instructions,
    bool from_agent_thread,
    std::stop_token stop_token) {
    if (!provider_) {
        return compaction_failure(
            ErrorCategory::Configuration, "missing_provider", "cannot compact without a provider");
    }
    const auto active = session_.build_context().messages;
    last_compaction_leaf_ = session_.leaf_id();
    if (active.empty()) return CompactionResult::success(std::nullopt);
    if (!compaction::tool_pairs_complete(active)) return compaction_failure(
        ErrorCategory::Validation, "compaction_incomplete_tools", "cannot compact an incomplete tool exchange");

    const auto split = compaction::split_zones(active, compaction_keep_tokens_);
    const std::size_t history_end = split.recent_start;
    std::vector<ai::AgentMessage> compressible;
    for (std::size_t index = 0; index < history_end; ++index) {
        if (split.newest_user_index && *split.newest_user_index == index) continue;
        compressible.push_back(active[index]);
    }
    if (compressible.empty()) {
        // Nothing compressible: the current request and recent zone own
        // everything. This is a no-op, not a failure.
        return CompactionResult::success(std::nullopt);
    }

    const std::uint64_t tokens_before =
        compaction::estimate_request_tokens(system_prompt_, tools_, active);

    // Step 1: trim bulky old tool output in the history zone, tightening the
    // excerpt until the summary input fits the model window.
    compaction::TrimPolicy policy;
    auto trimmed = compaction::trim_history_messages(compressible, policy);
    if (model_.context_window > 0) {
        const std::uint64_t summary_input_budget =
            model_.context_window > compaction_summary_tokens_ + 1'024
                ? model_.context_window - compaction_summary_tokens_ - 1'024
                : 0;
        const auto input_estimate = [&] {
            std::vector<ai::AgentMessage> probe = trimmed.messages;
            probe.emplace_back(ai::UserMessage{
                {ai::TextContent{compaction::summary_instruction(custom_instructions)}}, 0});
            return compaction::estimate_request_tokens(
                compaction::summary_system_prompt(), {}, probe);
        };
        if (input_estimate() > summary_input_budget) {
            return compaction_failure(
                ErrorCategory::Validation, "compaction_input_too_large",
                "the trimmed history does not fit the model window for summarization");
        }
    }

    // Step 2: one fresh checkpoint summary of the history zone only.
    ai::Context context;
    context.system_prompt = compaction::summary_system_prompt();
    context.messages = ai::default_convert_to_llm(trimmed.messages);
    if (context.messages.empty()) return CompactionResult::success(std::nullopt);
    context.messages.emplace_back(ai::UserMessage{
        {ai::TextContent{compaction::summary_instruction(custom_instructions)}}, ai::unix_time_ms()});
    ai::ModelDescriptor summary_model = model_;
    summary_model.max_tokens = compaction_summary_tokens_;
    auto summary_response =
        provider_->stream(summary_model, context, stream_options_, {}, stop_token);
    if (!summary_response) return CompactionResult::failure(summary_response.error());
    if (summary_response.value().stop_reason == ai::StopReason::Length) {
        return compaction_failure(
            ErrorCategory::ModelProtocol, "compaction_summary_truncated",
            "the compaction summary hit the output token limit and may be incomplete");
    }
    if (stop_token.stop_requested() || summary_response.value().stop_reason != ai::StopReason::Stop ||
        summary_response.value().error_message || std::any_of(summary_response.value().content.begin(),
            summary_response.value().content.end(), [](const auto& block) { return std::holds_alternative<ai::ToolCall>(block); })) {
        return compaction_failure(ErrorCategory::ModelProtocol, "compaction_summary_failed",
            "summary did not finish successfully; context left unchanged");
    }
    const auto summary = ai::message_text(ai::AgentMessage(summary_response.value()));
    if (summary.find_first_not_of(" \t\r\n") == std::string::npos) {
        return compaction_failure(
            ErrorCategory::ModelProtocol, "empty_compaction_summary",
            "provider returned an empty compaction summary");
    }
    if (!from_agent_thread && agent_ && agent_->state().is_streaming) {
        return compaction_failure(
            ErrorCategory::Validation, "agent_became_active",
            "the agent started a new run during compaction; the active context was left unchanged");
    }

    // Step 3: reassemble - verbatim user-request fragments from history, the
    // current user task (when it fell into the history zone) and the recent
    // zone, all in original order and roles.
    std::vector<ai::AgentMessage> retained =
        compaction::build_user_fragments(active, history_end, split.newest_user_index);
    if (split.newest_user_index && *split.newest_user_index < history_end) {
        retained.push_back(active[*split.newest_user_index]);
    }
    retained.insert(retained.end(),
        active.begin() + static_cast<std::ptrdiff_t>(history_end), active.end());

    if (!compaction::tool_pairs_complete(retained)) {
        return compaction_failure(
            ErrorCategory::Internal, "compaction_broke_tool_pairs",
            "the compacted context would separate tool calls from their results");
    }
    if (split.newest_user_index) {
        const auto task_wire = dump_json(ai::to_json(active[*split.newest_user_index]));
        const auto preserved = std::any_of(retained.begin(), retained.end(), [&](const auto& message) {
            return dump_json(ai::to_json(message)) == task_wire;
        });
        if (!preserved) {
            return compaction_failure(
                ErrorCategory::Internal, "compaction_lost_task",
                "the compacted context no longer contains the current user request");
        }
    }

    std::vector<ai::AgentMessage> compacted;
    compacted.reserve(retained.size() + 1);
    compacted.emplace_back(ai::CompactionSummaryMessage{summary, tokens_before, ai::unix_time_ms()});
    compacted.insert(compacted.end(), retained.begin(), retained.end());
    const std::uint64_t tokens_after =
        compaction::estimate_request_tokens(system_prompt_, tools_, compacted);
    if (tokens_after >= tokens_before) {
        return compaction_failure(
            ErrorCategory::Validation, "compaction_not_smaller",
            "compaction did not reduce the estimated context; the active context was left unchanged");
    }
    if (model_.context_window > 0) {
        const std::uint64_t input_budget = model_.context_window - compaction_reserve_tokens_;
        if (tokens_after > input_budget) {
            return compaction_failure(
                ErrorCategory::Validation, "protected_content_too_large",
                "after compaction the request still exceeds the model input budget of " +
                    std::to_string(input_budget) + " tokens; protected content is too large");
        }
    }

    JsonValue details = JsonValue::Object{
        {"historyMessages", JsonValue(static_cast<std::int64_t>(history_end))},
        {"compressibleMessages", JsonValue(static_cast<std::int64_t>(compressible.size()))},
        {"recentMessages", JsonValue(static_cast<std::int64_t>(active.size() - history_end))},
        {"trimmedToolResults", JsonValue(static_cast<std::int64_t>(trimmed.trimmed_results))},
        {"estimatedTokensBefore", JsonValue(static_cast<std::int64_t>(tokens_before))},
        {"estimatedTokensAfter", JsonValue(static_cast<std::int64_t>(tokens_after))},
    };
    auto appended = session_.append_compaction(
        summary, std::move(retained), tokens_before, std::move(details));
    if (!appended) return CompactionResult::failure(appended.error());
    last_compaction_leaf_ = session_.leaf_id();
    auto rebuilt = session_.build_context().messages;
    agent_->replace_messages(rebuilt);
    return CompactionResult::success(std::move(rebuilt));
}

std::size_t AgentSession::add_listener(agent::EventListener listener) {
    std::lock_guard lock(listener_mutex_);
    const auto id = next_listener_id_++;
    listeners_[id] = std::move(listener);
    return id;
}

void AgentSession::remove_listener(std::size_t id) {
    std::lock_guard lock(listener_mutex_);
    listeners_.erase(id);
}

agent::AgentState AgentSession::state() const { return agent_->state(); }
SessionManager& AgentSession::session() noexcept { return session_; }
const SessionManager& AgentSession::session() const noexcept { return session_; }
const ResourceSet& AgentSession::resources() const noexcept { return resources_; }
const std::string& AgentSession::system_prompt() const noexcept { return system_prompt_; }

}  // namespace runi::harness
