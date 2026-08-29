#pragma once

#include <chrono>
#include <compare>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>

#include "runi/core/result.hpp"
#include "runi/tui/input.hpp"

namespace runi::tui {

struct TerminalSize {
    unsigned columns{80};
    unsigned rows{24};

    auto operator<=>(const TerminalSize&) const = default;
};

class ITerminal {
public:
    virtual ~ITerminal() = default;
    [[nodiscard]] virtual bool interactive() const noexcept = 0;
    [[nodiscard]] virtual TerminalSize size() const noexcept = 0;
    [[nodiscard]] virtual Result<std::optional<KeyEvent>> read_event(
        std::chrono::milliseconds timeout,
        std::stop_token stop_token = {}) = 0;
    [[nodiscard]] virtual Result<void> write(std::string_view value) = 0;
};

class TerminalBackend final : public ITerminal {
public:
    ~TerminalBackend() override;
    TerminalBackend(TerminalBackend&&) = delete;
    TerminalBackend& operator=(TerminalBackend&&) = delete;
    TerminalBackend(const TerminalBackend&) = delete;
    TerminalBackend& operator=(const TerminalBackend&) = delete;

    [[nodiscard]] static bool stdio_is_interactive() noexcept;
    [[nodiscard]] static Result<std::unique_ptr<TerminalBackend>> open();

    [[nodiscard]] bool interactive() const noexcept override;
    [[nodiscard]] TerminalSize size() const noexcept override;
    [[nodiscard]] Result<std::optional<KeyEvent>> read_event(
        std::chrono::milliseconds timeout,
        std::stop_token stop_token = {}) override;
    [[nodiscard]] Result<void> write(std::string_view value) override;

private:
    struct Impl;
    explicit TerminalBackend(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class TerminalSession {
public:
    explicit TerminalSession(ITerminal& terminal);
    ~TerminalSession();
    TerminalSession(const TerminalSession&) = delete;
    TerminalSession& operator=(const TerminalSession&) = delete;

    [[nodiscard]] bool entered() const noexcept;

private:
    ITerminal* terminal_{nullptr};
    bool entered_{false};
};

}  // namespace runi::tui
