#pragma once

#include <stop_token>

#include "runi/tui/controller.hpp"
#include "runi/tui/renderer.hpp"
#include "runi/tui/terminal.hpp"

namespace runi::tui {

class TuiApplication {
public:
    TuiApplication(TuiActions actions, TuiRenderContext context);

    [[nodiscard]] Result<void> run(ITerminal& terminal, std::stop_token stop_token = {});
    [[nodiscard]] TuiController& controller() noexcept;
    [[nodiscard]] const TuiController& controller() const noexcept;

private:
    TuiController controller_;
    TuiRenderer renderer_;
};

}  // namespace runi::tui
