#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "runi/agent/tool.hpp"
#include "runi/ai/types.hpp"
#include "runi/harness/coding_tools.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template <typename T>
void require(const runi::Result<T>& result, const std::string& message) {
    if (!result) throw std::runtime_error(message + ": " + result.error().message);
}

runi::Result<runi::agent::ToolResult> call(
    const runi::agent::ToolPtr& tool,
    runi::JsonValue::Object arguments) {
    auto validated = tool->validate(arguments);
    if (!validated) return runi::Result<runi::agent::ToolResult>::failure(validated.error());
    return tool->execute("test-call", validated.value(), {}, [](const auto&) {});
}

std::string text(const runi::agent::ToolResult& result) {
    if (result.content.empty()) return {};
    const auto* value = std::get_if<runi::ai::TextContent>(&result.content.front());
    return value == nullptr ? std::string{} : value->text;
}

runi::harness::CodingToolOptions tool_options(const std::filesystem::path& root) {
    runi::harness::CodingToolOptions options;
    options.cwd = root;
    return options;
}

void test_truncation() {
    const auto head = runi::harness::truncate_head("one\ntwo\nthree", 2, 100);
    require(head.truncated && head.truncated_by == runi::harness::TruncatedBy::Lines, "head line truncation mismatch");
    require(head.content == "one\ntwo", "head truncation retained wrong lines");
    const auto tail = runi::harness::truncate_tail("one\ntwo\nthree", 2, 100);
    require(tail.content == "two\nthree", "tail truncation retained wrong lines");
    const auto oversized = runi::harness::truncate_head("123456", 10, 5);
    require(oversized.first_line_exceeds_limit && oversized.content.empty(), "oversized first line contract mismatch");
}

void test_file_tools(const std::filesystem::path& root) {
    auto options = tool_options(root);
    auto write = runi::harness::create_write_tool(options);
    auto written = call(write, {{"path", "src/example.txt"}, {"content", "alpha\nbeta\ngamma"}});
    require(written.has_value(), written ? "" : written.error().message);
    require(std::filesystem::exists(root / "src/example.txt"), "write did not create parent directories");

    auto read = runi::harness::create_read_tool(options);
    auto first = call(read, {{"path", "src/example.txt"}, {"limit", 1}});
    require(first.has_value(), first ? "" : first.error().message);
    require(text(first.value()).find("Use offset=2") != std::string::npos, "read did not emit continuation hint");
    auto second = call(read, {{"path", "src/example.txt"}, {"offset", 2}, {"limit", 2}});
    require(second.has_value() && text(second.value()).find("beta\ngamma") == 0, "read offset/limit mismatch");

    auto edit = runi::harness::create_edit_tool(options);
    runi::JsonValue::Array edits{
        runi::JsonValue::Object{{"oldText", "alpha"}, {"newText", "ALPHA"}},
        runi::JsonValue::Object{{"oldText", "gamma"}, {"newText", "GAMMA"}},
    };
    auto edited = call(edit, {{"path", "src/example.txt"}, {"edits", edits}});
    require(edited.has_value(), edited ? "" : edited.error().message);
    auto after = call(read, {{"path", "src/example.txt"}});
    require(after.has_value() && text(after.value()) == "ALPHA\nbeta\nGAMMA", "multi-edit result mismatch");

    require(call(write, {{"path", "tiny.png"}, {"content", "PNG"}}), "image fixture write failed");
    auto image = call(read, {{"path", "tiny.png"}});
    require(image.has_value() && image.value().content.size() == 2, "image read must return note and attachment");
    const auto* attachment = std::get_if<runi::ai::ImageContent>(&image.value().content[1]);
    require(attachment != nullptr && attachment->mime_type == "image/png", "image MIME detection mismatch");
}

void test_search_and_shell_tools(const std::filesystem::path& root) {
    auto options = tool_options(root);
    options.session_id = "session-fixture";
    options.session_file = root / "session.jsonl";
    options.provider = "faux";
    options.model = "model-fixture";
    options.reasoning_level = "high";
    auto write = runi::harness::create_write_tool(options);
    require(call(write, {{"path", "a.cpp"}, {"content", "needle one\nplain"}}), "a.cpp write failed");
    require(call(write, {{"path", "sub/b.cpp"}, {"content", "plain\nneedle two"}}), "b.cpp write failed");
    require(call(write, {{"path", "notes.txt"}, {"content", "needle text"}}), "notes write failed");

    auto ls = call(runi::harness::create_ls_tool(options), {});
    require(ls.has_value() && text(ls.value()).find("sub/") != std::string::npos, "ls directory suffix mismatch");
    auto found = call(runi::harness::create_find_tool(options), {{"pattern", "**/*.cpp"}});
    require(found.has_value(), found ? "" : found.error().message);
    require(text(found.value()).find("a.cpp") != std::string::npos &&
        text(found.value()).find("sub/b.cpp") != std::string::npos, "find glob mismatch");
    auto grep = call(runi::harness::create_grep_tool(options),
        {{"pattern", "needle"}, {"glob", "**/*.cpp"}, {"literal", true}});
    require(grep.has_value(), grep ? "" : grep.error().message);
    require(text(grep.value()).find("a.cpp:1:needle one") != std::string::npos, "grep first match missing");
    require(text(grep.value()).find("sub/b.cpp:2:needle two") != std::string::npos, "grep nested match missing");

    auto shell = call(runi::harness::create_bash_tool(options), {{"command", "echo shell-ok"}, {"timeout", 5}});
    require(shell.has_value(), shell ? "" : shell.error().message);
    require(text(shell.value()).find("shell-ok") != std::string::npos, "shell output missing");
#ifdef _WIN32
    auto environment = call(runi::harness::create_bash_tool(options),
        {{"command", "echo %RUNI_SESSION_ID%:%RUNI_PROVIDER%:%RUNI_MODEL%:%RUNI_REASONING_LEVEL% & echo %RUNI_SESSION_FILE%"}, {"timeout", 5}});
    require(environment.has_value() &&
            text(environment.value()).find("session-fixture:faux:model-fixture:high") != std::string::npos &&
            text(environment.value()).find(options.session_file->string()) != std::string::npos,
        "shell did not receive inherited RUNI session environment");
#endif
}

}  // namespace

int main() {
    const auto root = std::filesystem::absolute("build/coding-tool-tests").lexically_normal();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    try {
        require(!error, "failed to clear isolated tool test directory");
        std::filesystem::create_directories(root);
        test_truncation();
        test_file_tools(root);
        test_search_and_shell_tools(root);
        std::filesystem::remove_all(root, error);
        require(!error, "failed to clean isolated tool test directory");
        std::cout << "coding tool tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::filesystem::remove_all(root, error);
        std::cerr << "coding tool test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
