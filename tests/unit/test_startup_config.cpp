#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "runi/cli/startup_config.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void set_environment(std::string_view name, std::string_view value) {
#ifdef _WIN32
    static_cast<void>(_putenv_s(std::string(name).c_str(), std::string(value).c_str()));
#else
    if (value.empty()) static_cast<void>(unsetenv(std::string(name).c_str()));
    else static_cast<void>(setenv(std::string(name).c_str(), std::string(value).c_str(), 1));
#endif
}

void clear_configuration_environment() {
    for (const auto* name : {
             "RUNI_PROVIDER", "RUNI_MODEL", "RUNI_API_KEY", "RUNI_BASE_URL",
             "API_KEY", "BASE_URL", "MODEL_NAME", "GEMINI_API_KEY", "OPENAI_API_KEY", "ANTHROPIC_API_KEY",
             "RUNI_DEEPSEEK_API_KEY", "RUNI_DEEPSEEK_API_BASE", "RUNI_DEEPSEEK_MODEL", "RUNI_CONTEXT_WINDOW"}) {
        set_environment(name, "");
    }
}

void test_three_value_dotenv_starts_custom_provider() {
    clear_configuration_environment();
    const auto root = std::filesystem::temp_directory_path() / "runi-startup-config-test";
    const auto child = root / "project" / "src";
    std::filesystem::create_directories(child);
    {
        std::ofstream output(root / ".env", std::ios::binary | std::ios::trunc);
        output << "API_KEY=test-key\n"
                  "BASE_URL=https://example.test/openai\n"
                  "MODEL_NAME=example-model\n";
    }

    runi::cli::load_nearest_dotenv(child);
    const auto config = runi::cli::resolve_startup_config();
    require(config.provider == "custom", "Base URL without provider did not select custom provider");
    require(config.api_key == "test-key", "API_KEY was not loaded from nearest .env");
    require(config.base_url == "https://example.test/openai", "BASE_URL was not loaded from nearest .env");
    require(config.model == "example-model", "MODEL_NAME was not loaded from nearest .env");
    require(config.protocol == runi::ai::HttpProviderProtocol::OpenAIChatCompletions,
        "custom provider must use the OpenAI-compatible protocol");

    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
}

void test_canonical_names_and_cli_precedence() {
    clear_configuration_environment();
    set_environment("RUNI_PROVIDER", "deepseek");
    set_environment("RUNI_MODEL", "env-model");
    set_environment("RUNI_API_KEY", "env-key");
    set_environment("RUNI_BASE_URL", "https://env.example");
    runi::cli::StartupConfigInput input;
    input.provider = "openai";
    input.model = "cli-model";
    input.api_key = "cli-key";
    input.base_url = "https://cli.example";
    const auto config = runi::cli::resolve_startup_config(input);
    require(config.provider == "openai", "CLI provider did not override .env");
    require(config.model == "cli-model", "CLI model did not override .env");
    require(config.api_key == "cli-key", "CLI API key did not override .env");
    require(config.base_url == "https://cli.example", "CLI Base URL did not override .env");
}

void test_existing_provider_scoped_dotenv_contract() {
    clear_configuration_environment();
    set_environment("RUNI_PROVIDER", "deepseek");
    set_environment("RUNI_DEEPSEEK_API_KEY", "scoped-key");
    set_environment("RUNI_DEEPSEEK_API_BASE", "https://api.example/anthropic");
    set_environment("RUNI_DEEPSEEK_MODEL", "scoped-model");
    const auto config = runi::cli::resolve_startup_config();
    require(config.provider == "deepseek", "RUNI_PROVIDER was not used");
    require(config.api_key == "scoped-key", "provider-scoped API key was not used");
    require(config.base_url == "https://api.example/anthropic", "provider-scoped Base URL was not used");
    require(config.model == "scoped-model", "provider-scoped model was not used");
    require(config.protocol == runi::ai::HttpProviderProtocol::AnthropicMessages,
        "DeepSeek Anthropic-compatible Base URL did not select the Messages protocol");
}

void test_context_window_configuration() {
    clear_configuration_environment();
    require(runi::cli::resolve_startup_config().context_window == 128'000,
        "context window must default to 128000 tokens");
    set_environment("RUNI_CONTEXT_WINDOW", "2000000");
    require(runi::cli::resolve_startup_config().context_window == 2'000'000,
        "RUNI_CONTEXT_WINDOW was not applied");
    set_environment("RUNI_CONTEXT_WINDOW", "not-a-number");
    require(runi::cli::resolve_startup_config().context_window == 128'000,
        "invalid RUNI_CONTEXT_WINDOW must fall back to the default");
    set_environment("RUNI_CONTEXT_WINDOW", "0");
    require(runi::cli::resolve_startup_config().context_window == 128'000,
        "zero RUNI_CONTEXT_WINDOW must fall back to the default");
    set_environment("RUNI_CONTEXT_WINDOW", "");
    require(runi::cli::resolve_startup_config().context_window == 128'000,
        "empty RUNI_CONTEXT_WINDOW must fall back to the default");
}

}  // namespace

int main() {
    try {
        test_three_value_dotenv_starts_custom_provider();
        test_canonical_names_and_cli_precedence();
        test_existing_provider_scoped_dotenv_contract();
        test_context_window_configuration();
        clear_configuration_environment();
        std::cout << "startup config tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        clear_configuration_environment();
        std::cerr << "startup config test failed: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
