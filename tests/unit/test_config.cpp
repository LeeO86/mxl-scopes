#include <doctest/doctest.h>

#include "config/config.hpp"
#include "config/store.hpp"
#include "domain/scan.hpp"
#include "util/atomicfile.hpp"
#include "nmos/ids.hpp"
#include "util/uuid.hpp"

#include <filesystem>
#include <fstream>
#include <unistd.h>

using namespace scopes;

namespace
{
std::map<std::string, std::string> base()
{
    return {{"HOST_ID", "test-host"}, {"NMOS_HOST_ADDRESS", "192.0.2.10"}};
}

std::string tempDir()
{
    auto dir = std::filesystem::temp_directory_path() / ("scopes-test-" + std::to_string(::getpid()) + "-" + std::to_string(std::rand()));
    std::filesystem::create_directories(dir);
    return dir.string();
}
} // namespace

TEST_CASE("defaults")
{
    auto const cfg = loadConfig(base(), {});
    CHECK(cfg.display.mode == "luma");
    CHECK(cfg.display.updateRate == 25);
    CHECK(cfg.display.graticuleUnits == "mv");
    CHECK(cfg.display.graticuleWidth == 1);
    CHECK(cfg.display.traceColor == "green");
    CHECK(cfg.outputWidth == 1920);
    CHECK(cfg.outputHeight == 1080);
    CHECK_FALSE(cfg.outputRate.has_value());
    CHECK(cfg.webPort == 8170);
    CHECK(cfg.nmosPort == 3322);
    CHECK(cfg.mediamtxRtspPort == 8574);
    CHECK(cfg.mediamtxWhepPort == 8579);
    CHECK(cfg.mediamtxHlsPort == 8578);
    CHECK(cfg.mediamtxIcePort == 8279);
    CHECK(cfg.nmosSeed == "test-host-scopes");
    CHECK(cfg.outputDomainId == makeNmosIds("test-host-scopes").domain);
    CHECK(cfg.outputDomainDir == "/Volumes/mxl/scopes-" + cfg.outputDomainId.substr(0, 8));
    CHECK(cfg.stateDir == "/config");
    CHECK(cfg.nmosQueryPort == 3211);
}

TEST_CASE("environment beats the file, the file beats the defaults")
{
    auto env = base();
    env["SCOPES_UPDATE_RATE"] = "frame";
    auto const cfg = loadConfig(env, {{"SCOPES_UPDATE_RATE", "10"}, {"SCOPES_INTENSITY", "150"}});
    CHECK(cfg.display.updateRate == 0);
    CHECK(cfg.display.intensity == 150);
    CHECK(loadConfig(env, {{"SCOPES_INTENSITY", "1000"}}).display.intensity == 1000);
    // 1.3.0: the vectorscope, its zoom and the picture trace colour.
    auto const vector = loadConfig(env, {{"SCOPES_MODE", "vectorscope"}, {"SCOPES_VECTOR_ZOOM", "5"}, {"SCOPES_TRACE_COLOR", "picture"}});
    CHECK(vector.display.mode == "vectorscope");
    CHECK(vector.display.vectorZoom == 5);
    CHECK(vector.display.traceColor == "picture");
    CHECK(loadConfig(env, {}).display.vectorZoom == 1);
    CHECK(loadConfig(env, {{"SCOPES_VECTOR_ZOOM", "2"}}).display.vectorZoom == 2);
}

TEST_CASE("invalid values are configuration errors (exit 78)")
{
    std::vector<std::pair<std::string, std::string>> bad = {
        {"SCOPES_MODE", "waveform"},
        {"SCOPES_MODE", "luma-chroma"},
        {"SCOPES_VECTOR_ZOOM", "0"},
        {"SCOPES_VECTOR_ZOOM", "3"},
        {"SCOPES_VECTOR_ZOOM", "10"},
        {"SCOPES_UPDATE_RATE", "0.5"},
        {"SCOPES_UPDATE_RATE", "61"},
        {"SCOPES_UPDATE_RATE", "fast"},
        {"SCOPES_LINE_STEP", "9"},
        {"SCOPES_PIXEL_STEP", "4"},
        {"SCOPES_RANGE", "wide"},
        {"SCOPES_GRATICULE_LEVEL", "101"},
        {"SCOPES_GRATICULE_WIDTH", "0"},
        {"SCOPES_GRATICULE_WIDTH", "5"},
        {"SCOPES_INTENSITY", "0"},
        {"SCOPES_INTENSITY", "1001"},
        {"SCOPES_TRACE_COLOR", "red"},
        {"SCOPES_TRACE_COLOR", "colour"},
        {"SCOPES_OUTPUT_FORMAT", "1921x1080"},
        {"SCOPES_OUTPUT_FORMAT", "7680x4320"},
        {"SCOPES_OUTPUT_RATE", "120"},
        {"SCOPES_BACKEND", "cuda"},
        {"SCOPES_SIMD", "avx512vl"},
        {"SCOPES_THREADS", "9"},
        {"SCOPES_PREVIEW_HEIGHT", "541"},
        {"WEB_PORT", "0"},
        {"NMOS_HOST_ADDRESS", "127.0.0.1"},
        {"NMOS_TAGS", "[1]"},
        {"WIDGET_FRAME_ANCESTORS", "'self'; script-src *"},
        {"PREVIEW_PUBLISH_URL", "http://host"},
        {"LOG_LEVEL", "loud"},
    };
    for (auto const& [key, value] : bad)
    {
        CAPTURE(key);
        CAPTURE(value);
        auto env = base();
        env[key] = value;
        CHECK_THROWS_AS(loadConfig(env, {}), ConfigError);
    }
    CHECK_THROWS_AS(loadConfig(base(), {{"NOT_A_KEY", "1"}}), ConfigError);
}

TEST_CASE("SCOPES_THREADS 1-8 (strip workers, M2)")
{
    for (auto const* value : {"1", "2", "8"})
    {
        auto env = base();
        env["SCOPES_THREADS"] = value;
        CHECK(loadConfig(env, {}).threads == std::stoi(value));
    }
    auto env = base();
    env["SCOPES_THREADS"] = "0";
    CHECK_THROWS_AS(loadConfig(env, {}), ConfigError);
}

TEST_CASE("ports must not collide; MediaMTX ports count only in own mode")
{
    auto env = base();
    env["WEB_PORT"] = "3322";
    CHECK_THROWS_AS(loadConfig(env, {}), ConfigError);
    env = base();
    env["NMOS_PORT"] = "8169";
    env["WEB_PORT"] = "8170";
    CHECK_THROWS_AS(loadConfig(env, {}), ConfigError); // NMOS_PORT + 1
    env = base();
    env["MEDIAMTX_WHEP_PORT"] = "8170";
    CHECK_THROWS_AS(loadConfig(env, {}), ConfigError);
    env["PREVIEW_PUBLISH_URL"] = "rtsp://mediamtx:8554";
    CHECK_NOTHROW(loadConfig(env, {}));
}

TEST_CASE("unknown environment variables are ignored")
{
    auto env = base();
    env["MXL_REF"] = "abc";
    env["SCOPES_SOMETHING"] = "x";
    CHECK_NOTHROW(loadConfig(env, {}));
}

TEST_CASE("rates and update rates")
{
    CHECK(parseRateToken("5994")->num == 60000);
    CHECK(parseRateToken("5994")->den == 1001);
    CHECK(parseRateToken("30000/1001")->den == 1001);
    CHECK_FALSE(parseRateToken("12").has_value());
    CHECK(rateToken(Rate{50, 1}) == "50");
    CHECK(rateToken(Rate{60000, 1001}) == "5994");
    CHECK(parseUpdateRate("frame") == 0);
    CHECK(parseUpdateRate("12.5") == 12.5);
    auto env = base();
    env["SCOPES_OUTPUT_RATE"] = "2997";
    CHECK(loadConfig(env, {}).outputRate->num == 30000);
}

TEST_CASE("UUIDv5 ids are stable and distinct")
{
    auto const a = makeNmosIds("seed");
    auto const b = makeNmosIds("seed");
    CHECK(a.node == b.node);
    CHECK(isUuid(a.node));
    CHECK(a.node != a.device);
    CHECK(a.receiver != a.sender);
    CHECK(a.flow("1920x1080p50") != a.flow("1920x1080p5994"));
    CHECK(a.node[14] == '5');
    // RFC 4122 URL namespace, name "mxl-scopes/seed/node".
    CHECK(a.node == uuidV5(kUuidNamespaceUrl, "mxl-scopes/seed/node"));
}

TEST_CASE("store: file layer, atomic writes, live keys over the environment")
{
    auto const dir = tempDir();
    auto env = base();
    env["SCOPES_MODE"] = "luma";
    ConfigStore store(env);
    store.useFile(dir + "/config.json");
    auto updated = store.update({{"SCOPES_INTENSITY", std::string("200")}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(updated));
    CHECK(store.effectiveConfig().display.intensity == 200);
    CHECK(store.sourceOf("SCOPES_INTENSITY") == SettingSource::File);
    CHECK(std::filesystem::exists(dir + "/config.json"));
    // A key set in the environment cannot be saved to the file ...
    CHECK(std::holds_alternative<std::string>(store.update({{"SCOPES_MODE", std::string("luma")}})));
    // ... but the scope PATCH applies it live until the restart.
    auto live = store.applyLive({{"SCOPES_UPDATE_RATE", "frame"}, {"SCOPES_MODE", "luma"}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(live));
    CHECK(std::get<ConfigStore::UpdateResult>(live).notPersisted == std::vector<std::string>{"SCOPES_MODE"});
    CHECK(store.effectiveConfig().display.updateRate == 0);
    // Invalid values change nothing.
    CHECK(std::holds_alternative<std::string>(store.applyLive({{"SCOPES_INTENSITY", "1001"}})));
    CHECK(store.effectiveConfig().display.intensity == 200);
    // Restart keys are not live.
    CHECK(std::holds_alternative<std::string>(store.applyLive({{"WEB_PORT", "8000"}})));
    auto restart = store.update({{"WEB_PORT", std::string("8000")}});
    REQUIRE(std::holds_alternative<ConfigStore::UpdateResult>(restart));
    CHECK(std::get<ConfigStore::UpdateResult>(restart).restartRequired == std::vector<std::string>{"WEB_PORT"});
    // A new store reads the file back.
    ConfigStore again(env);
    again.useFile(dir + "/config.json");
    CHECK(again.effectiveConfig().display.intensity == 200);
    CHECK(again.effectiveConfig().display.updateRate == 0);
    CHECK(again.renderEnvBlock().find("SCOPES_INTENSITY=200\n") != std::string::npos);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a mirror with the id of its origin: the domain that has the flow wins")
{
    namespace fs = std::filesystem;
    auto const root = fs::temp_directory_path() / ("scopes-same-id-" + std::to_string(::getpid()));
    std::string const id = "11111111-1111-1111-1111-111111111111";
    std::string const flow = "33333333-3333-3333-3333-333333333333";
    for (char const* name : {"a-mirror", "b-origin", "c-mirror"})
    {
        fs::create_directories(root / name);
        std::ofstream(root / name / "domain_def.json")
            << "{\"id\":\"" << id << "\"" << (std::string(name) == "b-origin" ? "" : ",\"x-mxl-fabrics-agent\":{\"mirror\":true}") << "}";
    }
    // No domain has the flow yet: the original.
    CHECK(resolveDomain(root.string(), id, flow)->path == (root / "b-origin").string());
    fs::create_directories(root / "c-mirror" / (flow + ".mxl-flow"));
    CHECK(resolveDomain(root.string(), id, flow)->path == (root / "c-mirror").string());
    fs::create_directories(root / "b-origin" / (flow + ".mxl-flow"));
    CHECK(resolveDomain(root.string(), id, flow)->path == (root / "b-origin").string());
    // The reader found the flow alive in the mirror; that only counts while the flow is there.
    CHECK(resolveDomain(root.string(), id, flow, (root / "c-mirror").string())->path == (root / "c-mirror").string());
    CHECK(resolveDomain(root.string(), id, flow, (root / "a-mirror").string())->path == (root / "b-origin").string());
    CHECK_FALSE(resolveDomain(root.string(), "22222222-2222-2222-2222-222222222222", flow).has_value());
    fs::remove_all(root);
}

TEST_CASE("a domain_def.json that is no JSON or larger than 64 KiB is no domain, the others are found")
{
    namespace fs = std::filesystem;
    auto const root = fs::temp_directory_path() / ("scopes-bad-domain-" + std::to_string(::getpid()));
    std::string const id = "11111111-1111-1111-1111-111111111111";
    auto const domain = [&](std::string const& name, std::string const& text) {
        fs::create_directories(root / name);
        std::ofstream(root / name / "domain_def.json") << text;
    };
    domain("a", "{\"id\":1e999}");
    domain("b", "{\"id\":\"b\",\"x\":-1e999}");
    domain("c", "{\"id\":\"c\",\"label\":\"" + std::string(70000, 'x') + "\"}");
    domain("d", "");
    domain("e", "{\"id\":\"" + id + "\"}");
    auto const found = scanDomains(root.string());
    CHECK(found.size() == 1);
    CHECK(resolveDomain(root.string(), id)->path == (root / "e").string());
    fs::remove_all(root);
}

TEST_CASE("the clean-up removes only what MXL makes, and follows no link")
{
    namespace fs = std::filesystem;
    auto const root = fs::temp_directory_path() / ("scopes-clean-" + std::to_string(::getpid()));
    auto const out = root / "out";
    auto const fill = [&] {
        fs::create_directories(out / "a.mxl-flow" / "grains");
        fs::create_directories(out / ".mxl-tmp-abc");
        std::ofstream(out / "a.mxl-flow" / "data") << "x";
        std::ofstream(out / "domain_def.json") << "{}";
        std::ofstream(out / "options.json") << "{}";
    };
    fs::create_directories(root / "elsewhere");
    std::ofstream(root / "elsewhere" / "keep") << "x";
    fill();
    fs::create_directory_symlink(root / "elsewhere", out / "b.mxl-flow");
    CHECK(removeDomain(out.string()));
    CHECK_FALSE(fs::exists(out));
    CHECK(fs::exists(root / "elsewhere" / "keep"));
    fill();
    std::ofstream(out / "notes.txt") << "x";
    fs::create_directories(out / "recordings");
    CHECK_FALSE(removeDomain(out.string()));
    CHECK(fs::exists(out / "notes.txt"));
    CHECK(fs::exists(out / "recordings"));
    CHECK_FALSE(fs::exists(out / "a.mxl-flow"));
    CHECK_FALSE(fs::exists(out / "domain_def.json"));
    fs::remove_all(root);
}

TEST_CASE("a state file that cannot be written keeps its old content")
{
    namespace fs = std::filesystem;
    auto const dir = fs::temp_directory_path() / ("scopes-atomic-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    auto const path = (dir / "routes.json").string();
    auto const content = [&] {
        std::ifstream in(path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    CHECK(writeFileAtomic(path, "good"));
    CHECK(content() == "good");
    CHECK_FALSE(fs::exists(path + ".tmp"));
    // The temporary file cannot be made (as on a volume without room).
    fs::create_directories(path + ".tmp/x");
    CHECK_FALSE(writeFileAtomic(path, "bad"));
    CHECK(content() == "good");
    fs::remove_all(dir);
}

TEST_CASE("STATE_DIR is a second name of SCOPES_STATE_DIR")
{
    std::map<std::string, std::string> const base{{"HOST_ID", "test"}, {"NMOS_HOST_ADDRESS", "192.0.2.1"}};
    auto const with = [&](std::map<std::string, std::string> more) {
        more.insert(base.begin(), base.end());
        return ConfigStore(more);
    };
    CHECK(with({{"STATE_DIR", "/a"}}).effectiveConfig().stateDir == "/a");
    CHECK(with({{"STATE_DIR", "/a"}}).sourceOf("SCOPES_STATE_DIR") == SettingSource::Env);
    CHECK(with({{"STATE_DIR", "/a"}, {"SCOPES_STATE_DIR", "/a"}}).effectiveConfig().stateDir == "/a");
    CHECK_THROWS_AS(with({{"STATE_DIR", "/a"}, {"SCOPES_STATE_DIR", "/b"}}), ConfigError);
    // Empty means not set.
    CHECK(with({{"STATE_DIR", ""}, {"SCOPES_STATE_DIR", "/a"}}).effectiveConfig().stateDir == "/a");
    CHECK(with({{"STATE_DIR", "/a"}, {"SCOPES_STATE_DIR", ""}}).effectiveConfig().stateDir == "/a");
    CHECK(with({{"STATE_DIR", ""}}).effectiveConfig().stateDir == "/config");
}

TEST_CASE("yes/no settings and the log level take only known words")
{
    std::map<std::string, std::string> const base{{"HOST_ID", "test"}, {"NMOS_HOST_ADDRESS", "192.0.2.1"}};
    auto const load = [&](char const* key, std::string const& value) {
        auto env = base;
        env[key] = value;
        return loadConfig(env, {});
    };
    for (char const* yes : {"true", "1", "yes", "ON"})
    {
        CHECK(load("MXL_CLEANUP_ON_EXIT", yes).cleanupOnExit);
    }
    for (char const* no : {"False", "0", "no", "off"})
    {
        CHECK_FALSE(load("NMOS_ENABLE", no).nmosEnable);
    }
    for (char const* key : {"SCOPES_CAPTION", "SCOPES_OUTPUT_KEY", "MXL_CLEANUP_ON_EXIT", "NMOS_ENABLE", "NMOS_DNS_SD", "WEB_ENABLE", "LOG_LEVEL"})
    {
        CHECK_THROWS_WITH_AS(load(key, "maybe"), doctest::Contains(key), ConfigError);
    }
}
