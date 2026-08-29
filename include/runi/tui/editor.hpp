#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "runi/tui/input.hpp"

namespace runi::tui {

enum class EditorActionKind { None, Changed, Submit, Interrupt, EndOfFile };

struct EditorAction {
    EditorActionKind kind{EditorActionKind::None};
    std::optional<std::string> text;
};

class Editor {
public:
    EditorAction handle(const KeyEvent& event);

    [[nodiscard]] const std::string& text() const noexcept;
    [[nodiscard]] std::size_t cursor() const noexcept;
    [[nodiscard]] std::size_t cursor_line() const;
    [[nodiscard]] std::size_t cursor_column() const;
    void set_text(std::string text);
    void clear();

private:
    void insert(std::string_view text);
    void reset_history_navigation();
    void history_up();
    void history_down();
    void move_vertical(bool upward);

    std::string text_;
    std::size_t cursor_{0};
    std::vector<std::string> history_;
    std::optional<std::size_t> history_index_;
    std::string history_draft_;
};

}  // namespace runi::tui
