#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "runi/tui/editor.hpp"
#include "runi/tui/input.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

runi::tui::KeyEvent character(std::string text) {
    return runi::tui::KeyEvent{runi::tui::KeyKind::Character, std::move(text)};
}

void test_fragmented_utf8_and_escape_decoder() {
    runi::tui::InputDecoder decoder;
    auto first = decoder.push(std::string("a\xE4", 2));
    require(first.has_value() && first.value().size() == 1 && first.value()[0].text == "a",
        "decoder did not preserve an incomplete UTF-8 codepoint");
    auto second = decoder.push(std::string("\xBD\xA0\x1B[", 4));
    require(second.has_value() && second.value().size() == 1 && second.value()[0].text == "你",
        "decoder did not join fragmented UTF-8 input");
    auto third = decoder.push("D\x03");
    require(third.has_value() && third.value().size() == 2 &&
            third.value()[0].kind == runi::tui::KeyKind::Left &&
            third.value()[1].kind == runi::tui::KeyKind::Interrupt,
        "decoder did not join fragmented ANSI input or Ctrl+C");
}

void test_bracketed_paste_and_modified_enter() {
    runi::tui::InputDecoder decoder;
    auto start = decoder.push("\x1B[200~first\nsec");
    require(start.has_value() && start.value().empty(), "bracketed paste leaked partial key events");
    auto middle = decoder.push("ond\x1B[20");
    require(middle.has_value() && middle.value().empty(),
        "fragmented bracketed-paste terminator leaked partial input");
    auto finish = decoder.push("1~\x1B\r");
    require(finish.has_value() && finish.value().size() == 2,
        "bracketed paste did not produce paste and modified-enter events");
    require(finish.value()[0].kind == runi::tui::KeyKind::Paste &&
            finish.value()[0].text == "first\nsecond",
        "bracketed paste content mismatch");
    require(finish.value()[1].kind == runi::tui::KeyKind::Enter && finish.value()[1].alt,
        "Alt+Enter was not decoded as a multiline insertion key");
}

void test_editor_utf8_multiline_and_history() {
    runi::tui::Editor editor;
    for (const auto& text : std::vector<std::string>{"a", "你", "b"}) {
        require(editor.handle(character(text)).kind == runi::tui::EditorActionKind::Changed,
            "character insertion did not report a change");
    }
    editor.handle({runi::tui::KeyKind::Left});
    editor.handle({runi::tui::KeyKind::Backspace});
    require(editor.text() == "ab", "UTF-8 backspace removed a partial codepoint");

    runi::tui::KeyEvent multiline{runi::tui::KeyKind::Enter};
    multiline.shift = true;
    editor.handle(multiline);
    editor.handle(character("c"));
    auto submitted = editor.handle({runi::tui::KeyKind::Enter});
    require(submitted.kind == runi::tui::EditorActionKind::Submit &&
            submitted.text && *submitted.text == "a\ncb",
        "multiline editor submitted the wrong text");
    require(editor.text().empty(), "editor did not clear after submit");

    editor.handle({runi::tui::KeyKind::Up});
    require(editor.text() == "a\ncb", "history did not restore the previous submission");
    editor.handle({runi::tui::KeyKind::Down});
    require(editor.text().empty(), "history down did not return to the draft");
    editor.set_text("draft");
    editor.handle({runi::tui::KeyKind::Up});
    require(editor.text() == "a\ncb", "single-line draft did not enter history on Up");
    editor.handle({runi::tui::KeyKind::Down});
    require(editor.text() == "draft", "history did not restore the single-line draft");
}

void test_editor_navigation_delete_and_paste() {
    runi::tui::Editor editor;
    editor.handle({runi::tui::KeyKind::Paste, "one\r\ntwo"});
    require(editor.text() == "one\ntwo", "paste newline normalization mismatch");
    editor.handle({runi::tui::KeyKind::Home});
    editor.handle({runi::tui::KeyKind::DeleteKey});
    require(editor.text() == "one\nwo", "home/delete did not edit the active line");
    editor.handle({runi::tui::KeyKind::Up});
    editor.handle({runi::tui::KeyKind::End});
    editor.handle(character("!"));
    require(editor.text() == "one!\nwo", "vertical or end navigation mismatch");
    require(editor.handle({runi::tui::KeyKind::Interrupt}).kind ==
            runi::tui::EditorActionKind::Interrupt,
        "Ctrl+C did not surface an interrupt action");
}

}  // namespace

int main() {
    try {
        test_fragmented_utf8_and_escape_decoder();
        test_bracketed_paste_and_modified_enter();
        test_editor_utf8_multiline_and_history();
        test_editor_navigation_delete_and_paste();
        std::cout << "TUI editor tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "TUI editor test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
