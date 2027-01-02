// The HTTP server never blocks on a slow client: a WebSocket client that stops reading is
// dropped, and the probes keep answering (SPECIFICATION §9.4).
#include <doctest/doctest.h>

#include "ops/httpserver.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace scopes;

namespace
{
int connectTo(int port)
{
    int const fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    return fd;
}

// Sends `request` and reads until the peer closes or `timeoutMs` passes.
std::string exchange(int port, std::string const& request, int timeoutMs)
{
    int const fd = connectTo(port);
    ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
    std::string answer;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 50) <= 0)
        {
            continue;
        }
        char buf[4096];
        auto const n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        answer.append(buf, buf + n);
    }
    ::close(fd);
    return answer;
}
} // namespace

TEST_CASE("a WebSocket client that stops reading does not stall the server")
{
    HttpServer server;
    server.start(0, [](HttpRequest const& request) {
        HttpResponse response;
        if (request.path == "/ws")
        {
            response.websocket = true;
            return response;
        }
        response.body = "ok";
        return response;
    });
    int const port = server.port();
    REQUIRE(port > 0);
    // The stalled client: upgrades, then never reads again.
    int const stalled = connectTo(port);
    std::string const upgrade = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
    ::send(stalled, upgrade.data(), upgrade.size(), MSG_NOSIGNAL);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    std::string const big(64 * 1024, 'x');
    auto const t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i)
    {
        server.broadcast(big); // 12.8 MB in all: far more than the socket buffers hold
    }
    auto const broadcastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(broadcastMs < 1000);
    auto const t1 = std::chrono::steady_clock::now();
    auto const answer = exchange(port, "GET /livez HTTP/1.1\r\nHost: x\r\n\r\n", 2000);
    auto const probeMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count();
    CHECK(answer.rfind("HTTP/1.1 200", 0) == 0);
    CHECK(probeMs < 1000);
    ::close(stalled);
    server.stop();
}

TEST_CASE("an oversized request head is refused with 431")
{
    HttpServer server;
    server.start(0, [](HttpRequest const&) { return HttpResponse{}; });
    std::string request = "GET / HTTP/1.1\r\nX-Big: " + std::string(70 * 1024, 'a');
    auto const answer = exchange(server.port(), request, 2000);
    CHECK(answer.rfind("HTTP/1.1 431", 0) == 0);
    server.stop();
}

TEST_CASE("a client that half-closes after its request gets the answer")
{
    HttpServer server;
    server.start(0, [](HttpRequest const&) {
        HttpResponse response;
        response.body = std::string(256 * 1024, 'y'); // more than one send
        return response;
    });
    int const fd = connectTo(server.port());
    std::string const request = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
    ::shutdown(fd, SHUT_WR); // EOF on the server side while the reply drains
    std::size_t received = 0;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline)
    {
        char buf[65536];
        auto const n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
        {
            break;
        }
        received += static_cast<std::size_t>(n);
    }
    ::close(fd);
    CHECK(received > 256 * 1024);
    server.stop();
}

TEST_CASE("many idle connections do not keep the probes from answering")
{
    // The usual limit of a container; both ends of each connection are in this process.
    rlimit before{};
    ::getrlimit(RLIMIT_NOFILE, &before);
    rlimit usual = before;
    usual.rlim_cur = std::min<rlim_t>(1024, before.rlim_max);
    ::setrlimit(RLIMIT_NOFILE, &usual);
    HttpServer server;
    server.start(0, [](HttpRequest const&) { return HttpResponse{}; });
    std::vector<int> idle;
    for (int i = 0; i < 600; ++i)
    {
        idle.push_back(connectTo(server.port()));
    }
    CHECK(exchange(server.port(), "GET /livez HTTP/1.1\r\nHost: x\r\n\r\n", 2000).rfind("HTTP/1.1 200", 0) == 0);
    // Whatever the file limit is, at most 256 are still open.
    int open = 0;
    for (int const fd : idle)
    {
        char byte = 0;
        open += ::recv(fd, &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN ? 1 : 0;
    }
    CHECK(open <= 256);
    for (int const fd : idle)
    {
        ::close(fd);
    }
    server.stop();
    ::setrlimit(RLIMIT_NOFILE, &before);
}

TEST_CASE("an exception in the handler answers 500 and the server goes on")
{
    HttpServer server;
    server.start(0, [](HttpRequest const& request) -> HttpResponse {
        if (request.path == "/bad")
        {
            throw std::runtime_error("bad");
        }
        return HttpResponse{};
    });
    CHECK(exchange(server.port(), "GET /bad HTTP/1.1\r\nHost: x\r\n\r\n", 2000).rfind("HTTP/1.1 500", 0) == 0);
    CHECK(exchange(server.port(), "GET /livez HTTP/1.1\r\nHost: x\r\n\r\n", 2000).rfind("HTTP/1.1 200", 0) == 0);
    server.stop();
}

TEST_CASE("a body above 256 KiB is refused with 413, whatever length it gives")
{
    HttpServer server;
    server.start(0, [](HttpRequest const&) { return HttpResponse{}; });
    for (std::string const length : {"262145", "4294967296", "18446744073709551615", "-1", "99999999999999999999999"})
    {
        CAPTURE(length);
        auto const answer = exchange(server.port(), "PUT / HTTP/1.1\r\nHost: x\r\nContent-Length: " + length + "\r\n\r\n", 2000);
        CHECK(answer.rfind("HTTP/1.1 413", 0) == 0);
    }
    std::string const body(262144, ' ');
    CHECK(exchange(server.port(), "PUT / HTTP/1.1\r\nHost: x\r\nContent-Length: 262144\r\n\r\n" + body, 2000).rfind("HTTP/1.1 200", 0) == 0);
    server.stop();
}

TEST_CASE("large answers that nobody reads stay below 64 MiB, the probes still answer")
{
    HttpServer server;
    server.start(0, [](HttpRequest const& request) {
        HttpResponse response;
        response.body = request.path == "/big" ? std::string(8 * 1024 * 1024, 'x') : "ok";
        return response;
    });
    std::vector<int> clients;
    std::string const request = "GET /big HTTP/1.1\r\nHost: x\r\n\r\n";
    for (int i = 0; i < 40; ++i) // 320 MiB, far more than the limit and the socket buffers
    {
        clients.push_back(connectTo(server.port()));
        ::send(clients.back(), request.data(), request.size(), MSG_NOSIGNAL);
    }
    CHECK(exchange(server.port(), "GET /livez HTTP/1.1\r\nHost: x\r\n\r\n", 5000).rfind("HTTP/1.1 200", 0) == 0);
    CHECK(exchange(server.port(), request, 5000).rfind("HTTP/1.1 503", 0) == 0);
    for (int const fd : clients)
    {
        ::close(fd);
    }
    server.stop();
}

TEST_CASE("the origin of a write: the host of the page, or none")
{
    auto const allowed = [](std::string const& origin, std::string const& host, std::string const& forwarded = {}) {
        HttpRequest request;
        request.headers = {{"origin", origin}, {"host", host}, {"x-forwarded-host", forwarded}};
        return originAllowed(request);
    };
    CHECK(originAllowed(HttpRequest{})); // not a browser
    CHECK(allowed("http://scopes.test:8170", "scopes.test:8170"));
    CHECK(allowed("http://Scopes.Test:8170", "scopes.test:8170"));
    CHECK(allowed("https://scopes.test", "scopes.test"));
    CHECK(allowed("https://scopes.test", "scopes.test:443"));
    CHECK(allowed("http://scopes.test:80", "scopes.test"));
    CHECK(allowed("http://[::1]:8170", "[::1]:8170"));
    CHECK(allowed("https://scopes.test", "10.0.0.1:8170", "scopes.test, inner"));
    CHECK_FALSE(allowed("http://other.test", "scopes.test"));
    CHECK_FALSE(allowed("http://scopes.test:9000", "scopes.test:8170"));
    CHECK_FALSE(allowed("http://scopes.test.other.test", "scopes.test"));
    CHECK_FALSE(allowed("https://other.test", "10.0.0.1:8170", "scopes.test"));
    for (std::string const bad : {"null", "scopes.test", "http://", "http://other.test, http://scopes.test", " "})
    {
        CAPTURE(bad);
        CHECK_FALSE(allowed(bad, "scopes.test"));
        CHECK_FALSE(allowed(bad, ""));
    }
}
