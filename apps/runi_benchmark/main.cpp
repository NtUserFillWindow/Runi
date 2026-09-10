#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "runi/ai/http_provider.hpp"
#include "runi/benchmark/compaction_benchmark.hpp"
#include "runi/cli/startup_config.hpp"
#include "runi/core/json_codec.hpp"

// CLI entry point for the compaction_v1 benchmark. The five subcommands map
// one to one onto the benchmark library: fixture freezing (fixtures), frozen
// set verification (validate), offline boundary scenarios (boundary), the
// online effect run (run) and report aggregation (report). See
// docs/COMPACTION_BENCHMARK_PLAN.md section 6 for the artifact layout.
namespace {

namespace fs = std::filesystem;
namespace ai = runi::ai;
namespace compaction = runi::benchmark::compaction_v1;

void print_usage(std::ostream& out) {
    out << R"(runi_compaction_benchmark - compaction_v1 benchmark tool

Usage:
  runi_compaction_benchmark <command> [options]

Commands:
  fixtures <root>                    Write the frozen 12-scenario fixture set under <root>
                                     (manifest.json, fixtures/, gold/); refuses to overwrite
  validate <root>                    Load and hash-verify the fixture set, then validate it
  boundary <root>                    Run offline boundary scenarios E01-E04 (built-in scripted
                                     provider, no network) and print the results as JSON
  run <root> --out <dir> [options]   Run the online effect benchmark (C01..C08) against a real
                                     model; writes manifest.json, attempts.jsonl, artifacts/
                                     and report.md under <dir>
  report <run_dir>                   Aggregate a finished run's attempts.jsonl into report.md

Options for run:
  --out <dir>                        Required output directory for this run
  --scenarios <C01,C03,...>          Effect scenarios to run (default: all)
  --repeats <n>                      Repeats per scenario, 1-3 (default: 3)
  --run-id <id>                      Run id for the manifest (default: --out directory name)
  --code-version <v>                 Code version for the manifest (default: git HEAD)
  --provider <name>                  Provider (default: RUNI_PROVIDER, .env, then google)
  --model <id>                       Model id (default: RUNI_MODEL or provider default)
  --api-key <key>                    API key (default: RUNI_API_KEY, .env, provider variable)
  --base-url <url>                   Base URL override

  --help, -h                         Show this help

Provider settings for run resolve like the runi CLI (.env upward from the working
directory, then RUNI_* variables, then provider defaults). Online runs require an
Anthropic-protocol provider: token counting uses the count_tokens endpoint.
)";
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string read_file(const fs::path& path) {
    std::error_code error;
    if (!fs::is_regular_file(path, error) || error) return {};
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    return std::string{std::istreambuf_iterator<char>(input), {}};
}

std::vector<std::string> comma_list(std::string_view value) {
    std::vector<std::string> result;
    std::size_t start = 0;
    while (start <= value.size()) {
        const auto comma = value.find(',', start);
        auto item = std::string(value.substr(start, comma == std::string_view::npos ? value.size() - start : comma - start));
        item.erase(0, item.find_first_not_of(" \t"));
        const auto end = item.find_last_not_of(" \t");
        if (end != std::string::npos) item.erase(end + 1);
        if (!item.empty()) result.push_back(std::move(item));
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return result;
}

std::optional<int> parse_count(std::string_view value) {
    if (value.empty()) return std::nullopt;
    int result = 0;
    for (const char character : value) {
        if (character < '0' || character > '9') return std::nullopt;
        if (result > 100) return std::nullopt;
        result = result * 10 + (character - '0');
    }
    return result;
}

std::string join(const std::vector<std::string>& values, std::string_view separator) {
    std::string result;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index > 0) result.append(separator);
        result += values[index];
    }
    return result;
}

// Pure file-IO git version lookup (no git binary, no network): .git/HEAD is
// either a commit hash or "ref: refs/heads/<branch>", in which case the ref
// file holds the hash. Anything unreadable degrades to "unknown".
std::string git_head_version(const fs::path& start) {
    auto directory = start;
    std::error_code error;
    for (;;) {
        const auto head_file = directory / ".git" / "HEAD";
        if (fs::is_regular_file(head_file, error) && !error) {
            const auto head = trim(read_file(head_file));
            if (head.empty()) return "unknown";
            if (head.starts_with("ref: ")) {
                const auto reference = trim(read_file(directory / ".git" / head.substr(5)));
                return reference.empty() ? "unknown" : reference;
            }
            return head;
        }
        const auto parent = directory.parent_path();
        if (parent == directory || parent.empty()) return "unknown";
        directory = parent;
    }
}

std::string default_run_id(const fs::path& out_dir) {
    const auto usable = [](const std::string& name) {
        return !name.empty() && name != "." && name != "..";
    };
    const auto normalized = out_dir.lexically_normal();
    auto name = normalized.filename().string();
    if (!usable(name)) name = normalized.parent_path().filename().string();
    if (!usable(name)) name = "run";
    return name;
}

// run_effect_benchmark explains non-zero exits through out/runner_error.txt
// (internal error, e.g. the run directory already exists) or the manifest
// "error" field (blocked preflight); surface whichever exists.
void explain_run_failure(const fs::path& out_dir) {
    const auto runner_error = trim(read_file(out_dir / "runner_error.txt"));
    if (!runner_error.empty()) {
        std::cerr << "Error: " << runner_error << '\n';
        return;
    }
    if (auto manifest = runi::parse_json(read_file(out_dir / "manifest.json"))) {
        if (const auto* error = manifest.value().find("error"))
            std::cerr << "Error: " << error->string_or() << '\n';
    }
}

// ---------------------------------------------------------------------------
// Argument parsing
// ---------------------------------------------------------------------------

enum class Command { Fixtures, Validate, Boundary, Run, Report };

struct ParsedArgs {
    bool help{false};
    std::optional<std::string> positional;
    std::optional<fs::path> out;
    std::vector<std::string> scenarios;
    int repeats{3};
    std::optional<std::string> run_id;
    std::optional<std::string> code_version;
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> api_key;
    std::optional<std::string> base_url;
    std::vector<std::string> errors;
};

ParsedArgs parse_args(Command command, int argc, char** argv) {
    ParsedArgs result;
    const bool is_run = command == Command::Run;
    const auto require_value = [&](int& index, std::string_view option) -> std::optional<std::string> {
        if (index + 1 >= argc) {
            result.errors.push_back(std::string(option) + " requires a value");
            return std::nullopt;
        }
        return std::string(argv[++index]);
    };
    const auto reject = [&](std::string_view option) {
        result.errors.push_back("--" + std::string(option) + " is only valid for the run command");
    };
    for (int index = 2; index < argc; ++index) {
        const std::string argument(argv[index]);
        if (argument == "--help" || argument == "-h") result.help = true;
        else if (argument == "--out") {
            if (!is_run) reject("out");
            else if (auto value = require_value(index, argument)) result.out = fs::path(*value);
        } else if (argument == "--scenarios") {
            if (!is_run) reject("scenarios");
            else if (auto value = require_value(index, argument)) result.scenarios = comma_list(*value);
        } else if (argument == "--repeats") {
            if (!is_run) reject("repeats");
            else if (auto value = require_value(index, argument)) {
                if (const auto parsed = parse_count(*value)) {
                    if (*parsed >= 1 && *parsed <= 3) result.repeats = *parsed;
                    else result.errors.push_back("--repeats must be between 1 and 3");
                } else {
                    result.errors.push_back("--repeats must be an integer between 1 and 3");
                }
            }
        } else if (argument == "--run-id") {
            if (!is_run) reject("run-id");
            else if (auto value = require_value(index, argument)) result.run_id = *value;
        } else if (argument == "--code-version") {
            if (!is_run) reject("code-version");
            else if (auto value = require_value(index, argument)) result.code_version = *value;
        } else if (argument == "--provider") {
            if (!is_run) reject("provider");
            else if (auto value = require_value(index, argument)) result.provider = *value;
        } else if (argument == "--model") {
            if (!is_run) reject("model");
            else if (auto value = require_value(index, argument)) result.model = *value;
        } else if (argument == "--api-key") {
            if (!is_run) reject("api-key");
            else if (auto value = require_value(index, argument)) result.api_key = *value;
        } else if (argument == "--base-url") {
            if (!is_run) reject("base-url");
            else if (auto value = require_value(index, argument)) result.base_url = *value;
        } else if (argument.starts_with('-')) {
            result.errors.push_back("Unknown option: " + argument);
        } else if (!result.positional) {
            result.positional = argument;
        } else {
            result.errors.push_back("Unexpected argument: " + argument);
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Command handlers
// ---------------------------------------------------------------------------

int command_fixtures(const fs::path& root) {
    std::error_code error;
    if (fs::exists(root / "manifest.json", error)) {
        std::cerr << "Error: fixture set already exists: " << (root / "manifest.json").string()
                  << " (a frozen fixture set is never overwritten; move it away or pick another root)\n";
        return EXIT_FAILURE;
    }
    const auto written = compaction::write_fixture_set(root, compaction::BenchmarkConfig{});
    if (!written) {
        std::cerr << "Error: cannot write fixture set: " << written.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << (root / "manifest.json").string() << '\n';
    if (auto manifest = runi::parse_json(read_file(root / "manifest.json"))) {
        if (const auto* files = manifest.value().find("files"); files && files->is_array()) {
            for (const auto& entry : files->as_array()) {
                const auto id = entry.at("id").string_or();
                std::cout << (root / "fixtures" / (id + ".json")).string() << '\n';
                std::cout << (root / "gold" / (id + ".json")).string() << '\n';
            }
        }
    }
    return EXIT_SUCCESS;
}

int command_validate(const fs::path& root) {
    compaction::BenchmarkConfig config;
    const auto loaded = compaction::load_fixture_set(root, config);
    if (!loaded) {
        std::cerr << "Error: cannot load fixture set: " << loaded.error().message << '\n';
        return EXIT_FAILURE;
    }
    const auto report = compaction::validate_set(loaded.value(), config);
    if (!report.ok()) {
        for (const auto& problem : report.problems) std::cerr << problem << '\n';
        std::cerr << "Error: " << report.problems.size() << " fixture validation problem(s) in "
                  << root.string() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << loaded.value().size() << " fixtures valid\n";
    return EXIT_SUCCESS;
}

int command_boundary(const fs::path& root) {
    compaction::BenchmarkConfig config;
    const auto loaded = compaction::load_fixture_set(root, config);
    if (!loaded) {
        std::cerr << "Error: cannot load fixture set: " << loaded.error().message << '\n';
        return EXIT_FAILURE;
    }
    const auto results = compaction::run_boundary_scenarios(loaded.value(), config);
    std::cout << runi::dump_json(compaction::boundary_results_to_json(results)) << '\n';
    auto all_passed = true;
    for (const auto& result : results) {
        if (result.passed) {
            std::cout << result.id << ": pass\n";
            continue;
        }
        all_passed = false;
        std::cout << result.id << ": fail\n";
        for (const auto& failure : result.failures) std::cout << "  - " << failure << '\n';
    }
    return all_passed ? EXIT_SUCCESS : EXIT_FAILURE;
}

int command_run(const fs::path& root, const ParsedArgs& args) {
    compaction::BenchmarkConfig config;
    const auto loaded = compaction::load_fixture_set(root, config);
    if (!loaded) {
        std::cerr << "Error: cannot load fixture set: " << loaded.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::vector<std::string> available;
    for (const auto& fixture : loaded.value())
        if (fixture.kind == "effect") available.push_back(fixture.id);
    for (const auto& scenario : args.scenarios) {
        if (std::find(available.begin(), available.end(), scenario) == available.end()) {
            std::cerr << "Error: unknown scenario " << scenario << " (available: "
                      << join(available, ", ") << ")\n";
            return EXIT_FAILURE;
        }
    }

    std::error_code cwd_error;
    const auto cwd = fs::current_path(cwd_error);
    runi::cli::load_nearest_dotenv(cwd);
    const auto startup = runi::cli::resolve_startup_config(
        {args.provider, args.model, args.api_key, args.base_url});
    if (startup.api_key.empty()) {
        std::cerr << "Error: no API key for provider '" << startup.provider
                  << "'; pass --api-key, set RUNI_API_KEY (or the provider key variable) or add it to a .env file\n";
        return EXIT_FAILURE;
    }
    if (startup.protocol != ai::HttpProviderProtocol::AnthropicMessages) {
        std::cerr << "Error: online benchmark runs require the Anthropic messages protocol because"
                  << " token counting uses the count_tokens endpoint, but provider '" << startup.provider
                  << "' resolved to an OpenAI-compatible protocol; pass --provider anthropic"
                  << " or set RUNI_PROVIDER=anthropic\n";
        return 2;
    }

    ai::HttpProviderOptions provider_options;
    provider_options.id = startup.provider;
    provider_options.protocol = startup.protocol;
    provider_options.base_url = startup.base_url;
    provider_options.api_key = startup.api_key;
    compaction::RunnerDependencies deps;
    deps.provider = std::make_shared<ai::HttpModelProvider>(std::move(provider_options));
    deps.counter = std::make_shared<compaction::HttpTokenCounter>(
        startup.base_url, startup.api_key, startup.model);

    compaction::RunnerOptions options;
    options.actual_context_window = startup.context_window;
    options.scenarios = args.scenarios;
    options.repeats = args.repeats;
    options.run_id = args.run_id.value_or(default_run_id(*args.out));
    options.code_version = args.code_version.value_or(git_head_version(cwd));
    options.model_label = startup.model;
    options.provider_label = startup.provider;
    options.protocol_label = "anthropic-messages";  // enforced above

    const int code = compaction::run_effect_benchmark(loaded.value(), config, options, deps, *args.out);
    if (code != 0) {
        explain_run_failure(*args.out);
        return code;
    }
    std::cout << (*args.out / "report.md").string() << '\n';
    return code;
}

int command_report(const fs::path& run_dir) {
    const int code = compaction::write_run_report(run_dir);
    if (code != 0) {
        std::cerr << "Error: cannot write report from " << run_dir.string()
                  << " (expected a run directory with manifest.json and attempts.jsonl)\n";
        return code;
    }
    std::cout << (run_dir / "report.md").string() << '\n';
    return code;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(std::cerr);
        return EXIT_FAILURE;
    }
    const std::string name(argv[1]);
    if (name == "--help" || name == "-h") {
        print_usage(std::cout);
        return EXIT_SUCCESS;
    }
    Command command;
    if (name == "fixtures") command = Command::Fixtures;
    else if (name == "validate") command = Command::Validate;
    else if (name == "boundary") command = Command::Boundary;
    else if (name == "run") command = Command::Run;
    else if (name == "report") command = Command::Report;
    else {
        std::cerr << "Error: unknown command: " << name << "\n";
        print_usage(std::cerr);
        return EXIT_FAILURE;
    }
    const auto args = parse_args(command, argc, argv);
    if (args.help) {
        print_usage(std::cout);
        return EXIT_SUCCESS;
    }
    if (!args.errors.empty()) {
        for (const auto& error : args.errors) std::cerr << "Error: " << error << '\n';
        return EXIT_FAILURE;
    }
    if (!args.positional) {
        std::cerr << "Error: " << name << " requires <"
                  << (command == Command::Report ? "run_dir" : "root") << ">\n";
        return EXIT_FAILURE;
    }
    if (command == Command::Run && !args.out) {
        std::cerr << "Error: run requires --out <dir> (output directory for this run)\n";
        return EXIT_FAILURE;
    }
    const fs::path root(*args.positional);
    switch (command) {
        case Command::Fixtures: return command_fixtures(root);
        case Command::Validate: return command_validate(root);
        case Command::Boundary: return command_boundary(root);
        case Command::Run: return command_run(root, args);
        case Command::Report: return command_report(root);
    }
    return EXIT_FAILURE;
}
