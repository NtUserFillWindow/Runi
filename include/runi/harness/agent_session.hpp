#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "runi/agent/agent.hpp"
#include "runi/harness/resources.hpp"
#include "runi/harness/session.hpp"

namespace runi::harness {

struct AgentSessionOptions {
    AgentSessionOptions(
        ai::ModelDescriptor model_value,
        std::shared_ptr<ai::IModelProvider> provider_value,
        SessionManager session_value)
        : model(std::move(model_value)), provider(std::move(provider_value)),
          session(std::move(session_value)) {}

    ai::ModelDescriptor model;
    std::shared_ptr<ai::IModelProvider> provider;
    SessionManager session;
    ResourceSet resources;
    std::vector<agent::ToolPtr> tools;
    ai::ThinkingLevel thinking_level{ai::ThinkingLevel::Off};
    ai::StreamOptions stream_options;
    std::uint64_t compaction_reserve_tokens{16'384};
    std::size_t compaction_keep_messages{6};
    bool auto_compaction{true};
};

class AgentSession {
public:
    explicit AgentSession(AgentSessionOptions options);
    ~AgentSession();

    AgentSession(const AgentSession&) = delete;
    AgentSession& operator=(const AgentSession&) = delete;

    [[nodiscard]] Result<void> prompt(std::string text, std::vector<ai::ImageContent> images = {});
    [[nodiscard]] Result<agent::AgentRun> prompt_async(
        std::string text,
        std::vector<ai::ImageContent> images = {});
    [[nodiscard]] Result<void> continue_run();
    void steer(ai::AgentMessage message);
    void follow_up(ai::AgentMessage message);
    void abort();
    void wait_for_idle();

    [[nodiscard]] Result<void> set_model(
        ai::ModelDescriptor model,
        std::shared_ptr<ai::IModelProvider> provider);
    [[nodiscard]] Result<void> set_thinking_level(ai::ThinkingLevel level);
    void set_tools(std::vector<agent::ToolPtr> tools);
    [[nodiscard]] Result<void> branch(const std::optional<std::string>& entry_id);
    [[nodiscard]] Result<std::string> branch_with_summary(
        const std::optional<std::string>& entry_id,
        std::string from_id,
        std::string summary);
    [[nodiscard]] Result<std::filesystem::path> clone_active_branch(
        std::optional<std::filesystem::path> target_dir = std::nullopt);
    [[nodiscard]] Result<void> compact(std::optional<std::string> custom_instructions = std::nullopt);
    [[nodiscard]] Result<void> auto_compact_if_needed();

    [[nodiscard]] std::size_t add_listener(agent::EventListener listener);
    void remove_listener(std::size_t id);

    [[nodiscard]] agent::AgentState state() const;
    [[nodiscard]] SessionManager& session() noexcept;
    [[nodiscard]] const SessionManager& session() const noexcept;
    [[nodiscard]] const ResourceSet& resources() const noexcept;
    [[nodiscard]] const std::string& system_prompt() const noexcept;
    [[nodiscard]] std::uint64_t estimated_context_tokens() const;

private:
    void rebuild_agent();
    void subscribe_to_agent();
    [[nodiscard]] Result<void> handle_event(const agent::AgentEvent& event, std::stop_token token);

    ai::ModelDescriptor model_;
    std::shared_ptr<ai::IModelProvider> provider_;
    SessionManager session_;
    ResourceSet resources_;
    std::vector<agent::ToolPtr> tools_;
    ai::ThinkingLevel thinking_level_{ai::ThinkingLevel::Off};
    ai::StreamOptions stream_options_;
    std::uint64_t compaction_reserve_tokens_{16'384};
    std::size_t compaction_keep_messages_{6};
    bool auto_compaction_{true};
    std::string system_prompt_;
    std::unique_ptr<agent::Agent> agent_;
    std::size_t internal_subscription_{0};

    mutable std::mutex listener_mutex_;
    std::map<std::size_t, agent::EventListener> listeners_;
    std::size_t next_listener_id_{1};
};

}  // namespace runi::harness
