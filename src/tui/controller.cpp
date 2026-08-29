#include "runi/tui/controller.hpp"

#include <chrono>
#include <utility>

namespace runi::tui {
namespace {

std::string trim(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

}  // namespace

TuiController::TuiController(TuiActions actions, std::size_t queue_capacity)
    : actions_(std::move(actions)), events_(queue_capacity) {}

TuiController::~TuiController() { events_.close(); }

void TuiController::handle_key(const KeyEvent& event) {
    const auto action = editor_.handle(event);
    if (action.kind == EditorActionKind::Submit && action.text) submit(*action.text);
    else if (action.kind == EditorActionKind::Interrupt) {
        if (state_.running()) {
            if (actions_.abort) actions_.abort();
            state_.request_abort();
        } else if (!editor_.text().empty()) {
            editor_.clear();
        } else {
            exit_requested_ = true;
        }
    } else if (action.kind == EditorActionKind::EndOfFile && !state_.running()) {
        exit_requested_ = true;
    }
}

Result<void> TuiController::post_agent_event(
    agent::AgentEvent event,
    std::stop_token stop_token) {
    return events_.push(std::move(event), stop_token);
}

void TuiController::process_events() {
    while (auto event = events_.pop_for(std::chrono::milliseconds(0))) state_.apply(*event);
}

void TuiController::poll_run() {
    if (!active_run_.valid() ||
        active_run_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) return;
    const auto& result = active_run_.get();
    if (!result) state_.fail_run(result.error());
    active_run_ = {};
}

void TuiController::adopt_run(agent::AgentRun run) {
    active_run_ = std::move(run);
    state_.begin_run();
}

Editor& TuiController::editor() noexcept { return editor_; }
const Editor& TuiController::editor() const noexcept { return editor_; }
TuiState& TuiController::state() noexcept { return state_; }
const TuiState& TuiController::state() const noexcept { return state_; }
bool TuiController::exit_requested() const noexcept { return exit_requested_; }

void TuiController::submit(std::string text) {
    text = trim(std::move(text));
    if (text.empty()) return;
    if (text.starts_with('/') || text.starts_with('!')) {
        command(std::move(text));
        return;
    }
    if (state_.running()) {
        if (actions_.steer) actions_.steer(text);
        state_.add_notice("steering queued: " + text);
        return;
    }
    if (!actions_.prompt) {
        state_.add_error("TUI prompt action is not configured.");
        return;
    }
    auto started = actions_.prompt(std::move(text));
    if (!started) {
        state_.fail_run(started.error());
        return;
    }
    active_run_ = std::move(started.value());
    state_.begin_run();
}

void TuiController::command(std::string text) {
    if (text == "/exit" || text == "/quit") {
        if (state_.running()) state_.add_notice("Abort the active run before exiting.");
        else exit_requested_ = true;
        return;
    }
    if (text == "/help") {
        state_.add_notice(
            "Enter: submit  Shift/Alt+Enter: newline  Ctrl+C: abort/exit  "
            "/compact  /exit  !command");
        return;
    }
    if (text == "/compact") {
        if (state_.running()) {
            state_.add_notice("Compaction is unavailable while the agent is running.");
            return;
        }
        if (!actions_.compact) {
            state_.add_error("TUI compact action is not configured.");
            return;
        }
        const auto compacted = actions_.compact();
        if (compacted) state_.add_notice("context compacted");
        else state_.add_error(compacted.error().message);
        return;
    }
    if (text.starts_with('!')) {
        if (state_.running()) {
            state_.add_notice("Shell commands are unavailable while the agent is running.");
            return;
        }
        if (!actions_.shell) {
            state_.add_error("TUI shell action is not configured.");
            return;
        }
        auto output = actions_.shell(text.substr(1));
        if (output) state_.add_notice(output.value().empty() ? "(no output)" : output.value());
        else state_.add_error(output.error().message);
        return;
    }
    state_.add_error("Unknown command: " + text);
}

}  // namespace runi::tui
