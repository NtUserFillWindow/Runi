#include "runi/harness/resources.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

#include "runi/core/error.hpp"
#include "runi/harness/session.hpp"

namespace runi::harness {
namespace {

std::filesystem::path normalize(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    return (error ? path : absolute).lexically_normal();
}

Result<std::string> read_text(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return Result<std::string>::failure(make_error(
        ErrorCategory::Persistence, "resource_read_failed", "Could not read resource: " + path.string()));
    std::string result((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (result.starts_with("\xEF\xBB\xBF")) result.erase(0, 3);
    return Result<std::string>::success(std::move(result));
}

std::optional<std::filesystem::path> context_file(const std::filesystem::path& directory) {
    static constexpr std::array<std::string_view, 5> candidates{
        "AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD"};
    std::error_code error;
    for (const auto candidate : candidates) {
        const auto path = directory / candidate;
        if (std::filesystem::is_regular_file(path, error)) return path;
        error.clear();
    }
    return std::nullopt;
}

struct Frontmatter {
    std::map<std::string, std::string, std::less<>> fields;
    std::string body;
};

std::string trim(std::string value) {
    const auto is_space = [](unsigned char character) { return std::isspace(character) != 0; };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [&](char character) {
        return !is_space(static_cast<unsigned char>(character));
    }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [&](char character) {
        return !is_space(static_cast<unsigned char>(character));
    }).base(), value.end());
    if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
        (value.front() == '\'' && value.back() == '\''))) value = value.substr(1, value.size() - 2);
    return value;
}

Frontmatter parse_frontmatter(const std::string& content) {
    Frontmatter result;
    if (!content.starts_with("---\n") && !content.starts_with("---\r\n")) {
        result.body = content;
        return result;
    }
    std::istringstream input(content);
    std::string line;
    std::getline(input, line);
    bool closed = false;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "---") {
            closed = true;
            break;
        }
        const auto colon = line.find(':');
        if (colon != std::string::npos) result.fields[trim(line.substr(0, colon))] = trim(line.substr(colon + 1));
    }
    if (!closed) {
        result.fields.clear();
        result.body = content;
        return result;
    }
    result.body.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    if (!result.body.empty() && result.body.front() == '\n') result.body.erase(result.body.begin());
    return result;
}

void collect_markdown_files(const std::filesystem::path& path, std::vector<std::filesystem::path>& output) {
    std::error_code error;
    if (std::filesystem::is_regular_file(path, error)) {
        if (path.extension() == ".md") output.push_back(path);
        return;
    }
    if (!std::filesystem::is_directory(path, error)) return;
    for (std::filesystem::recursive_directory_iterator iterator(
             path, std::filesystem::directory_options::skip_permission_denied, error), end;
         iterator != end && !error; iterator.increment(error)) {
        if (iterator->is_regular_file(error) && iterator->path().extension() == ".md") output.push_back(iterator->path());
    }
}

std::string resolve_prompt_input(const std::string& input) {
    std::error_code error;
    if (std::filesystem::is_regular_file(input, error)) {
        auto loaded = read_text(input);
        if (loaded) return loaded.value();
    }
    return input;
}

std::vector<std::string> words(std::string_view text) {
    std::istringstream input{std::string(text)};
    std::vector<std::string> result;
    std::string word;
    while (input >> word) result.push_back(std::move(word));
    return result;
}

void replace_all(std::string& text, std::string_view needle, std::string_view replacement) {
    std::size_t offset = 0;
    while ((offset = text.find(needle, offset)) != std::string::npos) {
        text.replace(offset, needle.size(), replacement);
        offset += replacement.size();
    }
}

}  // namespace

Result<ResourceSet> load_resources(ResourceOptions options) {
    options.cwd = normalize(options.cwd.empty() ? std::filesystem::current_path() : options.cwd);
    options.agent_dir = normalize(options.agent_dir.empty() ? default_agent_dir() : options.agent_dir);
    ResourceSet result;
    if (options.load_context_files) {
        std::set<std::filesystem::path> seen;
        if (const auto global = context_file(options.agent_dir)) {
            auto content = read_text(*global);
            if (content) {
                result.context_files.push_back({normalize(*global), std::move(content.value())});
                seen.insert(normalize(*global));
            } else result.diagnostics.push_back({*global, content.error().message});
        }
        std::vector<std::filesystem::path> hierarchy;
        auto directory = options.cwd;
        while (true) {
            hierarchy.push_back(directory);
            const auto parent = directory.parent_path();
            if (parent == directory || parent.empty()) break;
            directory = parent;
        }
        std::reverse(hierarchy.begin(), hierarchy.end());
        for (const auto& ancestor : hierarchy) {
            if (const auto file = context_file(ancestor); file && !seen.contains(normalize(*file))) {
                auto content = read_text(*file);
                if (content) {
                    result.context_files.push_back({normalize(*file), std::move(content.value())});
                    seen.insert(normalize(*file));
                } else result.diagnostics.push_back({*file, content.error().message});
            }
        }
    }

    if (options.load_skills) {
        auto skill_paths = options.additional_skill_paths;
        skill_paths.push_back(options.agent_dir / "skills");
        skill_paths.push_back(options.cwd / ".pi" / "skills");
        std::vector<std::filesystem::path> files;
        for (const auto& path : skill_paths) collect_markdown_files(path, files);
        std::sort(files.begin(), files.end());
        std::set<std::string, std::less<>> names;
        for (const auto& file : files) {
            if (file.filename() != "SKILL.md") continue;
            auto content = read_text(file);
            if (!content) {
                result.diagnostics.push_back({file, content.error().message});
                continue;
            }
            const auto parsed = parse_frontmatter(content.value());
            const auto name_iterator = parsed.fields.find("name");
            const auto description_iterator = parsed.fields.find("description");
            const auto name = name_iterator == parsed.fields.end() ? file.parent_path().filename().string() : name_iterator->second;
            const auto description = description_iterator == parsed.fields.end() ? std::string{} : description_iterator->second;
            if (name.empty() || description.empty()) {
                result.diagnostics.push_back({file, "Skill requires name and description frontmatter"});
                continue;
            }
            if (!names.insert(name).second) {
                result.diagnostics.push_back({file, "Duplicate skill name: " + name});
                continue;
            }
            result.skills.push_back({name, description, normalize(file)});
        }
    }

    if (options.load_prompts) {
        auto prompt_paths = options.additional_prompt_paths;
        prompt_paths.push_back(options.agent_dir / "prompts");
        prompt_paths.push_back(options.cwd / ".pi" / "prompts");
        std::vector<std::filesystem::path> files;
        for (const auto& path : prompt_paths) collect_markdown_files(path, files);
        std::sort(files.begin(), files.end());
        std::set<std::string, std::less<>> names;
        for (const auto& file : files) {
            if (file.filename() == "SKILL.md") continue;
            auto content = read_text(file);
            if (!content) {
                result.diagnostics.push_back({file, content.error().message});
                continue;
            }
            auto parsed = parse_frontmatter(content.value());
            const auto name = parsed.fields.contains("name") ? parsed.fields.at("name") : file.stem().string();
            const auto description = parsed.fields.contains("description") ? parsed.fields.at("description") : std::string{};
            if (!names.insert(name).second) {
                result.diagnostics.push_back({file, "Duplicate prompt template name: " + name});
                continue;
            }
            result.prompts.push_back({name, description, std::move(parsed.body), normalize(file)});
        }
    }
    if (options.system_prompt) result.custom_system_prompt = resolve_prompt_input(*options.system_prompt);
    for (const auto& append : options.append_system_prompt) result.append_system_prompt.push_back(resolve_prompt_input(append));
    return Result<ResourceSet>::success(std::move(result));
}

std::string build_system_prompt(
    const std::filesystem::path& cwd,
    const std::vector<agent::ToolPtr>& tools,
    const ResourceSet& resources) {
    std::string prompt;
    if (resources.custom_system_prompt) {
        prompt = *resources.custom_system_prompt;
    } else {
        prompt = "You are an expert coding assistant operating inside Runi, a C++ coding agent harness. "
            "You help users by reading files, executing commands, editing code, and writing files.\n\nAvailable tools:\n";
        for (const auto& tool : tools) {
            prompt += "- " + tool->descriptor().name + ": " + tool->descriptor().description + "\n";
        }
        prompt += "\nGuidelines:\n- Be concise in your responses\n- Show file paths clearly when working with files\n";
    }
    for (const auto& append : resources.append_system_prompt) prompt += "\n\n" + append;
    if (!resources.context_files.empty()) {
        prompt += "\n\n<project_context>\n\nProject-specific instructions and guidelines:\n\n";
        for (const auto& file : resources.context_files) {
            prompt += "<project_instructions path=\"" + file.path.generic_string() + "\">\n" +
                file.content + "\n</project_instructions>\n\n";
        }
        prompt += "</project_context>\n";
    }
    const bool has_read = std::any_of(tools.begin(), tools.end(), [](const auto& tool) {
        return tool->descriptor().name == "read";
    });
    if (has_read && !resources.skills.empty()) {
        prompt += "\n<available_skills>\n";
        for (const auto& skill : resources.skills) {
            prompt += "<skill><name>" + skill.name + "</name><description>" + skill.description +
                "</description><location>" + skill.path.generic_string() + "</location></skill>\n";
        }
        prompt += "</available_skills>\n";
    }
    prompt += "\nCurrent working directory: " + normalize(cwd).generic_string();
    return prompt;
}

std::optional<std::string> expand_prompt_template(const ResourceSet& resources, std::string_view invocation) {
    if (!invocation.starts_with('/')) return std::nullopt;
    const auto space = invocation.find(' ');
    const auto name = std::string(invocation.substr(1, space == std::string_view::npos ?
        invocation.size() - 1 : space - 1));
    const auto arguments = space == std::string_view::npos ? std::string{} : trim(std::string(invocation.substr(space + 1)));
    const auto iterator = std::find_if(resources.prompts.begin(), resources.prompts.end(),
        [&](const auto& prompt) { return prompt.name == name; });
    if (iterator == resources.prompts.end()) return std::nullopt;
    auto result = iterator->content;
    replace_all(result, "$ARGUMENTS", arguments);
    const auto split = words(arguments);
    for (std::size_t index = 0; index < split.size(); ++index) {
        replace_all(result, "$" + std::to_string(index + 1), split[index]);
    }
    return result;
}

}  // namespace runi::harness
