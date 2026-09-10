#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "runi/agent/tool.hpp"
#include "runi/ai/http_provider.hpp"
#include "runi/ai/provider.hpp"
#include "runi/ai/types.hpp"
#include "runi/core/result.hpp"

// Compaction benchmark "compaction_v1": fixed 12-scenario fixture set
// (8 effect scenarios C01..C08 plus 4 boundary scenarios E01..E04), three
// comparison groups (B0 full history, B1 dropped-history ablation, B2 real
// production compaction) and deterministic scoring. See
// docs/COMPACTION_BENCHMARK_PLAN.md for the governing plan; the thresholds
// recorded here are the plan's evaluation window, not production defaults.
namespace runi::benchmark::compaction_v1 {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct BenchmarkConfig {
    // Logical evaluation window W and compaction parameters (plan section 3.2).
    std::uint64_t window{32'768};
    std::uint64_t reserve{8'192};
    std::uint64_t keep{4'096};
    std::uint64_t summary_tokens{2'048};
    double ratio{0.85};
    // Fixed output budget for continuation requests.
    std::uint64_t continuation_max_tokens{1'024};
    // Hard cap on real model requests for one full run (plan section 3.3).
    std::uint64_t max_model_requests{102};
    // Deterministic fixture seed.
    std::uint64_t seed{20'260'910};
    std::string generator_version{"compaction-fixture-gen/1"};

    [[nodiscard]] std::uint64_t threshold() const noexcept;   // H = min(a*W, W-R)
    [[nodiscard]] std::uint64_t input_budget() const noexcept;  // B = W - R
};

// ---------------------------------------------------------------------------
// Fixture model
// ---------------------------------------------------------------------------

struct FactMatch {
    enum class Kind { Exact, AllOf, Semantic };
    Kind kind{Kind::Exact};
    // Exact: exactly one value; AllOf: every value must be present; Semantic:
    // values are keywords used only to extract evidence for human review.
    std::vector<std::string> values;
    // Semantic only: the pre-written criterion the human reviewer applies.
    std::string criteria;
};

struct Fact {
    std::string id;
    // Stage 0 = base messages; stage k>0 = messages of stages[k-1].
    std::size_t source_stage{0};
    std::size_t source_index{0};
    std::string source_text;
    bool critical{false};
    bool history_only{false};
    int weight{1};
    // Checkpoints (C08: 1..3; others: 1) at which the fact is valid.
    std::vector<int> valid_at{1};
    FactMatch match;
};

struct Probe {
    std::string id;
    // One of: exact_fact, constraint, status, next_action.
    std::string kind;
    std::string question;
    // Pass condition: every group must have at least one member present in the
    // answer (word-boundary aware, case-insensitive, slash-normalized).
    std::vector<std::vector<std::string>> required;
    // next_action only: expected tool name and argument fragments.
    std::string expected_tool;
    std::vector<std::string> argument_contains;
};

struct Stage {
    std::vector<ai::AgentMessage> messages;
};

struct Fixture {
    std::string id;      // C01..C08, E01..E04
    std::string kind;    // "effect" or "boundary"
    std::string title;
    std::string system_prompt;
    std::vector<ai::ToolSpec> tools;
    std::vector<ai::AgentMessage> messages;
    // C08 only: two fixed progress appends after the 1st/2nd compaction.
    std::vector<Stage> stages;
    std::vector<Fact> facts;
    std::vector<Probe> probes;
    std::string notes;

    [[nodiscard]] std::vector<agent::ToolPtr> tool_handles() const;
    [[nodiscard]] int checkpoint_count() const;  // 1, or stages+1 for C08
};

// ---------------------------------------------------------------------------
// SHA-256
// ---------------------------------------------------------------------------

[[nodiscard]] std::string sha256_hex(std::string_view bytes);

// ---------------------------------------------------------------------------
// Generation, persistence, validation
// ---------------------------------------------------------------------------

// All messages the benchmark feeds into a session for the given stage
// (stage 0 = base; stage k>0 = base + first k appends).
[[nodiscard]] std::vector<ai::AgentMessage> messages_through_stage(
    const Fixture& fixture, std::size_t stage);

[[nodiscard]] std::vector<Fixture> generate_all(const BenchmarkConfig& config);

// Writes fixtures/<id>.json, gold/<id>.json and manifest.json under root.
[[nodiscard]] Result<void> write_fixture_set(
    const std::filesystem::path& root, const BenchmarkConfig& config);

// Loads and hash-verifies the frozen fixture set.
[[nodiscard]] Result<std::vector<Fixture>> load_fixture_set(
    const std::filesystem::path& root, BenchmarkConfig& config);

struct ValidationReport {
    std::vector<std::string> problems;
    [[nodiscard]] bool ok() const noexcept { return problems.empty(); }
};

// Structural, calibration and leak checks for one fixture (plan sections 2.1,
// 2.2, 5.1 step 2). Recent-zone facts must live in the history zone of the
// actual split_zones() result, and history-only fact values must not leak into
// the recent zone, the newest user message, the system prompt or any probe.
[[nodiscard]] ValidationReport validate_fixture(
    const Fixture& fixture, const BenchmarkConfig& config);

[[nodiscard]] ValidationReport validate_set(
    const std::vector<Fixture>& fixtures, const BenchmarkConfig& config);

// ---------------------------------------------------------------------------
// B1 ablation context (production split + fragments, no summary)
// ---------------------------------------------------------------------------

// Same zone split, verbatim user fragments and recent protection as a B2
// compaction, but the compressible history is dropped without a summary.
[[nodiscard]] std::vector<ai::AgentMessage> build_ablation_context(
    const std::vector<ai::AgentMessage>& active, const BenchmarkConfig& config);

// ---------------------------------------------------------------------------
// Scoring
// ---------------------------------------------------------------------------

struct FactScore {
    std::string id;
    bool critical{false};
    bool history_only{false};
    int weight{1};
    // All semantic verdicts require review, including exact anchors and revisions.
    bool anchor_found{false};
    std::string verdict;
    // Zones where the fact was found: summary / user_fragment / retained.
    std::vector<std::string> sources;
    // For pending_review facts: extracted evidence sentences (human review).
    std::vector<std::string> evidence;
};

struct FactScores {
    std::vector<FactScore> facts;
    // Diagnostic anchor coverage only; NOT semantic fact retention.
    std::uint64_t machine_weight{0};
    std::uint64_t machine_retained_weight{0};
    std::uint64_t machine_critical_total{0};
    std::uint64_t machine_critical_retained{0};
    std::uint64_t machine_history_weight{0};
    std::uint64_t machine_history_retained{0};
    // All facts awaiting human review; formal FR/KFR/HFR remain unavailable.
    std::uint64_t pending_weight{0};
    std::uint64_t pending_critical_total{0};
    std::uint64_t pending_history_weight{0};

    [[nodiscard]] std::optional<double> fr() const;
    [[nodiscard]] std::optional<double> kfr() const;
    [[nodiscard]] std::optional<double> hfr() const;
};

[[nodiscard]] FactScores score_facts(
    const Fixture& fixture,
    const std::vector<ai::AgentMessage>& final_context,
    int checkpoint);

struct ProbeScore {
    std::string id;
    bool passed{false};
    std::string reason;
    std::string answer;
};

struct ContinuationScores {
    std::vector<ProbeScore> probes;
    // "ok", "parse_failure", "truncated", "missing_answer".
    std::string status{"ok"};
    [[nodiscard]] std::size_t passed() const;
    [[nodiscard]] double cp() const;  // passed / probes
};

// model_output is the text content of the model's continuation reply.
[[nodiscard]] ContinuationScores score_continuation(
    const Fixture& fixture, const std::string& model_output);

// ---------------------------------------------------------------------------
// Structure gates (plan section 4.4)
// ---------------------------------------------------------------------------

struct GateReport {
    std::vector<std::string> failures;
    [[nodiscard]] bool ok() const noexcept { return failures.empty(); }
};

// before/after: active messages around one compaction. final_request: the
// provider-visible request JSON (anthropic_messages_request output) built from
// the post-compaction context.
[[nodiscard]] GateReport check_structure_gates(
    const Fixture& fixture,
    const std::vector<ai::AgentMessage>& before,
    const std::vector<ai::AgentMessage>& after,
    const BenchmarkConfig& config,
    const JsonValue& final_request);

// Tool pairing inside an actual provider request: every tool_use has exactly
// one tool_result in the immediately following user message, none duplicated.
[[nodiscard]] std::vector<std::string> check_request_tool_pairs(const JsonValue& request);

// ---------------------------------------------------------------------------
// Continuation request assembly
// ---------------------------------------------------------------------------

[[nodiscard]] std::string continuation_questionnaire(const Fixture& fixture);

// Frozen final context + the questionnaire as one provider request context.
[[nodiscard]] ai::Context build_continuation_context(
    const Fixture& fixture,
    const std::vector<ai::AgentMessage>& final_messages);

// ---------------------------------------------------------------------------
// Boundary scenarios (E01..E04, offline, scripted provider)
// ---------------------------------------------------------------------------

struct BoundaryResult {
    std::string id;
    bool passed{false};
    std::vector<std::string> assertions;  // human-readable sub-assertions
    std::vector<std::string> failures;
};

[[nodiscard]] std::vector<BoundaryResult> run_boundary_scenarios(
    const std::vector<Fixture>& fixtures, const BenchmarkConfig& config);

[[nodiscard]] JsonValue boundary_results_to_json(const std::vector<BoundaryResult>& results);

// ---------------------------------------------------------------------------
// Online runner
// ---------------------------------------------------------------------------

// Counts real input tokens of a provider request body through the official
// counting endpoint. The body is an anthropic_messages_request result minus
// the max_tokens/stream configuration keys.
class ITokenCounter {
public:
    virtual ~ITokenCounter() = default;
    [[nodiscard]] virtual Result<std::uint64_t> count(const JsonValue& request) = 0;
};

// Official Anthropic-protocol count_tokens HTTP client.
class HttpTokenCounter final : public ITokenCounter {
public:
    HttpTokenCounter(std::string base_url, std::string api_key, std::string model_id);
    [[nodiscard]] Result<std::uint64_t> count(const JsonValue& request) override;

private:
    std::string url_;
    std::string api_key_;
    std::string model_id_;
};

// One captured model call.
struct ProviderCall {
    ai::ModelDescriptor model;
    ai::Context context;
    bool succeeded{false};
    std::string response_text;
    ai::StopReason stop_reason{ai::StopReason::Pending};
    ai::Usage usage;
    std::uint64_t latency_ms{0};
    std::string error_code;
    std::string error_message;
};

// Decorator around any provider that records every call and enforces a hard
// cap on real model requests. The wrapped provider is called unmodified.
class RecordingProvider final : public ai::IModelProvider {
public:
    RecordingProvider(std::shared_ptr<ai::IModelProvider> inner, std::uint64_t max_calls);

    [[nodiscard]] std::string_view id() const noexcept override;
    [[nodiscard]] Result<ai::AssistantMessage> stream(
        const ai::ModelDescriptor& model,
        const ai::Context& context,
        const ai::StreamOptions& options,
        const ai::AssistantDeltaSink& sink,
        std::stop_token stop_token) override;

    [[nodiscard]] std::vector<ProviderCall> calls() const;
    [[nodiscard]] std::uint64_t calls_made() const noexcept;

private:
    std::shared_ptr<ai::IModelProvider> inner_;
    std::uint64_t max_calls_;
    std::vector<ProviderCall> calls_;
    mutable std::mutex mutex_;
};

struct AttemptRecord {
    std::string scenario;
    std::string group;  // B0 / B1 / B2
    int repeat{0};
    int stage{0};       // 1-based checkpoint; 1 for non-C08

    // "ok", "compaction_failed", "continuation_failed", "skipped_dependency",
    // "budget_exceeded".
    std::string status;
    std::string compaction_status{"not_applicable"};
    std::string structure_status{"not_checked"};
    std::string continuation_status{"not_attempted"};

    std::optional<std::uint64_t> est_before;    // estimator, full input
    std::optional<std::uint64_t> est_after;
    std::optional<std::uint64_t> real_before;   // official count_tokens
    std::optional<std::uint64_t> real_after;
    std::optional<std::uint64_t> bytes_before;  // serialized system+messages+tools
    std::optional<std::uint64_t> bytes_after;
    std::optional<std::uint64_t> est_summary_input;
    std::optional<std::uint64_t> est_history_before;
    std::string summary;
    std::optional<double> fr, kfr, hfr;
    std::optional<double> cp;
    std::optional<double> cp_automatic;
    std::vector<std::string> gate_failures;
    std::string error_code;
    std::string error_message;
    std::optional<ai::Usage> summary_usage;
    std::optional<ai::Usage> continuation_usage;
    std::uint64_t summary_latency_ms{0};
    std::uint64_t continuation_latency_ms{0};

    [[nodiscard]] JsonValue to_json() const;
};

struct RunnerOptions {
    std::uint64_t actual_context_window{128'000};
    std::vector<std::string> scenarios;  // empty = all effect scenarios
    int repeats{3};
    std::string run_id;                  // results/<run_id>
    std::string code_version;            // git head + diff hash, for manifest
    std::string model_label;
    std::string provider_label;
    std::string protocol_label;
};

struct RunnerDependencies {
    std::shared_ptr<ai::IModelProvider> provider;  // real model provider
    std::shared_ptr<ITokenCounter> counter;        // official token counting
};

// Executes the effect benchmark: for each scenario and repeat, runs B0/B1/B2
// in a rotated preset order, writes attempts.jsonl, artifacts/ and
// run_manifest.json into out_dir. Returns process exit code.
int run_effect_benchmark(
    const std::vector<Fixture>& fixtures,
    const BenchmarkConfig& config,
    const RunnerOptions& options,
    const RunnerDependencies& deps,
    const std::filesystem::path& out_dir);

// Aggregates attempts.jsonl into results/<run>/report.md (mechanical tables).
int write_run_report(const std::filesystem::path& run_dir);

}  // namespace runi::benchmark::compaction_v1
