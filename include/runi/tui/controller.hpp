#pragma once

#include <cstddef>
#include <functional>
#include <string>

#include "runi/agent/agent.hpp"
#include "runi/tui/editor.hpp"
#include "runi/tui/event_queue.hpp"
#include "runi/tui/state.hpp"

namespace runi::tui {

struct TuiActions {
    std::function<Result<agent::AgentRun>(std::string)> prompt;
    std::function<void(std::string)> steer;
    std::function<void()> abort;
    std::function<Result<void>()> compact;
    std::function<Result<std::string>(std::string)> shell;
};

class TuiController {
public:
    explicit TuiController(TuiActions actions, std::size_t queue_capacity = 1024);
    ~TuiController();

    TuiController(const TuiController&) = delete;
    TuiController& operator=(const TuiController&) = delete;

    void handle_key(const KeyEvent& event);
    [[nodiscard]] Result<void> post_agent_event(
        agent::AgentEvent event,
        std::stop_token stop_token);
    void process_events();
    void poll_run();
    void adopt_run(agent::AgentRun run);

    [[nodiscard]] Editor& editor() noexcept;
    [[nodiscard]] const Editor& editor() const noexcept;
    [[nodiscard]] TuiState& state() noexcept;
    [[nodiscard]] const TuiState& state() const noexcept;
    [[nodiscard]] bool exit_requested() const noexcept;

private:
    void submit(std::string text);
    void command(std::string text);

    TuiActions actions_;
    EventQueue<agent::AgentEvent> events_;
    Editor editor_;
    TuiState state_;
    agent::AgentRun active_run_;
    bool exit_requested_{false};
};

}  // namespace runi::tui
