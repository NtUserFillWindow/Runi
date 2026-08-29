#include <chrono>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "runi/tui/application.hpp"
#include "runi/tui/renderer.hpp"
#include "runi/tui/terminal.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

class FakeTerminal final : public runi::tui::ITerminal {
public:
    bool interactive() const noexcept override { return true; }
    runi::tui::TerminalSize size() const noexcept override { return size_; }
    runi::Result<std::optional<runi::tui::KeyEvent>> read_event(
        std::chrono::milliseconds,
        std::stop_token) override {
        if (!events.empty()) {
            auto event = std::move(events.front());
            events.pop_front();
            return runi::Result<std::optional<runi::tui::KeyEvent>>::success(std::move(event));
        }
        return runi::Result<std::optional<runi::tui::KeyEvent>>::success(std::nullopt);
    }
    runi::Result<void> write(std::string_view value) override {
        output.append(value);
        writes.emplace_back(value);
        return runi::Result<void>::success();
    }

    runi::tui::TerminalSize size_{40, 12};
    std::string output;
    std::vector<std::string> writes;
    std::deque<runi::tui::KeyEvent> events;
};

void test_terminal_scope_restores_terminal() {
    FakeTerminal terminal;
    {
        runi::tui::TerminalSession session(terminal);
        require(session.entered(), "terminal session did not enter alternate-screen mode");
        require(terminal.output.find("\x1b[?1049h") != std::string::npos &&
                terminal.output.find("\x1b[?2004h") != std::string::npos,
            "terminal session omitted alternate screen or bracketed paste");
    }
    require(terminal.output.find("\x1b[?2004l") != std::string::npos &&
            terminal.output.find("\x1b[?1049l") != std::string::npos &&
            terminal.output.ends_with("\x1b[0m"),
        "terminal session destructor did not restore terminal state");
}

void test_frame_layout_and_narrow_clipping() {
    runi::tui::TuiState state;
    state.add_notice("Welcome to Runi");
    state.begin_run();
    runi::ai::AssistantMessage partial;
    state.apply(runi::agent::MessageUpdateEvent{partial, {
        runi::ai::AssistantDeltaKind::TextDelta, partial, 0,
        "A streamed assistant answer that wraps.", std::nullopt}});
    runi::tui::Editor editor;
    editor.set_text("inspect src\nand run tests");
    runi::tui::TuiRenderer renderer({"openai", "model-a", "D:/work"});
    const auto frame = renderer.compose(state, editor, {32, 10});
    require(frame.rows.size() == 10, "renderer did not honor terminal height");
    require(frame.cursor_row < frame.rows.size() && frame.cursor_column < 32,
        "renderer produced an out-of-bounds cursor");
    for (const auto& row : frame.rows) require(runi::tui::display_width(row) <= 32,
        "renderer emitted a row wider than the terminal");
    std::string joined;
    for (const auto& row : frame.rows) joined += row + '\n';
    require(joined.find("streamed assistant") != std::string::npos &&
            joined.find("RUNNING") != std::string::npos &&
            joined.find("inspect src") != std::string::npos,
        "renderer omitted transcript, status, or editor content");
}

void test_cursor_tracks_wide_characters_and_soft_wraps() {
    runi::tui::TuiState state;
    state.add_notice("history");
    runi::tui::TuiRenderer renderer({"provider", "model", "D:/work"});

    runi::tui::Editor wide;
    wide.set_text("A你B");
    wide.handle({runi::tui::KeyKind::Left});
    const auto wide_frame = renderer.compose(state, wide, {20, 8});
    require(wide_frame.cursor_column == 5,
        "cursor column did not use terminal display width for a CJK character");

    runi::tui::Editor wrapped;
    wrapped.set_text("abcdefghij");
    const auto wrapped_frame = renderer.compose(state, wrapped, {12, 10});
    require(wrapped_frame.cursor_row == 7 && wrapped_frame.cursor_column == 4,
        "cursor did not follow the editor's visual soft wrap");
}

void test_cursor_scroll_keeps_active_line_visible() {
    runi::tui::TuiState state;
    state.add_notice("history");
    runi::tui::Editor editor;
    editor.set_text("zero\none\ntwo\nthree\nfour\nfive\nsix");
    for (int index = 0; index < 5; ++index) editor.handle({runi::tui::KeyKind::Up});
    runi::tui::TuiRenderer renderer({"provider", "model", "D:/work"});
    const auto frame = renderer.compose(state, editor, {30, 12});
    require(frame.cursor_row == 7,
        "cursor row was not mapped into the visible editor viewport");
    require(frame.rows[frame.cursor_row].find("one") != std::string::npos,
        "active editor line was clipped out of the viewport");
}

void test_empty_transcript_shows_anime_welcome() {
    runi::tui::TuiState state;
    runi::tui::Editor editor;
    runi::tui::TuiRenderer renderer({"deepseek", "deepseek-v4-pro", "D:/code/work"});
    const auto frame = renderer.compose(state, editor, {80, 24});
    std::string joined;
    for (const auto& row : frame.rows) joined += row + '\n';
    require(joined.find("/\\_/\\") != std::string::npos &&
            joined.find("RRRR") != std::string::npos,
        "welcome screen omitted the anime mascot or large RUNI wordmark");
    require(joined.find("MODEL") != std::string::npos &&
            joined.find("deepseek/deepseek-v4-pro") != std::string::npos &&
            joined.find("WORKSPACE") != std::string::npos &&
            joined.find("D:/code/work") != std::string::npos,
        "welcome screen omitted model or workspace information");

    const auto narrow = renderer.compose(state, editor, {28, 12});
    for (const auto& row : narrow.rows) require(runi::tui::display_width(row) <= 28,
        "narrow welcome screen exceeded terminal width");
}

void test_renderer_only_repaints_changed_rows() {
    FakeTerminal terminal;
    runi::tui::TuiState state;
    state.add_notice("first");
    runi::tui::Editor editor;
    runi::tui::TuiRenderer renderer({"provider", "model", "cwd"});
    auto first = renderer.draw(terminal, state, editor);
    require(first.has_value() && terminal.output.find("\x1b[2J") != std::string::npos,
        "first renderer draw did not clear and paint the screen");
    terminal.output.clear();
    terminal.writes.clear();
    auto unchanged = renderer.draw(terminal, state, editor);
    require(unchanged.has_value() && terminal.output.empty(),
        "unchanged frame caused redundant terminal writes");
    state.add_notice("second");
    auto changed = renderer.draw(terminal, state, editor);
    require(changed.has_value() && !terminal.output.empty() &&
            terminal.output.find("\x1b[2J") == std::string::npos,
        "changed frame did not use row-level differential repaint");
}

void test_application_loop_enters_and_restores_terminal() {
    FakeTerminal terminal;
    terminal.events.push_back({runi::tui::KeyKind::Enter});
    runi::tui::TuiActions actions;
    runi::tui::TuiApplication application(std::move(actions), {"provider", "model", "cwd"});
    application.controller().editor().set_text("/exit");
    const auto result = application.run(terminal);
    require(result.has_value(), result ? "" : result.error().message);
    require(terminal.output.find("\x1b[?1049h") != std::string::npos &&
            terminal.output.find("\x1b[?1049l") != std::string::npos,
        "TUI application did not restore terminal after /exit");
}

}  // namespace

int main() {
    try {
        test_terminal_scope_restores_terminal();
        test_frame_layout_and_narrow_clipping();
        test_cursor_tracks_wide_characters_and_soft_wraps();
        test_cursor_scroll_keeps_active_line_visible();
        test_empty_transcript_shows_anime_welcome();
        test_renderer_only_repaints_changed_rows();
        test_application_loop_enters_and_restores_terminal();
        std::cout << "TUI renderer tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "TUI renderer test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
