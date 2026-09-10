#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include "runi/harness/agent_session.hpp"
#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/core/utf8.hpp"
#include "runi/harness/compaction.hpp"

using namespace runi;
using namespace std::chrono_literals;
namespace {
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
ai::UserMessage user(std::string text) { return {{ai::TextContent{std::move(text)}}, 1}; }
ai::AssistantMessage answer(std::string text) {
    ai::AssistantMessage value;
    value.content.emplace_back(ai::TextContent{std::move(text)});
    value.stop_reason = ai::StopReason::Stop;
    return value;
}
ai::AssistantMessage call(std::string id, std::string name = "log") {
    auto value = answer("");
    value.content.emplace_back(ai::ToolCall{std::move(id), std::move(name), {}});
    value.stop_reason = ai::StopReason::ToolUse;
    return value;
}
ai::ToolResultMessage result(std::string id, std::string text, std::string name = "log") {
    ai::ToolResultMessage value;
    value.tool_call_id = std::move(id); value.tool_name = std::move(name);
    value.content.emplace_back(ai::TextContent{std::move(text)});
    return value;
}
std::string text(const ai::Context& context) {
    std::string out;
    for (const auto& m : context.messages)
        std::visit([&](const auto& v) { out += ai::message_text(ai::AgentMessage(v)) + "\n"; }, m);
    return out;
}
std::string serialized(const std::vector<ai::AgentMessage>& messages) {
    std::string out;
    for (const auto& m : messages) out += dump_json(ai::to_json(m));
    return out;
}
std::size_t summaries(const std::vector<ai::AgentMessage>& messages) {
    std::size_t n = 0;
    for (const auto& m : messages) if (std::holds_alternative<ai::CompactionSummaryMessage>(m)) ++n;
    return n;
}
class Provider final : public ai::IModelProvider {
public:
    std::vector<ai::Context> normal, compact_requests;
    std::vector<ai::AssistantMessage> replies;
    ai::AssistantMessage summary = answer("Goal: preserve task. Done: explored. Tests: not run. Next: continue.");
    std::uint64_t summary_limit = 0;
    bool fail_summary = false;
    bool block_normal = false;
    bool block_summary = false;
    std::atomic_bool entered{false}, released{false};
    std::string_view id() const noexcept override { return "test"; }
    Result<ai::AssistantMessage> stream(const ai::ModelDescriptor& model, const ai::Context& ctx,
        const ai::StreamOptions&, const ai::AssistantDeltaSink&, std::stop_token stop) override {
        const bool compact = ctx.system_prompt.find("Summarize") != std::string::npos;
        if (compact) { compact_requests.push_back(ctx); summary_limit = model.max_tokens; }
        else normal.push_back(ctx);
        if ((compact && block_summary) || (!compact && block_normal)) {
            entered = true;
            while (!released && !stop.stop_requested()) std::this_thread::sleep_for(1ms);
        }
        if (stop.stop_requested()) return Result<ai::AssistantMessage>::failure(
            make_error(ErrorCategory::Cancelled, "cancelled", "cancelled"));
        if (compact) {
            if (fail_summary) return Result<ai::AssistantMessage>::failure(
                make_error(ErrorCategory::ModelProtocol, "summary_failed", "summary failed"));
            return Result<ai::AssistantMessage>::success(summary);
        }
        auto next = normal.size() - 1;
        return Result<ai::AssistantMessage>::success(next < replies.size() ? replies[next] : answer("done"));
    }
};
class LogTool final : public agent::ITool {
public:
    agent::ToolDescriptor spec{"log", "Log", "Read a log", JsonValue::Object{}};
    int executions = 0;
    const agent::ToolDescriptor& descriptor() const noexcept override { return spec; }
    Result<JsonValue::Object> validate(const JsonValue::Object& args) const override {
        return Result<JsonValue::Object>::success(args);
    }
    Result<agent::ToolResult> execute(std::string_view, const JsonValue::Object&, std::stop_token,
        const agent::ToolUpdateSink&) override {
        ++executions;
        return Result<agent::ToolResult>::success({{ai::TextContent{std::string(7000, 'x')}}, {}, {}, {}, false});
    }
};
harness::AgentSessionOptions options(const std::shared_ptr<Provider>& p, bool automatic = false) {
    ai::ModelDescriptor m{"test", "Test", "test", "test", "", false, true, true, 20000, 512, {}};
    harness::AgentSessionOptions o(m, p, harness::SessionManager::in_memory("."));
    o.resources.custom_system_prompt = "FIXED PROJECT RULE: never delete user files.";
    o.auto_compaction = automatic;
    o.compaction_reserve_tokens = 1024;
    o.compaction_keep_tokens = 64;
    o.compaction_summary_tokens = 256;
    return o;
}
void append(harness::SessionManager& s, ai::AgentMessage m) {
    check(s.append_message(std::move(m)).has_value(), "fixture append failed");
}
void history(harness::SessionManager& s) {
    append(s, user("Original task. Never change the public API."));
    append(s, answer(std::string(5000, 'a')));
    append(s, user("Now implement the next step, preserving the constraint."));
    append(s, answer("RECENT EXACT REPLY"));
}
void manual_layers() {
    auto p = std::make_shared<Provider>(); auto o = options(p); history(o.session);
    harness::AgentSession s(std::move(o));
    check(s.compact().has_value(), "manual failed below auto threshold");
    auto ctx = s.state().messages;
    check(summaries(ctx) == 1, "one summary expected");
    auto wire = serialized(ctx);
    check(wire.find("Never change the public API") != std::string::npos, "original constraint lost");
    check(wire.find("Now implement") != std::string::npos, "current user task lost");
    check(wire.find("RECENT EXACT REPLY") != std::string::npos, "recent reply changed");
    check(text(p->compact_requests.at(0)).find("RECENT EXACT REPLY") == std::string::npos,
        "recent tail redundantly summarized");
    check(p->summary_limit == 256, "summary output budget not independent");
    check(s.system_prompt().find("FIXED PROJECT RULE") != std::string::npos, "system changed");
    check(serialized(s.session().build_context().messages).find("RECENT EXACT REPLY") != std::string::npos,
        "session and active state disagree");
}
void tool_group() {
    auto p = std::make_shared<Provider>(); auto o = options(p);
    history(o.session);
    auto batch = call("a"); batch.content.emplace_back(ai::ToolCall{"b", "log", {}});
    append(o.session, batch); append(o.session, result("a", "first")); append(o.session, result("b", "second"));
    o.compaction_keep_tokens = 1;
    harness::AgentSession s(std::move(o));
    check(s.compact().has_value(), "group compaction failed");
    auto messages = s.state().messages;
    check(messages.size() >= 3, "tool group disappeared");
    check(std::holds_alternative<ai::AssistantMessage>(messages[messages.size()-3]), "split tool calls");
    check(std::get<ai::ToolResultMessage>(messages.back()).tool_call_id == "b", "tail result changed");
}
void rollback() {
    for (int mode = 0; mode < 4; ++mode) {
        auto p = std::make_shared<Provider>(); auto o = options(p); history(o.session);
        if (mode == 0) p->summary = answer("");
        if (mode == 1) p->summary.stop_reason = ai::StopReason::Length;
        if (mode == 2) p->fail_summary = true;
        if (mode == 3) p->summary = answer(std::string(9000, 'z'));
        harness::AgentSession s(std::move(o));
        const auto before = serialized(s.state().messages); const auto count = s.session().entries().size();
        check(!s.compact(), "invalid summary accepted");
        check(serialized(s.state().messages) == before, "failure changed live history");
        check(s.session().entries().size() == count, "failure persisted checkpoint");
    }
}
void automatic_after_new_input() {
    auto p = std::make_shared<Provider>(); auto o = options(p, true); history(o.session);
    o.model.context_window = 10000; o.compaction_threshold_ratio = 0.20;
    o.resources.prompts.push_back({"big", "", std::string(4000, 'n') + "$ARGUMENTS", {}});
    harness::AgentSession s(std::move(o));
    check(s.prompt("/big CURRENT").has_value(), "new-input automatic compact failed");
    check(p->compact_requests.size() == 1, "expanded new input did not trigger compact");
    check(text(p->normal.at(0)).find("CURRENT") != std::string::npos, "incoming prompt lost");
}
void auto_manual_equivalent() {
    auto p = std::make_shared<Provider>(), q = std::make_shared<Provider>();
    auto a = options(p, true), b = options(q, false); history(a.session); history(b.session);
    a.compaction_threshold_ratio = 0.05;
    harness::AgentSession automatic(std::move(a)), manual(std::move(b));
    check(automatic.auto_compact_if_needed().has_value(), "auto failed");
    check(manual.compact().has_value(), "manual failed");
    check(text(p->compact_requests.at(0)) == text(q->compact_requests.at(0)), "different compaction algorithms");
}
void mid_turn() {
    auto p = std::make_shared<Provider>(); auto o = options(p, true);
    o.compaction_threshold_ratio = 0.09; o.model.context_window = 20000;
    auto tool = std::make_shared<LogTool>(); o.tools.push_back(tool);
    p->replies = {call("1"), call("2"), answer("finished")};
    harness::AgentSession s(std::move(o));
    check(s.prompt("Read twice then finish. Do not repeat side effects.").has_value(), "tool loop failed");
    check(!p->compact_requests.empty(), "tool growth did not trigger within turn");
    check(tool->executions == 2, "tool executed again during compression");
    check(summaries(s.state().messages) == 1, "loop state not replaced");
    check(text(p->normal.back()).find("Goal: preserve") != std::string::npos, "next request used stale history");
}
void no_history_and_guard() {
    auto p = std::make_shared<Provider>(); auto o = options(p, true); o.compaction_threshold_ratio = 0.01;
    harness::AgentSession s(std::move(o));
    check(s.prompt("Only a task").has_value(), "no-history prompt failed");
    check(s.compact().has_value(), "empty history should be a no-op");
    check(p->compact_requests.empty(), "compressed protected-only context");
}
void no_repeated_failure() {
    auto p = std::make_shared<Provider>(); auto o = options(p, true); history(o.session);
    o.compaction_threshold_ratio = 0.01; p->fail_summary = true;
    harness::AgentSession s(std::move(o));
    check(!s.auto_compact_if_needed(), "first failure not visible");
    check(s.auto_compact_if_needed().has_value(), "unchanged history retried automatically");
    check(p->compact_requests.size() == 1, "automatic compaction thrashed");
    check(!s.compact(), "manual retry unexpectedly succeeded");
    check(p->compact_requests.size() == 2, "manual retry suppressed");
}
void input_budget() {
    auto p = std::make_shared<Provider>(); auto o = options(p);
    o.model.context_window = 4000;
    auto tool = std::make_shared<LogTool>(); tool->spec.description = std::string(18000, 's'); o.tools.push_back(tool);
    harness::AgentSession s(std::move(o));
    check(!s.prompt("hello"), "oversized tool schema allowed");
    check(p->normal.empty(), "over-budget request sent to provider");
}
void pending_manual() {
    auto p = std::make_shared<Provider>(); auto o = options(p); history(o.session); p->block_normal = true;
    harness::AgentSession s(std::move(o));
    auto run = s.prompt_async("continue"); check(run.has_value(), "async failed");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!p->entered && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    if (!p->entered) { p->released = true; throw std::runtime_error("provider not entered"); }
    auto queued = s.compact(); p->released = true;
    check(queued.has_value(), "manual request not accepted during active stream");
    check(run.value().get().has_value(), "queued compact failed");
    check(p->compact_requests.size() == 1, "manual compact lost at final reply");
    check(p->normal.size() == 1, "manual compact started extra task inference");
}
void cancelled_summary() {
    auto p = std::make_shared<Provider>(); auto o = options(p, true); history(o.session);
    o.compaction_threshold_ratio = 0.01; p->block_summary = true;
    harness::AgentSession s(std::move(o));
    auto run = s.prompt_async("continue"); check(run.has_value(), "async compaction blocked");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!p->entered && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    s.abort(); p->released = true;
    check(!run.value().get(), "cancelled compaction reported success");
    check(summaries(s.state().messages) == 0, "cancel committed a checkpoint");
}
void invalid_configuration() {
    auto p = std::make_shared<Provider>(); auto o = options(p);
    o.compaction_reserve_tokens = o.model.context_window;
    bool rejected = false;
    try { harness::AgentSession s(std::move(o)); rejected = !s.prompt("hello"); }
    catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "invalid reserve silently disables compaction");
}
void audit_preserve_user_constraints() {
    const auto original = user(std::string(1500, 'a') + "DO NOT OVERWRITE INPUT" + std::string(1600, 'b'));
    auto fragments = harness::compaction::build_user_fragments({original}, 1, std::nullopt);
    check(ai::message_text(fragments.at(0)).find("DO NOT OVERWRITE INPUT") != std::string::npos,
        "middle user constraint discarded");
    auto twice = harness::compaction::build_user_fragments(fragments, 1, std::nullopt);
    check(serialized(fragments) == serialized(twice), "user fragments grow on repeated compaction");
}
void audit_utf8_and_pairs() {
    std::string chinese;
    for(int i=0;i<1500;++i) chinese += "\xE4\xB8\xAD";
    auto trimmed = harness::compaction::trim_history_messages({result("a", chinese)}, {});
    check(utf8::valid(ai::message_text(trimmed.messages[0])), "trim split UTF8");
    check(!harness::compaction::tool_pairs_complete({call("a")}), "missing result accepted");
    check(!harness::compaction::tool_pairs_complete({call("a"),result("a","ok"),result("a","ok")}),
        "duplicate result accepted");
    check(!harness::compaction::tool_pairs_complete({call("a"),user("interrupted"),result("a","ok")}),
        "nonadjacent result accepted");
}
void unique_history_over_budget() {
    auto p=std::make_shared<Provider>();auto o=options(p);
    append(o.session,user("Keep the evidence"));
    append(o.session,call("large"));
    std::string large;
    for(int i=0;i<12000;++i)large+="unique line "+std::to_string(i)+" evidence\n";
    append(o.session,result("large",large));
    append(o.session,user("Continue"));
    append(o.session,answer(std::string(400, 'r')));
    harness::AgentSession session(std::move(o));
    const auto before=serialized(session.state().messages);
    auto compact=session.compact();
    check(!compact && compact.error().code=="compaction_input_too_large","unique history must fail budget guard");
    check(p->compact_requests.empty(),"oversized input was sent to model");
    check(serialized(session.state().messages)==before,"budget failure mutated history");
}
void audit_trim_excerpts() {
    const harness::compaction::TrimPolicy policy{};
    // Long unique text must reach the summarizer intact.
    std::string bulky = "HEAD EVIDENCE E204\n";
    for (int i = 0; i < 300; ++i)
        bulky += "log line " + std::to_string(i) + " padding padding padding\n";
    bulky += std::string(2500, 'm') + "\nTAIL EVIDENCE cache.cpp:87";
    check(bulky.size() > policy.min_chars, "fixture unexpectedly small");
    const auto trimmed = harness::compaction::trim_history_messages({result("a", bulky)}, {});
    const auto text = ai::message_text(trimmed.messages[0]);
    check(trimmed.trimmed_results == 0, "unique output counted as reduced");
    check(text == bulky, "unique evidence lost before summarization");
    // One ASCII byte then 3-byte characters: both cut points (1200 and
    // size-400) land inside a character and must snap to a character start.
    std::string mixed = "A";
    for (int i = 0; i < 1500; ++i) mixed += "\xE4\xB8\xAD";
    const auto mixed_out = ai::message_text(
        harness::compaction::trim_history_messages({result("b", mixed)}, {}).messages[0]);
    check(utf8::valid(mixed_out), "trim split UTF8");
    check(mixed_out.substr(0, policy.head_chars) == mixed.substr(0, policy.head_chars),
        "UTF-8 head adjustment dropped head bytes");
    check(mixed_out == mixed,
        "multi-byte text not excerpted");
    // Uniform 3-byte characters: the tail cut point 4100 falls mid-character.
    std::string uniform;
    for (int i = 0; i < 1500; ++i) uniform += "\xE4\xB8\xAD";
    const auto uniform_out = ai::message_text(
        harness::compaction::trim_history_messages({result("c", uniform)}, {}).messages[0]);
    check(utf8::valid(uniform_out), "trim split UTF8 at the tail");
    check(uniform_out == uniform, "uniform multi-byte text not shortened");
    // Consecutive identical lines still collapse, and folding runs before the
    // preservation of unique content.
    std::string repeated;
    for (int i = 0; i < 600; ++i) repeated += "line\n";
    const auto folded = ai::message_text(
        harness::compaction::trim_history_messages({result("d", repeated)}, {}).messages[0]);
    check(folded.find("[previous line repeated 599 additional times]") != std::string::npos,
        "duplicate line folding lost");
    check(folded.find("...[trimmed ") == std::string::npos,
        "fully folded text should not carry a trim marker");
    const std::string combined = repeated + std::string(2000, 'f');
    const auto both = ai::message_text(
        harness::compaction::trim_history_messages({result("e", combined)}, {}).messages[0]);
    check(both.find("[previous line repeated 599 additional times]") != std::string::npos,
        "folding lost when the text still needs truncation");
    check(both.ends_with(std::string(2000, 'f')),
        "still-oversized folded text was not excerpted");
    // Texts at or below min_chars are returned untouched.
    const std::string small(200, 's');
    const auto small_out = harness::compaction::trim_history_messages({result("f", small)}, {});
    check(ai::message_text(small_out.messages[0]) == small, "short output was modified");
    check(small_out.trimmed_results == 0, "short output counted as trimmed");
    const std::string edge(policy.min_chars, 'e');
    const auto edge_out = harness::compaction::trim_history_messages({result("g", edge)}, {});
    check(ai::message_text(edge_out.messages[0]) == edge, "min_chars output was modified");
}
void audit_failed_summary_status() {
    for(auto reason : {ai::StopReason::Error,ai::StopReason::Aborted,ai::StopReason::ToolUse}) {
        auto p=std::make_shared<Provider>(); auto o=options(p); history(o.session);
        p->summary.stop_reason=reason;
        harness::AgentSession s(std::move(o)); const auto before=serialized(s.state().messages);
        check(!s.compact(), "non-final summary accepted");
        check(before==serialized(s.state().messages), "failed summary committed");
    }
}
}
int main() {
    const std::pair<const char*, void(*)()> cases[] = {
        {"manual layers", manual_layers}, {"tool group", tool_group}, {"rollback", rollback},
        {"new input", automatic_after_new_input}, {"equivalence", auto_manual_equivalent},
        {"mid turn", mid_turn}, {"no history", no_history_and_guard}, {"attempt guard", no_repeated_failure},
        {"schema budget", input_budget}, {"pending manual", pending_manual},
        {"cancel summary", cancelled_summary}, {"invalid config", invalid_configuration},
        {"audit constraints", audit_preserve_user_constraints}, {"audit utf8 pairs",audit_utf8_and_pairs},
        {"unique history over budget", unique_history_over_budget},
        {"audit trim excerpts", audit_trim_excerpts},
        {"audit summary status",audit_failed_summary_status}
    };
    int failures = 0;
    for (const auto& [name, test] : cases) {
        try { test(); std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failures; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    }
    return failures ? 1 : 0;
}
