#include "runi/tui/editor.hpp"

#include <algorithm>
#include <utility>

namespace runi::tui {
namespace {

bool continuation(unsigned char value) {
    return (value & 0xC0U) == 0x80U;
}

std::size_t previous_boundary(std::string_view text, std::size_t position) {
    if (position == 0) return 0;
    auto result = position - 1;
    while (result > 0 && continuation(static_cast<unsigned char>(text[result]))) --result;
    return result;
}

std::size_t next_boundary(std::string_view text, std::size_t position) {
    if (position >= text.size()) return text.size();
    auto result = position + 1;
    while (result < text.size() && continuation(static_cast<unsigned char>(text[result]))) ++result;
    return result;
}

std::size_t line_start(std::string_view text, std::size_t position) {
    if (position == 0) return 0;
    const auto newline = text.rfind('\n', position - 1);
    return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t line_end(std::string_view text, std::size_t position) {
    const auto newline = text.find('\n', position);
    return newline == std::string_view::npos ? text.size() : newline;
}

std::size_t codepoint_count(std::string_view text, std::size_t begin, std::size_t end) {
    std::size_t count = 0;
    for (auto position = begin; position < end; position = next_boundary(text, position)) ++count;
    return count;
}

std::size_t advance_codepoints(
    std::string_view text,
    std::size_t begin,
    std::size_t end,
    std::size_t count) {
    auto position = begin;
    while (position < end && count > 0) {
        position = next_boundary(text, position);
        --count;
    }
    return position;
}

std::string normalize_newlines(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\r') {
            if (index + 1 < text.size() && text[index + 1] == '\n') ++index;
            result.push_back('\n');
        } else {
            result.push_back(text[index]);
        }
    }
    return result;
}

}  // namespace

EditorAction Editor::handle(const KeyEvent& event) {
    switch (event.kind) {
        case KeyKind::Character:
            if (!event.text.empty()) {
                insert(event.text);
                return {EditorActionKind::Changed, std::nullopt};
            }
            break;
        case KeyKind::Paste:
            insert(normalize_newlines(event.text));
            return {EditorActionKind::Changed, std::nullopt};
        case KeyKind::Enter:
            if (event.shift || event.alt) {
                insert("\n");
                return {EditorActionKind::Changed, std::nullopt};
            }
            if (!text_.empty()) {
                auto submitted = text_;
                if (history_.empty() || history_.back() != submitted) history_.push_back(submitted);
                clear();
                return {EditorActionKind::Submit, std::move(submitted)};
            }
            break;
        case KeyKind::Backspace:
            if (cursor_ > 0) {
                reset_history_navigation();
                const auto previous = previous_boundary(text_, cursor_);
                text_.erase(previous, cursor_ - previous);
                cursor_ = previous;
                return {EditorActionKind::Changed, std::nullopt};
            }
            break;
        case KeyKind::DeleteKey:
            if (cursor_ < text_.size()) {
                reset_history_navigation();
                text_.erase(cursor_, next_boundary(text_, cursor_) - cursor_);
                return {EditorActionKind::Changed, std::nullopt};
            }
            break;
        case KeyKind::Left:
            if (cursor_ > 0) cursor_ = previous_boundary(text_, cursor_);
            break;
        case KeyKind::Right:
            if (cursor_ < text_.size()) cursor_ = next_boundary(text_, cursor_);
            break;
        case KeyKind::Home:
            cursor_ = line_start(text_, cursor_);
            break;
        case KeyKind::End:
            cursor_ = line_end(text_, cursor_);
            break;
        case KeyKind::Up:
            if (history_index_ || text_.find('\n') == std::string::npos) history_up();
            else move_vertical(true);
            return {EditorActionKind::Changed, std::nullopt};
        case KeyKind::Down:
            if (history_index_) history_down();
            else move_vertical(false);
            return {EditorActionKind::Changed, std::nullopt};
        case KeyKind::Interrupt:
            return {EditorActionKind::Interrupt, std::nullopt};
        case KeyKind::EndOfFile:
            return {EditorActionKind::EndOfFile, std::nullopt};
        default:
            break;
    }
    return {EditorActionKind::None, std::nullopt};
}

const std::string& Editor::text() const noexcept { return text_; }
std::size_t Editor::cursor() const noexcept { return cursor_; }

std::size_t Editor::cursor_line() const {
    return static_cast<std::size_t>(std::count(text_.begin(), text_.begin() +
        static_cast<std::ptrdiff_t>(cursor_), '\n'));
}

std::size_t Editor::cursor_column() const {
    return codepoint_count(text_, line_start(text_, cursor_), cursor_);
}

void Editor::set_text(std::string text) {
    text_ = std::move(text);
    cursor_ = text_.size();
    reset_history_navigation();
}

void Editor::clear() {
    text_.clear();
    cursor_ = 0;
    history_index_.reset();
    history_draft_.clear();
}

void Editor::insert(std::string_view text) {
    reset_history_navigation();
    text_.insert(cursor_, text);
    cursor_ += text.size();
}

void Editor::reset_history_navigation() {
    history_index_.reset();
    history_draft_.clear();
}

void Editor::history_up() {
    if (history_.empty()) return;
    if (!history_index_) {
        history_draft_ = text_;
        history_index_ = history_.size() - 1;
    } else if (*history_index_ > 0) {
        --*history_index_;
    }
    text_ = history_[*history_index_];
    cursor_ = text_.size();
}

void Editor::history_down() {
    if (!history_index_) return;
    if (*history_index_ + 1 < history_.size()) {
        ++*history_index_;
        text_ = history_[*history_index_];
    } else {
        history_index_.reset();
        text_ = std::move(history_draft_);
        history_draft_.clear();
    }
    cursor_ = text_.size();
}

void Editor::move_vertical(bool upward) {
    const auto current_start = line_start(text_, cursor_);
    const auto column = codepoint_count(text_, current_start, cursor_);
    if (upward) {
        if (current_start == 0) return;
        const auto previous_end = current_start - 1;
        const auto previous_start = line_start(text_, previous_end);
        cursor_ = advance_codepoints(text_, previous_start, previous_end, column);
    } else {
        const auto current_end = line_end(text_, cursor_);
        if (current_end == text_.size()) return;
        const auto next_start = current_end + 1;
        const auto next_end = line_end(text_, next_start);
        cursor_ = advance_codepoints(text_, next_start, next_end, column);
    }
}

}  // namespace runi::tui
