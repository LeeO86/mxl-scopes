#pragma once

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace scopes
{
struct HttpRequest
{
    std::string method;
    std::string path;
    std::string query;
    std::string body;
    std::map<std::string, std::string> headers;
};

struct HttpResponse
{
    int status = 200;
    std::string contentType = "text/plain";
    std::string body;
    bool websocket = false;
    // Extra response headers (CSP of the widget routes, CORS of /widgets).
    std::vector<std::pair<std::string, std::string>> headers{};
};

using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

// Whether a write or a WebSocket may come from this Origin: none (not a browser), or the host that the
// browser asked for (Host, or X-Forwarded-Host behind a proxy). Upper and lower case are the same, 80 and
// 443 count as no port, and the scheme is not compared: behind an HTTPS proxy this server sees only HTTP.
// `null` and anything unreadable are refused.
bool originAllowed(HttpRequest const& request);

class HttpServer
{
public:
    HttpServer();
    ~HttpServer();
    HttpServer(HttpServer const&) = delete;
    HttpServer& operator=(HttpServer const&) = delete;

    void start(int port, HttpHandler handler);
    void stop();
    [[nodiscard]] int port() const;
    void broadcast(std::string const& text);

private:
    struct Impl;
    Impl* impl_;
};
} // namespace scopes
