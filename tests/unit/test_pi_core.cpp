#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "runi/agent/agent.hpp"
#include "runi/ai/provider.hpp"
#include "runi/ai/types.hpp"
#include "runi/runi.hpp"

namespace {

using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

runi::ai::ModelDescriptor faux_model() {
    return runi::ai::ModelDescriptor{
        "faux-model", "Faux Model", "faux", "faux", "", false, false, true, 32'000, 4'096, {},
    };
}

runi::ai::AssistantMessage assistant(
    std::vector<runi::ai::AssistantContent> content,
    runi::ai::StopReason stop_reason) {
    runi::ai::AssistantMessage result;
    result.content = std::move(content);
    result.stop_reason = stop_reason;
    return result;
}

runi::agent::AgentOptions agent_options(std::shared_ptr<runi::ai::IModelProvider> provider) {
    runi::agent::AgentOptions options;
    options.model = faux_model();
    options.provider = std::move(provider);
    return options;
}

class TestTool final : public runi::agent::ITool {
public:
    TestTool(
        std::string name,
        std::chrono::milliseconds delay,
        runi::agent::ToolExecutionMode mode = runi::agent::ToolExecutionMode::Parallel,
        bool terminate = false,
        std::atomic<int>* concurrent = nullptr,
        std::atomic<int>* maximum = nullptr)
        : delay_(delay), terminate_(terminate), concurrent_(concurrent), maximum_(maximum) {
        descriptor_.name = std::move(name);
        descriptor_.label = descriptor_.name;
        descriptor_.description = "test tool";
        descriptor_.parameters = runi::JsonValue::Object{{"type", "object"}};
        descriptor_.execution_mode = mode;
    }

    const runi::agent::ToolDescriptor& descriptor() const noexcept override { return descriptor_; }

    runi::Result<runi::JsonValue::Object> validate(const runi::JsonValue::Object& arguments) const override {
        return runi::Result<runi::JsonValue::Object>::success(arguments);
    }

    runi::Result<runi::agent::ToolResult> execute(
        std::string_view,
        const runi::JsonValue::Object&,
        std::stop_token stop_token,
        const runi::agent::ToolUpdateSink& update) override {
        int current = 0;
        if (concurrent_ != nullptr) {
            current = concurrent_->fetch_add(1) + 1;
            int observed = maximum_->load();
            while (current > observed && !maximum_->compare_exchange_weak(observed, current)) {}
        }
        runi::agent::ToolResult partial;
        partial.content.emplace_back(runi::ai::TextContent{"working"});
        update(partial);
        const auto deadline = std::chrono::steady_clock::now() + delay_;
        while (std::chrono::steady_clock::now() < deadline) {
            if (stop_token.stop_requested()) {
                if (concurrent_ != nullptr) concurrent_->fetch_sub(1);
                return runi::Result<runi::agent::ToolResult>::failure(runi::make_error(
                    runi::ErrorCategory::ToolExecution, "aborted", "Operation aborted"));
            }
            std::this_thread::sleep_for(1ms);
        }
        if (concurrent_ != nullptr) concurrent_->fetch_sub(1);
        runi::agent::ToolResult result;
        result.content.emplace_back(runi::ai::TextContent{descriptor_.name + "-done"});
        result.terminate = terminate_;
        return runi::Result<runi::agent::ToolResult>::success(std::move(result));
    }

private:
    runi::agent::ToolDescriptor descriptor_;
    std::chrono::milliseconds delay_;
    bool terminate_;
    std::atomic<int>* concurrent_;
    std::atomic<int>* maximum_;
};

class BlockingProvider final : public runi::ai::IModelProvider {
public:
    std::string_view id() const noexcept override { return "blocking"; }

    runi::Result<runi::ai::AssistantMessage> stream(
        const runi::ai::ModelDescriptor&,
        const runi::ai::Context& context,
        const runi::ai::StreamOptions&,
        const runi::ai::AssistantDeltaSink&,
        std::stop_token stop_token) override {
        {
            std::lock_guard lock(mutex_);
            requests_.push_back(context);
        }
        const auto invocation = calls_.fetch_add(1);
        if (invocation == 0) {
            entered_.store(true);
            while (!released_.load() && !stop_token.stop_requested()) {
                std::this_thread::sleep_for(1ms);
            }
        }
        runi::ai::AssistantMessage result;
        result.content.emplace_back(runi::ai::TextContent{
            invocation == 0 ? "first" : "steered"});
        result.stop_reason = stop_token.stop_requested()
            ? runi::ai::StopReason::Aborted
            : runi::ai::StopReason::Stop;
        return runi::Result<runi::ai::AssistantMessage>::success(std::move(result));
    }

    void release() { released_.store(true); }
    bool entered() const { return entered_.load(); }
    std::vector<runi::ai::Context> requests() const {
        std::lock_guard lock(mutex_);
        return requests_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<runi::ai::Context> requests_;
    std::atomic<int> calls_{0};
    std::atomic_bool entered_{false};
    std::atomic_bool released_{false};
};

void test_text_event_order() {
    auto provider = std::make_shared<runi::ai::FauxProvider>(std::vector{
        assistant({runi::ai::TextContent{"hello"}}, runi::ai::StopReason::Stop),
    });
    runi::agent::Agent agent(agent_options(provider));
    std::vector<std::string> events;
    const auto subscription = agent.add_listener([&](const runi::agent::AgentEvent& event, std::stop_token) {
        events.push_back(runi::agent::event_name(event));
        return runi::Result<void>::success();
    });
    static_cast<void>(subscription);
    const auto result = agent.prompt("hi");
    require(result.has_value(), result ? "" : result.error().message);
    const std::vector<std::string> expected{
        "agent_start", "turn_start", "message_start", "message_end",
        "message_start", "message_update", "message_update", "message_update",
        "message_end", "turn_end", "agent_end",
    };
    require(events == expected, "text event order differs from pi contract");
    const auto state = agent.state();
    require(state.messages.size() == 2, "text run should persist user and assistant messages");
    require(runi::ai::message_text(state.messages.back()) == "hello", "assistant text mismatch");
}

void test_parallel_tools_preserve_transcript_order() {
    auto provider = std::make_shared<runi::ai::FauxProvider>(std::vector{
        assistant({
            runi::ai::ToolCall{"slow-id", "slow", {}},
            runi::ai::ToolCall{"fast-id", "fast", {}},
        }, runi::ai::StopReason::ToolUse),
        assistant({runi::ai::TextContent{"finished"}}, runi::ai::StopReason::Stop),
    });
    std::atomic<int> concurrent{0};
    std::atomic<int> maximum{0};
    auto slow = std::make_shared<TestTool>("slow", 60ms, runi::agent::ToolExecutionMode::Parallel, false, &concurrent, &maximum);
    auto fast = std::make_shared<TestTool>("fast", 5ms, runi::agent::ToolExecutionMode::Parallel, false, &concurrent, &maximum);
    auto options = agent_options(provider);
    options.tools = {slow, fast};
    runi::agent::Agent agent(std::move(options));
    std::mutex capture_mutex;
    std::vector<std::string> completion_order;
    const auto subscription = agent.add_listener([&](const runi::agent::AgentEvent& event, std::stop_token) {
        if (const auto* end = std::get_if<runi::agent::ToolExecutionEndEvent>(&event)) {
            std::lock_guard lock(capture_mutex);
            completion_order.push_back(end->tool_name);
        }
        return runi::Result<void>::success();
    });
    static_cast<void>(subscription);
    const auto result = agent.prompt("run both");
    require(result.has_value(), result ? "" : result.error().message);
    require(maximum.load() == 2, "parallel tools did not overlap");
    require(completion_order == std::vector<std::string>({"fast", "slow"}), "completion events must use completion order");

    const auto state = agent.state();
    std::vector<std::string> transcript_tools;
    for (const auto& message : state.messages) {
        if (const auto* tool = std::get_if<runi::ai::ToolResultMessage>(&message)) transcript_tools.push_back(tool->tool_name);
    }
    require(transcript_tools == std::vector<std::string>({"slow", "fast"}), "tool results must persist in assistant source order");
    require(provider->requests().size() == 2, "tool results should trigger a second model turn");
}

void test_sequential_override_and_termination() {
    auto provider = std::make_shared<runi::ai::FauxProvider>(std::vector{
        assistant({
            runi::ai::ToolCall{"one-id", "one", {}},
            runi::ai::ToolCall{"two-id", "two", {}},
        }, runi::ai::StopReason::ToolUse),
    });
    std::atomic<int> concurrent{0};
    std::atomic<int> maximum{0};
    auto one = std::make_shared<TestTool>("one", 10ms, runi::agent::ToolExecutionMode::Sequential, true, &concurrent, &maximum);
    auto two = std::make_shared<TestTool>("two", 10ms, runi::agent::ToolExecutionMode::Parallel, true, &concurrent, &maximum);
    auto options = agent_options(provider);
    options.tools = {one, two};
    runi::agent::Agent agent(std::move(options));
    const auto result = agent.prompt("run sequentially");
    require(result.has_value(), result ? "" : result.error().message);
    require(maximum.load() == 1, "a sequential tool should serialize the whole batch");
    require(provider->requests().size() == 1, "all terminating tools should skip the follow-up model turn");
}

void test_message_round_trip() {
    runi::ai::AssistantMessage source;
    source.content = {
        runi::ai::ThinkingContent{"reason"},
        runi::ai::TextContent{"answer"},
        runi::ai::ToolCall{"call-1", "read", {{"path", "README.md"}}},
    };
    source.api = "test-api";
    source.provider = "test-provider";
    source.model = "test-model";
    source.stop_reason = runi::ai::StopReason::ToolUse;
    source.timestamp_ms = 123;
    runi::ai::AgentMessage message = source;
    const auto parsed = runi::ai::agent_message_from_json(runi::ai::to_json(message));
    require(parsed.has_value(), parsed ? "" : parsed.error().message);
    require(runi::ai::message_text(parsed.value()) == "answer", "message round trip lost assistant text");
    const auto* assistant_message = std::get_if<runi::ai::AssistantMessage>(&parsed.value());
    require(assistant_message != nullptr && assistant_message->content.size() == 3, "message round trip lost content blocks");
}

void test_async_prompt_accepts_steering_and_reserves_busy_state() {
    auto provider = std::make_shared<BlockingProvider>();
    runi::agent::Agent agent(agent_options(provider));
    std::atomic_bool listener_finished{false};
    const auto subscription = agent.add_listener([&](const runi::agent::AgentEvent& event, std::stop_token) {
        if (std::holds_alternative<runi::agent::AgentEndEvent>(event)) {
            std::this_thread::sleep_for(25ms);
            listener_finished.store(true);
        }
        return runi::Result<void>::success();
    });
    static_cast<void>(subscription);

    const auto started = std::chrono::steady_clock::now();
    auto asynchronous = agent.prompt_async("initial");
    require(asynchronous.has_value(), asynchronous ? "" : asynchronous.error().message);
    require(std::chrono::steady_clock::now() - started < 100ms,
        "prompt_async blocked the caller");
    auto competing = agent.prompt_async("must-be-rejected");
    require(!competing.has_value() && competing.error().code == "agent_busy",
        "async run did not reserve the busy state before returning");

    const auto entered_deadline = std::chrono::steady_clock::now() + 1s;
    while (!provider->entered() && std::chrono::steady_clock::now() < entered_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    require(provider->entered(), "async provider never started");
    runi::ai::UserMessage steering;
    steering.content.emplace_back(runi::ai::TextContent{"correction"});
    agent.steer(runi::ai::AgentMessage(std::move(steering)));
    provider->release();

    const auto completed = asynchronous.value().get();
    require(completed.has_value(), completed ? "" : completed.error().message);
    agent.wait_for_idle();
    require(listener_finished.load(), "wait_for_idle returned before event listeners settled");
    const auto requests = provider->requests();
    require(requests.size() == 2, "steering message did not schedule another model turn");
    const auto* steered = std::get_if<runi::ai::UserMessage>(&requests[1].messages.back());
    require(steered != nullptr && !steered->content.empty() &&
            std::get<runi::ai::TextContent>(steered->content.front()).text == "correction",
        "steering message was not injected into the next model context");
}

void test_json_output_is_always_valid_unicode() {
    // GBK-encoded Chinese, a lone continuation byte, a truncated sequence,
    // an overlong encoding, a UTF-8 encoded surrogate and a code point above
    // U+10FFFF must never reach a provider as raw request-body bytes.
    const std::string hostile =
        "ok \xD6\xD0\xCE\xC4 \x80 \xE4\xB8 \xC0\xAF \xED\xA0\x80 \xF4\x90\x80\x80";
    for (const bool ensure_ascii : {false, true}) {
        const auto dumped = runi::dump_json(runi::JsonValue(hostile), -1, ensure_ascii);
        require(runi::utf8::valid(dumped), "dump_json emitted invalid UTF-8");
        auto parsed = runi::parse_json(dumped);
        require(parsed.has_value(), "sanitized JSON no longer parses");
        require(parsed.value().is_string() &&
                parsed.value().as_string().find('\xD6') == std::string::npos,
            "raw invalid bytes survived JSON serialization");
    }
    // Valid unicode passes through untouched and escapes exactly.
    const std::string friendly = "\xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x9A\x80";
    const auto raw = runi::dump_json(runi::JsonValue(friendly), -1, false);
    require(raw.find(friendly) != std::string::npos, "valid UTF-8 was mangled");
    const auto escaped = runi::dump_json(runi::JsonValue(friendly), -1, true);
    require(escaped.find("\\u4e2d") != std::string::npos, "ensure_ascii lost a CJK code point");
    require(escaped.find("\\ud83d\\ude80") != std::string::npos, "ensure_ascii lost an astral code point");
    auto reparsed = runi::parse_json(escaped);
    require(reparsed.has_value() && reparsed.value().as_string() == friendly,
        "escaped output does not round-trip to the original text");
}

}  // namespace

int main() {
    try {
        test_text_event_order();
        test_parallel_tools_preserve_transcript_order();
        test_sequential_override_and_termination();
        test_message_round_trip();
        test_async_prompt_accepts_steering_and_reserves_busy_state();
        test_json_output_is_always_valid_unicode();
        std::cout << "pi core tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "pi core test failure: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
