#include "runi/cli/cli.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "runi/ai/http_provider.hpp"
#include "runi/cli/startup_config.hpp"
#include "runi/core/json_codec.hpp"
#include "runi/harness/agent_session.hpp"
#include "runi/harness/coding_tools.hpp"
#include "runi/harness/resources.hpp"
#include "runi/harness/session.hpp"
#include "runi/tui/application.hpp"
#include "runi/tui/terminal.hpp"

namespace runi::cli {
namespace {

struct Args {
    bool help{false};
    bool version{false};
    bool print{false};
    bool no_session{false};
    bool continue_session{false};
    bool resume{false};
    bool no_tools{false};
    bool no_context{false};
    bool no_skills{false};
    bool no_prompts{false};
    bool no_tui{false};
    bool verbose{false};
    std::string mode{"text"};
    std::filesystem::path cwd;
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> api_key;
    std::optional<std::string> base_url;
    std::optional<std::string> system_prompt;
    std::vector<std::string> append_system_prompt;
    std::optional<ai::ThinkingLevel> thinking;
    std::optional<std::filesystem::path> session_dir;
    std::optional<std::string> session;
    std::optional<std::string> session_id;
    std::optional<std::string> fork;
    std::optional<std::string> name;
    std::vector<std::string> tools;
    std::set<std::string, std::less<>> excluded_tools;
    std::vector<std::filesystem::path> skills;
    std::vector<std::filesystem::path> prompts;
    std::vector<std::string> messages;
    std::vector<std::filesystem::path> files;
    std::vector<std::string> errors;
};

std::optional<std::string> environment(std::string_view name) {
    const auto* value = std::getenv(std::string(name).c_str());
    return value == nullptr || *value == '\0' ? std::nullopt : std::optional<std::string>(value);
}

std::optional<ai::ThinkingLevel> thinking_level(std::string_view value) {
    return ai::parse_thinking_level(value);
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

Args parse_args(int argc, char** argv) {
    Args result;
    std::error_code error;
    result.cwd = std::filesystem::current_path(error);
    bool positional_only = false;
    const auto require_value = [&](int& index, std::string_view option) -> std::optional<std::string> {
        if (index + 1 >= argc) {
            result.errors.push_back(std::string(option) + " requires a value");
            return std::nullopt;
        }
        return std::string(argv[++index]);
    };
    for (int index = 1; index < argc; ++index) {
        const std::string argument(argv[index]);
        if (!positional_only && argument == "--") {
            positional_only = true;
            continue;
        }
        if (!positional_only && (argument == "--help" || argument == "-h")) result.help = true;
        else if (!positional_only && (argument == "--version" || argument == "-v")) result.version = true;
        else if (!positional_only && (argument == "--print" || argument == "-p")) result.print = true;
        else if (!positional_only && argument == "--mode") {
            if (auto value = require_value(index, argument)) result.mode = *value;
        } else if (!positional_only && argument == "--json") result.mode = "json";
        else if (!positional_only && (argument == "--continue" || argument == "-c")) result.continue_session = true;
        else if (!positional_only && (argument == "--resume" || argument == "-r")) result.resume = true;
        else if (!positional_only && argument == "--no-session") result.no_session = true;
        else if (!positional_only && (argument == "--no-tools" || argument == "-nt")) result.no_tools = true;
        else if (!positional_only && (argument == "--no-context-files" || argument == "-nc")) result.no_context = true;
        else if (!positional_only && (argument == "--no-skills" || argument == "-ns")) result.no_skills = true;
        else if (!positional_only && (argument == "--no-prompt-templates" || argument == "-np")) result.no_prompts = true;
        else if (!positional_only && argument == "--no-tui") result.no_tui = true;
        else if (!positional_only && argument == "--verbose") result.verbose = true;
        else if (!positional_only && argument == "--provider") result.provider = require_value(index, argument);
        else if (!positional_only && argument == "--model") result.model = require_value(index, argument);
        else if (!positional_only && argument == "--api-key") result.api_key = require_value(index, argument);
        else if (!positional_only && argument == "--base-url") result.base_url = require_value(index, argument);
        else if (!positional_only && argument == "--system-prompt") result.system_prompt = require_value(index, argument);
        else if (!positional_only && argument == "--append-system-prompt") {
            if (auto value = require_value(index, argument)) result.append_system_prompt.push_back(*value);
        } else if (!positional_only && argument == "--thinking") {
            if (auto value = require_value(index, argument)) {
                result.thinking = thinking_level(*value);
                if (!result.thinking) result.errors.push_back("Invalid thinking level: " + *value);
            }
        } else if (!positional_only && argument.starts_with("--cwd=")) result.cwd = argument.substr(6);
        else if (!positional_only && argument == "--cwd") {
            if (auto value = require_value(index, argument)) result.cwd = *value;
        } else if (!positional_only && argument == "--session-dir") {
            if (auto value = require_value(index, argument)) result.session_dir = *value;
        } else if (!positional_only && argument == "--session") result.session = require_value(index, argument);
        else if (!positional_only && argument == "--session-id") result.session_id = require_value(index, argument);
        else if (!positional_only && argument == "--fork") result.fork = require_value(index, argument);
        else if (!positional_only && (argument == "--name" || argument == "-n")) result.name = require_value(index, argument);
        else if (!positional_only && (argument == "--tools" || argument == "-t")) {
            if (auto value = require_value(index, argument)) result.tools = comma_list(*value);
        } else if (!positional_only && (argument == "--exclude-tools" || argument == "-xt")) {
            if (auto value = require_value(index, argument)) {
                for (auto& tool : comma_list(*value)) result.excluded_tools.insert(std::move(tool));
            }
        } else if (!positional_only && argument == "--skill") {
            if (auto value = require_value(index, argument)) result.skills.emplace_back(*value);
        } else if (!positional_only && argument == "--prompt-template") {
            if (auto value = require_value(index, argument)) result.prompts.emplace_back(*value);
        } else if (!positional_only && argument.starts_with('-')) {
            result.errors.push_back("Unknown option: " + argument);
        } else if (argument.starts_with('@')) result.files.emplace_back(argument.substr(1));
        else result.messages.push_back(argument);
    }
    if (result.mode != "text" && result.mode != "json" && result.mode != "rpc") {
        result.errors.push_back("--mode must be text, json, or rpc");
    }
    return result;
}

void print_help() {
    std::cout << R"(runi - C++ AI coding assistant with read, bash, edit and write tools

Usage:
  runi [options] [--] [@files...] [messages...]

Options:
  --provider <name>              Provider (default: google)
  --model <id>                   Model ID, optionally provider/model or model:thinking
  --api-key <key>                API key (otherwise provider environment variable)
  --base-url <url>               OpenAI/Anthropic-compatible base URL
  --system-prompt <text|file>    Replace the default system prompt
  --append-system-prompt <text>  Append text or file contents (repeatable)
  --mode <text|json|rpc>         Output mode
  --print, -p                    Process the prompt and exit
  --continue, -c                 Continue the newest project session
  --resume, -r                   Resume the newest project session
  --session <path|id>            Open a session file or partial ID
  --session-id <id>              Open/create the exact project session ID
  --fork <path|id>               Clone the active branch into a new session
  --session-dir <dir>            Override session storage
  --no-session                   Use an in-memory session
  --name, -n <name>              Set session display name
  --tools, -t <names>            Enable selected built-in tools
  --exclude-tools, -xt <names>   Disable selected tools
  --no-tools, -nt                Disable all tools
  --thinking <level>             off|minimal|low|medium|high|xhigh|max
  --skill <path>                 Add a skill path (repeatable)
  --prompt-template <path>       Add a prompt template path (repeatable)
  --no-skills, -ns               Disable skill discovery
  --no-prompt-templates, -np     Disable prompt discovery
  --no-context-files, -nc        Disable AGENTS.md/CLAUDE.md discovery
  --no-tui                       Use the legacy line-oriented interactive mode
  --cwd <dir>                    Working directory
  --help, -h                     Show help
  --version, -v                  Show version

Built-in tools: read, bash, powershell, edit, write, grep, find, ls

Interactive commands: /help, /compact, /tree, /branch <id>, /thinking <level>,
/name <text>, /session, /context, /exit. Prefix a line with ! to execute a shell command.
)";
}

std::vector<agent::ToolPtr> selected_tools(const Args& args, const harness::CodingToolOptions& options) {
    if (args.no_tools) return {};
    const auto create = [&](std::string_view name) -> agent::ToolPtr {
        if (name == "read") return harness::create_read_tool(options);
        if (name == "bash") return harness::create_bash_tool(options);
        if (name == "powershell") return harness::create_powershell_tool(options);
        if (name == "edit") return harness::create_edit_tool(options);
        if (name == "write") return harness::create_write_tool(options);
        if (name == "grep") return harness::create_grep_tool(options);
        if (name == "find") return harness::create_find_tool(options);
        if (name == "ls") return harness::create_ls_tool(options);
        return nullptr;
    };
    const auto names = args.tools.empty() ? std::vector<std::string>{"read", "bash", "edit", "write"} : args.tools;
    std::vector<agent::ToolPtr> result;
    for (const auto& name : names) {
        if (args.excluded_tools.contains(name)) continue;
        if (auto tool = create(name)) result.push_back(std::move(tool));
    }
    return result;
}

Result<std::filesystem::path> find_session_file(
    std::string_view query,
    const std::filesystem::path& cwd,
    const std::filesystem::path& directory) {
    std::filesystem::path explicit_path(query);
    std::error_code error;
    if (std::filesystem::is_regular_file(explicit_path, error)) {
        return Result<std::filesystem::path>::success(std::filesystem::absolute(explicit_path).lexically_normal());
    }
    auto sessions = harness::SessionManager::list(cwd, directory);
    if (!sessions) return Result<std::filesystem::path>::failure(sessions.error());
    std::vector<std::filesystem::path> matches;
    for (const auto& item : sessions.value()) {
        if (item.id.starts_with(query) || (item.name && item.name->find(query) != std::string::npos)) {
            matches.push_back(item.file);
        }
    }
    if (matches.size() != 1) return Result<std::filesystem::path>::failure(make_error(
        ErrorCategory::Validation, matches.empty() ? "session_not_found" : "ambiguous_session",
        matches.empty() ? "No session matches: " + std::string(query) :
            "Session query is ambiguous: " + std::string(query)));
    return Result<std::filesystem::path>::success(matches.front());
}

Result<harness::SessionManager> select_session(
    const Args& args,
    const std::filesystem::path& directory) {
    if (args.no_session) return Result<harness::SessionManager>::success(
        harness::SessionManager::in_memory(args.cwd));
    if (args.fork) {
        auto source = find_session_file(*args.fork, args.cwd, directory);
        if (!source) return Result<harness::SessionManager>::failure(source.error());
        auto opened = harness::SessionManager::open(source.value(), directory);
        if (!opened) return opened;
        auto clone = opened.value().clone_active_branch(directory);
        if (!clone) return Result<harness::SessionManager>::failure(clone.error());
        return harness::SessionManager::open(clone.value(), directory);
    }
    if (args.session) {
        auto file = find_session_file(*args.session, args.cwd, directory);
        if (!file) return Result<harness::SessionManager>::failure(file.error());
        return harness::SessionManager::open(file.value(), directory);
    }
    auto sessions = harness::SessionManager::list(args.cwd, directory);
    if (!sessions) return Result<harness::SessionManager>::failure(sessions.error());
    if (args.session_id) {
        const auto found = std::find_if(sessions.value().begin(), sessions.value().end(),
            [&](const auto& item) { return item.id == *args.session_id; });
        if (found != sessions.value().end()) return harness::SessionManager::open(found->file, directory);
        return harness::SessionManager::create(args.cwd, directory, *args.session_id);
    }
    if ((args.continue_session || args.resume) && !sessions.value().empty()) {
        return harness::SessionManager::open(sessions.value().front().file, directory);
    }
    return harness::SessionManager::create(args.cwd, directory);
}

JsonValue event_json(const agent::AgentEvent& event) {
    JsonValue::Object result{{"type", agent::event_name(event)}};
    if (const auto* started = std::get_if<agent::MessageStartEvent>(&event)) result["message"] = ai::to_json(started->message);
    else if (const auto* updated = std::get_if<agent::MessageUpdateEvent>(&event)) {
        result["message"] = ai::to_json(ai::AgentMessage(updated->message));
        result["delta"] = updated->delta.delta;
    } else if (const auto* ended = std::get_if<agent::MessageEndEvent>(&event)) result["message"] = ai::to_json(ended->message);
    else if (const auto* tool_started = std::get_if<agent::ToolExecutionStartEvent>(&event)) {
        result["toolCallId"] = tool_started->tool_call_id;
        result["toolName"] = tool_started->tool_name;
        result["arguments"] = tool_started->arguments;
    } else if (const auto* tool_ended = std::get_if<agent::ToolExecutionEndEvent>(&event)) {
        result["toolCallId"] = tool_ended->tool_call_id;
        result["toolName"] = tool_ended->tool_name;
        result["isError"] = tool_ended->is_error;
    }
    return result;
}

agent::EventListener output_listener(std::string mode, bool verbose) {
    return [mode = std::move(mode), verbose](const agent::AgentEvent& event, std::stop_token) {
        if (mode == "json" || mode == "rpc") {
            std::cout << dump_json(event_json(event)) << '\n' << std::flush;
            return Result<void>::success();
        }
        if (const auto* update = std::get_if<agent::MessageUpdateEvent>(&event)) {
            if (update->delta.kind == ai::AssistantDeltaKind::TextDelta) {
                std::cout << update->delta.delta << std::flush;
            } else if (verbose && update->delta.kind == ai::AssistantDeltaKind::ThinkingDelta) {
                std::cerr << update->delta.delta << std::flush;
            }
        } else if (const auto* start = std::get_if<agent::ToolExecutionStartEvent>(&event)) {
            std::cerr << "\n[" << start->tool_name << "]\n";
        } else if (std::holds_alternative<agent::AgentEndEvent>(event)) {
            std::cout << '\n' << std::flush;
        }
        return Result<void>::success();
    };
}

std::string join_messages(const std::vector<std::string>& messages) {
    std::string result;
    for (const auto& message : messages) {
        if (!result.empty()) result += "\n";
        result += message;
    }
    return result;
}

Result<void> append_files(
    std::string& prompt,
    std::vector<ai::ImageContent>& images,
    const std::vector<std::filesystem::path>& files,
    const harness::CodingToolOptions& options) {
    auto read = harness::create_read_tool(options);
    for (const auto& file : files) {
        JsonValue::Object arguments{{"path", file.string()}};
        auto valid = read->validate(arguments);
        if (!valid) return Result<void>::failure(valid.error());
        auto loaded = read->execute("attachment", valid.value(), {}, [](const auto&) {});
        if (!loaded) return Result<void>::failure(loaded.error());
        for (const auto& block : loaded.value().content) {
            if (const auto* text = std::get_if<ai::TextContent>(&block)) {
                if (loaded.value().content.size() == 1) {
                    prompt += "\n\n<file path=\"" + file.generic_string() + "\">\n" + text->text + "\n</file>";
                }
            } else images.push_back(std::get<ai::ImageContent>(block));
        }
    }
    return Result<void>::success();
}

void print_tree(const harness::SessionManager& session) {
    for (const auto& entry : session.entries()) {
        const auto& base = harness::entry_base(entry);
        std::cout << base.id << " <- " << base.parent_id.value_or("root") << '\n';
    }
}

int rpc_loop(harness::AgentSession& session) {
    std::string line;
    while (std::getline(std::cin, line)) {
        auto command = parse_json(line);
        if (!command || !command.value().is_object()) {
            std::cout << dump_json(JsonValue::Object{{"type", "error"}, {"message", "invalid JSON command"}}) << '\n';
            continue;
        }
        const auto type = command.value().find("type") ? command.value().find("type")->string_or() : "";
        Result<void> result = Result<void>::success();
        if (type == "prompt") {
            result = session.prompt(command.value().find("message") ? command.value().find("message")->string_or() : "");
        } else if (type == "steer" || type == "follow_up") {
            ai::AgentMessage message = ai::UserMessage{{ai::TextContent{
                command.value().find("message") ? command.value().find("message")->string_or() : ""}}, ai::unix_time_ms()};
            if (type == "steer") session.steer(std::move(message)); else session.follow_up(std::move(message));
        } else if (type == "abort") session.abort();
        else if (type == "compact") result = session.compact();
        else if (type == "get_state") {
            const auto state = session.state();
            std::cout << dump_json(JsonValue::Object{
                {"type", "state"}, {"model", state.model.id}, {"provider", state.model.provider},
                {"thinking", std::string(ai::to_string(state.thinking_level))},
                {"messageCount", state.messages.size()}, {"isStreaming", state.is_streaming},
                {"sessionId", session.session().header().id},
            }) << '\n' << std::flush;
            continue;
        } else if (type == "branch") {
            result = session.branch(command.value().find("entryId") && !command.value().find("entryId")->is_null()
                ? std::optional(command.value().find("entryId")->string_or()) : std::nullopt);
        } else if (type == "exit") return EXIT_SUCCESS;
        else result = Result<void>::failure(make_error(
            ErrorCategory::Validation, "unknown_rpc_command", "Unknown RPC command: " + type));
        std::cout << dump_json(JsonValue::Object{
            {"type", result ? "response" : "error"}, {"command", type},
            {"message", result ? "ok" : result.error().message},
        }) << '\n' << std::flush;
    }
    return EXIT_SUCCESS;
}

int interactive_loop(harness::AgentSession& session) {
    std::cout << "Runi C++ coding agent 0.3.0  (type /help)\n";
    std::string input;
    while (true) {
        std::cout << "\nruni> " << std::flush;
        if (!std::getline(std::cin, input)) return EXIT_SUCCESS;
        if (input.empty()) continue;
        if (input == "/exit" || input == "/quit") return EXIT_SUCCESS;
        if (input == "/help") {
            std::cout << "/compact, /tree, /branch <id>, /thinking <level>, /name <text>, "
                "/session, /context, /exit; !command runs a shell command\n";
            continue;
        }
        if (input == "/compact") {
            auto result = session.compact();
            std::cout << (result ? "context compacted" : result.error().message) << '\n';
            continue;
        }
        if (input == "/tree") { print_tree(session.session()); continue; }
        if (input.starts_with("/branch ")) {
            auto result = session.branch(input.substr(8));
            std::cout << (result ? "branch selected" : result.error().message) << '\n';
            continue;
        }
        if (input.starts_with("/thinking ")) {
            auto level = thinking_level(input.substr(10));
            if (!level) std::cout << "invalid thinking level\n";
            else {
                auto result = session.set_thinking_level(*level);
                std::cout << (result ? "thinking level updated" : result.error().message) << '\n';
            }
            continue;
        }
        if (input.starts_with("/name ")) {
            auto result = session.session().append_session_info(input.substr(6));
            std::cout << (result ? "session renamed" : result.error().message) << '\n';
            continue;
        }
        if (input == "/session") {
            std::cout << session.session().header().id;
            if (session.session().session_file()) std::cout << "  " << session.session().session_file()->string();
            std::cout << '\n';
            continue;
        }
        if (input == "/context") {
            std::cout << session.estimated_context_tokens() << " estimated tokens\n";
            continue;
        }
        if (input.starts_with('!')) {
            harness::CodingToolOptions options;
            options.cwd = session.session().cwd();
            auto shell = harness::create_bash_tool(options);
            JsonValue::Object arguments{{"command", input.substr(1)}};
            auto valid = shell->validate(arguments);
            auto result = valid ? shell->execute("interactive-shell", valid.value(), {}, [](const auto&) {})
                                : Result<agent::ToolResult>::failure(valid.error());
            if (!result) std::cerr << result.error().message << '\n';
            else for (const auto& block : result.value().content) {
                if (const auto* text = std::get_if<ai::TextContent>(&block)) std::cout << text->text << '\n';
            }
            continue;
        }
        auto result = session.prompt(input);
        if (!result) std::cerr << result.error().message << '\n';
    }
}

Result<std::string> tui_shell(
    const harness::CodingToolOptions& options,
    std::string command) {
    auto shell = harness::create_bash_tool(options);
    JsonValue::Object arguments{{"command", std::move(command)}};
    auto valid = shell->validate(arguments);
    if (!valid) return Result<std::string>::failure(valid.error());
    auto result = shell->execute("tui-shell", valid.value(), {}, [](const auto&) {});
    if (!result) return Result<std::string>::failure(result.error());
    std::string output;
    for (const auto& block : result.value().content) {
        if (const auto* text = std::get_if<ai::TextContent>(&block)) {
            if (!output.empty()) output.push_back('\n');
            output += text->text;
        }
    }
    return Result<std::string>::success(std::move(output));
}

int tui_loop(
    harness::AgentSession& session,
    const ai::ModelDescriptor& model,
    const harness::CodingToolOptions& tool_options,
    std::string initial_prompt,
    std::vector<ai::ImageContent> images,
    std::unique_ptr<tui::TerminalBackend> terminal) {
    tui::TuiActions actions;
    actions.prompt = [&](std::string text) {
        return session.prompt_async(std::move(text));
    };
    actions.steer = [&](std::string text) {
        ai::UserMessage message;
        message.content.emplace_back(ai::TextContent{std::move(text)});
        message.timestamp_ms = ai::unix_time_ms();
        session.steer(ai::AgentMessage(std::move(message)));
    };
    actions.abort = [&] { session.abort(); };
    actions.compact = [&] { return session.compact(); };
    actions.shell = [&](std::string command) {
        return tui_shell(tool_options, std::move(command));
    };
    tui::TuiApplication application(
        std::move(actions),
        {model.provider, model.id, session.session().cwd().generic_string()});

    for (const auto& message : session.state().messages) {
        application.controller().state().apply(agent::MessageStartEvent{message});
        application.controller().state().apply(agent::MessageEndEvent{message});
    }
    const auto subscription = session.add_listener(
        [&](const agent::AgentEvent& event, std::stop_token token) {
            return application.controller().post_agent_event(event, token);
        });

    if (!initial_prompt.empty() || !images.empty()) {
        if (initial_prompt.empty()) initial_prompt = "Please analyze the attached files.";
        auto started = session.prompt_async(std::move(initial_prompt), std::move(images));
        if (started) application.controller().adopt_run(std::move(started.value()));
        else application.controller().state().fail_run(started.error());
    }

    auto result = application.run(*terminal);
    if (application.controller().state().running()) {
        session.abort();
        session.wait_for_idle();
    }
    session.remove_listener(subscription);
    if (!result) {
        std::cerr << "Error: " << result.error().message << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}

}  // namespace

int run(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    auto args = parse_args(argc, argv);
    if (args.help) { print_help(); return EXIT_SUCCESS; }
    if (args.version) { std::cout << "0.3.0\n"; return EXIT_SUCCESS; }
    if (!args.errors.empty()) {
        for (const auto& error : args.errors) std::cerr << "Error: " << error << '\n';
        return EXIT_FAILURE;
    }
    std::error_code path_error;
    args.cwd = std::filesystem::absolute(args.cwd, path_error).lexically_normal();
    if (path_error || !std::filesystem::is_directory(args.cwd)) {
        std::cerr << "Error: working directory does not exist: " << args.cwd.string() << '\n';
        return EXIT_FAILURE;
    }
    load_nearest_dotenv(args.cwd);
    try {
        auto startup = resolve_startup_config({args.provider, args.model, args.api_key, args.base_url});
        auto provider_name = startup.provider;
        auto model_name = startup.model;
        ai::ThinkingLevel thinking = args.thinking.value_or(ai::ThinkingLevel::Off);
        if (const auto colon = model_name.rfind(':'); colon != std::string::npos) {
            if (const auto parsed = thinking_level(model_name.substr(colon + 1))) {
                thinking = *parsed;
                model_name.erase(colon);
            }
        }
        ai::HttpProviderOptions provider_options;
        provider_options.id = provider_name;
        provider_options.protocol = startup.protocol;
        provider_options.base_url = startup.base_url;
        provider_options.api_key = startup.api_key;
        auto provider = std::make_shared<ai::HttpModelProvider>(std::move(provider_options));
        ai::ModelDescriptor model{
            model_name, model_name,
            startup.protocol == ai::HttpProviderProtocol::AnthropicMessages ? "anthropic-messages" : "openai-chat",
            provider_name, startup.base_url, thinking != ai::ThinkingLevel::Off, true, true,
            startup.context_window, 8'192, {},
        };

        auto agent_dir = environment("RUNI_CODING_AGENT_DIR").has_value()
            ? std::filesystem::path(*environment("RUNI_CODING_AGENT_DIR"))
            : args.cwd / ".runi" / "agent";
        auto session_directory = args.session_dir.value_or(
            environment("RUNI_CODING_AGENT_SESSION_DIR").has_value()
                ? std::filesystem::path(*environment("RUNI_CODING_AGENT_SESSION_DIR"))
                : harness::default_session_dir(args.cwd, agent_dir));
        auto session_result = select_session(args, session_directory);
        if (!session_result) {
            std::cerr << "Error: " << session_result.error().message << '\n';
            return EXIT_FAILURE;
        }
        auto session_manager = std::move(session_result.value());
        if (args.name) {
            auto named = session_manager.append_session_info(*args.name);
            if (!named) {
                std::cerr << "Error: " << named.error().message << '\n';
                return EXIT_FAILURE;
            }
        }
        harness::CodingToolOptions tool_options;
        tool_options.cwd = args.cwd;
        tool_options.session_id = session_manager.header().id;
        tool_options.session_file = session_manager.session_file();
        tool_options.provider = provider_name;
        tool_options.model = model_name;
        tool_options.reasoning_level = std::string(ai::to_string(thinking));
        auto tools = selected_tools(args, tool_options);
        harness::ResourceOptions resource_options;
        resource_options.cwd = args.cwd;
        resource_options.agent_dir = agent_dir;
        resource_options.load_context_files = !args.no_context;
        resource_options.load_skills = !args.no_skills;
        resource_options.load_prompts = !args.no_prompts;
        resource_options.system_prompt = args.system_prompt;
        resource_options.append_system_prompt = args.append_system_prompt;
        resource_options.additional_skill_paths = args.skills;
        resource_options.additional_prompt_paths = args.prompts;
        auto resources = harness::load_resources(std::move(resource_options));
        if (!resources) {
            std::cerr << "Error: " << resources.error().message << '\n';
            return EXIT_FAILURE;
        }
        if (args.verbose) for (const auto& diagnostic : resources.value().diagnostics) {
            std::cerr << "Warning: " << diagnostic.path.string() << ": " << diagnostic.message << '\n';
        }
        harness::AgentSessionOptions session_options(model, provider, std::move(session_manager));
        session_options.resources = std::move(resources.value());
        session_options.tools = std::move(tools);
        session_options.thinking_level = thinking;
        harness::AgentSession session(std::move(session_options));
        auto initial_prompt = join_messages(args.messages);
        std::vector<ai::ImageContent> images;
        auto attachments = append_files(initial_prompt, images, args.files, tool_options);
        if (!attachments) {
            std::cerr << "Error: " << attachments.error().message << '\n';
            return EXIT_FAILURE;
        }

        if (args.mode == "rpc") {
            const auto subscription = session.add_listener(output_listener(args.mode, args.verbose));
            static_cast<void>(subscription);
            return rpc_loop(session);
        }

        const bool use_tui = !args.no_tui && !args.print && args.mode == "text" &&
            tui::TerminalBackend::stdio_is_interactive();
        if (use_tui) {
            auto terminal = tui::TerminalBackend::open();
            if (terminal) return tui_loop(
                session,
                model,
                tool_options,
                std::move(initial_prompt),
                std::move(images),
                std::move(terminal.value()));
            std::cerr << "Warning: " << terminal.error().message << " Falling back to line mode.\n";
        }

        const auto subscription = session.add_listener(output_listener(args.mode, args.verbose));
        static_cast<void>(subscription);
        if (!initial_prompt.empty() || !images.empty()) {
            if (initial_prompt.empty()) initial_prompt = "Please analyze the attached files.";
            auto prompted = session.prompt(std::move(initial_prompt), std::move(images));
            if (!prompted) {
                std::cerr << "Error: " << prompted.error().message << '\n';
                return EXIT_FAILURE;
            }
        }
        if (args.print || args.mode == "json") return EXIT_SUCCESS;
        return interactive_loop(session);
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}

}  // namespace runi::cli
