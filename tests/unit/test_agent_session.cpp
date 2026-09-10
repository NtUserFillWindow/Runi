#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "runi/ai/provider.hpp"
#include "runi/harness/agent_session.hpp"
#include "runi/harness/resources.hpp"

namespace {

using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void write_fixture(const std::filesystem::path& path, std::string_view content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << content;
    if (!output) throw std::runtime_error("failed to write fixture: " + path.string());
}

runi::ai::AssistantMessage assistant(std::string text) {
    runi::ai::AssistantMessage message;
    message.content.emplace_back(runi::ai::TextContent{std::move(text)});
    message.stop_reason = runi::ai::StopReason::Stop;
    return message;
}

runi::ai::ModelDescriptor model() {
    return runi::ai::ModelDescriptor{
        "faux-model", "Faux", "faux", "faux", "", false, false, true,
        32'000, 4'096, {},
    };
}

class BlockingProvider final : public runi::ai::IModelProvider {
public:
    std::string_view id() const noexcept override { return "blocking"; }

    runi::Result<runi::ai::AssistantMessage> stream(
        const runi::ai::ModelDescriptor&,
        const runi::ai::Context&,
        const runi::ai::StreamOptions&,
        const runi::ai::AssistantDeltaSink&,
        std::stop_token stop_token) override {
        entered_.store(true);
        while (!released_.load() && !stop_token.stop_requested()) {
            std::this_thread::sleep_for(1ms);
        }
        auto result = assistant(stop_token.stop_requested() ? "aborted" : "async answer");
        if (stop_token.stop_requested()) result.stop_reason = runi::ai::StopReason::Aborted;
        return runi::Result<runi::ai::AssistantMessage>::success(std::move(result));
    }

    bool entered() const noexcept { return entered_.load(); }
    void release() noexcept { released_.store(true); }

private:
    std::atomic_bool entered_{false};
    std::atomic_bool released_{false};
};

void test_resources(const std::filesystem::path& root) {
    const auto agent_dir = root / "agent";
    const auto work = root / "work";
    const auto nested = work / "src";
    write_fixture(agent_dir / "AGENTS.md", "global instructions");
    write_fixture(work / "AGENTS.md", "root instructions");
    write_fixture(nested / "AGENTS.override.md", "nested instructions");
    write_fixture(agent_dir / "skills" / "review" / "SKILL.md",
        "---\nname: review\ndescription: Review source changes\n---\nSkill body\n");
    write_fixture(nested / ".pi" / "prompts" / "fix.md",
        "---\ndescription: Fix an issue\n---\nFix $1 in $ARGUMENTS\n");

    runi::harness::ResourceOptions options;
    options.cwd = nested;
    options.agent_dir = agent_dir;
    options.append_system_prompt = {"extra rule"};
    auto resources = runi::harness::load_resources(options);
    require(resources.has_value(), resources ? "" : resources.error().message);
    require(resources.value().context_files.size() == 3, "context hierarchy discovery mismatch");
    require(resources.value().context_files[0].content == "global instructions", "global context should load first");
    require(resources.value().context_files[2].content == "nested instructions", "nearest context should load last");
    require(resources.value().skills.size() == 1 && resources.value().skills.front().name == "review",
        "skill discovery/frontmatter mismatch");
    require(resources.value().prompts.size() == 1, "prompt template discovery mismatch");
    const auto expanded = runi::harness::expand_prompt_template(resources.value(), "/fix parser bug");
    require(expanded && *expanded == "Fix parser in parser bug\n", "prompt argument expansion mismatch");

    const auto prompt = runi::harness::build_system_prompt(nested, {}, resources.value());
    require(prompt.find("global instructions") < prompt.find("nested instructions"), "system prompt context order mismatch");
    require(prompt.find("extra rule") != std::string::npos, "append system prompt missing");
}

void test_agent_session_persistence_and_compaction(const std::filesystem::path& root) {
    auto created = runi::harness::SessionManager::create(root, root / "sessions", "agent-session");
    require(created.has_value(), created ? "" : created.error().message);
    auto provider = std::make_shared<runi::ai::FauxProvider>(std::vector{
        assistant(std::string(4'000, 'a')), assistant("checkpoint summary"), assistant("second answer"),
    });
    runi::harness::AgentSessionOptions options(model(), provider, std::move(created.value()));
    options.compaction_keep_tokens = 8;
    options.auto_compaction = false;
    options.resources.prompts.push_back({"hello", "", "expanded $ARGUMENTS", {}});
    runi::harness::AgentSession session(std::move(options));
    std::size_t ended_messages = 0;
    const auto subscription = session.add_listener([&](const runi::agent::AgentEvent& event, std::stop_token) {
        if (std::holds_alternative<runi::agent::MessageEndEvent>(event)) ++ended_messages;
        return runi::Result<void>::success();
    });
    static_cast<void>(subscription);
    auto first = session.prompt("/hello world");
    require(first.has_value(), first ? "" : first.error().message);
    require(ended_messages == 2, "session did not relay user/assistant end events");
    require(session.session().entries().size() == 2, "agent messages were not persisted to JSONL tree");
    require(runi::ai::message_text(session.state().messages.front()) == "expanded world",
        "prompt template was not applied before Agent prompt");

    auto compacted = session.compact();
    require(compacted.has_value(), compacted ? "" : compacted.error().message);
    const auto compacted_context = session.session().build_context();
    require(compacted_context.messages.size() == 2, "compaction should yield summary plus current user task");
    require(std::holds_alternative<runi::ai::CompactionSummaryMessage>(compacted_context.messages.front()),
        "compaction summary checkpoint missing");
    require(runi::ai::message_text(compacted_context.messages.back()) == "expanded world",
        "compaction dropped the current user request");

    auto second = session.prompt("continue");
    require(second.has_value(), second ? "" : second.error().message);
    require(runi::ai::message_text(session.state().messages.back()) == "second answer", "post-compaction run failed");
    require(provider->requests().size() == 3, "prompt/compaction/provider request count mismatch");
}

void test_agent_session_async_prompt(const std::filesystem::path& root) {
    auto provider = std::make_shared<BlockingProvider>();
    runi::harness::AgentSessionOptions options(
        model(), provider, runi::harness::SessionManager::in_memory(root));
    options.auto_compaction = false;
    runi::harness::AgentSession session(std::move(options));

    const auto started = std::chrono::steady_clock::now();
    auto asynchronous = session.prompt_async("work asynchronously");
    require(asynchronous.has_value(), asynchronous ? "" : asynchronous.error().message);
    require(std::chrono::steady_clock::now() - started < 100ms,
        "AgentSession::prompt_async blocked its caller");
    auto competing = session.prompt_async("overlap");
    require(!competing.has_value() && competing.error().code == "agent_busy",
        "AgentSession async bridge did not preserve Agent busy reservation");

    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!provider->entered() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    require(provider->entered(), "AgentSession async provider did not start");
    provider->release();
    auto completed = asynchronous.value().get();
    require(completed.has_value(), completed ? "" : completed.error().message);
    session.wait_for_idle();
    const auto entries = session.session().entries();
    require(entries.size() == 2, "async AgentSession did not persist user and assistant messages");
    require(runi::ai::message_text(session.state().messages.back()) == "async answer",
        "async AgentSession lost the assistant result");
}

}  // namespace

int main() {
    const auto root = std::filesystem::absolute("build/agent-session-tests").lexically_normal();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    try {
        require(!error, "failed to clear isolated AgentSession test directory");
        std::filesystem::create_directories(root);
        test_resources(root);
        test_agent_session_persistence_and_compaction(root);
        test_agent_session_async_prompt(root);
        std::filesystem::remove_all(root, error);
        require(!error, "failed to clean isolated AgentSession test directory");
        std::cout << "AgentSession tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::filesystem::remove_all(root, error);
        std::cerr << "AgentSession test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
