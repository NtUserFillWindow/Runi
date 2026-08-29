#include "runi/tui/renderer.hpp"

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <utility>

namespace runi::tui {
namespace {

struct Codepoint {
    std::uint32_t value{0};
    std::size_t bytes{1};
};

Codepoint decode(std::string_view text, std::size_t offset) {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first < 0x80U) return {first, 1};
    std::size_t length = 1;
    std::uint32_t value = 0xFFFDU;
    if ((first & 0xE0U) == 0xC0U) { length = 2; value = first & 0x1FU; }
    else if ((first & 0xF0U) == 0xE0U) { length = 3; value = first & 0x0FU; }
    else if ((first & 0xF8U) == 0xF0U) { length = 4; value = first & 0x07U; }
    if (offset + length > text.size()) return {0xFFFDU, 1};
    for (std::size_t index = 1; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(text[offset + index]);
        if ((byte & 0xC0U) != 0x80U) return {0xFFFDU, 1};
        value = (value << 6U) | (byte & 0x3FU);
    }
    return {value, length};
}

std::size_t codepoint_width(std::uint32_t value) {
    if (value == 0) return 0;
    if (value < 0x20U || (value >= 0x7FU && value < 0xA0U)) return 0;
    if ((value >= 0x1100U && value <= 0x115FU) ||
        (value >= 0x2E80U && value <= 0xA4CFU) ||
        (value >= 0xAC00U && value <= 0xD7A3U) ||
        (value >= 0xF900U && value <= 0xFAFFU) ||
        (value >= 0xFE10U && value <= 0xFE6FU) ||
        (value >= 0xFF00U && value <= 0xFF60U) ||
        (value >= 0x1F300U && value <= 0x1FAFFU) ||
        (value >= 0x20000U && value <= 0x3FFFFU)) return 2;
    return 1;
}

std::string clip(std::string_view text, std::size_t width) {
    std::string result;
    std::size_t used = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        const auto point = decode(text, offset);
        const auto point_width = codepoint_width(point.value);
        if (used + point_width > width) break;
        result.append(text.substr(offset, point.bytes));
        used += point_width;
        offset += point.bytes;
    }
    return result;
}

std::string fit(std::string_view text, std::size_t width) {
    auto result = clip(text, width);
    const auto used = display_width(result);
    if (used < width) result.append(width - used, ' ');
    return result;
}

std::vector<std::string> wrap(std::string_view text, std::size_t width) {
    width = std::max<std::size_t>(1, width);
    std::vector<std::string> lines;
    std::string line;
    std::size_t used = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        if (text[offset] == '\r') {
            ++offset;
            continue;
        }
        if (text[offset] == '\n') {
            lines.push_back(std::move(line));
            line.clear();
            used = 0;
            ++offset;
            continue;
        }
        const auto point = decode(text, offset);
        const auto point_width = codepoint_width(point.value);
        if (!line.empty() && used + point_width > width) {
            lines.push_back(std::move(line));
            line.clear();
            used = 0;
        }
        line.append(text.substr(offset, point.bytes));
        used += point_width;
        offset += point.bytes;
    }
    lines.push_back(std::move(line));
    return lines;
}

struct EditorLayout {
    std::vector<std::string> lines;
    std::size_t cursor_row{0};
    std::size_t cursor_column{0};
};

EditorLayout layout_editor(
    std::string_view text,
    std::size_t cursor,
    std::size_t width) {
    width = std::max<std::size_t>(1, width);
    EditorLayout result;
    std::string line;
    std::size_t used = 0;
    bool cursor_recorded = false;
    for (std::size_t offset = 0; offset < text.size();) {
        if (!cursor_recorded && offset == cursor) {
            result.cursor_row = result.lines.size();
            result.cursor_column = used;
            cursor_recorded = true;
        }
        if (text[offset] == '\r') {
            ++offset;
            continue;
        }
        if (text[offset] == '\n') {
            result.lines.push_back(std::move(line));
            line.clear();
            used = 0;
            ++offset;
            continue;
        }
        const auto point = decode(text, offset);
        const auto point_width = codepoint_width(point.value);
        if (!line.empty() && used + point_width > width) {
            result.lines.push_back(std::move(line));
            line.clear();
            used = 0;
        }
        line.append(text.substr(offset, point.bytes));
        used += point_width;
        offset += point.bytes;
    }
    if (!cursor_recorded) {
        result.cursor_row = result.lines.size();
        result.cursor_column = used;
    }
    result.lines.push_back(std::move(line));
    return result;
}

std::string centered(std::string_view text, std::size_t width) {
    auto content = clip(text, width);
    const auto content_width = display_width(content);
    const auto left = width > content_width ? (width - content_width) / 2 : 0;
    return fit(std::string(left, ' ') + content, width);
}

std::vector<std::string> welcome_rows(
    const TuiRenderContext& context,
    std::size_t width,
    std::size_t height) {
    std::vector<std::string> content;
    const bool wide_layout = width >= 64 && height >= 11;
    if (wide_layout) {
        content = {
            "       /\\_/\\          RRRR    U   U   N   N   IIIII",
            "      / o o \\         R   R   U   U   NN  N     I",
            "     (   ^   )        RRRR    U   U   N N N     I",
            "      \\  -  /         R  R    U   U   N  NN     I",
            "      /|   |\\         R   R    UUU    N   N   IIIII",
            "     (_|___|_)        C++ CODING AGENT",
            "",
            "MODEL      " + context.provider + "/" + context.model,
            "WORKSPACE  " + context.cwd,
        };
    } else {
        content = {
            "   /\\_/\\",
            "  ( o.o )",
            "   > ^ <",
            "R  U  N  I",
            "MODEL  " + context.provider + "/" + context.model,
            "WORKSPACE  " + context.cwd,
        };
    }
    if (wide_layout) {
        for (std::size_t index = 0; index < 6; ++index) content[index] = fit(content[index], 60);
    }
    if (height >= content.size() + 1) content.push_back("Enter: send  Shift+Enter: newline  Ctrl+C: abort/exit");
    if (content.size() > height) content.resize(height);

    std::vector<std::string> result;
    result.reserve(height);
    const auto top = height > content.size() ? (height - content.size()) / 2 : 0;
    for (std::size_t index = 0; index < top; ++index) result.push_back(std::string(width, ' '));
    for (const auto& line : content) result.push_back(centered(line, width));
    while (result.size() < height) result.push_back(std::string(width, ' '));
    return result;
}

std::string block_header(const TuiBlock& block) {
    switch (block.kind) {
        case BlockKind::User: return "> " + block.title;
        case BlockKind::Assistant: return "* " + block.title;
        case BlockKind::Thinking: return "~ " + block.title;
        case BlockKind::Tool:
            if (block.status == BlockStatus::Running) return "+ " + block.title + " [running]";
            if (block.status == BlockStatus::Error) return "! " + block.title + " [error]";
            return "✓ " + block.title;
        case BlockKind::Error: return "! " + block.title;
        case BlockKind::Notice: return "# " + block.title;
    }
    return block.title;
}

std::string border_row(
    std::string_view left,
    std::string_view label,
    std::string_view fill_value,
    std::string_view right,
    std::size_t width) {
    if (width == 0) return {};
    std::string result(left);
    result += label;
    while (display_width(result) + display_width(right) < width) result += fill_value;
    result += right;
    return clip(result, width);
}

}  // namespace

std::size_t display_width(std::string_view text) {
    std::size_t width = 0;
    for (std::size_t offset = 0; offset < text.size();) {
        const auto point = decode(text, offset);
        width += codepoint_width(point.value);
        offset += point.bytes;
    }
    return width;
}

TuiRenderer::TuiRenderer(TuiRenderContext context) : context_(std::move(context)) {}

RenderFrame TuiRenderer::compose(
    const TuiState& state,
    const Editor& editor,
    TerminalSize size) const {
    const auto columns = std::max<std::size_t>(1, size.columns);
    const auto rows = std::max<std::size_t>(1, size.rows);
    const auto editor_width = columns > 4 ? columns - 4 : 1;
    auto editor_layout = layout_editor(editor.text(), editor.cursor(), editor_width);
    const auto maximum_input = rows > 4 ? std::min<std::size_t>(6, rows - 2) : 1;
    const auto input_height = std::min<std::size_t>(
        std::max<std::size_t>(3, editor_layout.lines.size() + 2), maximum_input);
    const auto status_height = rows > input_height ? 1U : 0U;
    const auto transcript_height = rows - input_height - status_height;

    std::vector<std::string> transcript;
    if (state.blocks().empty()) {
        transcript = welcome_rows(context_, columns, transcript_height);
    } else {
        for (const auto& block : state.blocks()) {
            transcript.push_back(fit(block_header(block), columns));
            if (!block.collapsed && !block.text.empty()) {
                for (const auto& line : wrap(block.text, columns > 2 ? columns - 2 : 1)) {
                    transcript.push_back(fit("  " + line, columns));
                }
            }
        }
    }
    if (transcript.size() > transcript_height) {
        transcript.erase(transcript.begin(), transcript.end() - static_cast<std::ptrdiff_t>(transcript_height));
    }

    RenderFrame frame;
    frame.rows.reserve(rows);
    while (frame.rows.size() + transcript.size() < transcript_height) {
        frame.rows.push_back(std::string(columns, ' '));
    }
    for (auto& line : transcript) frame.rows.push_back(std::move(line));

    if (input_height >= 1) frame.rows.push_back(border_row("╭", "─ prompt ", "─", "╮", columns));
    const auto visible_editor_rows = input_height >= 2 ? input_height - 2 : 0;
    std::size_t editor_view_start = 0;
    if (visible_editor_rows != 0 && editor_layout.cursor_row >= visible_editor_rows) {
        editor_view_start = editor_layout.cursor_row - visible_editor_rows + 1;
    }
    for (std::size_t index = 0; index < visible_editor_rows; ++index) {
        const auto line_index = editor_view_start + index;
        const auto content = line_index < editor_layout.lines.size()
            ? editor_layout.lines[line_index] : std::string{};
        if (columns >= 4) frame.rows.push_back("│ " + fit(content, columns - 4) + " │");
        else frame.rows.push_back(fit(content, columns));
    }
    if (input_height >= 2) frame.rows.push_back(border_row("╰", "", "─", "╯", columns));

    if (status_height != 0) {
        std::string status = " RUNI  " + context_.provider + "/" + context_.model + "  " +
            (state.aborting() ? "ABORTING" : state.running() ? "RUNNING" : "IDLE") +
            "  " + context_.cwd;
        frame.rows.push_back(fit(status, columns));
    }
    while (frame.rows.size() < rows) frame.rows.push_back(std::string(columns, ' '));
    if (frame.rows.size() > rows) frame.rows.resize(rows);

    const auto editor_screen_start = transcript_height + (input_height >= 1 ? 1U : 0U);
    const auto visible_cursor_row = editor_layout.cursor_row >= editor_view_start
        ? editor_layout.cursor_row - editor_view_start : 0;
    frame.cursor_row = std::min<std::size_t>(
        rows - 1,
        editor_screen_start + std::min<std::size_t>(
            visible_cursor_row, visible_editor_rows == 0 ? 0 : visible_editor_rows - 1));
    const auto editor_left = columns >= 4 ? 2U : 0U;
    frame.cursor_column = std::min<std::size_t>(columns - 1, editor_left + editor_layout.cursor_column);
    return frame;
}

Result<void> TuiRenderer::draw(
    ITerminal& terminal,
    const TuiState& state,
    const Editor& editor) {
    const auto terminal_size = terminal.size();
    auto frame = compose(state, editor, terminal_size);
    const bool full = !painted_ || terminal_size != previous_size_ ||
        frame.rows.size() != previous_rows_.size();
    std::string output;
    if (full) {
        output = "\x1b[?25l\x1b[2J\x1b[H";
        for (std::size_t row = 0; row < frame.rows.size(); ++row) {
            if (row != 0) output.push_back('\n');
            output += frame.rows[row];
            output += "\x1b[K";
        }
    } else {
        for (std::size_t row = 0; row < frame.rows.size(); ++row) {
            if (frame.rows[row] == previous_rows_[row]) continue;
            if (output.empty()) output = "\x1b[?25l";
            output += "\x1b[" + std::to_string(row + 1) + ";1H" + frame.rows[row] + "\x1b[K";
        }
    }
    const bool cursor_changed = !painted_ || frame.cursor_row != previous_cursor_row_ ||
        frame.cursor_column != previous_cursor_column_;
    if (!output.empty() || cursor_changed) {
        output += "\x1b[" + std::to_string(frame.cursor_row + 1) + ";" +
            std::to_string(frame.cursor_column + 1) + "H\x1b[?25h";
    }
    if (!output.empty()) {
        auto written = terminal.write(output);
        if (!written) return written;
    }
    previous_rows_ = std::move(frame.rows);
    previous_size_ = terminal_size;
    previous_cursor_row_ = frame.cursor_row;
    previous_cursor_column_ = frame.cursor_column;
    painted_ = true;
    return Result<void>::success();
}

void TuiRenderer::reset() {
    previous_rows_.clear();
    painted_ = false;
}

}  // namespace runi::tui
