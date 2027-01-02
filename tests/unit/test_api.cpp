#include <doctest/doctest.h>

#include "app/state.hpp"
#include "media/timebase.hpp"
#include "ops/api.hpp"
#include "util/jsonutil.hpp"

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace scopes;

namespace
{
struct Fixture
{
    std::string dir;
    std::map<std::string, std::string> env;
    std::unique_ptr<ConfigStore> store;
    Config config;
    std::unique_ptr<AppState> state;
    Metrics metrics;
    std::unique_ptr<Api> api;

    Fixture()
    {
        dir = (std::filesystem::temp_directory_path() / ("scopes-api-" + std::to_string(::getpid()) + "-" + std::to_string(std::rand()))).string();
        std::filesystem::create_directories(dir);
        env = {{"HOST_ID", "test"}, {"NMOS_HOST_ADDRESS", "192.0.2.1"}, {"SCOPES_STATE_DIR", dir}, {"SCOPES_TRACE_COLOR", "white"}};
        store = std::make_unique<ConfigStore>(env);
        store->useFile(dir + "/config.json");
        config = store->effectiveConfig();
        state = std::make_unique<AppState>(config.display);
        api = std::make_unique<Api>(config, *store, *state, metrics, BuildInfo{});
    }
    ~Fixture()
    {
        std::filesystem::remove_all(dir);
    }
    HttpResponse call(std::string method, std::string path, std::string body = {}, std::string type = "application/json")
    {
        HttpRequest request;
        request.method = std::move(method);
        request.path = std::move(path);
        request.body = std::move(body);
        if (!type.empty())
        {
            request.headers["content-type"] = type;
        }
        return api->handle(request);
    }
};

picojson::value parse(std::string const& body)
{
    std::string error;
    auto value = json::parse(body, error);
    REQUIRE(error.empty());
    return value;
}
} // namespace

TEST_CASE("probes follow the heartbeats and the output flow")
{
    Fixture f;
    CHECK(f.call("GET", "/livez").status == 200); // starting is not a stall
    CHECK(f.call("GET", "/readyz").status == 503);
    f.state->beatRenderer(taiNowNs());
    f.state->beatWriter(taiNowNs());
    CHECK(f.call("GET", "/livez").status == 200);
    CHECK(f.call("GET", "/readyz").status == 503); // no output flow yet
    OutputView out;
    out.writing = true;
    f.state->setOutput(out);
    CHECK(f.call("GET", "/readyz").status == 200);
    CHECK(parse(f.call("GET", "/readyz").body).get("timing_trusted").get<bool>());
    f.state->setTimingTrusted(false);
    CHECK(f.call("GET", "/readyz").status == 200);
    CHECK_FALSE(parse(f.call("GET", "/readyz").body).get("timing_trusted").get<bool>());
}

TEST_CASE("livez names the media thread that has not moved for 10 s")
{
    Fixture f;
    auto const beat = [&](std::uint64_t rendererAge, std::uint64_t writerAge) {
        f.state->beatRenderer(taiNowNs() - rendererAge * 1'000'000'000);
        f.state->beatWriter(taiNowNs() - writerAge * 1'000'000'000);
        return f.call("GET", "/livez");
    };
    CHECK(beat(8, 8).status == 200);
    CHECK(beat(11, 0).status == 503);
    CHECK(parse(beat(11, 0).body).get("thread").to_str() == "renderer");
    CHECK(parse(beat(0, 11).body).get("thread").to_str() == "writer");
    CHECK(beat(0, 0).status == 200);
}

TEST_CASE("a sender switched off by IS-05 is ready without a flow, and stays off after a restart")
{
    Fixture f;
    f.state->beatWriter(taiNowNs());
    OutputView out;
    out.enabled = false;
    f.state->setOutput(out);
    CHECK(f.call("GET", "/readyz").status == 200);
    CHECK_FALSE(parse(f.call("GET", "/api/v1/output").body).get("enabled").get<bool>());

    CHECK(loadSenderEnabled(f.dir));
    CHECK(saveSenderEnabled(f.dir, false));
    CHECK_FALSE(loadSenderEnabled(f.dir));
    CHECK(saveSenderEnabled(f.dir, true));
    CHECK(loadSenderEnabled(f.dir));
    for (char const* broken : {"", "[]", "{\"senders\":{}}", "{\"senders\":[]}", "{\"senders\":[{\"enable\":0}]}"})
    {
        std::ofstream(f.dir + "/senders.json") << broken;
        CHECK(loadSenderEnabled(f.dir));
    }
}

TEST_CASE("PATCH /api/v1/scope: valid subsets apply and persist, invalid ones change nothing")
{
    Fixture f;
    auto ok = f.call("PATCH", "/api/v1/scope", R"({"update_rate":"frame","intensity":150,"caption":false})");
    CHECK(ok.status == 200);
    CHECK(f.state->settings()->updateRate == 0);
    CHECK(f.state->settings()->intensity == 150);
    CHECK_FALSE(f.state->settings()->caption);
    CHECK(f.store->sourceOf("SCOPES_INTENSITY") == SettingSource::File);
    auto const body = parse(ok.body);
    CHECK(body.get("scope").get("update_rate").get<std::string>() == "frame");
    // Environment keys apply live and are listed as not persisted.
    auto env = f.call("PATCH", "/api/v1/scope", R"({"trace_color":"amber"})");
    CHECK(env.status == 200);
    CHECK(f.state->settings()->traceColor == "amber");
    CHECK(parse(env.body).get("not_persisted").get(0).get<std::string>() == "trace_color");
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"intensity":0})").status == 400);
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"intensity":1001})").status == 400);
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"intensity":10,"mode":"rainbow"})").status == 400);
    CHECK(f.state->settings()->intensity == 150);
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"intensity":1000})").status == 200);
    CHECK(f.state->settings()->intensity == 1000);
    auto wide = f.call("PATCH", "/api/v1/scope", R"({"graticule_width":3})");
    CHECK(wide.status == 200);
    CHECK(f.state->settings()->graticuleWidth == 3);
    CHECK(parse(wide.body).get("scope").get("graticule_width").get<double>() == 3);
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"graticule_width":5})").status == 400);
    // The vectorscope and its zoom (1.3.0), live.
    auto vector = f.call("PATCH", "/api/v1/scope", R"({"mode":"vectorscope","vector_zoom":2})");
    CHECK(vector.status == 200);
    CHECK(f.state->settings()->mode == "vectorscope");
    CHECK(f.state->settings()->vectorZoom == 2);
    CHECK(parse(vector.body).get("scope").get("vector_zoom").get<double>() == 2);
    CHECK(parse(vector.body).get("scope").get("title").get<std::string>() == "Vectorscope");
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"vector_zoom":3})").status == 400);
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"trace_color":"picture"})").status == 200);
    CHECK(f.state->settings()->traceColor == "picture");
    CHECK(f.call("PATCH", "/api/v1/scope", R"({"web_port":1})").status == 400);
    CHECK(f.call("PATCH", "/api/v1/scope", "not json").status == 400);
    CHECK(f.call("DELETE", "/api/v1/scope").status == 405);
}

TEST_CASE("config: list, restart keys, export and import")
{
    Fixture f;
    auto const list = parse(f.call("GET", "/api/v1/config").body);
    CHECK(list.get("settings").get<picojson::array>().size() > 40);
    auto const put = f.call("PUT", "/api/v1/config", R"({"NMOS_LABEL":"Scope 1"})");
    CHECK(put.status == 200);
    CHECK(parse(put.body).get("restart_required").get<bool>());
    CHECK(f.call("PUT", "/api/v1/config", R"({"SCOPES_TRACE_COLOR":"green"})").status == 400); // environment
    saveRoute(f.dir, Route{true, "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb", ""});
    auto const exported = f.call("GET", "/api/v1/config/export");
    CHECK(exported.status == 200);
    auto const doc = parse(exported.body);
    CHECK(doc.get("secrets").get<bool>() == false);
    CHECK(doc.get("settings").get("NMOS_LABEL").get<std::string>() == "Scope 1");
    CHECK(doc.get("routes").get("routes").get(0).get("flow_id").get<std::string>() == "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb");
    auto const imported = f.call("POST", "/api/v1/config/import", exported.body);
    CHECK(imported.status == 200);
    auto const result = parse(imported.body);
    bool skippedColor = false;
    for (auto const& key : result.get("skipped").get<picojson::array>())
    {
        skippedColor = skippedColor || key.get<std::string>() == "SCOPES_TRACE_COLOR";
    }
    CHECK(skippedColor);
    CHECK(loadRoute(f.dir)->flowId == "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb");
    // CSRF: a cross-site form posts text/plain; routes are validated.
    CHECK(f.call("POST", "/api/v1/config/import", exported.body, "text/plain").status == 415);
    CHECK(f.call("POST", "/api/v1/config/import", exported.body, "").status == 415);
    CHECK(f.call("POST", "/api/v1/config/import", R"({"routes":{"routes":[{"enable":true,"flow_id":"../../etc"}]}})").status == 400);
    CHECK(f.call("POST", "/api/v1/config/import", R"({"routes":{"routes":"x"}})").status == 400);
    CHECK(loadRoute(f.dir)->flowId == "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb");
    auto const envText = f.call("GET", "/api/v1/config/env").body;
    CHECK(envText.find("NMOS_LABEL=Scope 1\n") != std::string::npos);
}

TEST_CASE("info, status, metrics, unknown paths")
{
    Fixture f;
    auto const info = parse(f.call("GET", "/api/v1/info").body);
    CHECK(info.get("name").get<std::string>() == "mxl-scopes");
    CHECK(info.get("simd").get("level").is<std::string>());
    CHECK(info.get("preview").get("path").get<std::string>() == "mxl-scopes/scope");
    CHECK(f.call("GET", "/api/v1/status").status == 200);
    CHECK(f.call("GET", "/statusz").status == 200);
    f.metrics.inc("updates_total", {{"mode", "luma"}});
    f.metrics.observe("analyse_seconds", {{"mode", "luma"}}, 0.0015);
    auto const metrics = f.call("GET", "/metrics").body;
    CHECK(metrics.find("mxl_scopes_updates_total{mode=\"luma\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_scopes_analyse_seconds_bucket{le=\"0.002\",mode=\"luma\"} 1") != std::string::npos);
    CHECK(metrics.find("mxl_scopes_analyse_seconds_bucket{le=\"+Inf\",mode=\"luma\"} 1") != std::string::npos);
    f.metrics.inc("output_frames_total", {}, 1234567);
    CHECK(f.call("GET", "/metrics").body.find("mxl_scopes_output_frames_total 1234567\n") != std::string::npos);
    CHECK(f.call("GET", "/nope").status == 404);
    CHECK(f.call("GET", "/api/v1/snapshot.png").status == 503);
}

TEST_CASE("routes.json round trip")
{
    Fixture f;
    Route route{true, "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb", "cccccccc-cccc-4ccc-8ccc-cccccccccccc"};
    REQUIRE(saveRoute(f.dir, route));
    CHECK(loadRoute(f.dir) == route);
}

TEST_CASE("process metrics: CPU, resident memory, start time, open files without the prefix")
{
    auto const text = Metrics::renderProcess();
    for (auto const* name : {"process_cpu_seconds_total ", "process_resident_memory_bytes ", "process_start_time_seconds ", "process_open_fds "})
    {
        CAPTURE(name);
        auto const at = text.find(std::string("\n") + name);
        REQUIRE(at != std::string::npos);
        // The CPU time of a test that just started can be 0 clock ticks.
        auto const value = text.substr(at + 1 + std::string(name).size(), text.find('\n', at + 1) - at - 1 - std::string(name).size());
        CHECK(std::stod(value) >= (std::string(name).rfind("process_cpu", 0) == 0 ? 0.0 : 1.0));
        CHECK(value.find_first_of("eE") == std::string::npos); // never 1.23457e+06
    }
    Fixture f;
    CHECK(f.call("GET", "/metrics").body.find("\nprocess_resident_memory_bytes ") != std::string::npos);
}

TEST_CASE("JSON nested too deeply is refused, not parsed")
{
    auto const repeat = [](std::string const& part, int count) {
        std::string out;
        for (int i = 0; i < count; ++i)
        {
            out += part;
        }
        return out;
    };
    auto const problem = [](std::string const& body) {
        std::string error;
        json::parse(body, error);
        return error;
    };
    CHECK_FALSE(problem(repeat("[", 100000)).empty());
    CHECK_FALSE(problem(repeat("{\"a\":", 60000)).empty());
    CHECK(problem(repeat("[", 64) + repeat("]", 64)).empty());
    CHECK_FALSE(problem(repeat("[", 65) + repeat("]", 65)).empty());
    // Brackets in a string and next to each other do not count.
    CHECK(problem("[\"\\\"" + repeat("[", 1000) + "\"]").empty());
    CHECK(problem("[" + repeat("[],", 1000) + "[]]").empty());
    Fixture f;
    CHECK(f.call("PUT", "/api/v1/config", repeat("[", 100000)).status == 400);
    CHECK(f.call("PATCH", "/api/v1/scope", repeat("[", 100000)).status == 400);
    CHECK(f.call("POST", "/api/v1/config/import", repeat("{\"a\":", 60000)).status == 400);
}

TEST_CASE("a page of another site changes nothing")
{
    Fixture f;
    auto const call = [&](std::string const& method, std::string const& path, std::string const& origin, std::string const& body = "{}") {
        HttpRequest request;
        request.method = method;
        request.path = path;
        request.body = body;
        request.headers = {{"content-type", "application/json"}, {"host", "scopes.test:8170"}};
        if (!origin.empty())
        {
            request.headers["origin"] = origin;
        }
        return f.api->handle(request);
    };
    std::string const mode = "{\"mode\":\"rgb-parade\"}";
    for (std::string const origin : {"http://other.test", "null"})
    {
        CAPTURE(origin);
        CHECK(call("PATCH", "/api/v1/scope", origin, mode).status == 403);
        CHECK(call("PUT", "/api/v1/config", origin, "{\"SCOPES_MODE\":\"rgb-parade\"}").status == 403);
        CHECK(call("POST", "/api/v1/config/import", origin).status == 403);
        CHECK(call("GET", "/api/v1/events", origin).status == 403);
        CHECK_FALSE(call("GET", "/api/v1/events", origin).websocket);
        auto const read = call("GET", "/api/v1/scope", origin); // without CORS the browser keeps it from the page
        CHECK(read.status == 200);
        CHECK(read.headers.empty());
    }
    CHECK(f.state->settings()->mode == "luma");
    CHECK(call("GET", "/api/v1/events", "http://scopes.test:8170").websocket);
    CHECK(call("GET", "/api/v1/events", "").websocket);
    CHECK(call("PATCH", "/api/v1/scope", "http://scopes.test:8170", mode).status == 200);
    CHECK(f.state->settings()->mode == "rgb-parade");
}

TEST_CASE("JSON with a number that no double holds is refused")
{
    Fixture f;
    for (std::string const body : {"{\"a\":1e999}", "{\"a\":-1e999}", "{\"settings\":{\"a\":[1e999]}}"})
    {
        CAPTURE(body);
        CHECK(f.call("PUT", "/api/v1/config", body).status == 400);
        CHECK(f.call("PATCH", "/api/v1/scope", body).status == 400);
        CHECK(f.call("POST", "/api/v1/config/import", body).status == 400);
    }
}

TEST_CASE("whole numbers are checked before they are used")
{
    auto const value = [](std::string const& text) {
        std::string error;
        return json::fieldInt(json::parse("{\"n\":" + text + "}", error), "n", 1, 7680);
    };
    CHECK(value("1") == 1);
    CHECK(value("7680") == 7680);
    for (std::string const text : {"0", "-1", "1.5", "7681", "2147483647", "4294967297", "1e300", "-1e300", "1e999", "\"1920\"", "null", "[1]"})
    {
        CAPTURE(text);
        CHECK_FALSE(value(text));
    }
    CHECK_FALSE(json::fieldInt(picojson::value(), "n", 1, 7680));
}
