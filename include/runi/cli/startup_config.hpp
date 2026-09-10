#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "runi/ai/http_provider.hpp"

namespace runi::cli {

struct StartupConfigInput {
    std::optional<std::string> provider;
    std::optional<std::string> model;
    std::optional<std::string> api_key;
    std::optional<std::string> base_url;
};

struct StartupConfig {
    std::string provider;
    std::string model;
    std::string api_key;
    std::string base_url;
    ai::HttpProviderProtocol protocol{ai::HttpProviderProtocol::OpenAIChatCompletions};
    // Model context window in tokens; drives compaction thresholds.
    std::uint64_t context_window{128'000};
};

// Loads the first .env found from `start` toward the filesystem root. Existing
// process environment variables always win over values in the file.
void load_nearest_dotenv(const std::filesystem::path& start);

// Precedence: command-line input, RUNI_* variables, compatibility aliases,
// provider defaults. Supplying a Base URL without a provider selects the
// OpenAI-compatible `custom` provider.
[[nodiscard]] StartupConfig resolve_startup_config(const StartupConfigInput& input = {});

}  // namespace runi::cli
