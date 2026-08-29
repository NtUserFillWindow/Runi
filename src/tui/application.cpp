#include "runi/tui/application.hpp"

#include <chrono>
#include <utility>

#include "runi/core/error.hpp"

namespace runi::tui {

TuiApplication::TuiApplication(TuiActions actions, TuiRenderContext context)
    : controller_(std::move(actions)), renderer_(std::move(context)) {}

Result<void> TuiApplication::run(ITerminal& terminal, std::stop_token stop_token) {
    if (!terminal.interactive()) return Result<void>::failure(make_error(
        ErrorCategory::Configuration, "terminal_not_interactive", "TUI requires an interactive terminal."));
    TerminalSession session(terminal);
    if (!session.entered()) return Result<void>::failure(make_error(
        ErrorCategory::Configuration, "terminal_enter_failed", "Could not initialize the TUI terminal session."));

    while (!controller_.exit_requested()) {
        controller_.process_events();
        controller_.poll_run();
        auto drawn = renderer_.draw(terminal, controller_.state(), controller_.editor());
        if (!drawn) return drawn;
        if (stop_token.stop_requested()) {
            if (controller_.state().running()) controller_.handle_key(KeyEvent{KeyKind::Interrupt});
            return Result<void>::failure(make_error(
                ErrorCategory::ToolExecution, "tui_cancelled", "TUI event loop was cancelled."));
        }
        auto input = terminal.read_event(std::chrono::milliseconds(16), stop_token);
        if (!input) return Result<void>::failure(input.error());
        if (!input.value()) continue;
        if (input.value()->kind == KeyKind::Resize) renderer_.reset();
        else controller_.handle_key(*input.value());
    }
    controller_.process_events();
    controller_.poll_run();
    return Result<void>::success();
}

TuiController& TuiApplication::controller() noexcept { return controller_; }
const TuiController& TuiApplication::controller() const noexcept { return controller_; }

}  // namespace runi::tui
