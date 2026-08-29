#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "runi/core/result.hpp"

namespace runi::tui {

enum class KeyKind {
    Character,
    Paste,
    Enter,
    Backspace,
    DeleteKey,
    Left,
    Right,
    Up,
    Down,
    Home,
    End,
    Tab,
    Escape,
    Interrupt,
    EndOfFile,
    Resize,
};

struct KeyEvent {
    KeyEvent() = default;
    KeyEvent(KeyKind kind_value) : kind(kind_value) {}
    KeyEvent(KeyKind kind_value, std::string text_value)
        : kind(kind_value), text(std::move(text_value)) {}

    KeyKind kind{KeyKind::Character};
    std::string text;
    bool ctrl{false};
    bool alt{false};
    bool shift{false};
    unsigned columns{0};
    unsigned rows{0};
};

class InputDecoder {
public:
    explicit InputDecoder(std::size_t max_paste_bytes = 1024 * 1024);

    [[nodiscard]] Result<std::vector<KeyEvent>> push(std::string_view bytes);
    [[nodiscard]] Result<std::vector<KeyEvent>> finish();
    void reset();

private:
    [[nodiscard]] Result<void> decode(std::vector<KeyEvent>& output, bool finishing);

    std::string buffer_;
    std::string paste_buffer_;
    std::size_t max_paste_bytes_{0};
    bool paste_mode_{false};
};

}  // namespace runi::tui
