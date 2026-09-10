#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <stop_token>
#include <string>

#include "runi/core/result.hpp"

namespace runi {

struct ProcessRequest {
    std::string command;
    std::filesystem::path working_directory;
    std::map<std::string, std::string, std::less<>> environment;
    std::chrono::seconds timeout{20};
    bool inherit_environment{true};
};

struct ProcessResult {
    int exit_code{0};
    std::string stdout_text;
    std::string stderr_text;
    bool timed_out{false};
};

class IProcessRunner {
public:
    virtual ~IProcessRunner() = default;
    [[nodiscard]] virtual Result<ProcessResult> run(
        const ProcessRequest& request,
        std::stop_token stop_token = {}) const = 0;
};

class ProcessRunner final : public IProcessRunner {
public:
    [[nodiscard]] Result<ProcessResult> run(
        const ProcessRequest& request,
        std::stop_token stop_token = {}) const override;
};

#ifdef _WIN32
// Normalizes captured process output: valid UTF-8 is returned unchanged;
// otherwise the bytes are treated as text in the given console code page
// (GBK on Chinese systems) and transcoded to UTF-8. Text that is invalid in
// both encodings is returned unchanged so downstream JSON sanitization can
// replace it.
[[nodiscard]] std::string console_output_to_utf8(std::string raw, unsigned int codepage);
#endif

}  // namespace runi
