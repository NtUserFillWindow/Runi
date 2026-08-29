#include "runi/tui/input.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

#include "runi/core/error.hpp"

namespace runi::tui {
namespace {

constexpr std::string_view kPasteStart = "\x1b[200~";
constexpr std::string_view kPasteEnd = "\x1b[201~";

std::size_t utf8_length(unsigned char lead) {
    if (lead < 0x80U) return 1;
    if ((lead & 0xE0U) == 0xC0U) return 2;
    if ((lead & 0xF0U) == 0xE0U) return 3;
    if ((lead & 0xF8U) == 0xF0U) return 4;
    return 0;
}

bool valid_utf8(std::string_view value) {
    if (value.empty()) return false;
    const auto length = utf8_length(static_cast<unsigned char>(value.front()));
    if (length == 0 || value.size() != length) return false;
    return std::all_of(value.begin() + 1, value.end(), [](unsigned char byte) {
        return (byte & 0xC0U) == 0x80U;
    });
}

Result<void> invalid_input(std::string message) {
    return Result<void>::failure(make_error(
        ErrorCategory::Parse, "invalid_terminal_input", std::move(message)));
}

KeyEvent modified_arrow(char final, std::string_view sequence) {
    KeyEvent event;
    if (final == 'A') event.kind = KeyKind::Up;
    else if (final == 'B') event.kind = KeyKind::Down;
    else if (final == 'C') event.kind = KeyKind::Right;
    else event.kind = KeyKind::Left;
    const auto semicolon = sequence.rfind(';');
    if (semicolon != std::string_view::npos && semicolon + 1 < sequence.size()) {
        const char modifier = sequence[semicolon + 1];
        event.shift = modifier == '2' || modifier == '4' || modifier == '6' || modifier == '8';
        event.alt = modifier == '3' || modifier == '4' || modifier == '7' || modifier == '8';
        event.ctrl = modifier == '5' || modifier == '6' || modifier == '7' || modifier == '8';
    }
    return event;
}

}  // namespace

InputDecoder::InputDecoder(std::size_t max_paste_bytes)
    : max_paste_bytes_(max_paste_bytes) {}

Result<std::vector<KeyEvent>> InputDecoder::push(std::string_view bytes) {
    buffer_.append(bytes);
    std::vector<KeyEvent> output;
    auto decoded = decode(output, false);
    if (!decoded) return Result<std::vector<KeyEvent>>::failure(decoded.error());
    return Result<std::vector<KeyEvent>>::success(std::move(output));
}

Result<std::vector<KeyEvent>> InputDecoder::finish() {
    std::vector<KeyEvent> output;
    auto decoded = decode(output, true);
    if (!decoded) return Result<std::vector<KeyEvent>>::failure(decoded.error());
    if (paste_mode_) return Result<std::vector<KeyEvent>>::failure(make_error(
        ErrorCategory::Parse, "incomplete_terminal_paste", "Terminal input ended inside bracketed paste."));
    return Result<std::vector<KeyEvent>>::success(std::move(output));
}

void InputDecoder::reset() {
    buffer_.clear();
    paste_buffer_.clear();
    paste_mode_ = false;
}

Result<void> InputDecoder::decode(std::vector<KeyEvent>& output, bool finishing) {
    while (!buffer_.empty()) {
        if (paste_mode_) {
            const auto end = buffer_.find(kPasteEnd);
            if (end == std::string::npos) {
                std::size_t retained = 0;
                const auto maximum = std::min(buffer_.size(), kPasteEnd.size() - 1);
                for (std::size_t length = maximum; length > 0; --length) {
                    if (std::string_view(buffer_).substr(buffer_.size() - length) ==
                        kPasteEnd.substr(0, length)) {
                        retained = length;
                        break;
                    }
                }
                paste_buffer_.append(buffer_, 0, buffer_.size() - retained);
                if (retained == 0) buffer_.clear();
                else buffer_.erase(0, buffer_.size() - retained);
                if (paste_buffer_.size() > max_paste_bytes_) return invalid_input(
                    "Bracketed paste exceeded the configured byte limit.");
                break;
            }
            paste_buffer_.append(buffer_, 0, end);
            buffer_.erase(0, end + kPasteEnd.size());
            if (paste_buffer_.size() > max_paste_bytes_) return invalid_input(
                "Bracketed paste exceeded the configured byte limit.");
            output.push_back(KeyEvent{KeyKind::Paste, std::move(paste_buffer_)});
            paste_buffer_.clear();
            paste_mode_ = false;
            continue;
        }

        const auto lead = static_cast<unsigned char>(buffer_.front());
        if (lead == 0x1BU) {
            if (buffer_.starts_with(kPasteStart)) {
                buffer_.erase(0, kPasteStart.size());
                paste_mode_ = true;
                continue;
            }
            if (buffer_.size() == 1) {
                if (!finishing) break;
                output.push_back(KeyEvent{KeyKind::Escape});
                buffer_.clear();
                continue;
            }
            if (buffer_[1] == '\r' || buffer_[1] == '\n') {
                KeyEvent event{KeyKind::Enter};
                event.alt = true;
                output.push_back(std::move(event));
                buffer_.erase(0, 2);
                continue;
            }
            if (buffer_[1] == '[') {
                std::size_t end = 2;
                while (end < buffer_.size()) {
                    const unsigned char byte = static_cast<unsigned char>(buffer_[end]);
                    if (byte >= 0x40U && byte <= 0x7EU) break;
                    ++end;
                }
                if (end == buffer_.size()) {
                    if (!finishing) break;
                    output.push_back(KeyEvent{KeyKind::Escape});
                    buffer_.erase(0, 1);
                    continue;
                }
                const auto sequence = std::string_view(buffer_).substr(2, end - 1);
                const char final = buffer_[end];
                if (final == 'A' || final == 'B' || final == 'C' || final == 'D') {
                    output.push_back(modified_arrow(final, sequence));
                } else if (final == 'H') {
                    output.push_back(KeyEvent{KeyKind::Home});
                } else if (final == 'F') {
                    output.push_back(KeyEvent{KeyKind::End});
                } else if (final == '~') {
                    const auto parameter = std::string_view(buffer_).substr(2, end - 2);
                    if (parameter == "3") output.push_back(KeyEvent{KeyKind::DeleteKey});
                    else if (parameter == "1" || parameter == "7") output.push_back(KeyEvent{KeyKind::Home});
                    else if (parameter == "4" || parameter == "8") output.push_back(KeyEvent{KeyKind::End});
                }
                buffer_.erase(0, end + 1);
                continue;
            }
            KeyEvent event{KeyKind::Character, buffer_.substr(1, 1)};
            event.alt = true;
            output.push_back(std::move(event));
            buffer_.erase(0, 2);
            continue;
        }

        if (lead == 0x03U) output.push_back(KeyEvent{KeyKind::Interrupt});
        else if (lead == 0x04U) output.push_back(KeyEvent{KeyKind::EndOfFile});
        else if (lead == 0x08U || lead == 0x7FU) output.push_back(KeyEvent{KeyKind::Backspace});
        else if (lead == '\r') output.push_back(KeyEvent{KeyKind::Enter});
        else if (lead == '\n') {
            KeyEvent event{KeyKind::Enter};
            event.shift = true;
            output.push_back(std::move(event));
        } else if (lead == '\t') output.push_back(KeyEvent{KeyKind::Tab});
        else if (lead < 0x20U) {
            buffer_.erase(0, 1);
            continue;
        } else {
            const auto length = utf8_length(lead);
            if (length == 0) return invalid_input("Terminal input contains an invalid UTF-8 lead byte.");
            if (buffer_.size() < length) {
                if (!finishing) break;
                return invalid_input("Terminal input ended inside a UTF-8 codepoint.");
            }
            const auto codepoint = std::string_view(buffer_).substr(0, length);
            if (!valid_utf8(codepoint)) return invalid_input("Terminal input contains invalid UTF-8 continuation bytes.");
            output.push_back(KeyEvent{KeyKind::Character, std::string(codepoint)});
            buffer_.erase(0, length);
            continue;
        }
        buffer_.erase(0, 1);
    }
    return Result<void>::success();
}

}  // namespace runi::tui
