#include "runi/harness/compaction.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <type_traits>
#include <sstream>

#include "runi/core/json_codec.hpp"

namespace runi::harness::compaction {
namespace {

// Byte overhead of the JSON envelope each message occupies on the wire.
// The estimate only needs to be stable and conservative, not byte-exact.
constexpr std::uint64_t kUserEnvelopeBytes = 30;
constexpr std::uint64_t kAssistantEnvelopeBytes = 40;
constexpr std::uint64_t kToolEnvelopeBytes = 55;
constexpr std::uint64_t kToolCallBytes = 90;
constexpr std::uint64_t kImageBlockBytes = 60;
constexpr std::uint64_t kSystemEnvelopeBytes = 30;
constexpr std::uint64_t kToolSpecBytes = 130;

std::uint64_t llm_wire_bytes(const ai::LlmMessage& message) {
    return std::visit([](const auto& value) -> std::uint64_t {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ai::UserMessage>) {
            std::uint64_t bytes = kUserEnvelopeBytes;
            for (const auto& block : value.content) {
                if (const auto* text = std::get_if<ai::TextContent>(&block)) {
                    bytes += text->text.size() + 2;
                } else {
                    bytes += kImageBlockBytes +
                        std::get<ai::ImageContent>(block).data.size();
                }
            }
            return bytes;
        } else if constexpr (std::is_same_v<T, ai::AssistantMessage>) {
            std::uint64_t bytes = kAssistantEnvelopeBytes;
            for (const auto& block : value.content) {
                if (const auto* text = std::get_if<ai::TextContent>(&block)) {
                    bytes += text->text.size() + 2;
                } else if (const auto* call = std::get_if<ai::ToolCall>(&block)) {
                    bytes += kToolCallBytes + call->id.size() + call->name.size() +
                        dump_json(JsonValue(call->arguments)).size();
                }
                else if (const auto* thinking = std::get_if<ai::ThinkingContent>(&block)) {
                    bytes += thinking->thinking.size() + 30;
                }
            }
            return bytes;
        } else {
            std::uint64_t bytes = kToolEnvelopeBytes +
                value.tool_call_id.size() + value.tool_name.size();
            for (const auto& block : value.content) {
                if (const auto* text = std::get_if<ai::TextContent>(&block)) {
                    bytes += text->text.size() + 2;
                } else {
                    bytes += kImageBlockBytes + std::get<ai::ImageContent>(block).data.size();
                }
            }
            return bytes;
        }
    }, message);
}

bool has_tool_calls(const ai::AssistantMessage& message) {
    return std::any_of(message.content.begin(), message.content.end(), [](const auto& block) {
        return std::holds_alternative<ai::ToolCall>(block);
    });
}

std::string excerpt(const std::string& text, std::size_t, std::size_t) {
    // Only collapse consecutive identical lines. Unknown unique evidence must
    // reach the summarizer regardless of its position in a tool result.
    std::string folded, previous;
    std::size_t repeats = 0;
    const auto flush = [&] {
        if (repeats > 0) folded += "[previous line repeated " + std::to_string(repeats) + " additional times]\n";
    };
    for (std::size_t start = 0; start < text.size();) {
        const auto end = text.find('\n', start);
        const auto line = text.substr(start, end == std::string::npos ? text.size()-start : end-start+1);
        if (line == previous) ++repeats;
        else { flush(); repeats = 0; folded += line; previous = line; }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    flush();
    // Folding can even grow short-line noise (the marker outweighs the lines
    // it replaces), so only use it when it actually shrank the text.
    const std::string& source = folded.size() < text.size() ? folded : text;
    return source;
}

}  // namespace

std::uint64_t message_wire_bytes(const ai::AgentMessage& message) {
    std::uint64_t bytes = 0;
    for (const auto& converted : ai::default_convert_to_llm({message})) {
        bytes += llm_wire_bytes(converted);
    }
    return bytes;
}

std::uint64_t estimate_request_tokens(
    const std::string& system_prompt,
    const std::vector<agent::ToolPtr>& tools,
    const std::vector<ai::AgentMessage>& messages) {
    std::uint64_t bytes = kSystemEnvelopeBytes + system_prompt.size();
    for (const auto& tool : tools) {
        if (!tool) continue;
        const auto& descriptor = tool->descriptor();
        bytes += kToolSpecBytes + descriptor.name.size() + descriptor.description.size() +
            dump_json(JsonValue(descriptor.parameters)).size();
    }
    for (const auto& message : messages) bytes += message_wire_bytes(message);
    return (bytes + 3) / 4;
}

ZoneSplit split_zones(
    const std::vector<ai::AgentMessage>& messages,
    std::uint64_t recent_budget_tokens) {
    ZoneSplit split;
    split.recent_start = messages.size();
    for (std::size_t index = messages.size(); index-- > 0;) {
        if (std::holds_alternative<ai::UserMessage>(messages[index])) {
            split.newest_user_index = index;
            break;
        }
    }
    const std::uint64_t budget_bytes = recent_budget_tokens * 4;
    std::uint64_t accumulated = 0;
    std::size_t start = messages.size();
    while (start > 0) {
        const std::size_t index = start - 1;
        if (std::holds_alternative<ai::ToolResultMessage>(messages[index])) {
            // One assistant message plus its contiguous results form an
            // atomic exchange group; never split it at the budget boundary.
            std::size_t run_start = index;
            while (run_start > 0 &&
                   std::holds_alternative<ai::ToolResultMessage>(messages[run_start - 1])) {
                --run_start;
            }
            std::size_t unit_start = run_start;
            if (run_start > 0) {
                if (const auto* assistant = std::get_if<ai::AssistantMessage>(&messages[run_start - 1]);
                    assistant && has_tool_calls(*assistant)) {
                    unit_start = run_start - 1;
                }
            }
            std::uint64_t cost = 0;
            for (std::size_t position = unit_start; position < start; ++position) {
                cost += message_wire_bytes(messages[position]);
            }
            start = unit_start;
            if (accumulated + cost > budget_bytes) break;
            accumulated += cost;
            continue;
        }
        const std::uint64_t cost = message_wire_bytes(messages[index]);
        if (split.newest_user_index == index) {
            // The current user request is not subject to budget truncation.
            start = index;
            accumulated += cost;
            if (accumulated > budget_bytes) break;
            continue;
        }
        if (accumulated + cost > budget_bytes) break;
        start = index;
        accumulated += cost;
    }
    split.recent_start = start;
    return split;
}

TrimmedHistory trim_history_messages(
    const std::vector<ai::AgentMessage>& messages,
    const TrimPolicy& policy) {
    TrimmedHistory result;
    result.messages = messages;
    for (auto& message : result.messages) {
        if (auto* tool = std::get_if<ai::ToolResultMessage>(&message)) {
            bool changed = false;
            for (auto& block : tool->content) {
                if (auto* text = std::get_if<ai::TextContent>(&block)) {
                    if (text->text.size() > policy.min_chars) {
                        auto reduced = excerpt(text->text, policy.head_chars, policy.tail_chars);
                        changed = changed || reduced != text->text;
                        text->text = std::move(reduced);
                    }
                } else {
                    block = ai::TextContent{"[image output omitted during compaction]"};
                    changed = true;
                }
            }
            if (changed) ++result.trimmed_results;
        } else if (auto* bash = std::get_if<ai::BashExecutionMessage>(&message)) {
            if (!bash->exclude_from_context && bash->output.size() > policy.min_chars) {
                auto reduced = excerpt(bash->output, policy.head_chars, policy.tail_chars);
                if (reduced != bash->output) ++result.trimmed_results;
                bash->output = std::move(reduced);
            }
        }
    }
    return result;
}

std::string summary_system_prompt() {
    return
        "Summarize the earlier conversation history for a coding agent context checkpoint. "
        "You are summarizing only the history that is about to leave the active context; the "
        "current user request and the most recent messages are preserved separately and must "
        "not be restated in full.\n\n"
        "Write one summary with exactly these sections:\n"
        "Goal and background: the problem this history was solving.\n"
        "Active constraints and decisions: still-relevant requirements, choices and their "
        "reasons; quote still-valid user constraints verbatim.\n"
        "Completed work: what was actually done and which files were involved.\n"
        "Verification results: which commands or tests ran and their outcomes; state clearly "
        "when something was not verified.\n"
        "Remaining work: open tasks and current problems.\n"
        "Key details: paths, identifiers, error messages and code fragments later work needs.\n\n"
        "Rules:\n"
        "- If the history already contains an earlier checkpoint summary, merge it into this "
        "new summary; never produce a chain of summaries.\n"
        "- Do not record internal reasoning, do not present plans as completed work, and do "
        "not start performing tasks described in the history.\n"
        "- When this summary conflicts with the latest user instructions, the latest "
        "instructions win.";
}

std::string summary_instruction(const std::optional<std::string>& custom_instructions) {
    std::string instruction =
        "Create the checkpoint summary of the history above now. Do not continue the coding task.";
    if (custom_instructions && !custom_instructions->empty()) {
        instruction += "\nFocus especially on: " + *custom_instructions;
    }
    return instruction;
}

std::vector<ai::AgentMessage> build_user_fragments(
    const std::vector<ai::AgentMessage>& messages,
    std::size_t history_end,
    const std::optional<std::size_t>& newest_user_index) {
    std::vector<ai::AgentMessage> fragments;
    for (std::size_t index = 0; index < history_end && index < messages.size(); ++index) {
        if (newest_user_index && *newest_user_index == index) continue;
        std::string text;
        std::int64_t timestamp = 0;
        if (const auto* user = std::get_if<ai::UserMessage>(&messages[index])) {
            for (const auto& block : user->content) {
                if (const auto* item = std::get_if<ai::TextContent>(&block)) text += item->text;
            }
            timestamp = user->timestamp_ms;
        } else if (const auto* custom = std::get_if<ai::CustomMessage>(&messages[index])) {
            for (const auto& block : custom->content) {
                if (const auto* item = std::get_if<ai::TextContent>(&block)) text += item->text;
            }
            timestamp = custom->timestamp_ms;
        } else {
            continue;
        }
        if (text.empty()) continue;
        // Without explicit constraint annotations, truncating user-authored
        // text can silently discard a still-active requirement. Preserve it;
        // the final budget guard can reject an oversized protected context.
        const std::string marker = "[User request from earlier in this session, preserved verbatim]\n";
        if (!text.starts_with(marker)) text = marker + text;
        fragments.emplace_back(ai::UserMessage{
            {ai::TextContent{std::move(text)}},
            timestamp,
        });
    }
    return fragments;
}

bool tool_pairs_complete(const std::vector<ai::AgentMessage>& messages) {
    std::set<std::string> calls, seen;
    for (const auto& message : messages) {
        if (!calls.empty() && !std::holds_alternative<ai::ToolResultMessage>(message)) return false;
        if (const auto* assistant = std::get_if<ai::AssistantMessage>(&message)) {
            for (const auto& block : assistant->content) {
                if (const auto* call = std::get_if<ai::ToolCall>(&block)) {
                    if (call->id.empty() || !seen.insert(call->id).second) return false;
                    calls.insert(call->id);
                }
            }
        } else if (const auto* result = std::get_if<ai::ToolResultMessage>(&message)) {
            if (calls.erase(result->tool_call_id) != 1) return false;
        }
    }
    return calls.empty();
}

}  // namespace runi::harness::compaction
