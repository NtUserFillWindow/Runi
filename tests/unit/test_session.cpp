#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "runi/ai/types.hpp"
#include "runi/harness/session.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

runi::ai::AgentMessage user(std::string text) {
    return runi::ai::UserMessage{{runi::ai::TextContent{std::move(text)}}, runi::ai::unix_time_ms()};
}

runi::ai::AgentMessage assistant(std::string text) {
    runi::ai::AssistantMessage message;
    message.content.emplace_back(runi::ai::TextContent{std::move(text)});
    message.stop_reason = runi::ai::StopReason::Stop;
    message.timestamp_ms = runi::ai::unix_time_ms();
    return message;
}

void test_tree_branching() {
    auto session = runi::harness::SessionManager::in_memory(".");
    const auto root = session.append_message(user("question"));
    require(root.has_value(), root ? "" : root.error().message);
    const auto first = session.append_message(assistant("first answer"));
    require(first.has_value(), first ? "" : first.error().message);

    const auto moved = session.branch(root.value());
    require(moved.has_value(), moved ? "" : moved.error().message);
    const auto second = session.append_message(assistant("second answer"));
    require(second.has_value(), second ? "" : second.error().message);

    const auto children = session.children(root.value());
    require(children.size() == 2, "branch point should retain both children");
    const auto active = session.active_branch();
    require(active.size() == 2, "active branch should contain root and selected child");
    const auto context = session.build_context();
    require(context.messages.size() == 2, "active context should exclude the abandoned branch");
    require(runi::ai::message_text(context.messages.back()) == "second answer", "active leaf mismatch");
}

void test_compaction_checkpoint() {
    auto session = runi::harness::SessionManager::in_memory(".");
    require(session.append_thinking_level_change(runi::ai::ThinkingLevel::High), "thinking change failed");
    require(session.append_model_change("faux", "model-a"), "model change failed");
    require(session.append_message(user("old question")), "old question append failed");
    require(session.append_message(assistant("old answer")), "old answer append failed");
    require(session.append_compaction("summary", {user("retained tail")}, 800), "compaction append failed");
    require(session.append_message(assistant("new answer")), "new answer append failed");

    const auto context = session.build_context();
    require(context.thinking_level == runi::ai::ThinkingLevel::High, "thinking state was lost across compaction");
    require(context.model == std::pair(std::string("faux"), std::string("model-a")), "model state was lost across compaction");
    require(context.messages.size() == 3, "compaction context must contain checkpoint, retained tail and newer messages");
    require(std::holds_alternative<runi::ai::CompactionSummaryMessage>(context.messages.front()), "compaction checkpoint missing");
    require(runi::ai::message_text(context.messages[1]) == "retained tail", "retained tail missing");
    require(runi::ai::message_text(context.messages[2]) == "new answer", "post-compaction message missing");
}

void test_persistence_and_clone() {
    const auto test_root = std::filesystem::absolute("build/session-tests").lexically_normal();
    std::error_code error;
    std::filesystem::remove_all(test_root, error);
    require(!error, "failed to clear isolated session test directory");

    auto created = runi::harness::SessionManager::create(".", test_root, "session-test");
    require(created.has_value(), created ? "" : created.error().message);
    auto session = std::move(created.value());
    require(session.append_message(user("persisted")), "persisted message append failed");
    require(session.append_custom_message(
        "notice",
        {runi::ai::TextContent{"custom text"}, runi::ai::ImageContent{"aGVsbG8=", "image/png"}},
        true,
        runi::JsonValue::Object{{"source", "test"}}), "custom message append failed");
    require(session.append_label_change(*session.leaf_id(), "checkpoint"), "label append failed");
    require(session.append_session_info("named session"), "session info append failed");

    const auto source_file = *session.session_file();
    auto reopened = runi::harness::SessionManager::open(source_file, test_root);
    require(reopened.has_value(), reopened ? "" : reopened.error().message);
    require(reopened.value().entries().size() == 4, "session JSONL round trip lost entries");
    require(reopened.value().session_name() == "named session", "session name round trip failed");
    const auto context = reopened.value().build_context();
    require(context.messages.size() == 2, "custom message should participate in context");
    const auto* custom = std::get_if<runi::ai::CustomMessage>(&context.messages.back());
    require(custom != nullptr && custom->content.size() == 2, "custom text/image content round trip failed");

    const auto cloned = reopened.value().clone_active_branch(test_root / "clones");
    require(cloned.has_value(), cloned ? "" : cloned.error().message);
    require(std::filesystem::exists(cloned.value()), "cloned JSONL file does not exist");
    auto clone = runi::harness::SessionManager::open(cloned.value(), test_root / "clones");
    require(clone.has_value(), clone ? "" : clone.error().message);
    require(clone.value().entries().size() == reopened.value().active_branch().size(), "clone did not copy active branch");
    require(clone.value().header().parent_session == source_file, "clone parent session link missing");

    std::filesystem::remove_all(test_root, error);
    require(!error, "failed to clean isolated session test directory");
}

}  // namespace

int main() {
    try {
        test_tree_branching();
        test_compaction_checkpoint();
        test_persistence_and_clone();
        std::cout << "session tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "session test failure: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
