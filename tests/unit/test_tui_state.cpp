#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "runi/tui/controller.hpp"
#include "runi/tui/event_queue.hpp"
#include "runi/tui/state.hpp"

namespace {

using namespace std::chrono_literals;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void test_bounded_queue_backpressure_and_close() {
    runi::tui::EventQueue<int> queue(1);
    require(queue.push(1).has_value(), "queue rejected its first item");
    std::atomic_bool second_pushed{false};
    std::jthread producer([&] {
        const auto pushed = queue.push(2);
        second_pushed.store(pushed.has_value());
    });
    std::this_thread::sleep_for(20ms);
    require(!second_pushed.load(), "bounded queue did not apply backpressure");
    auto first = queue.pop_for(50ms);
    require(first && *first == 1, "queue popped the wrong first item");
    producer.join();
    require(second_pushed.load(), "queue producer did not resume after capacity became available");
    auto second = queue.pop_for(50ms);
    require(second && *second == 2, "queue popped the wrong second item");
    std::stop_source stopped;
    stopped.request_stop();
    require(queue.push(3, stopped.get_token()).has_value(),
        "queue dropped a final event even though capacity was immediately available");
    require(queue.pop_for(50ms) == std::optional<int>(3), "queue lost the final stopped-run event");
    queue.close();
    require(!queue.push(4).has_value() && !queue.pop_for(1ms),
        "closed queue accepted or produced an item");
}

void test_state_reduces_stream_and_tool_lifecycle() {
    runi::tui::TuiState state;
    state.apply(runi::agent::AgentStartEvent{});
    require(state.running(), "agent_start did not enter running state");

    runi::ai::AssistantMessage partial;
    runi::ai::AssistantDelta text_start{
        runi::ai::AssistantDeltaKind::TextStart, partial, 0, {}, std::nullopt};
    state.apply(runi::agent::MessageUpdateEvent{partial, text_start});
    runi::ai::AssistantDelta hello{
        runi::ai::AssistantDeltaKind::TextDelta, partial, 0, "hel", std::nullopt};
    runi::ai::AssistantDelta world{
        runi::ai::AssistantDeltaKind::TextDelta, partial, 0, "lo", std::nullopt};
    state.apply(runi::agent::MessageUpdateEvent{partial, hello});
    state.apply(runi::agent::MessageUpdateEvent{partial, world});
    runi::ai::AssistantDelta thinking_start{
        runi::ai::AssistantDeltaKind::ThinkingStart, partial, 1, {}, std::nullopt};
    runi::ai::AssistantDelta thinking{
        runi::ai::AssistantDeltaKind::ThinkingDelta, partial, 1, "plan", std::nullopt};
    state.apply(runi::agent::MessageUpdateEvent{partial, thinking_start});
    state.apply(runi::agent::MessageUpdateEvent{partial, thinking});

    state.apply(runi::agent::ToolExecutionStartEvent{"call-1", "read", {{"path", "a.cpp"}}});
    runi::agent::ToolResult update;
    update.content.emplace_back(runi::ai::TextContent{"reading"});
    state.apply(runi::agent::ToolExecutionUpdateEvent{"call-1", "read", {}, update});
    runi::agent::ToolResult result;
    result.content.emplace_back(runi::ai::TextContent{"contents"});
    state.apply(runi::agent::ToolExecutionEndEvent{"call-1", "read", result, false});
    state.apply(runi::agent::AgentEndEvent{});

    require(!state.running(), "agent_end did not settle the UI state");
    require(state.blocks().size() == 3, "stream/tool reducer created the wrong number of blocks");
    require(state.blocks()[0].kind == runi::tui::BlockKind::Assistant &&
            state.blocks()[0].text == "hello",
        "assistant deltas were not assembled incrementally");
    require(state.blocks()[1].kind == runi::tui::BlockKind::Thinking &&
            state.blocks()[1].text == "plan",
        "thinking deltas were not isolated");
    require(state.blocks()[2].kind == runi::tui::BlockKind::Tool &&
            state.blocks()[2].status == runi::tui::BlockStatus::Success &&
            state.blocks()[2].text == "contents",
        "tool lifecycle was not reduced into one completed block");
}

void test_controller_prompt_steer_abort_and_exit() {
    std::promise<runi::Result<void>> completion;
    auto future = completion.get_future().share();
    std::vector<std::string> prompts;
    std::vector<std::string> steering;
    int aborts = 0;
    runi::tui::TuiActions actions;
    actions.prompt = [&](std::string text) {
        prompts.push_back(std::move(text));
        return runi::Result<runi::agent::AgentRun>::success(future);
    };
    actions.steer = [&](std::string text) { steering.push_back(std::move(text)); };
    actions.abort = [&] { ++aborts; };
    actions.compact = [] { return runi::Result<void>::success(); };
    runi::tui::TuiController controller(std::move(actions));

    controller.editor().set_text("inspect");
    controller.handle_key({runi::tui::KeyKind::Enter});
    require(prompts == std::vector<std::string>{"inspect"} && controller.state().running(),
        "idle submit did not start an asynchronous prompt");

    controller.editor().set_text("focus tests");
    controller.handle_key({runi::tui::KeyKind::Enter});
    require(steering == std::vector<std::string>{"focus tests"},
        "running submit did not enqueue steering");
    controller.handle_key({runi::tui::KeyKind::Interrupt});
    require(aborts == 1 && controller.state().aborting(), "Ctrl+C did not abort the active run");

    require(controller.post_agent_event(runi::agent::AgentEndEvent{}, {}).has_value(),
        "controller rejected agent_end event");
    controller.process_events();
    completion.set_value(runi::Result<void>::success());
    controller.poll_run();
    controller.editor().set_text("/exit");
    controller.handle_key({runi::tui::KeyKind::Enter});
    require(controller.exit_requested(), "/exit did not request TUI shutdown while idle");
}

}  // namespace

int main() {
    try {
        test_bounded_queue_backpressure_and_close();
        test_state_reduces_stream_and_tool_lifecycle();
        test_controller_prompt_steer_abort_and_exit();
        std::cout << "TUI state tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "TUI state test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
