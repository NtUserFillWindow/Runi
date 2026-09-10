#include "runi/cli/startup_config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string_view>

namespace runi::cli {
namespace {

struct ProviderSpec {
    ai::HttpProviderProtocol protocol{ai::HttpProviderProtocol::OpenAIChatCompletions};
    std::string base_url;
    std::string key_environment;
    std::string default_model;
};

std::optional<std::string> environment(std::string_view name) {
    const auto* value = std::getenv(std::string(name).c_str());
    return value == nullptr || *value == '\0' ? std::nullopt : std::optional<std::string>(value);
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool valid_environment_name(std::string_view name) {
    if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name.front())) || name.front() == '_')) {
        return false;
    }
    return std::all_of(name.begin() + 1, name.end(), [](char character) {
        const auto value = static_cast<unsigned char>(character);
        return std::isalnum(value) || character == '_';
    });
}

void set_environment_if_absent(const std::string& name, const std::string& value) {
    if (environment(name)) return;
#ifdef _WIN32
    static_cast<void>(_putenv_s(name.c_str(), value.c_str()));
#else
    static_cast<void>(setenv(name.c_str(), value.c_str(), 0));
#endif
}

ProviderSpec provider_spec(std::string_view name) {
    static const std::map<std::string, ProviderSpec, std::less<>> providers{
        {"google", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://generativelanguage.googleapis.com/v1beta/openai", "GEMINI_API_KEY", "gemini-2.5-pro"}},
        {"openai", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.openai.com", "OPENAI_API_KEY", "gpt-4o"}},
        {"anthropic", {ai::HttpProviderProtocol::AnthropicMessages,
            "https://api.anthropic.com", "ANTHROPIC_API_KEY", "claude-sonnet-4-6"}},
        {"deepseek", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.deepseek.com", "DEEPSEEK_API_KEY", "deepseek-chat"}},
        {"groq", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.groq.com/openai", "GROQ_API_KEY", "openai/gpt-oss-120b"}},
        {"xai", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.x.ai", "XAI_API_KEY", "grok-4"}},
        {"mistral", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.mistral.ai", "MISTRAL_API_KEY", "mistral-large-latest"}},
        {"openrouter", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://openrouter.ai/api", "OPENROUTER_API_KEY", "anthropic/claude-sonnet-4"}},
        {"together", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.together.xyz", "TOGETHER_API_KEY", "openai/gpt-oss-120b"}},
        {"fireworks", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.fireworks.ai/inference", "FIREWORKS_API_KEY", "accounts/fireworks/models/gpt-oss-120b"}},
        {"moonshot", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.moonshot.ai", "MOONSHOT_API_KEY", "kimi-k2.5"}},
        {"zai", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.z.ai/api/coding/paas/v4", "ZAI_API_KEY", "glm-4.7"}},
        {"minimax", {ai::HttpProviderProtocol::OpenAIChatCompletions,
            "https://api.minimax.io", "MINIMAX_API_KEY", "MiniMax-M2.1"}},
    };
    const auto iterator = providers.find(name);
    if (iterator != providers.end()) return iterator->second;
    return {ai::HttpProviderProtocol::OpenAIChatCompletions, "http://127.0.0.1:8080", "RUNI_API_KEY", "default"};
}

std::optional<std::string> first_environment(
    std::string_view primary,
    std::string_view compatibility = {}) {
    if (auto value = environment(primary)) return value;
    if (!compatibility.empty()) return environment(compatibility);
    return std::nullopt;
}

std::string uppercase_environment_segment(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](char character) {
        if (character == '-') return '_';
        return static_cast<char>(std::toupper(static_cast<unsigned char>(character)));
    });
    return result;
}

std::optional<std::string> provider_environment(
    std::string_view provider,
    std::string_view suffix) {
    return environment("RUNI_" + uppercase_environment_segment(provider) + "_" + std::string(suffix));
}

// RUNI_CONTEXT_WINDOW must be a positive integer token count; anything else
// falls back to the default window.
std::uint64_t resolve_context_window() {
    const auto raw = environment("RUNI_CONTEXT_WINDOW");
    if (!raw || raw->empty()) return 128'000;
    std::uint64_t value = 0;
    for (const char character : *raw) {
        if (character < '0' || character > '9') return 128'000;
        value = value * 10 + static_cast<std::uint64_t>(character - '0');
        if (value > 1'000'000'000) return 128'000;
    }
    return value == 0 ? 128'000 : value;
}

}  // namespace

void load_nearest_dotenv(const std::filesystem::path& start) {
    auto directory = start;
    for (;;) {
        const auto file = directory / ".env";
        std::error_code error;
        if (std::filesystem::is_regular_file(file, error) && !error) {
            std::ifstream input(file, std::ios::binary);
            std::string line;
            bool first_line = true;
            while (std::getline(input, line)) {
                if (first_line && line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
                first_line = false;
                auto prepared = trim(std::move(line));
                if (prepared.empty() || prepared.starts_with('#')) continue;
                if (prepared.starts_with("export ")) prepared = trim(prepared.substr(7));
                const auto equals = prepared.find('=');
                if (equals == std::string::npos) continue;
                auto name = trim(prepared.substr(0, equals));
                if (!valid_environment_name(name)) continue;
                auto value = trim(prepared.substr(equals + 1));
                if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                          (value.front() == '\'' && value.back() == '\''))) {
                    value = value.substr(1, value.size() - 2);
                } else if (const auto comment = value.find(" #"); comment != std::string::npos) {
                    value = trim(value.substr(0, comment));
                }
                set_environment_if_absent(name, value);
            }
            return;
        }
        const auto parent = directory.parent_path();
        if (parent == directory || parent.empty()) return;
        directory = parent;
    }
}

StartupConfig resolve_startup_config(const StartupConfigInput& input) {
    auto configured_base_url = input.base_url
        ? input.base_url
        : first_environment("RUNI_BASE_URL", "BASE_URL");

    auto provider = input.provider.value_or(
        environment("RUNI_PROVIDER").value_or(configured_base_url ? "custom" : "google"));
    if (!configured_base_url) {
        configured_base_url = provider == "ollama"
            ? provider_environment(provider, "HOST")
            : provider_environment(provider, "API_BASE");
    }
    auto configured_api_key = input.api_key
        ? input.api_key
        : first_environment("RUNI_API_KEY", "API_KEY");
    if (!configured_api_key) configured_api_key = provider_environment(provider, "API_KEY");

    auto model = input.model.value_or(
        environment("RUNI_MODEL").value_or(
            environment("MODEL_NAME").value_or(provider_environment(provider, "MODEL").value_or(""))));
    if (const auto slash = model.find('/'); slash != std::string::npos) {
        provider = model.substr(0, slash);
        model.erase(0, slash + 1);
    }

    auto spec = provider_spec(provider);
    if (model.empty()) model = spec.default_model;
    const auto api_key = configured_api_key.value_or(environment(spec.key_environment).value_or(""));
    const auto base_url = configured_base_url.value_or(spec.base_url);
    if (provider == "deepseek" && base_url.find("/anthropic") != std::string::npos) {
        spec.protocol = ai::HttpProviderProtocol::AnthropicMessages;
    }
    return StartupConfig{
        std::move(provider),
        std::move(model),
        api_key,
        base_url,
        spec.protocol,
        resolve_context_window(),
    };
}

}  // namespace runi::cli
