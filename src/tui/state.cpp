#include "runi/tui/state.hpp"

#include <type_traits>
#include <utility>

#include "runi/ai/types.hpp"
#include "runi/core/json_codec.hpp"

namespace runi::tui {
namespace {

std::string tool_text(const agent::ToolResult& result) {
    std::string output;
    for (const auto& block : result.content) {
        if (const auto* text = std::get_if<ai::TextContent>(&block)) {
            if (!output.empty()) output.push_back('\n');
            output += text->text;
        }
    }
    return output;
}

}  // namespace

void TuiState::apply(const agent::AgentEvent& event) {
    if (std::holds_alternative<agent::AgentStartEvent>(event)) {
        running_ = true;
        aborting_ = false;
        last_error_.reset();
        content_blocks_.clear();
        tool_blocks_.clear();
        assistant_streamed_ = false;
        return;
    }
    if (std::holds_alternative<agent::AgentEndEvent>(event)) {
        running_ = false;
        aborting_ = false;
        content_blocks_.clear();
        tool_blocks_.clear();
        assistant_streamed_ = false;
        return;
    }
    if (const auto* started = std::get_if<agent::MessageStartEvent>(&event)) {
        if (std::holds_alternative<ai::UserMessage>(started->message)) {
            blocks_.push_back(TuiBlock{
                BlockKind::User, "you", ai::message_text(started->message), BlockStatus::None, false});
        } else if (const auto* assistant = std::get_if<ai::AssistantMessage>(&started->message);
                   assistant != nullptr && !assistant->content.empty()) {
            append_complete_assistant(*assistant);
            assistant_streamed_ = true;
        }
        return;
    }
    if (const auto* updated = std::get_if<agent::MessageUpdateEvent>(&event)) {
        const auto& delta = updated->delta;
        switch (delta.kind) {
            case ai::AssistantDeltaKind::TextStart:
                static_cast<void>(ensure_content_block(delta.content_index, BlockKind::Assistant, "assistant"));
                assistant_streamed_ = true;
                break;
            case ai::AssistantDeltaKind::TextDelta: {
                const auto block = ensure_content_block(delta.content_index, BlockKind::Assistant, "assistant");
                blocks_[block].text += delta.delta;
                assistant_streamed_ = true;
                break;
            }
            case ai::AssistantDeltaKind::ThinkingStart:
                static_cast<void>(ensure_content_block(delta.content_index, BlockKind::Thinking, "thinking"));
                assistant_streamed_ = true;
                break;
            case ai::AssistantDeltaKind::ThinkingDelta: {
                const auto block = ensure_content_block(delta.content_index, BlockKind::Thinking, "thinking");
                blocks_[block].text += delta.delta;
                assistant_streamed_ = true;
                break;
            }
            default:
                break;
        }
        return;
    }
    if (const auto* ended = std::get_if<agent::MessageEndEvent>(&event)) {
        if (const auto* assistant = std::get_if<ai::AssistantMessage>(&ended->message)) {
            if (!assistant_streamed_) append_complete_assistant(*assistant);
            if (assistant->error_message) add_error(*assistant->error_message);
            content_blocks_.clear();
            assistant_streamed_ = false;
        }
        return;
    }
    if (const auto* started = std::get_if<agent::ToolExecutionStartEvent>(&event)) {
        const auto index = blocks_.size();
        blocks_.push_back(TuiBlock{
            BlockKind::Tool,
            started->tool_name,
            dump_json(JsonValue(started->arguments)),
            BlockStatus::Running,
            false,
        });
        tool_blocks_[started->tool_call_id] = index;
        return;
    }
    if (const auto* updated = std::get_if<agent::ToolExecutionUpdateEvent>(&event)) {
        const auto found = tool_blocks_.find(updated->tool_call_id);
        if (found != tool_blocks_.end()) {
            const auto text = tool_text(updated->partial_result);
            if (!text.empty()) blocks_[found->second].text = text;
        }
        return;
    }
    if (const auto* ended = std::get_if<agent::ToolExecutionEndEvent>(&event)) {
        auto found = tool_blocks_.find(ended->tool_call_id);
        if (found == tool_blocks_.end()) {
            const auto index = blocks_.size();
            blocks_.push_back(TuiBlock{BlockKind::Tool, ended->tool_name, {}, BlockStatus::Running, false});
            found = tool_blocks_.emplace(ended->tool_call_id, index).first;
        }
        auto& block = blocks_[found->second];
        const auto text = tool_text(ended->result);
        if (!text.empty()) block.text = text;
        block.status = ended->is_error ? BlockStatus::Error : BlockStatus::Success;
    }
}

void TuiState::begin_run() {
    running_ = true;
    aborting_ = false;
    last_error_.reset();
}

void TuiState::request_abort() {
    if (running_) aborting_ = true;
}

void TuiState::fail_run(const Error& error) {
    running_ = false;
    aborting_ = false;
    add_error(error.message);
}

void TuiState::add_notice(std::string text) {
    blocks_.push_back(TuiBlock{BlockKind::Notice, "runi", std::move(text), BlockStatus::None, false});
}

void TuiState::add_error(std::string text) {
    last_error_ = text;
    blocks_.push_back(TuiBlock{BlockKind::Error, "error", std::move(text), BlockStatus::Error, false});
}

bool TuiState::running() const noexcept { return running_; }
bool TuiState::aborting() const noexcept { return aborting_; }
const std::vector<TuiBlock>& TuiState::blocks() const noexcept { return blocks_; }
const std::optional<std::string>& TuiState::last_error() const noexcept { return last_error_; }

std::size_t TuiState::ensure_content_block(
    std::size_t content_index,
    BlockKind kind,
    std::string title) {
    const auto found = content_blocks_.find(content_index);
    if (found != content_blocks_.end()) return found->second;
    const auto block = blocks_.size();
    blocks_.push_back(TuiBlock{kind, std::move(title), {}, BlockStatus::None, false});
    content_blocks_[content_index] = block;
    return block;
}

void TuiState::append_complete_assistant(const ai::AssistantMessage& message) {
    for (const auto& content : message.content) {
        if (const auto* text = std::get_if<ai::TextContent>(&content); text != nullptr && !text->text.empty()) {
            blocks_.push_back(TuiBlock{
                BlockKind::Assistant, "assistant", text->text, BlockStatus::None, false});
        } else if (const auto* thinking = std::get_if<ai::ThinkingContent>(&content);
                   thinking != nullptr && !thinking->thinking.empty()) {
            blocks_.push_back(TuiBlock{
                BlockKind::Thinking, "thinking", thinking->thinking, BlockStatus::None, false});
        }
    }
}

}  // namespace runi::tui
