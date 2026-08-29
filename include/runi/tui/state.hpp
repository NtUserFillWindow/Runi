#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "runi/agent/agent.hpp"
#include "runi/core/error.hpp"

namespace runi::tui {

enum class BlockKind { User, Assistant, Thinking, Tool, Notice, Error };
enum class BlockStatus { None, Running, Success, Error };

struct TuiBlock {
    BlockKind kind{BlockKind::Notice};
    std::string title;
    std::string text;
    BlockStatus status{BlockStatus::None};
    bool collapsed{false};
};

class TuiState {
public:
    void apply(const agent::AgentEvent& event);
    void begin_run();
    void request_abort();
    void fail_run(const Error& error);
    void add_notice(std::string text);
    void add_error(std::string text);

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool aborting() const noexcept;
    [[nodiscard]] const std::vector<TuiBlock>& blocks() const noexcept;
    [[nodiscard]] const std::optional<std::string>& last_error() const noexcept;

private:
    std::size_t ensure_content_block(
        std::size_t content_index,
        BlockKind kind,
        std::string title);
    void append_complete_assistant(const ai::AssistantMessage& message);

    std::vector<TuiBlock> blocks_;
    std::map<std::size_t, std::size_t> content_blocks_;
    std::map<std::string, std::size_t, std::less<>> tool_blocks_;
    std::optional<std::string> last_error_;
    bool running_{false};
    bool aborting_{false};
    bool assistant_streamed_{false};
};

}  // namespace runi::tui
