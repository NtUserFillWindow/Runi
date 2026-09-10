#include "runi/benchmark/compaction_benchmark.hpp"
#include "runi/core/json_codec.hpp"
#include <algorithm>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <set>

namespace runi::benchmark::compaction_v1 {
namespace {
JsonValue load(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("missing report input: " + p.filename().string());
    auto parsed = parse_json(std::string(std::istreambuf_iterator<char>(in), {}));
    if (!parsed) throw std::runtime_error("invalid report JSON");
    return parsed.value();
}
void save(const std::filesystem::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
    if (!out) throw std::runtime_error("cannot write report");
}
JsonValue value(const JsonValue& row, const std::string& key) {
    const auto* v = row.find(key);
    return v ? *v : JsonValue(nullptr);
}
std::string number(const JsonValue& v) {
    if (!v.is_number()) return "N/A";
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << v.as_number();
    return out.str();
}
// Missing observations never disappear from a denominator. Partial ranges
// are diagnostic; the official mean is absent until every repeat is scored.
JsonValue stats(const std::vector<JsonValue>& values) {
    std::vector<double> known;
    for (const auto& v : values) if (v.is_number()) known.push_back(v.as_number());
    JsonValue result = JsonValue::Object{{"attempts", values.size()}, {"scored", known.size()},
        {"mean", nullptr}, {"min", nullptr}, {"max", nullptr}};
    if (!known.empty()) {
        result["min"] = *std::min_element(known.begin(), known.end());
        result["max"] = *std::max_element(known.begin(), known.end());
        if (known.size() == values.size())
            result["mean"] = std::accumulate(known.begin(), known.end(), 0.0) / static_cast<double>(known.size());
    }
    return result;
}
std::string artifact_name(const JsonValue& row) {
    return row.at("scenario").as_string() + "_" + row.at("group").as_string() + "_r" +
        std::to_string(row.at("repeat").integer_or()) + "_s" + std::to_string(row.at("stage").integer_or());
}
JsonValue conditional(const std::filesystem::path& dir, const JsonValue& b0, const JsonValue& b2) {
    if (!value(b0, "cp").is_number() || !value(b2, "cp").is_number()) return nullptr;
    const auto p0 = dir / "artifacts" / artifact_name(b0) / "probes.json";
    const auto p2 = dir / "artifacts" / artifact_name(b2) / "probes.json";
    if (!std::filesystem::exists(p0) || !std::filesystem::exists(p2)) return nullptr;
    const auto a = load(p0), b = load(p2);
    std::map<std::string, bool> answers;
    for (const auto& p : b.at("probes").as_array()) answers.emplace(p.at("id").as_string(), p.at("passed").bool_or());
    std::size_t total = 0, kept = 0;
    for (const auto& p : a.at("probes").as_array()) if (p.at("passed").bool_or()) {
        ++total;
        const auto i = answers.find(p.at("id").as_string());
        if (i == answers.end()) return nullptr;
        if (i->second) ++kept;
    }
    return total ? JsonValue(static_cast<double>(kept) / static_cast<double>(total)) : JsonValue(nullptr);
}
}

int write_run_report(const std::filesystem::path& dir) {
    try {
        const auto manifest = load(dir / "manifest.json");
        std::ifstream in(dir / "attempts.jsonl");
        if (!in) return 2;
        JsonValue::Array rows, paired, stages;
        std::map<std::string, std::vector<JsonValue>> cases;
        std::map<std::string, std::map<std::string, JsonValue>> pairs;
        std::size_t b2_count = 0, b2_ok = 0;
        for (std::string line; std::getline(in, line);) {
            if (line.empty()) continue;
            auto parsed = parse_json(line);
            if (!parsed) return 2;
            auto row = parsed.value();
            const auto group = row.at("group").as_string();
            const bool valid = group != "B2" ||
                (value(row, "compaction_status").string_or() == "succeeded" &&
                 value(row, "structure_status").string_or() == "passed" && row.at("gate_failures").as_array().empty());
            // Recompute instead of trusting a stale effective_cr from old runs.
            row["raw_cr"] = nullptr;
            if (value(row, "est_before").is_number() && row.at("est_before").as_number() > 0 && value(row, "est_after").is_number())
                row["raw_cr"] = 1.0 - row.at("est_after").as_number() / row.at("est_before").as_number();
            row["effective_cr"] = valid ? row.at("raw_cr") : JsonValue(0.0);
            row["real_cr"] = nullptr;
            if (value(row, "real_before").is_number() && row.at("real_before").as_number() > 0 && value(row, "real_after").is_number())
                row["real_cr"] = 1.0 - row.at("real_after").as_number() / row.at("real_before").as_number();
            row["effective_real_cr"] = valid || row.at("real_cr").is_null() ? row.at("real_cr") : JsonValue(0.0);
            // Legacy files contain anchor-subset FR: never relabel as reviewed.
            if (!row.find("compaction_status")) for (const auto* m : {"fr", "kfr", "hfr", "cp"}) row[m] = nullptr;
            if (group == "B2") { ++b2_count; if (valid) ++b2_ok; }
            if (row.at("scenario").string_or() == "C08") stages.push_back(row);
            rows.push_back(row);
            if (!value(row, "final_checkpoint").bool_or()) continue;
            cases[row.at("scenario").as_string() + "/" + group].push_back(row);
            const auto key = row.at("scenario").as_string() + "/" + std::to_string(row.at("repeat").integer_or());
            if (!pairs[key].emplace(group, row).second) throw std::runtime_error("duplicate final checkpoint");
        }
        for (const auto& [key, groups] : pairs) {
            const auto b0 = groups.find("B0"), b2 = groups.find("B2");
            JsonValue delta = nullptr, kept = nullptr;
            if (b0 != groups.end() && b2 != groups.end()) {
                const auto a = value(b0->second, "cp"), b = value(b2->second, "cp");
                if (a.is_number() && b.is_number()) delta = b.as_number() - a.as_number();
                kept = conditional(dir, b0->second, b2->second);
            }
            paired.push_back(JsonValue::Object{{"scenario_repeat", key}, {"delta_cp", delta}, {"conditional_retention", kept}});
        }
        JsonValue::Object per_case, macro;
        const std::vector<std::string> metrics{"effective_cr", "effective_real_cr", "fr", "kfr", "hfr", "cp", "cp_automatic"};
        for (const auto& [key, observations] : cases) {
            JsonValue::Object entry;
            for (const auto& metric : metrics) {
                std::vector<JsonValue> values;
                for (const auto& row : observations) values.push_back(value(row, metric));
                entry[metric] = stats(values);
            }
            per_case[key] = entry;
        }
        for (const auto* group : {"B0", "B1", "B2"}) {
            JsonValue::Object entry;
            for (const auto& metric : metrics) {
                std::vector<JsonValue> means;
                for (const auto& [key, result] : per_case) if (key.ends_with(std::string("/") + group))
                    means.push_back(result.at(metric).at("mean"));
                entry[metric] = stats(means);
            }
            macro[group] = entry;
        }
        JsonValue::Object paired_cases, paired_macro;
        std::map<std::string, std::vector<JsonValue>> paired_by_case;
        for (const auto& p : paired) {
            const auto key = p.at("scenario_repeat").as_string();
            paired_by_case[key.substr(0, key.find('/'))].push_back(p);
        }
        for (const auto* metric : {"delta_cp", "conditional_retention"}) {
            std::vector<JsonValue> means;
            for (const auto& [id, observations] : paired_by_case) {
                std::vector<JsonValue> values;
                for (const auto& p : observations) values.push_back(p.at(metric));
                if (!paired_cases.contains(id)) paired_cases[id] = JsonValue::Object{};
                paired_cases[id][metric] = stats(values);
                means.push_back(paired_cases[id].at(metric).at("mean"));
            }
            paired_macro[metric] = stats(means);
        }
        JsonValue::Array drift;
        std::map<std::string, std::map<std::int64_t, JsonValue>> trajectories;
        for (const auto& r : stages) trajectories[r.at("group").as_string()+"/"+std::to_string(r.at("repeat").integer_or())][r.at("stage").integer_or()] = r;
        for (const auto& [key, points] : trajectories) {
            JsonValue::Object changes{{"group_repeat", key}};
            for (const auto* metric : {"fr", "kfr", "hfr"}) {
                JsonValue delta = nullptr;
                if (points.contains(1) && points.contains(3)) {
                    const auto a = value(points.at(1), metric), b = value(points.at(3), metric);
                    if (a.is_number() && b.is_number()) delta = b.as_number()-a.as_number();
                }
                changes[std::string(metric)+"_change"] = delta;
            }
            drift.push_back(changes);
        }
        bool complete = cases.size() == 24 && value(manifest, "repeats").integer_or() == 3;
        for (const auto& [key, observations] : cases) {
            std::set<std::int64_t> repeats;
            for (const auto& row : observations) repeats.insert(row.at("repeat").integer_or());
            complete = complete && repeats == std::set<std::int64_t>{0, 1, 2};
        }
        JsonValue::Object acceptance;
        const auto threshold = [&](const JsonValue& n, double minimum) {
            return !n.is_number() ? "pending" : n.as_number() < minimum ? "fail" : complete ? "pass" : "pending";
        };
        acceptance["coverage"] = complete ? "pass" : "pending";
        acceptance["structure_and_compaction"] = b2_count != b2_ok ? "fail" : complete && b2_count == 30 ? "pass" : "pending";
        acceptance["estimated_cr"] = threshold(macro.at("B2").at("effective_cr").at("mean"), .60);
        acceptance["real_cr"] = threshold(macro.at("B2").at("effective_real_cr").at("mean"), .60);
        for (const auto* id : {"C01/B2", "C02/B2"}) {
            const auto it = per_case.find(id);
            acceptance[std::string(id) + "_cr"] = it == per_case.end() ? "pending" : threshold(it->second.at("effective_cr").at("mean"), .70);
        }
        acceptance["fr"] = threshold(macro.at("B2").at("fr").at("mean"), .95);
        acceptance["cp"] = threshold(macro.at("B2").at("cp").at("mean"), .90);
        acceptance["delta_cp"] = threshold(paired_macro.at("delta_cp").at("mean"), -.05);
        // Critical facts, drift and boundary evidence require their individual
        // reviewed artifacts. Absence of review is never a successful gate.
        acceptance["critical_facts_and_probes"] = "pending";
        std::string drift_status = complete ? "pass" : "pending";
        for (const auto& change : drift) if (change.at("group_repeat").as_string().starts_with("B2/")) {
            const auto& delta = change.at("fr_change");
            if (!delta.is_number() && drift_status != "fail") drift_status = "pending";
            if (delta.is_number() && delta.as_number() < -.05) drift_status = "fail";
        }
        acceptance["c08_drift"] = drift_status;
        acceptance["offline_boundary_evidence"] = "pending";
        acceptance["overall"] = "pending";
        for (const auto& [key, v] : acceptance) if (v.string_or() == "fail") { acceptance["overall"] = "fail"; break; }
        JsonValue summary = JsonValue::Object{{"schema_version", 2}, {"scenarios", per_case}, {"macro", macro},
            {"paired", paired}, {"paired_scenarios", paired_cases}, {"paired_macro", paired_macro},
            {"c08_checkpoints", stages}, {"c08_drift", drift}, {"acceptance", acceptance}, {"attempts", rows}};
        std::ostringstream out;
        out << "# 压缩 Benchmark 结果\n\n状态：" << value(manifest, "status").string_or()
            << "；模型：" << value(manifest, "model").string_or() << "；请求数：" << value(manifest, "calls_made").integer_or()
            << "。\n\nFR/KFR/HFR 为正式语义指标，未复核时 N/A。锚点命中仅作为证据，不是事实保留。"
            << "CP 遇到非规范回答待复核；cp_automatic 仅为诊断。所有失败保留分母。\n\n";
        if (const auto* error = manifest.find("error")) out << "阻塞原因：" << error->string_or() << "\n\n";
        out << "|场景/组|重复|阶段|压缩状态|结构状态|续接状态|原始估算 CR|有效估算 CR|错误代码|\n|---|---:|---:|---|---|---|---:|---:|---|\n";
        for (const auto& r : rows) out << "|" << r.at("scenario").as_string() << "/" << r.at("group").as_string()
            << "|" << r.at("repeat").integer_or() << "|" << r.at("stage").integer_or()
            << "|" << value(r,"compaction_status").string_or("unknown")
            << "|" << value(r,"structure_status").string_or("unknown")
            << "|" << value(r,"continuation_status").string_or("unknown")
            << "|" << number(value(r,"raw_cr")) << "|" << number(value(r,"effective_cr"))
            << "|" << value(r,"error_code").string_or() << "|\n";
        out << "\n";
        out << "|场景/组|指标|均值|最差/最小|最大|已评分/尝试|\n|---|---|---:|---:|---:|---:|\n";
        for (const auto& [key, entry] : per_case) for (const auto& m : metrics) {
            const auto& st = entry.at(m);
            out << "|" << key << "|" << m << "|" << number(st.at("mean")) << "|" << number(st.at("min"))
                << "|" << number(st.at("max")) << "|" << st.at("scored").integer_or() << "/" << st.at("attempts").integer_or() << "|\n";
        }
        out << "\n场景等权宏平均（C08 只取最终检查点；当前覆盖范围见验收项）：\n\n|组|指标|宏平均|\n|---|---|---:|\n";
        for (const auto& [group, entry] : macro) for (const auto& m : metrics)
            out << "|" << group << "|" << m << "|" << number(entry.at(m).at("mean")) << "|\n";
        out << "\n同场景同重复配对（ΔCP 为比例差，乘 100 即百分点）：\n\n|配对|ΔCP|条件保持率|\n|---|---:|---:|\n";
        for (const auto& p : paired) out << "|" << p.at("scenario_repeat").as_string() << "|" << number(p.at("delta_cp")) << "|" << number(p.at("conditional_retention")) << "|\n";
        out << "\n配对场景宏平均 ΔCP：" << number(paired_macro.at("delta_cp").at("mean"))
            << "；条件保持率：" << number(paired_macro.at("conditional_retention").at("mean")) << "。\n";
        out << "\nC08 三阶段曲线：\n\n|组|重复|阶段|原始估算 CR|有效估算 CR|FR|KFR|HFR|\n|---|---:|---:|---:|---:|---:|---:|---:|\n";
        for (const auto& r : stages) out << "|" << r.at("group").as_string() << "|" << r.at("repeat").integer_or() << "|" << r.at("stage").integer_or() << "|" << number(value(r,"raw_cr")) << "|" << number(value(r,"effective_cr")) << "|" << number(value(r,"fr")) << "|" << number(value(r,"kfr")) << "|" << number(value(r,"hfr")) << "|\n";
        out << "\nC08 第三次减第一次的保留率变化（含各阶段修订后的事实集合，逐事实证据需联合复核）：\n\n|组/重复|FR 变化|KFR 变化|HFR 变化|\n|---|---:|---:|---:|\n";
        for (const auto& change : drift) out << "|" << change.at("group_repeat").as_string() << "|" << number(change.at("fr_change")) << "|" << number(change.at("kfr_change")) << "|" << number(change.at("hfr_change")) << "|\n";
        out << "\n验收：\n\n|项目|结论|\n|---|---|\n";
        for (const auto& [key, v] : acceptance) out << "|" << key << "|" << v.string_or() << "|\n";
        out << "\nsummary.json 保留全部检查点及独立状态；artifacts 保留请求、摘要、事实证据和逐题回答。估算 token、真实 token 与序列化字节分别记录，不可互换。\n";
        save(dir / "summary.json", dump_json(summary));
        save(dir / "report.md", out.str());
        return 0;
    } catch (const std::exception&) { return 2; }
}
} // namespace runi::benchmark::compaction_v1
