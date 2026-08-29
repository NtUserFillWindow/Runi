#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <stop_token>
#include <string>

#include "runi/core/result.hpp"

namespace runi {

struct HttpResponse {
    int status{0};
    std::string body;
    std::map<std::string, std::string, std::less<>> headers;
};

struct HttpStreamCallbacks {
    std::function<Result<void>(
        int status,
        const std::map<std::string, std::string, std::less<>>& headers)> on_headers;
    std::function<Result<void>(std::string_view chunk)> on_chunk;
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;
    [[nodiscard]] virtual Result<HttpResponse> post(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds timeout) const = 0;
    [[nodiscard]] virtual Result<HttpResponse> post_stream(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds timeout,
        const HttpStreamCallbacks& callbacks,
        std::stop_token stop_token) const;
};

class HttpClient final : public IHttpClient {
public:
    [[nodiscard]] Result<HttpResponse> post(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds timeout) const override;
    [[nodiscard]] Result<HttpResponse> post_stream(
        const std::string& url,
        const std::map<std::string, std::string, std::less<>>& headers,
        std::string_view body,
        std::chrono::milliseconds timeout,
        const HttpStreamCallbacks& callbacks,
        std::stop_token stop_token) const override;
};

}  // namespace runi
