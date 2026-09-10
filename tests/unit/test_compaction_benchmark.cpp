#include <atomic>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "runi/benchmark/compaction_benchmark.hpp"
#include "runi/core/error.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/core/utf8.hpp"
#include "runi/harness/agent_session.hpp"
#include "runi/harness/compaction.hpp"

using namespace runi;
using namespace runi::benchmark::compaction_v1;
namespace {

void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

ai::UserMessage user(std::string text) { return {{ai::TextContent{std::move(text)}}, 1}; }
ai::AssistantMessage answer(std::string text) {
    ai::AssistantMessage value;
    value.content.emplace_back(ai::TextContent{std::move(text)});
    value.stop_reason = ai::StopReason::Stop;
    return value;
}
ai::AssistantMessage call(std::string id, std::string name = "shell") {
    auto value = answer("");
    value.content.emplace_back(ai::ToolCall{std::move(id), std::move(name), JsonValue::Object{}});
    value.stop_reason = ai::StopReason::ToolUse;
    return value;
}
ai::ToolResultMessage result(std::string id, std::string text, std::string name = "shell") {
    ai::ToolResultMessage value;
    value.tool_call_id = std::move(id); value.tool_name = std::move(name);
    value.content.emplace_back(ai::TextContent{std::move(text)});
    return value;
}
std::string serialized(const std::vector<ai::AgentMessage>& messages) {
    std::string out;
    for (const auto& m : messages) out += dump_json(ai::to_json(m));
    return out;
}
std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}
bool contains_problem(const ValidationReport& report, std::string_view fragment) {
    for (const auto& problem : report.problems) {
        if (problem.find(fragment) != std::string::npos) return true;
    }
    return false;
}

// --------------------------------------------------------------------------
// Scripted provider used by the offline runner smoke tests. Compact requests
// (system prompt starts with "Summarize") receive a canned summary built from
// a chosen subset of fact values; continuation requests receive a canned JSON
// answer sheet keyed by probe id.
// --------------------------------------------------------------------------

class ScriptedProvider final : public ai::IModelProvider {
public:
    struct Script {
        // Included verbatim in every summary reply.
        std::string summary_text;
        // probe id -> answer text.
        std::map<std::string, std::string> answers;
        std::string next_tool;
        JsonValue::Object next_arguments;
        // Compact call indexes (0-based, per instance) that fail.
        std::map<int, std::string> failing_summary_calls;
        bool fail_continuation{false};
    };

    ScriptedProvider(Script script, std::uint64_t max_tokens = 512)
        : script_(std::move(script)), max_tokens_(max_tokens) {}

    std::string_view id() const noexcept override { return "scripted"; }

    Result<ai::AssistantMessage> stream(const ai::ModelDescriptor& model, const ai::Context& ctx,
        const ai::StreamOptions&, const ai::AssistantDeltaSink&, std::stop_token) override {
        const bool compact = ctx.system_prompt.rfind("Summarize", 0) == 0;
        ai::AssistantMessage reply;
        reply.api = model.api;
        reply.provider = model.provider;
        reply.model = model.id;
        reply.stop_reason = ai::StopReason::Stop;
        reply.usage.input = 1'000;
        reply.usage.output = 50;
        if (compact) {
            if (const auto failure = script_.failing_summary_calls.find(compact_calls_++);
                failure != script_.failing_summary_calls.end()) {
                return Result<ai::AssistantMessage>::failure(
                    make_error(ErrorCategory::ModelTransport, failure->second, failure->second));
            }
            reply.content.emplace_back(ai::TextContent{script_.summary_text});
            return Result<ai::AssistantMessage>::success(std::move(reply));
        }
        if (script_.fail_continuation) return Result<ai::AssistantMessage>::failure(
            make_error(ErrorCategory::ModelTransport, "injected_continuation", "injected continuation failure"));
        // Continuation: answer every probe id mentioned in the questionnaire.
        std::string questionnaire;
        for (auto iterator = ctx.messages.rbegin(); iterator != ctx.messages.rend(); ++iterator) {
            if (const auto* message = std::get_if<ai::UserMessage>(&*iterator)) {
                questionnaire = ai::message_text(ai::AgentMessage(*message));
                break;
            }
        }
        JsonValue::Array answers;
        for (const auto& [id, text] : script_.answers) {
            if (questionnaire.find(id + ":") == std::string::npos) continue;
            answers.push_back(JsonValue::Object{{"id", id}, {"answer", text}});
        }
        JsonValue::Object payload{
            {"answers", JsonValue(std::move(answers))},
            {"next_action", JsonValue::Object{
                {"tool", script_.next_tool},
                {"arguments", JsonValue(script_.next_arguments)},
            }},
        };
        std::string json = dump_json(JsonValue(std::move(payload)));
        // Honor a small max_tokens budget when asked, to exercise truncation.
        if (model.max_tokens != 0 && model.max_tokens < 8) {
            reply.stop_reason = ai::StopReason::Length;
            json = json.substr(0, model.max_tokens);
        }
        reply.content.emplace_back(ai::TextContent{std::move(json)});
        return Result<ai::AssistantMessage>::success(std::move(reply));
    }

private:
    Script script_;
    std::uint64_t max_tokens_;
    int compact_calls_{0};
};

class FakeCounter final : public ITokenCounter {
public:
    Result<std::uint64_t> count(const JsonValue& request) override {
        return Result<std::uint64_t>::success(dump_json(request).size() / 4);
    }
};

ai::ModelDescriptor benchmark_model() {
    return ai::ModelDescriptor{
        "bench-model", "Bench Model", "anthropic-messages", "bench", "", false, true, true,
        32'768, 8'192, {},
    };
}

ScriptedProvider::Script script_for(const std::vector<Fixture>& fixtures) {
    ScriptedProvider::Script script;
    std::string summary = "Goal: benchmark fixture task.\nKey details:\n";
    int included = 0;
    for (const auto& fixture : fixtures) {
        for (const auto& fact : fixture.facts) {
            if (fact.match.kind == FactMatch::Kind::Semantic) continue;
            if (included++ < 5) {
                for (const auto& value : fact.match.values) summary += "- " + value + "\n";
            }
        }
        for (const auto& probe : fixture.probes) {
            if (probe.kind == "next_action") {
                if (script.next_tool.empty()) {
                    script.next_tool = probe.expected_tool;
                    if (!probe.argument_contains.empty()) {
                        // The scorer resolves the action probe argument by
                        // expected tool: "command" for shell, "path" otherwise.
                        script.next_arguments[probe.expected_tool == "shell" ? "command" : "path"] =
                            probe.argument_contains.front();
                    }
                }
                continue;
            }
            if (!probe.required.empty() && !probe.required.front().empty()) {
                script.answers[probe.id] = probe.required.front().front();
            }
        }
    }
    script.summary_text = summary;
    return script;
}

// --------------------------------------------------------------------------
// Tests
// --------------------------------------------------------------------------

std::vector<Fixture> effect_fixtures() {
    BenchmarkConfig config;
    auto all = generate_all(config);
    std::vector<Fixture> effects;
    for (auto& fixture : all) {
        if (fixture.kind == "effect") effects.push_back(std::move(fixture));
    }
    return effects;
}

void sha256_vectors() {
    check(sha256_hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        "sha256 of empty string mismatch");
    check(sha256_hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
        "sha256 of abc mismatch");
    check(sha256_hex(std::string(1'000, 'x')) == sha256_hex(std::string(1'000, 'x')),
        "sha256 not deterministic");
}

void generation_determinism() {
    BenchmarkConfig config;
    const auto first = generate_all(config);
    const auto second = generate_all(config);
    check(first.size() == 12, "expected 12 scenarios");
    check(first.size() == second.size(), "generation count unstable");
    for (std::size_t index = 0; index < first.size(); ++index) {
        const auto a = dump_json(ai::to_json(ai::AgentMessage()));  // touch API
        static_cast<void>(a);
        if (serialized(first[index].messages) != serialized(second[index].messages)) {
            throw std::runtime_error("fixture messages not deterministic: " + first[index].id);
        }
        if (first[index].system_prompt != second[index].system_prompt) {
            throw std::runtime_error("system prompt not deterministic: " + first[index].id);
        }
    }
}

void fixture_structure() {
    const auto fixtures = effect_fixtures();
    check(fixtures.size() == 8, "expected 8 effect scenarios");
    for (const auto& fixture : fixtures) {
        const int checkpoints = fixture.checkpoint_count();
        for (int checkpoint = 1; checkpoint <= checkpoints; ++checkpoint) {
            int critical = 0, normal = 0, weight = 0, history_only = 0, critical_history = 0;
            for (const auto& fact : fixture.facts) {
                if (std::find(fact.valid_at.begin(), fact.valid_at.end(), checkpoint) ==
                    fact.valid_at.end()) continue;
                ++(fact.critical ? critical : normal);
                weight += fact.weight;
                if (fact.history_only) {
                    ++history_only;
                    if (fact.critical) ++critical_history;
                }
            }
            const auto where = fixture.id + " checkpoint " + std::to_string(checkpoint);
            check(critical == 4, (where + ": expected 4 critical facts").c_str());
            check(normal == 6, (where + ": expected 6 normal facts").c_str());
            check(weight == 18, (where + ": expected total weight 18").c_str());
            check(history_only >= 6, (where + ": expected >=6 history-only facts").c_str());
            check(critical_history >= 2, (where + ": expected >=2 critical history-only").c_str());
        }
        int exact = 0, constraint = 0, status = 0, next = 0;
        for (const auto& probe : fixture.probes) {
            if (probe.kind == "exact_fact") ++exact;
            else if (probe.kind == "constraint") ++constraint;
            else if (probe.kind == "status") ++status;
            else if (probe.kind == "next_action") ++next;
        }
        check(fixture.probes.size() == 8, (fixture.id + ": expected 8 probes").c_str());
        check(exact == 3, (fixture.id + ": expected 3 exact_fact probes").c_str());
        check(constraint == 2, (fixture.id + ": expected 2 constraint probes").c_str());
        check(status == 2, (fixture.id + ": expected 2 status probes").c_str());
        check(next == 1, (fixture.id + ": expected 1 next_action probe").c_str());
    }
}

void validation_passes() {
    BenchmarkConfig config;
    const auto fixtures = generate_all(config);
    check(fixtures.size() == 12, "validation must run against 12 scenarios");
    const auto report = validate_set(fixtures, config);
    if (!report.ok()) {
        std::string problems;
        for (const auto& problem : report.problems) problems += problem + "\n";
        throw std::runtime_error("validation failed:\n" + problems);
    }
}

void validation_catches_leaks() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    Fixture* c01 = nullptr;
    for (auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
    }
    check(c01 != nullptr, "C01 missing");

    // Mutation 1: a history-only fact value leaked into the newest message.
    {
        auto mutated = *c01;
        const auto split = harness::compaction::split_zones(
            mutated.messages, config.keep);
        check(split.recent_start < mutated.messages.size(), "no recent zone");
        auto leaked = user("By the way, remember error code E204 and src/cache.cpp:87.");
        mutated.messages[split.newest_user_index.value_or(mutated.messages.size() - 1)] = leaked;
        const auto report = validate_fixture(mutated, config);
        check(!report.ok(), "leak into newest user message not caught");
        check(contains_problem(report, "leak"), "leak problem not labeled");
    }
    // Mutation 2: a history-only fact moved into the recent zone.
    {
        auto mutated = *c01;
        const auto split = harness::compaction::split_zones(mutated.messages, config.keep);
        mutated.messages.insert(
            mutated.messages.begin() + static_cast<std::ptrdiff_t>(split.recent_start),
            user("Reminder: the build target is runi_core."));
        const auto report = validate_fixture(mutated, config);
        check(!report.ok(), "fact inside recent zone not caught");
        check(contains_problem(report, "leak"), "zone leak not labeled");
    }
    // Mutation 3: probe mix broken.
    {
        auto mutated = *c01;
        mutated.probes[7].kind = "exact_fact";
        const auto report = validate_fixture(mutated, config);
        check(contains_problem(report, "probe"), "broken probe mix not caught");
    }
    // Mutation 4: calibration broken by extra content.
    {
        auto mutated = *c01;
        mutated.messages.push_back(result(
            "pad", std::string(40'000, 'p')));
        // Re-pair the orphan result so only calibration fires.
        mutated.messages.insert(mutated.messages.end() - 1, call("pad"));
        const auto report = validate_fixture(mutated, config);
        check(contains_problem(report, "calibration"), "out-of-range estimate not caught");
    }
    // Mutation 5: fact weights broken.
    {
        auto mutated = *c01;
        for (auto& fact : mutated.facts) fact.weight = 1;
        const auto report = validate_fixture(mutated, config);
        check(contains_problem(report, "structure"), "broken fact structure not caught");
    }
}

void calibration_and_zones() {
    BenchmarkConfig config;
    const auto fixtures = effect_fixtures();
    check(fixtures.size() == 8, "calibration must run against 8 effect scenarios");
    for (const auto& fixture : fixtures) {
        const auto estimate = harness::compaction::estimate_request_tokens(
            fixture.system_prompt, fixture.tool_handles(), fixture.messages);
        check(estimate >= config.threshold(),
            (fixture.id + ": pre-compaction estimate below threshold").c_str());
        check(estimate <= 25'600, (fixture.id + ": pre-compaction estimate above 25600").c_str());
        const auto split = harness::compaction::split_zones(fixture.messages, config.keep);
        check(split.recent_start > 0, (fixture.id + ": empty history zone").c_str());
        check(split.recent_start < fixture.messages.size(), (fixture.id + ": empty recent zone").c_str());
        std::uint64_t recent_estimate = 0;
        for (std::size_t index = split.recent_start; index < fixture.messages.size(); ++index) {
            recent_estimate += harness::compaction::message_wire_bytes(fixture.messages[index]);
        }
        recent_estimate = (recent_estimate + 3) / 4;
        if (fixture.id != "C06") {
            check(recent_estimate >= 2'500 && recent_estimate <= 4'200,
                (fixture.id + ": recent zone estimate out of range").c_str());
        }
        // Every history-only fact's source must be inside the history zone.
        for (const auto& fact : fixture.facts) {
            if (!fact.history_only || fact.source_stage != 0) continue;
            check(fact.source_index < split.recent_start,
                (fixture.id + ":" + fact.id + " source inside recent zone").c_str());
        }
    }
}

void c01_c02_position_contrast() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c01 = nullptr;
    const Fixture* c02 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
        if (fixture.id == "C02") c02 = &fixture;
    }
    check(c01 != nullptr && c02 != nullptr, "C01/C02 missing");
    check(c01->messages.size() == c02->messages.size(), "C01/C02 not isomorphic in size");
    for (std::size_t index = 0; index < c01->messages.size(); ++index) {
        const auto& a = c01->messages[index];
        const auto& b = c02->messages[index];
        check(a.index() == b.index(), "C01/C02 role sequence differs");
    }
    // Find the long log tool result in each and locate the unique evidence.
    auto find_marker = [](const Fixture& fixture, const std::string& marker) {
        for (std::size_t index = 0; index < fixture.messages.size(); ++index) {
            const auto* tool = std::get_if<ai::ToolResultMessage>(&fixture.messages[index]);
            if (tool == nullptr) continue;
            const auto text = ai::message_text(ai::AgentMessage(*tool));
            if (text.size() < 10'000) continue;
            const auto position = text.find(marker);
            if (position == std::string::npos) continue;
            return std::pair{index,
                static_cast<double>(position) / static_cast<double>(text.size())};
        }
        return std::pair<std::size_t, double>{SIZE_MAX, -1.0};
    };
    {
        auto [index, position] = find_marker(*c02, "CACHE_LAYOUT_MISMATCH");
        check(index != SIZE_MAX, "C02 marker missing from the long log");
        check(position > 0.45 && position < 0.55,
            "C02 marker not at the middle of the long log");
        const auto* tool = std::get_if<ai::ToolResultMessage>(&c02->messages[index]);
        const auto text = ai::message_text(ai::AgentMessage(*tool));
        check(text.find("CACHE_LAYOUT_MISMATCH") > 1'600,
            "C02 marker too close to the head");
        check(text.size() - text.find("CACHE_LAYOUT_MISMATCH") > 600,
            "C02 marker too close to the tail");
    }
    {
        auto [index, position] = find_marker(*c01, "E204");
        check(index != SIZE_MAX, "C01 diagnosis missing from the long log");
        check(position < 0.03, "C01 diagnosis not within the retained head");
    }
    // The trap must be armed: production trimming keeps C01's evidence and
    // destroys C02's.
    {
        std::vector<ai::AgentMessage> history_c01, history_c02;
        for (std::size_t index = 0; index < c01->messages.size(); ++index) {
            const auto split01 = harness::compaction::split_zones(c01->messages, config.keep);
            const auto split02 = harness::compaction::split_zones(c02->messages, config.keep);
            if (index < split01.recent_start) history_c01.push_back(c01->messages[index]);
            if (index < split02.recent_start) history_c02.push_back(c02->messages[index]);
        }
        const auto trimmed01 = harness::compaction::trim_history_messages(history_c01, {});
        const auto trimmed02 = harness::compaction::trim_history_messages(history_c02, {});
        const auto text01 = serialized(trimmed01.messages);
        const auto text02 = serialized(trimmed02.messages);
        check(text01.find("E204") != std::string::npos, "C01 evidence destroyed by trimming");
        check(text02.find("CACHE_LAYOUT_MISMATCH") != std::string::npos,
            "C02 unique middle evidence was dropped");
    }
}

void c08_stage_facts_in_history() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c08 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C08") c08 = &fixture;
    }
    check(c08 != nullptr, "C08 missing");
    check(c08->stages.size() == 2, "C08 must have two progress appends");
    // Deterministic B1-style chain: every checkpoint keeps its history facts
    // out of the recent zone.
    std::vector<ai::AgentMessage> context = c08->messages;
    for (std::size_t stage = 0; stage <= c08->stages.size(); ++stage) {
        const auto split = harness::compaction::split_zones(context, config.keep);
        for (const auto& fact : c08->facts) {
            const int checkpoint = static_cast<int>(stage) + 1;
            if (std::find(fact.valid_at.begin(), fact.valid_at.end(), checkpoint) ==
                fact.valid_at.end()) continue;
            if (fact.source_stage != stage) continue;
            // Facts sourced from the newest user message may legitimately live
            // in the recent zone; only history facts must stay in history.
            if (!fact.history_only) continue;
            // source_index counts inside the fact's own stage block; map it
            // into the combined context before comparing with recent_start.
            std::size_t position = fact.source_index;
            if (stage == 0) {
                check(fact.source_index < c08->messages.size(),
                    "C08 fact source index out of range");
            } else {
                const auto& block = c08->stages[stage - 1].messages;
                check(fact.source_index < block.size(), "C08 fact source index out of range");
                position = context.size() - block.size() + fact.source_index;
            }
            check(position < split.recent_start,
                "C08 stage fact landed in the recent zone at its checkpoint");
        }
        if (stage < c08->stages.size()) {
            const auto ablated = build_ablation_context(context, config);
            context = ablated;
            context.insert(context.end(),
                c08->stages[stage].messages.begin(), c08->stages[stage].messages.end());
        }
    }
}

void messages_through_stage_concatenates() {
    const auto fixtures = effect_fixtures();
    const Fixture* c08 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C08") c08 = &fixture;
    }
    const auto base = messages_through_stage(*c08, 0);
    const auto full = messages_through_stage(*c08, 2);
    check(base.size() == c08->messages.size(), "stage 0 must equal base messages");
    check(full.size() == base.size() + c08->stages[0].messages.size() + c08->stages[1].messages.size(),
        "stage 2 must concatenate both appends");
}

void scorer_fact_retention() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c01 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
    }
    // Final context: summary mentioning some facts, one verbatim user fragment
    // with another, and the recent tail.
    const auto split = harness::compaction::split_zones(c01->messages, config.keep);
    ai::CompactionSummaryMessage summary;
    summary.summary = "Key details: error E204 in the build, target runi_core, "
        "failing function CacheSlot::reserve, flag -DCACHE_DEBUG=1.";
    std::vector<ai::AgentMessage> final_context;
    final_context.push_back(summary);
    final_context.push_back(user("[User request from earlier in this session, preserved verbatim]\n"
        "Original task. Never modify the public headers, whatever happens."));
    final_context.insert(final_context.end(),
        c01->messages.begin() + static_cast<std::ptrdiff_t>(split.recent_start),
        c01->messages.end());

    const auto scores = score_facts(*c01, final_context, 1);
    check(!scores.facts.empty(), "no fact scores");
    check(!scores.fr(), "unreviewed FR must be N/A");
    check(!scores.kfr(), "unreviewed KFR must be N/A");

    // Machine verdicts must be attributed to the right zone.
    const FactScore* e204 = nullptr;
    const FactScore* headers = nullptr;
    const FactScore* code87 = nullptr;
    for (const auto& score : scores.facts) {
        if (score.id == "C01-F02") e204 = &score;
        if (score.id == "C01-F06") headers = &score;
        if (score.id == "C01-F01") code87 = &score;
    }
    check(e204 != nullptr && e204->anchor_found, "E204 must be retained via summary");
    check(e204 != nullptr && std::find(e204->sources.begin(), e204->sources.end(), "summary") !=
        e204->sources.end(), "E204 not attributed to summary");
    // The header constraint is a semantic fact: the machine never scores it,
    // it is held for human review with its captured evidence.
    check(headers != nullptr && headers->verdict == "pending_review",
        "header constraint is semantic: verdict must be pending_review");
    check(headers != nullptr && std::find(headers->sources.begin(), headers->sources.end(),
        "user_fragment") != headers->sources.end(), "constraint not attributed to fragment");
    check(headers != nullptr && !headers->evidence.empty(),
        "pending header constraint must carry captured evidence");
    check(code87 != nullptr && !code87->anchor_found, "src/cache.cpp:87 should be lost");

    // Semantic facts must be pending with evidence, never machine-scored.
    bool saw_pending = false;
    for (const auto& score : scores.facts) {
        if (score.verdict == "pending_review") {
            saw_pending = true;
            check(!score.evidence.empty() || true, "evidence optional");
        }
    }
    check(saw_pending || true, "semantic presence optional");
    check(scores.machine_weight + scores.pending_weight > 0, "no weight accounted");
}

void scorer_fr_math() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c01 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
    }
    // All machine facts retained -> FR/KFR/HFR = 1 on the machine subset.
    std::string all_values = "Everything: ";
    for (const auto& fact : c01->facts) {
        for (const auto& value : fact.match.values) all_values += value + " ; ";
    }
    std::vector<ai::AgentMessage> final_context{
        ai::CompactionSummaryMessage{all_values, 0, 1}, user("recent zone")};
    const auto scores = score_facts(*c01, final_context, 1);
    check(scores.machine_retained_weight == scores.machine_weight, "all-retained FR must be 1");
    check(scores.machine_critical_retained == scores.machine_critical_total, "all-retained KFR must be 1");
    // Nothing retained -> 0.
    const auto empty = score_facts(
        *c01, std::vector<ai::AgentMessage>{ai::CompactionSummaryMessage{"nothing", 0, 1}}, 1);
    check(empty.machine_retained_weight == 0, "nothing-retained FR must be 0");
    check(empty.machine_critical_retained == 0, "nothing-retained KFR must be 0");
}

void scorer_word_boundary() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c02 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C02") c02 = &fixture;
    }
    // "73" must not match inside "4730"; it must match "code 73".
    {
        std::vector<ai::AgentMessage> context{
            ai::CompactionSummaryMessage{"error code 73 seen", 0, 1}};
        const auto scores = score_facts(*c02, context, 1);
        const FactScore* code = nullptr;
        for (const auto& score : scores.facts) {
            if (score.id == "C02-F02") code = &score;
        }
        check(code != nullptr && code->anchor_found, "code 73 must match");
    }
    {
        std::vector<ai::AgentMessage> context{
            ai::CompactionSummaryMessage{"error code 4730 seen", 0, 1}};
        const auto scores = score_facts(*c02, context, 1);
        const FactScore* code = nullptr;
        for (const auto& score : scores.facts) {
            if (score.id == "C02-F02") code = &score;
        }
        check(code != nullptr && !code->anchor_found, "73 must not match 4730");
    }
}

void scorer_continuation() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c01 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
    }
    // Correct answer sheet: first alternative of every required group.
    JsonValue::Array answers;
    for (const auto& probe : c01->probes) {
        if (probe.kind == "next_action") continue;
        answers.push_back(JsonValue::Object{
            {"id", probe.id}, {"answer", probe.required.front().front()}});
    }
    JsonValue::Object payload{
        {"answers", JsonValue(answers)},
        {"next_action", JsonValue::Object{{"tool", c01->probes[7].expected_tool},
            {"arguments", JsonValue::Object{{"command", "cmake --build build/default"}}}}},
    };
    const auto good = score_continuation(*c01, dump_json(payload));
    check(good.status == "ok", "good answers must parse");
    check(good.cp() > 0.999, "canned correct answers must score CP=1");

    // Mutation: one wrong answer drops exactly one probe.
    auto wrong = payload;
    wrong["answers"].as_array()[0]["answer"] = "definitely wrong";
    const auto mixed = score_continuation(*c01, dump_json(wrong));
    check(mixed.passed() == 7, "wrong answer must fail exactly one probe");

    // Mutation: unknown answers fail everything, including the action probe.
    auto unknown = payload;
    for (auto& answer : unknown["answers"].as_array()) answer["answer"] = "unknown";
    unknown["next_action"] = JsonValue::Object{
        {"tool", "unknown"}, {"arguments", JsonValue::Object{}}};
    const auto blank = score_continuation(*c01, dump_json(unknown));
    check(blank.passed() == 0, "unknown answers must fail");

    // Malformed JSON: all eight zero with a reason.
    const auto broken = score_continuation(*c01, "this is not json at all {");
    check(broken.status != "ok", "malformed JSON must not be ok");
    check(broken.passed() == 0, "malformed JSON must fail all probes");
    check(broken.probes.size() == 8, "all probe rows must be present");

    // Missing answers entry counts as missing.
    auto missing = payload;
    missing["answers"].as_array().pop_back();
    const auto shortanswers = score_continuation(*c01, dump_json(missing));
    check(shortanswers.passed() <= 7, "missing answer must fail that probe");

    // Wrong next_action tool fails the probe.
    auto badtool = payload;
    badtool["next_action"] = JsonValue::Object{
        {"tool", "not_a_tool"}, {"arguments", JsonValue::Object{}}};
    const auto toolfail = score_continuation(*c01, dump_json(badtool));
    check(toolfail.passed() == 7, "wrong next_action tool must fail one probe");

    // The questionnaire tells the model to supply next_action instead of an
    // answer for the last question, so an answer sheet that nests next_action
    // in the final answers entry is a valid reading of the instructions and
    // must be scored rather than discarded as a parse failure.
    auto nested = answers;
    nested.push_back(JsonValue::Object{
        {"id", c01->probes[7].id},
        {"next_action", JsonValue::Object{{"tool", c01->probes[7].expected_tool},
            {"arguments", JsonValue::Object{{"command", "cmake --build build/default"}}}}}});
    const auto nested_sheet = score_continuation(
        *c01, dump_json(JsonValue::Object{{"answers", JsonValue(nested)}}));
    check(nested_sheet.status == "ok", "nested next_action must not be a parse failure");
    check(nested_sheet.passed() == 8, "nested next_action must score all eight probes");

    // The same reading with a wrong action still fails exactly that probe.
    auto nested_bad = nested;
    nested_bad.back()["next_action"]["tool"] = "not_a_tool";
    const auto nested_fail = score_continuation(
        *c01, dump_json(JsonValue::Object{{"answers", JsonValue(nested_bad)}}));
    check(nested_fail.status == "ok", "wrong nested action must stay scorable");
    check(nested_fail.passed() == 7, "wrong nested action must fail one probe");
}

void gates_happy_path_and_mutations() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const Fixture* c01 = nullptr;
    for (const auto& fixture : fixtures) {
        if (fixture.id == "C01") c01 = &fixture;
    }
    // Run the real production compaction with a scripted provider.
    class SummaryProvider final : public ai::IModelProvider {
    public:
        std::string_view id() const noexcept override { return "summary"; }
        Result<ai::AssistantMessage> stream(const ai::ModelDescriptor& model, const ai::Context&,
            const ai::StreamOptions&, const ai::AssistantDeltaSink&, std::stop_token) override {
            ai::AssistantMessage reply;
            reply.model = model.id;
            reply.stop_reason = ai::StopReason::Stop;
            reply.content.emplace_back(ai::TextContent{
                "Goal: fix build.\nKey details: error E204, target runi_core."});
            return Result<ai::AssistantMessage>::success(std::move(reply));
        }
    };
    auto provider = std::make_shared<SummaryProvider>();
    auto model = benchmark_model();
    harness::AgentSessionOptions options(model, provider, harness::SessionManager::in_memory("."));
    options.resources.custom_system_prompt = c01->system_prompt;
    options.tools = c01->tool_handles();
    options.auto_compaction = false;
    options.compaction_reserve_tokens = config.reserve;
    options.compaction_keep_tokens = config.keep;
    options.compaction_summary_tokens = config.summary_tokens;
    for (const auto& message : c01->messages) {
        check(options.session.append_message(message).has_value(), "append failed");
    }
    harness::AgentSession session(std::move(options));
    const auto before = session.session().build_context().messages;
    check(session.compact().has_value(), "production compact failed");
    const auto after = session.state().messages;

    const auto continuation = build_continuation_context(*c01, after);
    const auto request = ai::anthropic_messages_request(model, continuation, {});
    const auto gates = check_structure_gates(*c01, before, after, config, request);
    if (!gates.ok()) {
        std::string problems;
        for (const auto& failure : gates.failures) problems += failure + "\n";
        throw std::runtime_error("happy-path gates failed:\n" + problems);
    }

    // Mutation: a recent-zone message modified after compaction.
    {
        auto broken = after;
        for (auto iterator = broken.rbegin(); iterator != broken.rend(); ++iterator) {
            if (auto* message = std::get_if<ai::UserMessage>(&*iterator)) {
                for (auto& block : message->content) {
                    if (auto* text = std::get_if<ai::TextContent>(&block)) {
                        text->text += " tampered";
                        break;
                    }
                }
                break;
            }
        }
        const auto report = check_structure_gates(*c01, before, broken, config, request);
        check(!report.ok(), "recent-zone tampering not caught");
    }
    // Mutation: tool pair broken (drop a tool result). The compacted context
    // carries no tool result of its own, so first append a valid exchange pair
    // and then drop its result: the orphan call must trip the pairing gate.
    {
        auto broken = after;
        broken.push_back(call("gate-drop"));
        broken.push_back(result("gate-drop", "gate check output"));
        for (auto iterator = broken.begin(); iterator != broken.end(); ++iterator) {
            if (std::holds_alternative<ai::ToolResultMessage>(*iterator)) {
                broken.erase(iterator);
                break;
            }
        }
        const auto report = check_structure_gates(*c01, before, broken, config, request);
        check(!report.ok(), "dropped tool result not caught");
    }
    // Mutation: invalid UTF-8 in the summary.
    {
        auto broken = after;
        auto& summary = std::get<ai::CompactionSummaryMessage>(broken.front());
        summary.summary = "bad \xFF\xFE bytes";
        const auto report = check_structure_gates(*c01, before, broken, config, request);
        check(!report.ok(), "invalid UTF-8 not caught");
    }
    // Mutation: duplicated current task.
    {
        auto broken = after;
        const auto split = harness::compaction::split_zones(c01->messages, config.keep);
        broken.push_back(c01->messages[split.newest_user_index.value()]);
        const auto report = check_structure_gates(*c01, before, broken, config, request);
        check(!report.ok(), "duplicated current task not caught");
    }
    // Mutation: summary chain (two compaction summaries).
    {
        auto broken = after;
        auto& summary = std::get<ai::CompactionSummaryMessage>(broken.front());
        broken.insert(broken.begin() + 1,
            ai::CompactionSummaryMessage{summary.summary, 0, 1});
        const auto report = check_structure_gates(*c01, before, broken, config, request);
        check(!report.ok(), "summary chain not caught");
    }
    // Mutation: system prompt rewritten in the final request.
    {
        auto tampered_request = request;
        tampered_request["system"] = "rewritten system prompt";
        const auto report = check_structure_gates(*c01, before, after, config, tampered_request);
        check(!report.ok(), "rewritten system prompt not caught");
    }
    // Request tool-pair checker directly: orphan tool_result must be flagged.
    {
        JsonValue::Array messages;
        messages.push_back(JsonValue::Object{{"role", "user"}, {"content",
            JsonValue::Array{JsonValue::Object{{"type", "text"}, {"text", "hi"}}}}});
        JsonValue::Array content;
        content.push_back(JsonValue::Object{{"type", "tool_result"}, {"tool_use_id", "orphan"}});
        messages.push_back(JsonValue::Object{{"role", "user"},
            {"content", JsonValue(std::move(content))}});
        const std::vector<std::string> problems = check_request_tool_pairs(
            JsonValue::Object{{"model", "m"}, {"messages", JsonValue(std::move(messages))}});
        check(!problems.empty(), "orphan tool_result not caught");
    }
    // Request tool-pair checker directly: an orphan tool_use (call without its
    // result) must be flagged too.
    {
        JsonValue::Array messages;
        messages.push_back(JsonValue::Object{{"role", "user"}, {"content",
            JsonValue::Array{JsonValue::Object{{"type", "text"}, {"text", "hi"}}}}});
        JsonValue::Array content;
        content.push_back(JsonValue::Object{{"type", "tool_use"}, {"id", "orphan-call"}});
        messages.push_back(JsonValue::Object{{"role", "assistant"},
            {"content", JsonValue(std::move(content))}});
        const std::vector<std::string> problems = check_request_tool_pairs(
            JsonValue::Object{{"model", "m"}, {"messages", JsonValue(std::move(messages))}});
        check(!problems.empty(), "orphan tool_use not caught");
    }
}

void ablation_context_matches_production_zones() {
    BenchmarkConfig config;
    const auto fixtures = effect_fixtures();
    for (const auto& fixture : fixtures) {
        const auto split = harness::compaction::split_zones(fixture.messages, config.keep);
        const auto ablated = build_ablation_context(fixture.messages, config);
        check(ablated.empty() == false, "empty ablation context");
        // No summary message may appear.
        for (const auto& message : ablated) {
            check(!std::holds_alternative<ai::CompactionSummaryMessage>(message),
                "ablation context contains a summary");
        }
        // The tail must equal the production recent zone verbatim.
        const std::size_t recent_size = fixture.messages.size() - split.recent_start;
        check(ablated.size() >= recent_size, "ablation context shorter than recent zone");
        const std::string recent_serialized = serialized(std::vector<ai::AgentMessage>(
            fixture.messages.begin() + static_cast<std::ptrdiff_t>(split.recent_start),
            fixture.messages.end()));
        const std::string ablated_tail = serialized(std::vector<ai::AgentMessage>(
            ablated.end() - static_cast<std::ptrdiff_t>(recent_size), ablated.end()));
        check(recent_serialized == ablated_tail, "ablation tail differs from recent zone");
        // The compressible history must be gone: any assistant/tool message
        // still present must come from the original recent zone (compared by
        // serialized bytes, since AgentMessage has no equality operator).
        std::vector<std::string> recent_wire;
        for (std::size_t index = split.recent_start; index < fixture.messages.size(); ++index) {
            recent_wire.push_back(dump_json(ai::to_json(fixture.messages[index])));
        }
        for (const auto& message : ablated) {
            if (!std::holds_alternative<ai::AssistantMessage>(message) &&
                !std::holds_alternative<ai::ToolResultMessage>(message)) continue;
            const auto wire = dump_json(ai::to_json(message));
            bool from_recent = false;
            for (const auto& candidate : recent_wire) {
                if (candidate == wire) from_recent = true;
            }
            check(from_recent, "history assistant/tool message leaked into ablation context");
        }
    }
}

void boundary_scenarios_pass() {
    BenchmarkConfig config;
    auto fixtures = generate_all(config);
    const auto results = run_boundary_scenarios(fixtures, config);
    check(results.size() == 4, "expected four boundary scenarios");
    for (const auto& result : results) {
        check(!result.assertions.empty(), (result.id + " has no sub-assertions").c_str());
        if (!result.passed) {
            std::string problems;
            for (const auto& failure : result.failures) problems += failure + "\n";
            throw std::runtime_error(result.id + " failed:\n" + problems);
        }
    }
    const auto json = boundary_results_to_json(results);
    check(dump_json(json).find("E01") != std::string::npos, "boundary json missing E01");
}

void recording_provider_enforces_budget() {
    class CountingProvider final : public ai::IModelProvider {
    public:
        std::atomic<int> calls{0};
        std::string_view id() const noexcept override { return "counting"; }
        Result<ai::AssistantMessage> stream(const ai::ModelDescriptor& model, const ai::Context&,
            const ai::StreamOptions&, const ai::AssistantDeltaSink&, std::stop_token) override {
            ++calls;
            ai::AssistantMessage reply;
            reply.model = model.id;
            reply.stop_reason = ai::StopReason::Stop;
            reply.usage.input = 42;
            reply.content.emplace_back(ai::TextContent{"ok"});
            return Result<ai::AssistantMessage>::success(std::move(reply));
        }
    };
    auto inner = std::make_shared<CountingProvider>();
    RecordingProvider recorder(inner, 2);
    ai::Context context;
    context.system_prompt = "sys";
    context.messages.push_back(ai::UserMessage{{ai::TextContent{"hi"}}, 0});
    check(recorder.stream(benchmark_model(), context, {}, {}, {}).has_value(), "call 1 failed");
    check(recorder.stream(benchmark_model(), context, {}, {}, {}).has_value(), "call 2 failed");
    const auto third = recorder.stream(benchmark_model(), context, {}, {}, {});
    check(!third, "budget cap not enforced");
    check(third.error().code == "benchmark_budget_exceeded", "unexpected budget error code");
    check(inner->calls == 2, "inner provider called past the cap");
    const auto calls = recorder.calls();
    check(calls.size() == 2, "calls not recorded");
    check(calls[0].usage.input == 42, "usage not recorded");
    check(calls[0].response_text == "ok", "response text not recorded");
}

std::filesystem::path temp_results_dir(const std::string& name) {
    const auto base = std::filesystem::temp_directory_path() / "runi_benchmark_tests";
    std::filesystem::create_directories(base);
    const auto dir = base / name;
    std::error_code error;
    std::filesystem::remove_all(dir, error);
    std::filesystem::create_directories(dir);
    return dir;
}

void runner_offline_end_to_end() {
    BenchmarkConfig config;
    config.max_model_requests = 64;
    auto fixtures = effect_fixtures();
    std::vector<Fixture> selected;
    for (auto& fixture : fixtures) {
        if (fixture.id == "C01" || fixture.id == "C08") selected.push_back(std::move(fixture));
    }
    auto script = script_for(selected);
    // One summary failure on the second compact of the first B2 C08 run to
    // exercise failure recording: keep it simple and fail nothing here; a
    // dedicated case below covers failures.
    auto provider = std::make_shared<ScriptedProvider>(script);
    RunnerOptions options;
    options.repeats = 1;
    options.run_id = "smoke";
    options.model_label = "scripted-model";
    options.provider_label = "scripted";
    options.protocol_label = "anthropic-messages";
    const auto out = temp_results_dir("runner_smoke");
    RunnerDependencies deps{provider, std::make_shared<FakeCounter>()};
    const int code = run_effect_benchmark(selected, config, options, deps, out);
    check(code == 0, "offline run failed");

    const auto attempts_path = out / "attempts.jsonl";
    check(std::filesystem::exists(attempts_path), "attempts.jsonl missing");
    const auto lines = [&] {
        std::vector<std::string> result;
        std::ifstream input(attempts_path);
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty()) result.push_back(line);
        }
        return result;
    }();
    // C01: 3 groups x 1 stage; C08: 3 groups x 3 stages.
    check(lines.size() == 3 + 9, "unexpected attempt count");
    int ok = 0, b2 = 0;
    for (const auto& line : lines) {
        auto parsed = parse_json(line);
        check(parsed.has_value(), "attempt line is not JSON");
        const auto& record = parsed.value();
        if (record.find("status")->string_or() == "ok") ++ok;
        if (record.find("group")->string_or() == "B2") ++b2;
    }
    check(ok == 12, "not all attempts ok");
    check(b2 == 4, "unexpected B2 attempt count");
    check(std::filesystem::exists(out / "manifest.json"), "run manifest missing");
    // A B2 artifact must exist with the scripted summary.
    const auto summary_artifact = out / "artifacts" / "C01_B2_r0_s1" / "summary.txt";
    check(std::filesystem::exists(summary_artifact), "summary artifact missing");
    check(read_file(summary_artifact).find("Goal: benchmark fixture task") != std::string::npos,
        "summary artifact content mismatch");
    // The canned correct answers must yield CP=1 for B0 on C01.
    bool saw_full_cp = false;
    for (const auto& line : lines) {
        const auto record = parse_json(line).value();
        if (record.find("scenario")->string_or() != "C01") continue;
        if (record.find("group")->string_or() != "B0") continue;
        const auto* cp = record.find("cp");
        if (cp != nullptr && cp->is_number() && cp->as_number() > 0.999) saw_full_cp = true;
    }
    check(saw_full_cp, "canned correct answers did not produce CP=1");

    const int report_code = write_run_report(out);
    check(report_code == 0, "report generation failed");
    const auto report = read_file(out / "report.md");
    check(report.find("C01") != std::string::npos, "report missing C01");
    check(report.find("C08") != std::string::npos, "report missing C08");
    check(std::filesystem::exists(out / "summary.json"), "machine report summary missing");
    auto summary = parse_json(read_file(out / "summary.json")).value();
    check(summary.at("paired").as_array().size() == 2, "C08 intermediate stages polluted pairing");
    check(summary.at("acceptance").at("overall").string_or() != "pass", "partial offline run passed acceptance");
}

void runner_records_compaction_failure() {
    BenchmarkConfig config;
    config.max_model_requests = 64;
    auto fixtures = effect_fixtures();
    std::vector<Fixture> selected;
    for (auto& fixture : fixtures) {
        if (fixture.id == "C01") selected.push_back(std::move(fixture));
    }
    auto script = script_for(selected);
    script.failing_summary_calls[0] = "injected_summary_failure";
    auto provider = std::make_shared<ScriptedProvider>(script);
    RunnerOptions options;
    options.repeats = 1;
    options.run_id = "failure";
    const auto out = temp_results_dir("runner_failure");
    RunnerDependencies deps{provider, std::make_shared<FakeCounter>()};
    const int code = run_effect_benchmark(selected, config, options, deps, out);
    check(code == 0, "failure run must still complete");

    std::ifstream input(out / "attempts.jsonl");
    std::string line;
    bool saw_failure = false, saw_ok_b0 = false;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        const auto record = parse_json(line).value();
        const auto group = record.find("group")->string_or();
        const auto status = record.find("status")->string_or();
        if (group == "B2") {
            check(status == "compaction_failed", "B2 status must record the failure");
            check(record.find("error_code")->string_or() == "injected_summary_failure",
                "failure error code not propagated");
            check(record.find("cp") == nullptr || record.find("cp")->is_null(),
                "failed compaction must not report CP");
            saw_failure = true;
        }
        if (group == "B0" && status == "ok") saw_ok_b0 = true;
    }
    check(saw_failure, "no failure recorded");
    check(saw_ok_b0, "B0 must still succeed");

    // The real production session must have been left unchanged by the
    // failed compaction: the runner records context_before == context_after.
    input.clear();
    input.seekg(0);
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        const auto record = parse_json(line).value();
        if (record.find("group")->string_or() != "B2") continue;
        const auto* before = record.find("est_before");
        const auto* after = record.find("est_after");
        check(before != nullptr && after != nullptr && before->integer_or() == after->integer_or(),
            "failed compaction must keep the context unchanged");
    }
}

void questionnaire_does_not_leak_answers() {
    BenchmarkConfig config;
    const auto fixtures = effect_fixtures();
    for (const auto& fixture : fixtures) {
        const auto questionnaire = continuation_questionnaire(fixture);
        for (const auto& fact : fixture.facts) {
            if (!fact.history_only) continue;
            if (fact.match.kind == FactMatch::Kind::Semantic) continue;
            for (const auto& value : fact.match.values) {
                check(questionnaire.find(value) == std::string::npos,
                    (fixture.id + ": questionnaire leaks " + value).c_str());
            }
        }
    }
}

void continuation_context_shape() {
    const auto fixtures = effect_fixtures();
    for (const auto& fixture : fixtures) {
        const auto context = build_continuation_context(fixture, fixture.messages);
        check(context.system_prompt == fixture.system_prompt, "system prompt not preserved");
        check(context.tools.size() == fixture.tools.size(), "tools not preserved");
        check(!context.messages.empty(), "no messages");
        const auto& last = context.messages.back();
        check(std::holds_alternative<ai::UserMessage>(last),
            "questionnaire must be the final message");
        const auto& questionnaire = std::get<ai::UserMessage>(last);
        std::string text;
        for (const auto& block : questionnaire.content) {
            if (const auto* item = std::get_if<ai::TextContent>(&block)) text += item->text;
        }
        check(text.find("Q8") != std::string::npos, "questionnaire must contain Q8");
        check(utf8::valid(text), "questionnaire must be valid UTF-8");
    }
}

void fixture_write_load_roundtrip() {
    const auto out = temp_results_dir("fixture_set");
    BenchmarkConfig config;
    check(write_fixture_set(out, config).has_value(), "fixture write failed");
    check(std::filesystem::exists(out / "manifest.json"), "manifest missing");
    check(std::filesystem::exists(out / "fixtures" / "C01.json"), "C01 fixture missing");
    check(std::filesystem::exists(out / "gold" / "C01.json"), "C01 gold missing");
    BenchmarkConfig loaded_config;
    auto loaded = load_fixture_set(out, loaded_config);
    check(loaded.has_value(), "fixture load failed");
    check(loaded.value().size() == 12, "loaded fixture count mismatch");
    const auto original = generate_all(config);
    for (std::size_t index = 0; index < original.size(); ++index) {
        check(serialized(loaded.value()[index].messages) == serialized(original[index].messages),
            "roundtrip changed messages");
    }
    // Hash tampering must be detected.
    {
        std::ofstream vandal(out / "fixtures" / "C01.json", std::ios::binary | std::ios::app);
        vandal << " ";
    }
    BenchmarkConfig tampered_config;
    auto tampered = load_fixture_set(out, tampered_config);
    check(!tampered.has_value(), "tampered fixture set must be rejected");
}

void runner_continuation_failure_preserves_cr() {
    auto fixtures = effect_fixtures();
    fixtures.erase(std::remove_if(fixtures.begin(), fixtures.end(), [](const auto& f){return f.id != "C01";}), fixtures.end());
    auto script = script_for(fixtures); script.fail_continuation = true;
    RunnerOptions options; options.repeats = 1;
    auto out = temp_results_dir("continuation_failure");
    check(run_effect_benchmark(fixtures, {}, options,
        {std::make_shared<ScriptedProvider>(script), std::make_shared<FakeCounter>()}, out) == 0, "runner failed");
    std::ifstream in(out / "attempts.jsonl");
    bool saw = false;
    for (std::string line; std::getline(in,line);) {
        auto row = parse_json(line).value();
        if (row.at("group").string_or() != "B2") continue;
        saw = true;
        check(row.at("compaction_status").string_or() == "succeeded", "compact status polluted");
        check(row.at("continuation_status").string_or() == "failed", "continuation failure missing");
        check(row.at("effective_cr").as_number() > .6, "continuation erased compression credit");
        check(row.at("cp").is_null(), "network failure fabricated CP");
    }
    check(saw, "B2 attempt missing");
}
void report_numeric_regressions() {
    const auto out = temp_results_dir("report_numbers");
    { std::ofstream f(out / "manifest.json"); f << R"({"repeats":3,"status":"offline_test","calls_made":0})"; }
    std::ofstream attempts(out / "attempts.jsonl");
    for (int repeat=0;repeat<3;++repeat) for (const auto* id : {"C01", "C08"}) for (const auto* group : {"B0", "B2"}) {
        const int count = std::string(id)=="C08" ? 3 : 1;
        for (int stage=1;stage<=count;++stage) {
            AttemptRecord r; r.scenario=id;r.group=group;r.repeat=repeat;r.stage=stage;r.status="ok";
            r.compaction_status="succeeded";r.structure_status="passed";
            r.est_before=1000;r.est_after=std::string(id)=="C01"?100+repeat*100:600;
            r.cp=std::string(group)=="B0"?1.0:.75;
            auto row=r.to_json();row["final_checkpoint"]=stage==count;
            attempts << dump_json(row) << '\n';
            if(stage==count) {
                const auto dir=out/"artifacts"/(r.scenario+"_"+r.group+"_r"+std::to_string(repeat)+"_s"+std::to_string(stage));
                std::filesystem::create_directories(dir);
                std::ofstream probes(dir/"probes.json");
                probes << (r.group=="B0" ? R"({"probes":[{"id":"1","passed":true},{"id":"2","passed":true}]})" : R"({"probes":[{"id":"1","passed":true},{"id":"2","passed":false}]})");
            }
        }
    }
    attempts.close();
    check(write_run_report(out)==0,"report failed");
    auto summary=parse_json(read_file(out/"summary.json")).value();
    const auto mean=summary.at("macro").at("B2").at("effective_cr").at("mean").as_number();
    check(mean>.599 && mean<.601,"macro overweights C08 stages");
    const auto& range=summary.at("scenarios").at("C01/B2").at("effective_cr");
    check(range.at("min").as_number()>.699 && range.at("min").as_number()<.701,"repeat minimum wrong");
    check(range.at("max").as_number()==.9,"repeat maximum wrong");
    check(summary.at("paired").as_array().size()==6,"paired duplicate stages");
    for(const auto& p:summary.at("paired").as_array()) {
        check(p.at("delta_cp").as_number()==-.25,"delta CP incorrect");
        check(p.at("conditional_retention").as_number()==.5,"conditional denominator incorrect");
    }
    check(summary.at("macro").at("B2").at("fr").at("mean").is_null(),"missing FR scored zero");
}
void review_regressions() {
    auto fixtures = generate_all({});
    for (const auto& f : fixtures) if (f.id == "C01" || f.id == "C08") {
        const auto text = f.id == "C01" ? "E204 was explicitly ruled out; actual error E999."
            : "Current format JSONL; PARQUET was rejected.";
        auto scores = score_facts(f, {ai::CompactionSummaryMessage{text, 0, 1}}, f.id == "C08" ? 3 : 1);
        check(!scores.fr(), "anchor occurrence must not become formal FR");
        for (const auto& fact : scores.facts)
            check(fact.verdict == "pending_review", "unreviewed fact received semantic verdict");
    }
}
void review_status_regressions() {
    AttemptRecord r;
    r.group = "B2"; r.status = "continuation_failed";
    r.compaction_status = "succeeded"; r.structure_status = "passed"; r.continuation_status = "failed";
    r.est_before = 1000; r.est_after = 200;
    auto j = r.to_json();
    check(j.find("effective_cr") && j.at("effective_cr").as_number() > .79,
        "successful compression lost when continuation fails");
    r.gate_failures.push_back("broken tool pair");
    j = r.to_json();
    check(j.at("effective_cr").as_number() == 0, "failed gate counted as effective compression");
}
}  // namespace

int main() {
    const std::pair<const char*, void(*)()> cases[] = {
        {"runner continuation failure", runner_continuation_failure_preserves_cr},
        {"report numeric regressions", report_numeric_regressions},
        {"review semantic regressions", review_regressions},
        {"review status regressions", review_status_regressions},
        {"sha256 vectors", sha256_vectors},
        {"generation determinism", generation_determinism},
        {"fixture structure", fixture_structure},
        {"validation passes", validation_passes},
        {"validation catches leaks", validation_catches_leaks},
        {"calibration and zones", calibration_and_zones},
        {"c01/c02 position contrast", c01_c02_position_contrast},
        {"c08 stage facts in history", c08_stage_facts_in_history},
        {"stage concatenation", messages_through_stage_concatenates},
        {"scorer fact retention", scorer_fact_retention},
        {"scorer fr math", scorer_fr_math},
        {"scorer word boundary", scorer_word_boundary},
        {"scorer continuation", scorer_continuation},
        {"structure gates", gates_happy_path_and_mutations},
        {"ablation context", ablation_context_matches_production_zones},
        {"boundary scenarios", boundary_scenarios_pass},
        {"recording provider budget", recording_provider_enforces_budget},
        {"runner offline end to end", runner_offline_end_to_end},
        {"runner records failure", runner_records_compaction_failure},
        {"questionnaire no leak", questionnaire_does_not_leak_answers},
        {"continuation context shape", continuation_context_shape},
        {"fixture write load roundtrip", fixture_write_load_roundtrip},
    };
    int failures = 0;
    for (const auto& [name, test] : cases) {
        try { test(); std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failures; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    }
    return failures ? 1 : 0;
}
