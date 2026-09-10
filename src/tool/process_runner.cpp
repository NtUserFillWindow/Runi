#include "runi/tool/process_runner.hpp"

#include <array>
#include <cstdio>
#include <future>
#include <map>
#include <sstream>
#include <thread>
#include <vector>

#include "runi/core/utf8.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace runi {
namespace {

#ifdef _WIN32

std::wstring widen(std::string_view text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::string read_pipe(HANDLE handle) {
    std::string output;
    std::array<char, 4096> buffer{};
    DWORD count = 0;
    while (ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) && count > 0) {
        output.append(buffer.data(), count);
    }
    CloseHandle(handle);
    return output;
}

struct CaseInsensitiveWideLess {
    bool operator()(const std::wstring& left, const std::wstring& right) const noexcept {
        return _wcsicmp(left.c_str(), right.c_str()) < 0;
    }
};

std::vector<wchar_t> environment_block(
    const std::map<std::string, std::string, std::less<>>& overrides,
    bool inherit) {
    std::map<std::wstring, std::wstring, CaseInsensitiveWideLess> values;
    if (inherit) {
        LPWCH raw = GetEnvironmentStringsW();
        if (raw != nullptr) {
            for (const wchar_t* item = raw; *item != L'\0'; item += std::wcslen(item) + 1) {
                const std::wstring entry(item);
                const auto separator = entry.find(L'=', entry.starts_with(L'=') ? 1 : 0);
                if (separator != std::wstring::npos) {
                    values[entry.substr(0, separator)] = entry.substr(separator + 1);
                }
            }
            FreeEnvironmentStringsW(raw);
        }
    }
    for (const auto& [name, value] : overrides) values[widen(name)] = widen(value);

    std::vector<wchar_t> block;
    for (const auto& [name, value] : values) {
        block.insert(block.end(), name.begin(), name.end());
        block.push_back(L'=');
        block.insert(block.end(), value.begin(), value.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

#endif

}  // namespace

#ifdef _WIN32

std::string console_output_to_utf8(std::string raw, unsigned int codepage) {
    if (utf8::valid(raw) || codepage == 0 || raw.empty()) return raw;
    const auto wide_size = MultiByteToWideChar(
        static_cast<UINT>(codepage), MB_ERR_INVALID_CHARS,
        raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wide_size <= 0) return raw;
    std::wstring wide(static_cast<std::size_t>(wide_size), L'\0');
    MultiByteToWideChar(
        static_cast<UINT>(codepage), MB_ERR_INVALID_CHARS,
        raw.data(), static_cast<int>(raw.size()), wide.data(), wide_size);
    const auto utf8_size = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), wide_size, nullptr, 0, nullptr, nullptr);
    if (utf8_size <= 0) return raw;
    std::string utf8(static_cast<std::size_t>(utf8_size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), wide_size, utf8.data(), utf8_size, nullptr, nullptr);
    return utf8;
}

#endif

Result<ProcessResult> ProcessRunner::run(
    const ProcessRequest& request,
    std::stop_token stop_token) const {
    if (request.command.empty()) return Result<ProcessResult>::failure(make_error(
        ErrorCategory::Validation, "empty_command", "command must not be empty"));
    if (stop_token.stop_requested()) return Result<ProcessResult>::failure(make_error(
        ErrorCategory::ToolExecution, "process_aborted", "Command was cancelled before it started."));
#ifdef _WIN32
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE stdout_read = nullptr;
    HANDLE stdout_write = nullptr;
    HANDLE stderr_read = nullptr;
    HANDLE stderr_write = nullptr;
    if (!CreatePipe(&stdout_read, &stdout_write, &attributes, 0)) {
        return Result<ProcessResult>::failure(make_error(
            ErrorCategory::ToolExecution, "pipe_create_failed", "Could not create process output pipes."));
    }
    if (!CreatePipe(&stderr_read, &stderr_write, &attributes, 0)) {
        CloseHandle(stdout_read);
        CloseHandle(stdout_write);
        return Result<ProcessResult>::failure(make_error(
            ErrorCategory::ToolExecution, "pipe_create_failed", "Could not create process output pipes."));
    }
    SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = stdout_write;
    startup.hStdError = stderr_write;
    PROCESS_INFORMATION process{};

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job == nullptr || !SetInformationJobObject(
            job, JobObjectExtendedLimitInformation, &job_limits, sizeof(job_limits))) {
        if (job != nullptr) CloseHandle(job);
        CloseHandle(stdout_read);
        CloseHandle(stdout_write);
        CloseHandle(stderr_read);
        CloseHandle(stderr_write);
        return Result<ProcessResult>::failure(make_error(
            ErrorCategory::ToolExecution, "job_create_failed", "Could not create a cancellable process job."));
    }

    auto command_line = widen("cmd.exe /D /S /C \"" + request.command + "\"");
    command_line.push_back(L'\0');
    const auto directory = widen(request.working_directory.string());
    auto environment = environment_block(request.environment, request.inherit_environment);
    const bool use_custom_environment = !request.environment.empty() || !request.inherit_environment;
    const BOOL created = CreateProcessW(
        nullptr,
        command_line.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED |
            (use_custom_environment ? CREATE_UNICODE_ENVIRONMENT : 0),
        use_custom_environment ? environment.data() : nullptr,
        directory.empty() ? nullptr : directory.c_str(),
        &startup,
        &process);
    CloseHandle(stdout_write);
    CloseHandle(stderr_write);
    if (!created) {
        CloseHandle(job);
        CloseHandle(stdout_read);
        CloseHandle(stderr_read);
        return Result<ProcessResult>::failure(make_error(
            ErrorCategory::ToolExecution, "process_start_failed", "Could not start shell command."));
    }
    if (!AssignProcessToJobObject(job, process.hProcess)) {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(job);
        CloseHandle(stdout_read);
        CloseHandle(stderr_read);
        return Result<ProcessResult>::failure(make_error(
            ErrorCategory::ToolExecution, "job_assign_failed", "Could not attach the shell command to its process job."));
    }
    ResumeThread(process.hThread);

    auto stdout_future = std::async(std::launch::async, read_pipe, stdout_read);
    auto stderr_future = std::async(std::launch::async, read_pipe, stderr_read);
    const auto deadline = std::chrono::steady_clock::now() + request.timeout;
    bool timed_out = false;
    bool aborted = false;
    while (true) {
        const DWORD wait_result = WaitForSingleObject(process.hProcess, 25);
        if (wait_result == WAIT_OBJECT_0) break;
        if (wait_result == WAIT_FAILED) {
            TerminateJobObject(job, 1);
            WaitForSingleObject(process.hProcess, INFINITE);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            CloseHandle(job);
            static_cast<void>(stdout_future.get());
            static_cast<void>(stderr_future.get());
            return Result<ProcessResult>::failure(make_error(
                ErrorCategory::ToolExecution, "process_wait_failed", "Could not wait for the shell command."));
        }
        if (stop_token.stop_requested()) {
            aborted = true;
            TerminateJobObject(job, 1);
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            TerminateJobObject(job, 1);
            break;
        }
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    CloseHandle(job);

    ProcessResult result;
    result.exit_code = static_cast<int>(exit_code);
    // Console children (cmd.exe, PowerShell) write localized text in the
    // console code page, e.g. GBK on Chinese Windows; normalize it to UTF-8.
    UINT console_codepage = GetConsoleOutputCP();
    if (console_codepage == 0) console_codepage = GetOEMCP();
    result.stdout_text = console_output_to_utf8(stdout_future.get(), console_codepage);
    result.stderr_text = console_output_to_utf8(stderr_future.get(), console_codepage);
    result.timed_out = timed_out;
    if (aborted) return Result<ProcessResult>::failure(make_error(
        ErrorCategory::ToolExecution, "process_aborted", "Command was cancelled."));
    if (timed_out) return Result<ProcessResult>::failure(make_error(
        ErrorCategory::Timeout, "process_timeout", "Command timed out after " + std::to_string(request.timeout.count()) + " seconds."));
    return Result<ProcessResult>::success(std::move(result));
#else
    const auto command = "cd \"" + request.working_directory.string() + "\" && " + request.command + " 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) return Result<ProcessResult>::failure(make_error(
        ErrorCategory::ToolExecution, "process_start_failed", "Could not start shell command."));
    std::array<char, 4096> buffer{};
    std::string output;
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) output += buffer.data();
    const int status = pclose(pipe);
    ProcessResult result;
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : status;
    result.stdout_text = std::move(output);
    return Result<ProcessResult>::success(std::move(result));
#endif
}

}  // namespace runi
