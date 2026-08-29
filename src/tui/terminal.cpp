#include "runi/tui/terminal.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <string>
#include <utility>

#include "runi/core/error.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace runi::tui {
namespace {

constexpr std::string_view kEnterTerminal =
    "\x1b[?1049h\x1b[?2004h\x1b[?25h\x1b[2J\x1b[H";
constexpr std::string_view kLeaveTerminal =
    "\x1b[?25h\x1b[?2004l\x1b[?1049l\x1b[0m";

Error terminal_error(std::string code, std::string message) {
    return make_error(ErrorCategory::Configuration, std::move(code), std::move(message));
}

#ifdef _WIN32

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int count = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<std::size_t>(count), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), count, nullptr, nullptr);
    return result;
}

bool has_modifier(DWORD state, DWORD mask) {
    return (state & mask) != 0;
}

#endif

}  // namespace

struct TerminalBackend::Impl {
#ifdef _WIN32
    HANDLE input{INVALID_HANDLE_VALUE};
    HANDLE output{INVALID_HANDLE_VALUE};
    DWORD original_input_mode{0};
    DWORD original_output_mode{0};
    wchar_t high_surrogate{0};
    bool restore_modes{false};
#else
    termios original{};
    InputDecoder decoder;
    std::deque<KeyEvent> pending;
    TerminalSize last_size{};
    bool restore_mode{false};
#endif
};

TerminalBackend::TerminalBackend(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TerminalBackend::~TerminalBackend() {
    if (!impl_) return;
#ifdef _WIN32
    if (impl_->restore_modes) {
        SetConsoleMode(impl_->input, impl_->original_input_mode);
        SetConsoleMode(impl_->output, impl_->original_output_mode);
    }
#else
    if (impl_->restore_mode) tcsetattr(STDIN_FILENO, TCSAFLUSH, &impl_->original);
#endif
}
bool TerminalBackend::stdio_is_interactive() noexcept {
#ifdef _WIN32
    DWORD input_mode = 0;
    DWORD output_mode = 0;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &input_mode) != 0 &&
           GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &output_mode) != 0;
#else
    return isatty(STDIN_FILENO) != 0 && isatty(STDOUT_FILENO) != 0;
#endif
}

Result<std::unique_ptr<TerminalBackend>> TerminalBackend::open() {
    auto impl = std::make_unique<Impl>();
#ifdef _WIN32
    impl->input = GetStdHandle(STD_INPUT_HANDLE);
    impl->output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (impl->input == INVALID_HANDLE_VALUE || impl->output == INVALID_HANDLE_VALUE ||
        !GetConsoleMode(impl->input, &impl->original_input_mode) ||
        !GetConsoleMode(impl->output, &impl->original_output_mode)) {
        return Result<std::unique_ptr<TerminalBackend>>::failure(terminal_error(
            "terminal_not_interactive", "stdin/stdout are not attached to a Windows Console."));
    }
    DWORD input_mode = impl->original_input_mode;
    input_mode &= ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_QUICK_EDIT_MODE);
    input_mode |= ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT;
    DWORD output_mode = impl->original_output_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    if (!SetConsoleMode(impl->input, input_mode) || !SetConsoleMode(impl->output, output_mode)) {
        return Result<std::unique_ptr<TerminalBackend>>::failure(terminal_error(
            "terminal_mode_failed", "Could not enable Windows Console raw/ANSI mode."));
    }
    impl->restore_modes = true;
#else
    if (!stdio_is_interactive() || tcgetattr(STDIN_FILENO, &impl->original) != 0) {
        return Result<std::unique_ptr<TerminalBackend>>::failure(terminal_error(
            "terminal_not_interactive", "stdin/stdout are not attached to a terminal."));
    }
    auto raw = impl->original;
    raw.c_iflag &= static_cast<tcflag_t>(~(BRKINT | ICRNL | INPCK | ISTRIP | IXON));
    raw.c_oflag &= static_cast<tcflag_t>(~OPOST);
    raw.c_cflag |= CS8;
    raw.c_lflag &= static_cast<tcflag_t>(~(ECHO | ICANON | IEXTEN | ISIG));
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        return Result<std::unique_ptr<TerminalBackend>>::failure(terminal_error(
            "terminal_mode_failed", "Could not enable POSIX terminal raw mode."));
    }
    impl->restore_mode = true;
    winsize dimensions{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &dimensions) == 0) {
        impl->last_size = {dimensions.ws_col, dimensions.ws_row};
    }
#endif
    return Result<std::unique_ptr<TerminalBackend>>::success(
        std::unique_ptr<TerminalBackend>(new TerminalBackend(std::move(impl))));
}

bool TerminalBackend::interactive() const noexcept { return impl_ != nullptr; }

TerminalSize TerminalBackend::size() const noexcept {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!impl_ || !GetConsoleScreenBufferInfo(impl_->output, &info)) return {};
    return {
        static_cast<unsigned>(info.srWindow.Right - info.srWindow.Left + 1),
        static_cast<unsigned>(info.srWindow.Bottom - info.srWindow.Top + 1),
    };
#else
    winsize dimensions{};
    if (!impl_ || ioctl(STDOUT_FILENO, TIOCGWINSZ, &dimensions) != 0) return {};
    return {dimensions.ws_col, dimensions.ws_row};
#endif
}

Result<std::optional<KeyEvent>> TerminalBackend::read_event(
    std::chrono::milliseconds timeout,
    std::stop_token stop_token) {
    if (!impl_) return Result<std::optional<KeyEvent>>::failure(terminal_error(
        "terminal_closed", "Terminal backend is closed."));
    if (stop_token.stop_requested()) return Result<std::optional<KeyEvent>>::success(std::nullopt);
#ifdef _WIN32
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!stop_token.stop_requested()) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining.count() < 0) return Result<std::optional<KeyEvent>>::success(std::nullopt);
        const auto wait_ms = static_cast<DWORD>(std::clamp<long long>(remaining.count(), 0, 50));
        const auto wait = WaitForSingleObject(impl_->input, wait_ms);
        if (wait == WAIT_TIMEOUT) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return Result<std::optional<KeyEvent>>::success(std::nullopt);
            }
            continue;
        }
        if (wait != WAIT_OBJECT_0) return Result<std::optional<KeyEvent>>::failure(terminal_error(
            "terminal_read_failed", "Could not wait for Windows Console input."));
        INPUT_RECORD record{};
        DWORD count = 0;
        if (!ReadConsoleInputW(impl_->input, &record, 1, &count)) {
            return Result<std::optional<KeyEvent>>::failure(terminal_error(
                "terminal_read_failed", "Could not read Windows Console input."));
        }
        if (count == 0) continue;
        if (record.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            const auto dimensions = record.Event.WindowBufferSizeEvent.dwSize;
            KeyEvent resized{KeyKind::Resize};
            resized.columns = static_cast<unsigned>(std::max<SHORT>(1, dimensions.X));
            resized.rows = static_cast<unsigned>(std::max<SHORT>(1, dimensions.Y));
            return Result<std::optional<KeyEvent>>::success(std::move(resized));
        }
        if (record.EventType != KEY_EVENT || !record.Event.KeyEvent.bKeyDown) continue;
        const auto& key = record.Event.KeyEvent;
        KeyEvent event;
        event.shift = has_modifier(key.dwControlKeyState, SHIFT_PRESSED);
        event.alt = has_modifier(key.dwControlKeyState, LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED);
        event.ctrl = has_modifier(key.dwControlKeyState, LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
        if (event.ctrl && key.wVirtualKeyCode == 'C') event.kind = KeyKind::Interrupt;
        else if (event.ctrl && key.wVirtualKeyCode == 'D') event.kind = KeyKind::EndOfFile;
        else if (event.ctrl && key.wVirtualKeyCode == 'J') {
            event.kind = KeyKind::Enter;
            event.shift = true;
        } else if (key.wVirtualKeyCode == VK_RETURN) event.kind = KeyKind::Enter;
        else if (key.wVirtualKeyCode == VK_BACK) event.kind = KeyKind::Backspace;
        else if (key.wVirtualKeyCode == VK_DELETE) event.kind = KeyKind::DeleteKey;
        else if (key.wVirtualKeyCode == VK_LEFT) event.kind = KeyKind::Left;
        else if (key.wVirtualKeyCode == VK_RIGHT) event.kind = KeyKind::Right;
        else if (key.wVirtualKeyCode == VK_UP) event.kind = KeyKind::Up;
        else if (key.wVirtualKeyCode == VK_DOWN) event.kind = KeyKind::Down;
        else if (key.wVirtualKeyCode == VK_HOME) event.kind = KeyKind::Home;
        else if (key.wVirtualKeyCode == VK_END) event.kind = KeyKind::End;
        else if (key.wVirtualKeyCode == VK_ESCAPE) event.kind = KeyKind::Escape;
        else if (key.wVirtualKeyCode == VK_TAB) event.kind = KeyKind::Tab;
        else if (key.uChar.UnicodeChar != 0) {
            const wchar_t character = key.uChar.UnicodeChar;
            if (character >= 0xD800 && character <= 0xDBFF) {
                impl_->high_surrogate = character;
                continue;
            }
            std::wstring characters;
            if (impl_->high_surrogate != 0 && character >= 0xDC00 && character <= 0xDFFF) {
                characters.push_back(impl_->high_surrogate);
                impl_->high_surrogate = 0;
            }
            characters.push_back(character);
            event.kind = KeyKind::Character;
            event.text = utf8(characters);
            if (event.text.empty()) continue;
        } else {
            continue;
        }
        return Result<std::optional<KeyEvent>>::success(std::move(event));
    }
    return Result<std::optional<KeyEvent>>::success(std::nullopt);
#else
    if (!impl_->pending.empty()) {
        auto event = std::move(impl_->pending.front());
        impl_->pending.pop_front();
        return Result<std::optional<KeyEvent>>::success(std::move(event));
    }
    const auto current_size = size();
    if (current_size != impl_->last_size) {
        impl_->last_size = current_size;
        KeyEvent resized{KeyKind::Resize};
        resized.columns = current_size.columns;
        resized.rows = current_size.rows;
        return Result<std::optional<KeyEvent>>::success(std::move(resized));
    }
    pollfd descriptor{STDIN_FILENO, POLLIN, 0};
    const int timeout_ms = static_cast<int>(std::clamp<long long>(timeout.count(), 0, 2147483647LL));
    const int ready = poll(&descriptor, 1, timeout_ms);
    if (ready < 0) return Result<std::optional<KeyEvent>>::failure(terminal_error(
        "terminal_read_failed", "Could not poll POSIX terminal input."));
    if (ready == 0) return Result<std::optional<KeyEvent>>::success(std::nullopt);
    std::string bytes(256, '\0');
    const auto count = ::read(STDIN_FILENO, bytes.data(), bytes.size());
    if (count <= 0) return Result<std::optional<KeyEvent>>::success(
        std::optional<KeyEvent>(KeyEvent{KeyKind::EndOfFile}));
    bytes.resize(static_cast<std::size_t>(count));
    auto decoded = impl_->decoder.push(bytes);
    if (!decoded) return Result<std::optional<KeyEvent>>::failure(decoded.error());
    for (auto& event : decoded.value()) impl_->pending.push_back(std::move(event));
    if (impl_->pending.empty()) return Result<std::optional<KeyEvent>>::success(std::nullopt);
    auto event = std::move(impl_->pending.front());
    impl_->pending.pop_front();
    return Result<std::optional<KeyEvent>>::success(std::move(event));
#endif
}

Result<void> TerminalBackend::write(std::string_view value) {
    if (!impl_) return Result<void>::failure(terminal_error(
        "terminal_closed", "Terminal backend is closed."));
#ifdef _WIN32
    std::size_t written_total = 0;
    while (written_total < value.size()) {
        const auto remaining = value.size() - written_total;
        const auto requested = static_cast<DWORD>(std::min<std::size_t>(
            remaining, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written = 0;
        if (!WriteFile(impl_->output, value.data() + written_total, requested, &written, nullptr)) {
            return Result<void>::failure(terminal_error(
                "terminal_write_failed", "Could not write Windows Console output."));
        }
        written_total += written;
    }
#else
    std::size_t written_total = 0;
    while (written_total < value.size()) {
        const auto written = ::write(
            STDOUT_FILENO, value.data() + written_total, value.size() - written_total);
        if (written <= 0) return Result<void>::failure(terminal_error(
            "terminal_write_failed", "Could not write POSIX terminal output."));
        written_total += static_cast<std::size_t>(written);
    }
#endif
    return Result<void>::success();
}

TerminalSession::TerminalSession(ITerminal& terminal) : terminal_(&terminal) {
    entered_ = terminal_->write(kEnterTerminal).has_value();
}

TerminalSession::~TerminalSession() {
    if (entered_ && terminal_ != nullptr) static_cast<void>(terminal_->write(kLeaveTerminal));
}

bool TerminalSession::entered() const noexcept { return entered_; }

}  // namespace runi::tui
