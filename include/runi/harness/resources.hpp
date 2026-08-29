#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "runi/agent/tool.hpp"
#include "runi/core/result.hpp"

namespace runi::harness {

struct ResourceDiagnostic {
    std::filesystem::path path;
    std::string message;
};

struct ProjectContextFile {
    std::filesystem::path path;
    std::string content;
};

struct SkillResource {
    std::string name;
    std::string description;
    std::filesystem::path path;
};

struct PromptTemplate {
    std::string name;
    std::string description;
    std::string content;
    std::filesystem::path path;
};

struct ResourceSet {
    std::vector<ProjectContextFile> context_files;
    std::vector<SkillResource> skills;
    std::vector<PromptTemplate> prompts;
    std::vector<ResourceDiagnostic> diagnostics;
    std::optional<std::string> custom_system_prompt;
    std::vector<std::string> append_system_prompt;
};

struct ResourceOptions {
    std::filesystem::path cwd;
    std::filesystem::path agent_dir;
    bool load_context_files{true};
    bool load_skills{true};
    bool load_prompts{true};
    std::optional<std::string> system_prompt;
    std::vector<std::string> append_system_prompt;
    std::vector<std::filesystem::path> additional_skill_paths;
    std::vector<std::filesystem::path> additional_prompt_paths;
};

[[nodiscard]] Result<ResourceSet> load_resources(ResourceOptions options);
[[nodiscard]] std::string build_system_prompt(
    const std::filesystem::path& cwd,
    const std::vector<agent::ToolPtr>& tools,
    const ResourceSet& resources);
[[nodiscard]] std::optional<std::string> expand_prompt_template(
    const ResourceSet& resources,
    std::string_view invocation);

}  // namespace runi::harness
