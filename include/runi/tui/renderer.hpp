#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "runi/tui/editor.hpp"
#include "runi/tui/state.hpp"
#include "runi/tui/terminal.hpp"

namespace runi::tui {

struct TuiRenderContext {
    std::string provider;
    std::string model;
    std::string cwd;
};

struct RenderFrame {
    std::vector<std::string> rows;
    std::size_t cursor_row{0};
    std::size_t cursor_column{0};
};

[[nodiscard]] std::size_t display_width(std::string_view text);

class TuiRenderer {
public:
    explicit TuiRenderer(TuiRenderContext context = {});

    [[nodiscard]] RenderFrame compose(
        const TuiState& state,
        const Editor& editor,
        TerminalSize size) const;
    [[nodiscard]] Result<void> draw(
        ITerminal& terminal,
        const TuiState& state,
        const Editor& editor);
    void reset();

private:
    TuiRenderContext context_;
    std::vector<std::string> previous_rows_;
    TerminalSize previous_size_{};
    std::size_t previous_cursor_row_{0};
    std::size_t previous_cursor_column_{0};
    bool painted_{false};
};

}  // namespace runi::tui
