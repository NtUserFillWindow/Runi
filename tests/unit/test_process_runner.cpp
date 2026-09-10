#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "runi/tool/process_runner.hpp"

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

void test_stop_token_terminates_process_tree() {
    runi::ProcessRequest request;
#ifdef _WIN32
    request.command = "ping 127.0.0.1 -n 31 >nul";
#else
    request.command = "sleep 30";
#endif
    request.working_directory = std::filesystem::current_path();
    request.timeout = std::chrono::seconds(40);

    runi::ProcessRunner runner;
    std::stop_source source;
    std::promise<runi::Result<runi::ProcessResult>> completion;
    auto future = completion.get_future();
    const auto started = std::chrono::steady_clock::now();
    std::jthread worker([&] {
        completion.set_value(runner.run(request, source.get_token()));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    source.request_stop();

    require(future.wait_for(std::chrono::seconds(3)) == std::future_status::ready,
        "cancelled process did not settle promptly");
    const auto result = future.get();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    require(!result.has_value(), "cancelled process unexpectedly succeeded");
    require(result.error().code == "process_aborted", "cancelled process returned the wrong typed error");
    require(elapsed < std::chrono::seconds(3), "process cancellation exceeded its latency bound");
}

void test_pre_cancelled_request_never_starts() {
    runi::ProcessRequest request;
    request.command = "echo should-not-run";
    request.working_directory = std::filesystem::current_path();
    std::stop_source source;
    source.request_stop();
    runi::ProcessRunner runner;
    const auto result = runner.run(request, source.get_token());
    require(!result.has_value() && result.error().code == "process_aborted",
        "pre-cancelled process request was not rejected");
}

#ifdef _WIN32
void test_console_output_transcoding() {
    // cmd.exe writes localized text in the console code page (GBK here);
    // it must arrive in the tool result as UTF-8.
    const std::string gbk = "\xD6\xD0\xCE\xC4 output";
    const auto transcoded = runi::console_output_to_utf8(gbk, 936);
    require(transcoded == "\xE4\xB8\xAD\xE6\x96\x87 output",
        "GBK console output was not transcoded to UTF-8");
    // Valid UTF-8 output (e.g. after `chcp 65001`) stays untouched.
    const std::string utf8 = "\xE4\xB8\xAD\xE6\x96\x87";
    require(runi::console_output_to_utf8(utf8, 936) == utf8,
        "valid UTF-8 console output was rewritten");
    // Bytes invalid in both encodings pass through for JSON sanitization.
    const std::string binary = "\xFF\xFE\x01\x00";
    require(runi::console_output_to_utf8(binary, 936) == binary,
        "binary console output should pass through unchanged");
}
#endif

}  // namespace

int main() {
    try {
        test_stop_token_terminates_process_tree();
        test_pre_cancelled_request_never_starts();
#ifdef _WIN32
        test_console_output_transcoding();
#endif
        std::cout << "Process runner tests passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception& value) {
        std::cerr << "Process runner test failure: " << value.what() << '\n';
        return EXIT_FAILURE;
    }
}
