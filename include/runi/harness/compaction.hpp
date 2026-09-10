#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "runi/agent/tool.hpp"
#include "runi/ai/types.hpp"

namespace runi::harness::compaction {

// Estimates the tokens of a full model request using the wire format actually
// sent to providers: system prompt, tool definitions and converted messages.
// Persistent-only fields (usage, timestamps, stop reasons) and assistant
// thinking blocks are not counted because they are not resent to the model.
[[nodiscard]] std::uint64_t estimate_request_tokens(
    const std::string& system_prompt,
    const std::vector<agent::ToolPtr>& tools,
    const std::vector<ai::AgentMessage>& messages);

// Wire-format byte size of a single agent message (0 for messages that
// default_convert_to_llm drops, such as excluded bash executions).
[[nodiscard]] std::uint64_t message_wire_bytes(const ai::AgentMessage& message);

struct ZoneSplit {
    // messages[recent_start ..] form the recent zone kept verbatim.
    std::size_t recent_start{0};
    // Index of the newest user message, wherever it lands.
    std::optional<std::size_t> newest_user_index{};
};

// Splits active messages into a history zone [0, recent_start) and a recent
// zone. The recent zone is selected from the newest message backwards under a
// token budget with two protections: a tool-call group (one assistant message
// plus its contiguous results) is never split - when the budget boundary falls
// inside a group the whole group is included - and the newest user request is
// included even when it alone exceeds the budget. The budget is a selection
// guide, not a hard cap.
[[nodiscard]] ZoneSplit split_zones(
    const std::vector<ai::AgentMessage>& messages,
    std::uint64_t recent_budget_tokens);

struct TrimPolicy {
    // Legacy compatibility fields; unique text is never clipped.
    std::size_t head_chars{1'200};
    std::size_t tail_chars{400};
    // Texts at or below this size are kept as-is.
    std::size_t min_chars{2'400};
};

struct TrimmedHistory {
    std::vector<ai::AgentMessage> messages;
    std::size_t trimmed_results{0};
};

// Fold consecutive identical lines in large tool outputs, preserving unique
// text in full. Old images become placeholders. The session rejects summary
// input that still exceeds the window; it never silently clips unique evidence.
[[nodiscard]] TrimmedHistory trim_history_messages(
    const std::vector<ai::AgentMessage>& messages,
    const TrimPolicy& policy);

// System prompt for the single checkpoint summary. Starts with "Summarize".
[[nodiscard]] std::string summary_system_prompt();

// Final user instruction for the summary request, optionally focused by the
// caller's custom instructions.
[[nodiscard]] std::string summary_instruction(const std::optional<std::string>& custom_instructions);

// Verbatim fragments of user-authored messages from the history zone
// (excluding the newest user request, which is re-injected whole), so that
// still-valid goals and constraints survive compaction without depending on
// the summary model.
[[nodiscard]] std::vector<ai::AgentMessage> build_user_fragments(
    const std::vector<ai::AgentMessage>& messages,
    std::size_t history_end,
    const std::optional<std::size_t>& newest_user_index);

// True when every tool result in the list has a matching tool call in an
// earlier assistant message.
[[nodiscard]] bool tool_pairs_complete(const std::vector<ai::AgentMessage>& messages);

}  // namespace runi::harness::compaction
