#include "runi/harness/agent_session.hpp"

#include <algorithm>
#include <cmath>

#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"

namespace runi::harness {

AgentSession::AgentSession(AgentSessionOptions options)
    : model_(std::move(options.model)), provider_(std::move(options.provider)),
      session_(std::move(options.session)), resources_(std::move(options.resources)),
      tools_(std::move(options.tools)), thinking_level_(options.thinking_level),
      stream_options_(std::move(options.stream_options)),
      compaction_reserve_tokens_(options.compaction_reserve_tokens),
      compaction_keep_messages_(options.compaction_keep_messages),
      auto_compaction_(options.auto_compaction) {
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
    auto compacted = auto_compact_if_needed();
    if (!compacted) return compacted;
    if (const auto expanded = expand_prompt_template(resources_, text)) text = *expanded;
    return agent_->prompt(std::move(text), std::move(images));
}

Result<agent::AgentRun> AgentSession::prompt_async(
    std::string text,
    std::vector<ai::ImageContent> images) {
    auto compacted = auto_compact_if_needed();
    if (!compacted) return Result<agent::AgentRun>::failure(compacted.error());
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
    rebuild_agent();
    return Result<void>::success();
}

Result<std::string> AgentSession::branch_with_summary(
    const std::optional<std::string>& entry_id,
    std::string from_id,
    std::string summary) {
    auto result = session_.branch_with_summary(entry_id, std::move(from_id), std::move(summary));
    if (!result) return result;
    rebuild_agent();
    return result;
}

Result<std::filesystem::path> AgentSession::clone_active_branch(
    std::optional<std::filesystem::path> target_dir) {
    return session_.clone_active_branch(std::move(target_dir));
}

std::uint64_t AgentSession::estimated_context_tokens() const {
    std::uint64_t bytes = static_cast<std::uint64_t>(system_prompt_.size());
    for (const auto& message : session_.build_context().messages) {
        bytes += static_cast<std::uint64_t>(dump_json(ai::to_json(message)).size());
    }
    return (bytes + 3) / 4;
}

Result<void> AgentSession::auto_compact_if_needed() {
    if (!auto_compaction_ || model_.context_window == 0 ||
        model_.context_window <= compaction_reserve_tokens_) return Result<void>::success();
    if (estimated_context_tokens() < model_.context_window - compaction_reserve_tokens_) {
        return Result<void>::success();
    }
    return compact();
}

Result<void> AgentSession::compact(std::optional<std::string> custom_instructions) {
    if (!provider_) return Result<void>::failure(make_error(
        ErrorCategory::Configuration, "missing_provider", "cannot compact without a provider"));
    const auto current = session_.build_context().messages;
    if (current.empty()) return Result<void>::success();
    const auto tokens_before = estimated_context_tokens();
    ai::Context context;
    context.system_prompt =
        "Summarize the coding conversation for a replacement context checkpoint. Preserve the user goal, "
        "important design decisions, modified files, commands/tests and unresolved work. Be precise and concise.";
    context.messages = ai::default_convert_to_llm(current);
    std::string instruction = custom_instructions.value_or(
        "Create the checkpoint summary now. Do not continue the coding task.");
    context.messages.emplace_back(ai::UserMessage{{ai::TextContent{std::move(instruction)}}, ai::unix_time_ms()});
    auto summary_response = provider_->stream(model_, context, stream_options_, {}, {});
    if (!summary_response) return Result<void>::failure(summary_response.error());
    const auto summary = ai::message_text(ai::AgentMessage(summary_response.value()));
    if (summary.empty()) return Result<void>::failure(make_error(
        ErrorCategory::ModelProtocol, "empty_compaction_summary", "provider returned an empty compaction summary"));
    const auto keep = std::min(compaction_keep_messages_, current.size());
    std::vector<ai::AgentMessage> retained(current.end() - static_cast<std::ptrdiff_t>(keep), current.end());
    auto appended = session_.append_compaction(summary, std::move(retained), tokens_before);
    if (!appended) return Result<void>::failure(appended.error());
    rebuild_agent();
    return Result<void>::success();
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
