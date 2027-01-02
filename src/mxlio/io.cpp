#include "mxlio/io.hpp"

#include "app/triplebuffer.hpp"
#include "domain/scan.hpp"
#include "nmos/ids.hpp"
#include "scope/engine.hpp"
#include "scope/scheduler.hpp"
#include "util/jsonutil.hpp"
#include "util/logging.hpp"

#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <thread>
#include <tuple>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace scopes
{
namespace
{
// Longest wait for the next grain before the renderer looks at its state again.
constexpr std::uint64_t kGrainWaitNs = 20'000'000;
// The longest pause between two tries to open a missing domain or flow (the first is 250 ms).
constexpr int kMaxBackoffMs = 2000;
// No new grain for this long: the open flow may be a dead copy, look for a live one, this often.
constexpr std::uint64_t kDeadFlowNs = 1'000'000'000;
// A copy whose newest grain is younger than this is alive.
constexpr std::uint64_t kLiveCopyNs = 500'000'000;
// MXL called a flow invalid and the file on disk is still the same one (flow files copied by another tool):
// open it again only this often.
constexpr std::uint64_t kInvalidRetryNs = 2'000'000'000;
// The first grain read from a flow counts as new only when it is not older than this; a dead flow's
// last grain must not show as a running input.
constexpr std::uint64_t kStaleGrainNs = 1'000'000'000;
// How often the latest picture is copied for GET /api/v1/snapshot.png.
constexpr auto kSnapshotEvery = std::chrono::milliseconds(500);

// How often flow_def.json of the open flow is looked at: it can be written again under the same id.
constexpr std::uint64_t kDefCheckNs = 1'000'000'000;

// The largest raster that MXL takes (FlowParser at 218ddaa).
constexpr int kMaxWidth = 7680;
constexpr int kMaxHeight = 4320;

struct FlowMeta
{
    int width = 0;
    int height = 0;
    int rateNum = 0;
    int rateDen = 1;
    bool interlaced = false;
    std::string mediaType;
    std::string label;
    std::string colorspace;
};

FlowMeta parseFlow(std::string const& body)
{
    FlowMeta meta;
    std::string error;
    auto const root = json::parse(body, error);
    if (!error.empty() || !root.is<picojson::object>())
    {
        return meta;
    }
    // 0 when it is not a whole number in the range of MXL: formatProblem() refuses it.
    meta.width = json::fieldInt(root, "frame_width", 1, kMaxWidth).value_or(0);
    meta.height = json::fieldInt(root, "frame_height", 1, kMaxHeight).value_or(0);
    meta.mediaType = json::fieldString(root, "media_type").value_or("");
    meta.label = json::fieldString(root, "label").value_or("");
    meta.colorspace = json::fieldString(root, "colorspace").value_or("");
    meta.interlaced = json::fieldString(root, "interlace_mode").value_or("").rfind("interlaced", 0) == 0;
    auto const& rate = root.get("grain_rate");
    meta.rateNum = json::fieldInt(rate, "numerator", 1, 1'000'000'000).value_or(0);
    meta.rateDen = json::fieldInt(rate, "denominator", 1, 1'000'000'000).value_or(1);
    return meta;
}

std::filesystem::path flowDefFile(std::string const& domainDir, std::string const& flowId)
{
    return std::filesystem::path(domainDir) / (flowId + ".mxl-flow") / "flow_def.json";
}

// Device and inode of a flow's data file, zeros when there is none.
std::pair<dev_t, ino_t> flowFile(std::string const& domainDir, std::string const& flowId)
{
    struct stat info{};
    if (::stat((std::filesystem::path(domainDir) / (flowId + ".mxl-flow") / "data").c_str(), &info) != 0)
    {
        return {};
    }
    return {info.st_dev, info.st_ino};
}

// The files of a killed writer stay, so "the directory exists" does not say that the flow is alive. Returns
// another directory with this domain id whose copy of the flow has a recent grain, or "".
std::string findLiveCopy(std::string const& root, std::string const& domainId, std::string const& flowId, std::string const& currentDomain)
{
    std::string live;
    for (auto const& domain : scanDomains(root))
    {
        std::error_code ec;
        if (!live.empty() || domain.id != domainId || domain.path == currentDomain ||
            !std::filesystem::exists(std::filesystem::path(domain.path) / (flowId + ".mxl-flow"), ec))
        {
            continue;
        }
        auto* instance = mxlCreateInstance(domain.path.c_str(), nullptr);
        if (instance == nullptr)
        {
            continue;
        }
        mxlFlowReader reader = nullptr;
        if (mxlCreateFlowReader(instance, flowId.c_str(), nullptr, &reader) == MXL_STATUS_OK)
        {
            mxlFlowInfo info{};
            if (mxlFlowReaderGetInfo(reader, &info) == MXL_STATUS_OK && info.runtime.headIndex != MXL_UNDEFINED_INDEX &&
                mxlIndexToTimestamp(&info.config.common.grainRate, info.runtime.headIndex) + kLiveCopyNs > mxlGetTime())
            {
                live = domain.path;
            }
            mxlReleaseFlowReader(instance, reader);
        }
        mxlDestroyInstance(instance);
    }
    return live;
}

// True when a process has a flow of this domain open for writing: MXL writers hold a shared lock
// on the flow's data file, readers none (mxlGarbageCollectFlows tests the same way).
bool hasActiveWriter(std::string const& domainDir)
{
    std::error_code ec;
    for (auto const& entry : std::filesystem::directory_iterator(domainDir, ec))
    {
        if (entry.path().extension() != ".mxl-flow")
        {
            continue;
        }
        int const fd = ::open((entry.path() / "data").c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
        {
            continue;
        }
        bool const active = ::flock(fd, LOCK_EX | LOCK_NB) != 0;
        ::close(fd);
        if (active)
        {
            return true;
        }
    }
    return false;
}

// Empty when the scope can analyse the flow (receiver caps, SPECIFICATION §6), else why not.
std::string formatProblem(FlowMeta const& meta)
{
    if (meta.mediaType != "video/v210" && meta.mediaType != "video/v210a")
    {
        return "media_type " + (meta.mediaType.empty() ? std::string("missing") : meta.mediaType);
    }
    if (meta.width < 1 || meta.height < 1 || meta.width > 3840 || meta.height > 2160)
    {
        return "raster " + std::to_string(meta.width) + "x" + std::to_string(meta.height);
    }
    double const hz = meta.rateNum > 0 ? static_cast<double>(meta.rateNum) / meta.rateDen : 0;
    if (hz < 23.0 || hz > 60.5)
    {
        return "grain_rate";
    }
    return {};
}

std::uint64_t threadCpuNs()
{
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

std::string formatText(InputView const& view)
{
    if (view.width <= 0 || view.rateNum <= 0)
    {
        return {};
    }
    double const hz = static_cast<double>(view.rateNum) / view.rateDen;
    // The grain rate: the field rate of an interlaced flow (MXL grains are fields), so 1080i50.
    double const shown = hz;
    char rate[32];
    if (std::fabs(shown - std::round(shown)) < 0.005)
    {
        std::snprintf(rate, sizeof(rate), "%.0f", shown);
    }
    else
    {
        std::snprintf(rate, sizeof(rate), "%.2f", shown);
    }
    return std::to_string(view.height) + (view.interlaced ? "i" : "p") + rate;
}

std::string stateText(std::string const& state)
{
    if (state == "not_routed")
    {
        return "NOT ROUTED";
    }
    if (state == "waiting")
    {
        return "WAITING";
    }
    if (state == "no_signal")
    {
        return "NO SIGNAL";
    }
    if (state == "format_mismatch")
    {
        return "FORMAT";
    }
    return {};
}

std::string rateLabel(double hz)
{
    if (hz <= 0)
    {
        return "every frame";
    }
    char text[32];
    std::snprintf(text, sizeof(text), "%g Hz", hz);
    return text;
}

std::string videoFlowDefinition(std::string const& id, std::string const& description, std::string const& mode, int width, int height, Rate rate, bool key)
{
    return std::string("{\"id\":\"") + id + "\",\"format\":\"urn:x-nmos:format:video\",\"label\":\"Scopes Out Video\",\"description\":\"" +
           jsonEscape(description) +
           "\",\"tags\":{\"urn:x-nmos:tag:grouphint/v1.0\":[\"Scopes Out:Video\"],\"urn:x-mxl:tag:scope-mode/v1.0\":[\"" + jsonEscape(mode) +
           "\"]},\"parents\":[],\"media_type\":\"" + (key ? "video/v210a" : "video/v210") + "\",\"grain_rate\":{\"numerator\":" + std::to_string(rate.num) + ",\"denominator\":" +
           std::to_string(rate.den) + "},\"frame_width\":" + std::to_string(width) + ",\"frame_height\":" + std::to_string(height) +
           ",\"interlace_mode\":\"progressive\",\"colorspace\":\"BT709\",\"transfer_characteristic\":\"SDR\",\"components\":[{\"name\":\"Y\",\"width\":" +
           std::to_string(width) + ",\"height\":" + std::to_string(height) + ",\"bit_depth\":10},{\"name\":\"Cb\",\"width\":" + std::to_string(width / 2) +
           ",\"height\":" + std::to_string(height) + ",\"bit_depth\":10},{\"name\":\"Cr\",\"width\":" + std::to_string(width / 2) + ",\"height\":" +
           std::to_string(height) + ",\"bit_depth\":10}]}";
}
} // namespace

struct MediaIo::Impl
{
    Config config;
    AppState& state;
    Metrics& metrics;
    SimdLevel level;
    NmosIds ids;
    std::string domainId;
    std::atomic<bool> run{false};
    std::atomic<bool> firstFrame{false};
    // One picture on its way from the renderer to the writer: the still picture (background,
    // graticule, texts) and the packed groups that carry the trace (§2.4). The renderer computes
    // the groups right after the analyse step; the writer only writes the groups that differ
    // into each output grain, so a slow update skips ticks and never delays an output grain.
    struct Job
    {
        std::shared_ptr<std::vector<std::uint8_t> const> still;
        std::uint64_t stillVersion = 0;
        std::vector<TraceGroup> trace;
        // The mode the picture shows (for /api/v1/output).
        std::string mode;
    };
    TripleSlot<Job> jobs;
    std::thread renderer;
    std::thread writer;
    std::mutex flowMu;
    std::function<void(OutputFlow const&)> onFlow;

    Impl(Config cfg, AppState& stateIn, Metrics& metricsIn, SimdLevel levelIn)
        : config(std::move(cfg))
        , state(stateIn)
        , metrics(metricsIn)
        , level(levelIn)
        , ids(makeNmosIds(config.nmosSeed))
    {
    }

    void ensureDomain()
    {
        if (isMirrorDomain(config.outputDomainDir))
        {
            throw ConfigError("the output domain " + config.outputDomainDir + " is a fabrics mirror");
        }
        std::error_code ec;
        std::filesystem::create_directories(config.outputDomainDir, ec);
        if (ec)
        {
            throw ConfigError("cannot create the output domain " + config.outputDomainDir + ": " + ec.message());
        }
        domainId = config.outputDomainId;
        auto const defPath = std::filesystem::path(config.outputDomainDir) / "domain_def.json";
        if (!std::filesystem::exists(defPath))
        {
            // BCP-007-03: id, label, description and tags.
            std::ofstream out(defPath);
            out << "{\"id\":\"" << domainId << "\",\"label\":\"mxl-scopes\",\"description\":\"Scopes output domain\",\"tags\":{}}\n";
            if (!out.flush())
            {
                throw ConfigError("cannot write " + defPath.string());
            }
        }
        else if (auto const existing = readDomainId(config.outputDomainDir))
        {
            if (*existing != domainId)
            {
                if (config.outputDomainIdSet)
                {
                    throw ConfigError("the output domain " + config.outputDomainDir + " has the id " + *existing + ", not MXL_OUTPUT_DOMAIN_ID " + domainId +
                                      ": nothing is written there");
                }
                logError("domain_id_mismatch", {{"path", defPath.string()}, {"file", *existing}, {"configured", domainId}});
            }
            domainId = *existing;
        }
        auto const options = std::filesystem::path(config.outputDomainDir) / "options.json";
        if (!std::filesystem::exists(options))
        {
            std::ofstream out(options);
            out << "{\"urn:x-mxl:option:history_duration/v1.0\":" << config.historyNs << "}\n";
        }
    }

    // §11: writes the output domain again after someone removed it (its directory, its
    // domain_def.json), with the id it had; true when it is there.
    bool restoreDomain()
    {
        std::error_code ec;
        std::filesystem::create_directories(config.outputDomainDir, ec);
        if (ec)
        {
            return false;
        }
        auto const defPath = std::filesystem::path(config.outputDomainDir) / "domain_def.json";
        if (!std::filesystem::exists(defPath))
        {
            std::ofstream out(defPath);
            out << "{\"id\":\"" << domainId << "\",\"label\":\"mxl-scopes\",\"description\":\"Scopes output domain\",\"tags\":{}}\n";
            if (!out.flush())
            {
                return false;
            }
        }
        auto const options = std::filesystem::path(config.outputDomainDir) / "options.json";
        if (!std::filesystem::exists(options))
        {
            std::ofstream out(options);
            out << "{\"urn:x-mxl:option:history_duration/v1.0\":" << config.historyNs << "}\n";
        }
        return true;
    }

    void rendererMain()
    {
        ScopeEngine engine(level, kDefaultStripColumns, config.threads);
        UpdateScheduler scheduler;
        mxlInstance instance = nullptr;
        mxlFlowReader reader = nullptr;
        std::string openDomainPath;
        Route openRoute;
        bool firstRoute = true;
        FlowMeta meta;
        std::string problem;
        std::uint32_t grainCount = 0;
        int backoff = 250;
        InputView view;
        bool haveGrain = false;
        // The last grain index fetched, valid or not: the next read waits for cursor + 1, so an
        // invalid or partly written head grain never makes the loop spin.
        bool haveCursor = false;
        std::uint64_t cursor = 0;
        // Set by every open: a re-created flow may count at another grain rate, so `newest` and the
        // scheduler's index of the old one say nothing about its grains.
        bool newReader = false;
        // When the open flow last gave a new grain, valid or not (or was opened, or looked for elsewhere).
        std::uint64_t lastSign = 0;
        // The directory of the copy of the flow found alive, when several have the routed domain id.
        std::string livePath;
        // The open flow's file, and the one MXL last called invalid.
        std::pair<dev_t, ino_t> openFile;
        std::pair<dev_t, ino_t> invalidFile;
        std::uint64_t invalidAt = 0;
        // When the open flow's flow_def.json was written, and the next look at it.
        std::filesystem::file_time_type defTime;
        std::uint64_t nextDefCheck = 0;
        // Lines of one grain (half the frame for an interlaced flow) and grains per update.
        int grainRows = 0;
        int fields = 1;
        std::uint64_t newest = 0;
        std::uint64_t newestOrigin = 0;
        // When the newest grain arrived (TAI ns): HOLDING and NO SIGNAL count from here. From the
        // grain's origin a flow with a latency near 3 frames (e.g. behind a processing stage)
        // flipped between running and holding with every grain.
        std::uint64_t newestArrival = 0;
        std::string metricState;
        RendererView stats;
        std::string shownKey;
        Labels modeLabel{{"mode", "luma"}};
        // SCOPES_ACCUMULATE=all: grains added into the back job since the last update, and the
        // analyse time they took.
        int accGrains = 0;
        // The settings or the format changed: draw the new picture without waiting for a tick.
        bool redraw = false;
        double accWallMs = 0;
        double accCpuMs = 0;

        // The reader goes; what was last seen on this route stays, so a flow that disappears
        // holds and then shows NO SIGNAL like one that stops (§11).
        auto closeReader = [&] {
            if (reader != nullptr)
            {
                mxlReleaseFlowReader(instance, reader);
                reader = nullptr;
            }
            problem.clear();
            haveCursor = false;
        };
        auto closeAll = [&] {
            closeReader();
            if (instance != nullptr)
            {
                mxlDestroyInstance(instance);
                instance = nullptr;
            }
            openDomainPath.clear();
        };
        auto publishView = [&] {
            if (metricState != view.state)
            {
                for (char const* name : {"not_routed", "waiting", "running", "holding", "no_signal", "format_mismatch"})
                {
                    metrics.set("input_state", {{"state", name}}, view.state == name ? 1 : 0);
                }
                logInfo("input_state", {{"state", view.state}, {"reason", view.reason}, {"flow", view.route.flowId}});
                metricState = view.state;
            }
            state.setInput(view);
        };
        auto caption = [&](DisplaySettings const& s) {
            if (!s.caption)
            {
                return std::string{};
            }
            std::string text = modeTitle(s.mode);
            if (!view.label.empty())
            {
                text += "  |  " + view.label;
            }
            if (auto const format = formatText(view); !format.empty())
            {
                text += "  |  " + format;
            }
            double const inputHz = view.rateDen > 0 ? static_cast<double>(view.rateNum) / view.rateDen / (view.interlaced ? 2 : 1) : 0;
            return text + "  |  " + rateLabel(modeUpdateRate(s.mode, s.updateRate, inputHz));
        };
        // Hands a picture to the writer: the trace of the analysed counts, or a state picture
        // (no trace). Clears the counts.
        Measurements publishedMeasurements;
        auto publishJob = [&](std::string const& captionText, std::string const& stateText) {
            redraw = false;
            accGrains = 0;
            accWallMs = 0;
            accCpuMs = 0;
            auto& job = jobs.back();
            auto const t0 = std::chrono::steady_clock::now();
            engine.trace(captionText, stateText, job.trace);
            auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            job.still = engine.stillShared();
            job.stillVersion = engine.stillVersion();
            job.mode = engine.paintParams().settings.mode;
            jobs.publish();
            firstFrame.store(true);
            if (stateText.empty())
            {
                stats.renderMs = seconds * 1000.0;
                metrics.observe("render_seconds", modeLabel, seconds);
            }
            // §4.7: the measurements of this update; none while a state text shows.
            Measurements measured = engine.measurements();
            if (!stateText.empty())
            {
                measured = Measurements{};
                measured.update = engine.measurements().update;
                measured.mode = engine.paintParams().settings.mode;
            }
            if (!(measured == publishedMeasurements))
            {
                publishedMeasurements = measured;
                state.setMeasurements(measured);
                auto const gauge = [&](char const* name, auto const& value) {
                    if (value)
                    {
                        metrics.set(name, {}, static_cast<double>(*value));
                    }
                    else
                    {
                        metrics.remove(name, {});
                    }
                };
                gauge("luma_min_code", measured.lumaMin);
                gauge("luma_max_code", measured.lumaMax);
                gauge("luma_mean_code", measured.lumaMean);
                gauge("luma_below_legal_ratio", measured.lumaBelow);
                gauge("luma_above_legal_ratio", measured.lumaAbove);
                gauge("chroma_out_of_range_ratio", measured.chromaOut);
                gauge("rgb_out_of_gamut_ratio", measured.rgbOutOfGamut);
            }
        };
        // The picture of a state without a trace; drawn again only when something it shows changed.
        auto showState = [&](DisplaySettings const& s) {
            auto const text = stateText(view.state);
            auto const out = state.outputSettings();
            auto const key = text + "\n" + caption(s) + "\n" + s.mode + "\n" + std::to_string(s.graticuleLevel) + "w" + std::to_string(s.graticuleWidth) + s.graticuleUnits + (s.limitedRange ? "l" : "f") +
                             std::to_string(out.width) + "x" + std::to_string(out.height) + (out.key ? "a" : "") + std::to_string(s.bgAlpha) + s.layout + std::to_string(s.splitRatio) + "z" + std::to_string(s.vectorZoom);
            if (key == shownKey && firstFrame.load())
            {
                return;
            }
            publishJob(caption(s), text);
            shownKey = key;
        };
        auto wait = [&](int ms) {
            for (int slept = 0; slept < ms && run.load(); slept += 10)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };

        while (run.load())
        {
            auto const settingsPtr = state.settings();
            auto const& settings = *settingsPtr;
            // The output raster and key (live, §7): the engine draws for the flow the writer opens.
            auto const output = state.outputSettings();
            auto const route = state.route();
            state.beatRenderer(mxlGetTime());
            if (modeLabel[0].second != settings.mode)
            {
                modeLabel = Labels{{"mode", settings.mode}};
                metrics.inc("updates_total", modeLabel, 0);
            }
            if (firstRoute || !(route == openRoute))
            {
                closeReader();
                openRoute = route;
                firstRoute = false;
                backoff = 250;
                livePath.clear();
                view = InputView{.grains = view.grains, .resyncs = view.resyncs};
                view.route = route;
                haveGrain = false;
                scheduler.resetInput();
            }
            if (!route.enable || route.flowId.empty() || route.domainId.empty())
            {
                closeAll();
                view.state = "not_routed";
                view.reason.clear();
                publishView();
                engine.configure({}, settings, output.width, output.height, output.key);
                showState(settings);
                wait(50);
                continue;
            }
            // §11: the last picture holds for SCOPES_HOLD_MS after the newest grain arrived, then NO
            // SIGNAL; HOLDING after 3 grain times without a new grain.
            auto const staleState = [&](std::uint64_t now) {
                auto const frameNs = meta.rateNum > 0 ? static_cast<std::uint64_t>(1e9 * meta.rateDen / meta.rateNum) : 40'000'000ull;
                if (now > newestArrival + static_cast<std::uint64_t>(settings.holdMs) * 1'000'000ull)
                {
                    view.state = "no_signal";
                }
                else if (now > newestArrival + 3 * frameNs)
                {
                    view.state = "holding";
                }
            };
            auto const toWaiting = [&](char const* reason) {
                if (haveGrain)
                {
                    // The flow was running on this route: it went away, it is not missing yet.
                    staleState(mxlGetTime());
                    view.reason = reason;
                    publishView();
                    if (view.state == "no_signal")
                    {
                        showState(settings);
                    }
                    wait(std::min(backoff, 250));
                    return;
                }
                view.state = "waiting";
                view.reason = reason;
                publishView();
                engine.configure({}, settings, output.width, output.height, output.key);
                showState(settings);
                wait(backoff);
                backoff = std::min(kMaxBackoffMs, backoff * 2);
            };
            // True when another directory with the same domain id has the live flow (a mirror and its origin,
            // when a source moves to or from this host): the next resolveDomain() takes it.
            auto const lookForCopy = [&] {
                auto const live = findLiveCopy(config.scanPath, route.domainId, route.flowId, openDomainPath);
                if (live.empty())
                {
                    return false;
                }
                logInfo("input_other_domain", {{"flow", route.flowId}, {"left", openDomainPath}, {"next", live}});
                livePath = live;
                return true;
            };
            // The domain scan reads every domain_def.json: only while no reader is open.
            if (reader == nullptr)
            {
                auto const domain = resolveDomain(config.scanPath, route.domainId, route.flowId, livePath);
                if (!domain)
                {
                    closeAll();
                    toWaiting("domain_not_found");
                    continue;
                }
                if (instance != nullptr && openDomainPath != domain->path)
                {
                    closeAll();
                }
                if (instance == nullptr)
                {
                    instance = mxlCreateInstance(domain->path.c_str(), nullptr);
                    if (instance == nullptr)
                    {
                        toWaiting("domain_not_found");
                        continue;
                    }
                    openDomainPath = domain->path;
                }
            }
            if (reader == nullptr)
            {
                openFile = flowFile(openDomainPath, route.flowId);
                if (openFile.second != 0 && openFile == invalidFile && mxlGetTime() < invalidAt + kInvalidRetryNs)
                {
                    if (!lookForCopy())
                    {
                        toWaiting("no_grain");
                    }
                    continue;
                }
                if (mxlCreateFlowReader(instance, route.flowId.c_str(), nullptr, &reader) != MXL_STATUS_OK)
                {
                    reader = nullptr;
                    lookForCopy();
                    toWaiting("flow_not_found");
                    continue;
                }
                backoff = 250;
                newReader = true;
                lastSign = mxlGetTime();
                std::error_code ec;
                defTime = std::filesystem::last_write_time(flowDefFile(openDomainPath, route.flowId), ec);
                nextDefCheck = mxlGetTime() + kDefCheckNs;
                meta = parseFlow(json::readSmallFile(flowDefFile(openDomainPath, route.flowId)));
                mxlFlowInfo info{};
                grainCount = 0;
                if (mxlFlowReaderGetInfo(reader, &info) == MXL_STATUS_OK)
                {
                    grainCount = info.config.discrete.grainCount;
                    // MXL indexes grains at its own rate: the field rate of an interlaced flow
                    // (twice the flow_def grain_rate, FlowParser at 218ddaa).
                    if (info.config.common.grainRate.numerator > 0 && info.config.common.grainRate.denominator > 0)
                    {
                        meta.rateNum = static_cast<int>(info.config.common.grainRate.numerator);
                        meta.rateDen = static_cast<int>(info.config.common.grainRate.denominator);
                    }
                }
                problem = formatProblem(meta);
                if (problem.empty() && meta.interlaced && meta.height % 2 != 0)
                {
                    problem = "interlaced height " + std::to_string(meta.height) + " is odd";
                }
                // An interlaced grain is one field: half the lines (§4.1); an update takes both.
                grainRows = meta.interlaced ? meta.height / 2 : meta.height;
                fields = meta.interlaced ? 2 : 1;
                view.label = meta.label;
                view.mediaType = meta.mediaType;
                view.width = meta.width;
                view.height = meta.height;
                view.rateNum = meta.rateNum;
                view.rateDen = meta.rateDen;
                view.interlaced = meta.interlaced;
                view.colorimetry = meta.colorspace;
                // v1 assumes BT.709 (§4.1): anything else is shown, not refused.
                view.colorimetryWarning = !meta.colorspace.empty() && meta.colorspace != "BT709";
                logInfo("input_opened", {{"flow", route.flowId}, {"media_type", meta.mediaType}, {"format", formatText(view)}, {"problem", problem}});
            }
            if (!problem.empty())
            {
                view.state = "format_mismatch";
                view.reason = problem;
                publishView();
                engine.configure({}, settings, output.width, output.height, output.key);
                showState(settings);
                // Open the flow again in a second: a writer may re-create it in a format that fits.
                closeReader();
                wait(1000);
                continue;
            }
            if (mxlGetTime() > nextDefCheck)
            {
                // flow_def.json was written again under the same flow id: open the flow again with the new raster.
                nextDefCheck = mxlGetTime() + kDefCheckNs;
                std::error_code ec;
                if (auto const time = std::filesystem::last_write_time(flowDefFile(openDomainPath, route.flowId), ec); !ec && time != defTime)
                {
                    closeReader();
                    continue;
                }
            }
            // The input's frame rate: for an interlaced flow two field grains make one frame.
            double const frameHz = static_cast<double>(meta.rateNum) / meta.rateDen / fields;
            double const updateRate = modeUpdateRate(settings.mode, settings.updateRate, frameHz);
            scheduler.configure(updateRate, frameHz, static_cast<std::uint64_t>(fields));
            // §4.3: `all` adds every frame between two updates: room for input rate / update rate
            // frames, rounded up, and one more for jitter.
            bool const accumulateAll = settings.accumulate == "all" && !scheduler.frameMode();
            int const framesCapacity = accumulateAll ? static_cast<int>(std::ceil(frameHz / updateRate)) + 1 : 1;
            try
            {
                if (engine.configure({meta.width, grainRows, v210RowBytes(meta.width), fields, framesCapacity}, settings, output.width, output.height, output.key))
                {
                    // New tables (the counts start again from zero); draw the new picture at once,
                    // also while the input holds (a mode change without new grains).
                    accGrains = 0;
                    accWallMs = 0;
                    accCpuMs = 0;
                    redraw = true;
                    stats.lineStep = engine.lineStep();
                }
            }
            catch (std::exception const& ex)
            {
                // Never terminate on an input the tables cannot take: show FORMAT instead.
                logError("analyse_configure_failed", {{"error", ex.what()}, {"flow", route.flowId}});
                view.state = "format_mismatch";
                view.reason = std::string("analyse: ") + ex.what();
                publishView();
                engine.configure({}, settings, output.width, output.height, output.key);
                showState(settings);
                closeReader();
                wait(1000);
                continue;
            }
            auto const grainBytes = v210RowBytes(meta.width) * static_cast<std::size_t>(grainRows);

            mxlFlowInfo info{};
            if (mxlFlowReaderGetInfo(reader, &info) != MXL_STATUS_OK)
            {
                closeReader();
                toWaiting("flow_not_found");
                continue;
            }
            mxlRational const rate{meta.rateNum, meta.rateDen};
            auto const head = info.runtime.headIndex;
            mxlGrainInfo grain{};
            std::uint8_t* payload = nullptr;
            mxlStatus status = MXL_STATUS_OK;
            // Wait for the grain after the last one fetched; jump to the head only when behind.
            // A blocking read with a timeout, so a head grain that is invalid or not yet complete
            // never makes this loop spin. `all` reads every grain while it is still in the ring.
            bool const inRing = haveCursor && cursor + 1 < head && head - (cursor + 1) + 2 < grainCount;
            std::uint64_t const want = accumulateAll && inRing ? cursor + 1 : (!haveCursor || cursor + 1 < head ? head : cursor + 1);
            std::uint64_t timeout = kGrainWaitNs;
            if (auto const tick = scheduler.nextTickNs(), now = mxlGetTime(); tick > now)
            {
                timeout = std::clamp<std::uint64_t>(tick - now, 1'000'000, kGrainWaitNs);
            }
            status = mxlFlowReaderGetGrain(reader, want, timeout, &grain, &payload);
            if (status == MXL_ERR_OUT_OF_RANGE_TOO_LATE)
            {
                ++view.resyncs;
                metrics.inc("input_resyncs_total", {});
                haveCursor = false;
                // MXL gives out the newest grainCount - 1 grains: with a history of one grain there is never one.
                if (haveGrain)
                {
                    staleState(mxlGetTime());
                }
                else
                {
                    view.state = "waiting";
                    view.reason = grainCount < 2 ? "history_too_short" : "no_grain";
                }
                publishView();
                if (!haveGrain || view.state == "no_signal")
                {
                    showState(settings);
                }
                wait(5);
                continue;
            }
            bool sign = false;
            if (status == MXL_STATUS_OK)
            {
                sign = haveCursor || !newReader || mxlGetTime() < mxlIndexToTimestamp(&rate, grain.index) + kStaleGrainNs;
                if (haveCursor && want > cursor + 1)
                {
                    // The jump to the head left grains out (§2.2): counted once, here, when the
                    // grain after the gap is read.
                    auto const skipped = static_cast<double>(want - cursor - 1);
                    metrics.inc("input_grains_skipped_total", {}, skipped);
                    if (accumulateAll)
                    {
                        metrics.inc("accumulate_dropped_total", {}, skipped);
                    }
                }
                // Not grain.index: the slot of a grain its writer left out still holds an older one.
                cursor = want;
                if ((grain.flags & MXL_GRAIN_FLAG_INVALID) != 0 && grain.index == want)
                {
                    metrics.inc("input_grains_invalid_total", {});
                }
                haveCursor = true;
            }
            else if (status != MXL_ERR_OUT_OF_RANGE_TOO_EARLY && status != MXL_ERR_TIMEOUT && status != MXL_ERR_FLOW_INVALID)
            {
                // Any other answer comes back at once: do not spin on it. (A wait that ran out
                // answers MXL_ERR_OUT_OF_RANGE_TOO_EARLY, not MXL_ERR_TIMEOUT: no pause after it,
                // or the grain that arrives meanwhile is read late and the next one is jumped over.)
                wait(5);
            }
            if (status == MXL_ERR_FLOW_INVALID)
            {
                // The writer re-created the flow: open it again. The last picture holds.
                ++view.resyncs;
                metrics.inc("input_resyncs_total", {});
                closeReader();
                invalidFile = openFile;
                invalidAt = mxlGetTime();
                continue;
            }
            auto const now = mxlGetTime();
            if (sign)
            {
                lastSign = now;
            }
            else if (now > lastSign + kDeadFlowNs)
            {
                lastSign = now;
                if (lookForCopy())
                {
                    closeAll();
                    continue;
                }
            }
            bool fresh = false;
            if (sign && grain.index == want && payload != nullptr && (grain.flags & MXL_GRAIN_FLAG_INVALID) == 0 && grain.grainSize >= grainBytes &&
                (!haveGrain || newReader || grain.index > newest))
            {
                fresh = true;
                if (newReader)
                {
                    newReader = false;
                    scheduler.resetInput();
                }
                newest = grain.index;
                newestOrigin = mxlIndexToTimestamp(&rate, grain.index);
                newestArrival = now;
                haveGrain = true;
                ++view.grains;
                metrics.inc("input_grains_total", {});
                view.state = "running";
                view.reason.clear();
                view.latencyMs = now > newestOrigin ? static_cast<double>(now - newestOrigin) / 1e6 : 0;
            }
            else if (!haveGrain)
            {
                view.state = "waiting";
                view.reason = "no_grain";
            }
            else
            {
                staleState(now);
            }
            publishView();

            bool const live = haveGrain && (view.state == "running" || view.state == "holding");
            // Checks that the writer did not reach the analysed slots meanwhile (§2.2): the head
            // far enough behind, and each grain still the one read.
            auto const fetch = [&](std::uint64_t index, std::uint8_t** picture) {
                mxlGrainInfo info{};
                if (mxlFlowReaderGetGrainNonBlocking(reader, index, &info, picture) != MXL_STATUS_OK || *picture == nullptr ||
                    (info.flags & MXL_GRAIN_FLAG_INVALID) != 0 || info.index != index || info.grainSize < grainBytes)
                {
                    *picture = nullptr;
                }
            };
            auto const tornRead = [&](std::uint64_t const* indexes, std::uint8_t* const* pictures, int count) {
                mxlFlowRuntimeInfo runtime{};
                auto const oldest = *std::min_element(indexes, indexes + count);
                if (grainCount > 0 && mxlFlowReaderGetRuntimeInfo(reader, &runtime) == MXL_STATUS_OK && runtime.headIndex + 1 >= oldest + grainCount)
                {
                    return true;
                }
                for (int f = 0; f < count; ++f)
                {
                    std::uint8_t* again = nullptr;
                    fetch(indexes[f], &again);
                    if (again != pictures[f])
                    {
                        return true;
                    }
                }
                return false;
            };
            if (accumulateAll && fresh && live && accGrains >= engine.maxGrains())
            {
                // More grains than the cells were sized for (jitter beyond the capacity): not added.
                metrics.inc("accumulate_dropped_total", {});
            }
            else if (accumulateAll && fresh && live)
            {
                // `all`: every new grain (each field of an interlaced flow) goes into the counts
                // of the next update as it arrives.
                auto const c0 = threadCpuNs();
                auto const t0 = std::chrono::steady_clock::now();
                engine.analyse(payload);
                auto const t1 = std::chrono::steady_clock::now();
                auto const c1 = threadCpuNs();
                std::uint64_t const index = grain.index;
                std::uint8_t* const picture = payload;
                if (tornRead(&index, &picture, 1))
                {
                    // The counts of this update are lost; the next update starts again.
                    ++stats.torn;
                    metrics.inc("updates_torn_total", {});
                    engine.clear();
                    accGrains = 0;
                    accWallMs = 0;
                    accCpuMs = 0;
                }
                else
                {
                    ++accGrains;
                    accWallMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
                    accCpuMs += static_cast<double>(c1 - c0) / 1e6;
                }
            }
            std::uint64_t target = newest;
            if (live && settings.inputOffsetGrains > 0 && grainCount > 2)
            {
                // §2.2: the grain SCOPES_INPUT_OFFSET_GRAINS behind the newest, if still in the ring.
                auto const back = std::min<std::uint64_t>(static_cast<std::uint64_t>(settings.inputOffsetGrains), grainCount - 2);
                target = newest >= back ? newest - back : newest;
            }
            if (fields == 2 && target % 2 == 0 && target > 0)
            {
                // Interlaced: an update is a whole frame, fields (2k, 2k + 1); the newest complete
                // frame ends on an odd field. So `frame` updates once per frame and no field is
                // analysed twice.
                --target;
            }
            auto const decision = scheduler.poll(now, live, target);
            if (decision.skipped > 0)
            {
                stats.skipped += decision.skipped;
                metrics.inc("updates_skipped_total", {}, static_cast<double>(decision.skipped));
            }
            if ((decision.update || redraw) && accumulateAll && accGrains > 0)
            {
                // `all`: the grains since the last update are in the counts already. A redraw
                // after a settings change shows them at once instead of analysing the newest
                // grain a second time.
                ++stats.updates;
                stats.analyseMs = accWallMs;
                stats.analyseCpuMs = accCpuMs;
                stats.lastIndex = newest;
                metrics.inc("updates_total", modeLabel);
                metrics.observe("analyse_seconds", modeLabel, accWallMs / 1e3);
                metrics.observe("analyse_cpu_seconds", modeLabel, accCpuMs / 1e3);
                publishJob(caption(settings), "");
                shownKey.clear();
            }
            else if (decision.update || (redraw && live))
            {
                // The grains of this update: the target, and for an interlaced flow the field
                // before it as well (both fields of a frame). Each is checked for its size.
                std::uint8_t* pictures[2] = {nullptr, nullptr};
                std::uint64_t indexes[2] = {target, target};
                fetch(target, &pictures[0]);
                if (fields == 2)
                {
                    indexes[1] = target > 0 ? target - 1 : target;
                    fetch(indexes[1], &pictures[1]);
                    if (pictures[1] == nullptr)
                    {
                        // No earlier field in the ring: the one field counts twice.
                        pictures[1] = pictures[0];
                        indexes[1] = target;
                    }
                }
                if (pictures[0] == nullptr && redraw)
                {
                    // The newest grain left the ring: the new settings' picture without a trace.
                    engine.clear();
                    publishJob(caption(settings), "");
                }
                if (pictures[0] != nullptr)
                {
                    auto const c0 = threadCpuNs();
                    auto const t0 = std::chrono::steady_clock::now();
                    for (int f = 0; f < fields; ++f)
                    {
                        engine.analyse(pictures[f]);
                    }
                    auto const t1 = std::chrono::steady_clock::now();
                    auto const c1 = threadCpuNs();
                    // §2.2: analysed in place, so check the writer did not reach these slots.
                    if (tornRead(indexes, pictures, fields))
                    {
                        ++stats.torn;
                        metrics.inc("updates_torn_total", {});
                        engine.clear();
                        accGrains = 0;
                        accWallMs = 0;
                        accCpuMs = 0;
                        // The oldest grain that MXL gives out, and the tick falls on the moment it is replaced:
                        // analyse the next one as soon as it arrives.
                        redraw = *std::min_element(indexes, indexes + fields) + grainCount <= newest + 2;
                    }
                    else
                    {
                        // The trace groups go to the writer, which writes them into its next
                        // output grain (§2.4). (An `all` update that found no new grain since the
                        // last one analyses the newest frame, like `latest`.)
                        ++stats.updates;
                        stats.lastIndex = target;
                        stats.analyseMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
                        stats.analyseCpuMs = static_cast<double>(c1 - c0) / 1e6;
                        metrics.inc("updates_total", modeLabel);
                        metrics.observe("analyse_seconds", modeLabel, std::chrono::duration<double>(t1 - t0).count());
                        metrics.observe("analyse_cpu_seconds", modeLabel, static_cast<double>(c1 - c0) / 1e9);
                        publishJob(caption(settings), "");
                        shownKey.clear();
                    }
                }
            }
            else if (!live)
            {
                showState(settings);
            }
            stats.updateHz = scheduler.effectiveHz();
            metrics.set("update_rate_hz", {}, stats.updateHz);
            state.setRenderer(stats);
        }
        closeAll();
    }

    [[nodiscard]] Rate desiredRate(Rate current, std::optional<Rate> const& fixed) const
    {
        if (fixed)
        {
            return *fixed;
        }
        // SCOPES_OUTPUT_RATE=input: the routed flow's rate once known (§7).
        auto const in = state.input();
        if (in.rateNum > 0 && in.state != "format_mismatch")
        {
            Rate rate{in.rateNum, in.rateDen};
            if (rate.hz() >= 23.0 && rate.hz() <= 60.5)
            {
                return rate;
            }
        }
        return current;
    }

    void writerMain()
    {
        auto* instance = mxlCreateInstance(config.outputDomainDir.c_str(), nullptr);
        if (instance == nullptr)
        {
            logError("output_domain_open_failed", {{"path", config.outputDomainDir}});
            return;
        }
        if (domainId == config.outputDomainId)
        {
            // Not in a domain with another id (`domain_id_mismatch`): it is not ours.
            mxlGarbageCollectFlows(instance);
        }
        for (int i = 0; i < 200 && !firstFrame.load() && run.load(); ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        mxlFlowWriter writer = nullptr;
        std::uint32_t grainCount = 0;
        // The still picture of the newest job and its version.
        std::shared_ptr<std::vector<std::uint8_t> const> still;
        std::uint64_t stillVersion = 0;
        // The mode the NMOS flow describes; a live mode change keeps the flow id (§7.1).
        std::string announcedMode = state.settings()->mode;
        // The picture is the still picture plus the trace groups of the newest update. Each ring
        // slot remembers which still picture and which trace groups it holds, so writing a grain
        // touches only the groups that differ (§2.4: no render buffer, no full copy).
        std::vector<TraceGroup> current;
        // Bumped whenever the trace groups change; equal traces (a still input) keep it.
        std::uint64_t generation = 1;
        struct SlotRecord
        {
            std::uint64_t still = 0;
            std::uint64_t generation = 0;
            // The trace groups this slot holds: fill offsets and, with a key, key offsets.
            std::vector<std::uint32_t> offsets;
            std::vector<std::uint32_t> keyOffsets;
        };
        std::vector<SlotRecord> slots;
        std::vector<std::uint8_t> black;
        // IS-05 can switch the sender off (§7.1): no flow then. The picture goes into this buffer, a ring of
        // one slot, for the preview and the snapshot.
        bool enabled = state.senderEnabled();
        std::vector<std::uint8_t> offPicture;
        std::uint8_t const* previous = nullptr;
        std::uint64_t previousIndex = 0;
        auto nextSnapshot = std::chrono::steady_clock::now();
        std::tuple<std::uint64_t, std::uint64_t, int, int> snapshotOf{};
        // The snapshot buffers (§2.5): the published one, one a reader (the preview encoder, the
        // PNG) may still hold, and the one written next; their vectors keep their capacity. When
        // none is free the tick has no snapshot.
        std::array<std::shared_ptr<Snapshot>, 3> shots;
        std::uint64_t snapshotNumber = 0;
        for (auto& shot : shots)
        {
            shot = std::make_shared<Snapshot>();
        }
        // The output flow settings this flow was opened with; a change opens a new flow (§7).
        OutputSettings output = state.outputSettings();
        Rate rate = output.rate.value_or(Rate{50, 1});
        rate = desiredRate(rate, output.rate);
        OutputView view;
        view.domainId = domainId;
        // §11: the device and inode of the output flow's data file, checked once a second. When
        // the file is gone or another one (someone removed the domain or the flow), the scope
        // would go on writing into a file nobody can open: the domain and the flow are made
        // again.
        auto const fileIdentity = [](std::string const& path) -> std::pair<std::uint64_t, std::uint64_t> {
            struct stat st
            {
            };
            if (::stat(path.c_str(), &st) != 0)
            {
                return {0, 0};
            }
            return {static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
        };
        std::string flowFile;
        std::pair<std::uint64_t, std::uint64_t> flowIdentity{0, 0};
        int flowFd = -1; // our data file, only to lock it in release()
        // MXL deletes the flow by its path when nobody else locks our own data file. When that path
        // no longer has our file, a flow there belongs to another writer (a second scope with the
        // same ids): a lock of our own keeps MXL from deleting it.
        auto const release = [&] {
            if (flowFd >= 0 && fileIdentity(flowFile) != flowIdentity)
            {
                ::flock(flowFd, LOCK_SH | LOCK_NB);
            }
            mxlReleaseFlowWriter(instance, writer);
            writer = nullptr;
            if (flowFd >= 0)
            {
                ::close(flowFd);
                flowFd = -1;
            }
        };
        auto nextFlowCheck = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        // An own flow directory without a data file (left by a killed process, or by a
        // removal that met the start of this one) keeps MXL from making the flow: it goes. Only in a domain with our id
        // that nobody writes in; MXL renames a new flow into place complete.
        auto const removeHalfFlow = [&](std::filesystem::path const& flowDir) {
            std::error_code ec;
            if (!std::filesystem::exists(flowDir, ec) || std::filesystem::exists(flowDir / "data", ec) || ec ||
                readDomainId(config.outputDomainDir).value_or("") != config.outputDomainId || hasActiveWriter(config.outputDomainDir))
            {
                return;
            }
            std::filesystem::remove_all(flowDir, ec);
            logWarn("output_flow_leftover_removed", {{"path", flowDir.string()}, {"error", ec ? ec.message() : ""}});
        };
        auto open = [&] {
            view.width = output.width;
            view.height = output.height;
            view.key = output.key;
            if (writer != nullptr)
            {
                release();
            }
            // The flow token (§7.1): format, rate and key; a v210a output is another flow.
            auto const token = std::to_string(output.width) + "x" + std::to_string(output.height) + "p" + rateToken(rate) + (output.key ? "a" : "");
            auto const flowId = ids.flow(token);
            announcedMode = state.settings()->mode;
            auto const description = modeTitle(announcedMode);
            auto const def = videoFlowDefinition(flowId, description, announcedMode, output.width, output.height, rate, output.key);
            auto const flowDir = std::filesystem::path(config.outputDomainDir) / (flowId + ".mxl-flow");
            mxlFlowConfigInfo flowConfig{};
            if (enabled)
            {
                removeHalfFlow(flowDir);
            }
            if (enabled && mxlCreateFlowWriter(instance, def.c_str(), "{\"maxCommitBatchSizeHint\":1}", &writer, &flowConfig, nullptr) != MXL_STATUS_OK)
            {
                writer = nullptr;
                logError("output_flow_failed", {{"flow", flowId}});
            }
            auto const pictureBytes = (v210RowBytes(output.width) + (output.key ? alphaRowBytes(output.width) : 0)) * static_cast<std::size_t>(output.height);
            offPicture = std::vector<std::uint8_t>(enabled ? 0 : pictureBytes);
            grainCount = !enabled ? 1 : writer != nullptr ? flowConfig.discrete.grainCount : 0;
            flowFile = (flowDir / "data").string();
            flowFd = writer != nullptr ? ::open(flowFile.c_str(), O_RDONLY | O_CLOEXEC) : -1;
            flowIdentity = writer != nullptr ? fileIdentity(flowFile) : std::pair<std::uint64_t, std::uint64_t>{0, 0};
            // A new flow: nothing is known about the contents of its slots.
            slots.assign(grainCount, SlotRecord{});
            black.clear();
            previous = nullptr;
            view.flowId = flowId;
            view.rateNum = rate.num;
            view.rateDen = rate.den;
            view.enabled = enabled;
            view.writing = writer != nullptr;
            state.setOutput(view);
            logInfo("output_flow", {{"flow", flowId}, {"format", token}, {"sender", enabled ? "on" : "off"}});
            std::function<void(OutputFlow const&)> callback;
            {
                std::lock_guard lock{flowMu};
                callback = onFlow;
            }
            if (callback && (writer != nullptr || !enabled))
            {
                callback(OutputFlow{flowId, output.width, output.height, rate, description, announcedMode, output.key});
            }
        };
        open();
        mxlRational mxlRate{rate.num, rate.den};
        std::uint64_t index = mxlGetCurrentIndex(&mxlRate);
        while (run.load())
        {
            state.beatWriter(mxlGetTime());
            if (auto const checkNow = std::chrono::steady_clock::now(); (writer != nullptr || !enabled) && checkNow >= nextFlowCheck)
            {
                nextFlowCheck = checkNow + std::chrono::seconds(1);
                bool const domainGone = !std::filesystem::exists(std::filesystem::path(config.outputDomainDir) / "domain_def.json");
                if (domainGone)
                {
                    // Without the file nobody finds the domain, even if the flow is still there.
                    logWarn("output_domain_lost", {{"domain", config.outputDomainDir}});
                    restoreDomain();
                }
                if (auto const now = fileIdentity(flowFile); writer != nullptr && (now.second == 0 || now != flowIdentity))
                {
                    logWarn("output_flow_lost", {{"flow", view.flowId}, {"domain", config.outputDomainDir}, {"domain_removed", domainGone ? "true" : "false"}});
                    metrics.inc("output_flow_restored_total", {});
                    release();
                    mxlDestroyInstance(instance);
                    instance = restoreDomain() ? mxlCreateInstance(config.outputDomainDir.c_str(), nullptr) : nullptr;
                    if (instance == nullptr)
                    {
                        logError("output_domain_open_failed", {{"path", config.outputDomainDir}});
                        view.writing = false;
                        state.setOutput(view);
                        // Try again in a second.
                        while (run.load() && instance == nullptr)
                        {
                            state.beatWriter(mxlGetTime());
                            std::this_thread::sleep_for(std::chrono::seconds(1));
                            instance = restoreDomain() ? mxlCreateInstance(config.outputDomainDir.c_str(), nullptr) : nullptr;
                        }
                        if (instance == nullptr)
                        {
                            break;
                        }
                    }
                    open();
                    mxlRate = mxlRational{rate.num, rate.den};
                    index = mxlGetCurrentIndex(&mxlRate);
                    if (writer != nullptr)
                    {
                        logInfo("output_flow_restored", {{"flow", view.flowId}});
                    }
                }
            }
            if (state.senderEnabled() != enabled)
            {
                // IS-05 switched the sender: the flow goes from the disk, or comes back with its id.
                enabled = !enabled;
                restoreDomain();
                open();
                index = mxlGetCurrentIndex(&mxlRate);
            }
            if (auto const next = state.outputSettings(); !(next == output))
            {
                // SCOPES_OUTPUT_FORMAT, _RATE or _KEY changed: a new output flow, a new flow id (§7).
                output = next;
                rate = desiredRate(output.rate.value_or(rate), output.rate);
                open();
                mxlRate = mxlRational{rate.num, rate.den};
                index = mxlGetCurrentIndex(&mxlRate);
            }
            if (auto const wanted = desiredRate(rate, output.rate); !(wanted == rate))
            {
                // A route to a flow of another rate: a new output flow, a new flow id (§7).
                rate = wanted;
                open();
                mxlRate = mxlRational{rate.num, rate.den};
                index = mxlGetCurrentIndex(&mxlRate);
            }
            auto const nowIndex = mxlGetCurrentIndex(&mxlRate);
            if (nowIndex != MXL_UNDEFINED_INDEX && nowIndex > index)
            {
                if (enabled)
                {
                    auto const skipped = nowIndex - index;
                    view.missed += skipped;
                    view.late += skipped;
                    metrics.inc("output_frames_missed_total", {}, static_cast<double>(skipped));
                    metrics.inc("output_frames_late_total", {}, static_cast<double>(skipped));
                }
                index = nowIndex;
            }
            auto const when = mxlIndexToTimestamp(&mxlRate, index);
            if (mxlGetTime() + 1'000'000 < when)
            {
                mxlSleepUntil(when);
            }
            if (writer != nullptr || !enabled)
            {
                mxlGrainInfo grain{};
                std::uint8_t* payload = enabled ? nullptr : offPicture.data();
                auto const fillBytes = v210RowBytes(output.width) * static_cast<std::size_t>(output.height);
                auto const pictureBytes = fillBytes + (output.key ? alphaRowBytes(output.width) * static_cast<std::size_t>(output.height) : 0);
                if (!enabled || (mxlFlowWriterOpenGrain(writer, index, &grain, &payload) == MXL_STATUS_OK && payload != nullptr && grain.grainSize >= pictureBytes))
                {
                    if (auto* job = jobs.take(); job != nullptr)
                    {
                        bool const same = job->trace.size() == current.size() &&
                                          (current.empty() || std::memcmp(job->trace.data(), current.data(), current.size() * sizeof(TraceGroup)) == 0);
                        if (!same)
                        {
                            current.swap(job->trace);
                            ++generation;
                        }
                        still = job->still;
                        stillVersion = job->stillVersion;
                        view.mode = job->mode;
                    }
                    if (still != nullptr && still->size() == pictureBytes)
                    {
                        SlotRecord fresh;
                        auto& slot = grainCount > 0 ? slots[index % grainCount] : fresh;
                        auto const version = stillVersion;
                        auto const deltaBytes = (slot.offsets.size() + current.size()) * (output.key ? 24u : 16u);
                        bool const previousCurrent = previous != nullptr && index > previousIndex && index - previousIndex < grainCount &&
                                                     slots[previousIndex % grainCount].still == version &&
                                                     slots[previousIndex % grainCount].generation == generation;
                        if (slot.still == version && slot.generation == generation)
                        {
                            // The slot holds this very picture already (a still input, no signal).
                        }
                        else if (slot.still == version && deltaBytes * 4 < pictureBytes)
                        {
                            // Undo the trace this slot got last time, then draw the current one.
                            for (auto const offset : slot.offsets)
                            {
                                std::memcpy(payload + offset, still->data() + offset, 16);
                            }
                            for (auto const offset : slot.keyOffsets)
                            {
                                std::memcpy(payload + offset, still->data() + offset, 8);
                            }
                            applyTrace(current, payload);
                        }
                        else if (previousCurrent)
                        {
                            // A large trace (a noisy picture): one copy of the previous grain.
                            std::memcpy(payload, previous, pictureBytes);
                        }
                        else
                        {
                            std::memcpy(payload, still->data(), pictureBytes);
                            applyTrace(current, payload);
                        }
                        slot.still = version;
                        slot.generation = generation;
                        slot.offsets.resize(current.size());
                        slot.keyOffsets.clear();
                        for (std::size_t i = 0; i < current.size(); ++i)
                        {
                            slot.offsets[i] = current[i].offset;
                            if (current[i].keyOffset != 0)
                            {
                                slot.keyOffsets.push_back(current[i].keyOffset);
                            }
                        }
                    }
                    else
                    {
                        // No picture for this raster yet (before the first one, or for a moment
                        // after a live output change, until the renderer draws for it): limited-
                        // range black, key 0; the slot holds nothing known.
                        if (black.size() != pictureBytes)
                        {
                            Frame422 frame;
                            frame.allocate(output.width, output.height);
                            black.assign(pictureBytes, 0);
                            packV210(frame, black.data(), v210RowBytes(output.width));
                        }
                        std::memcpy(payload, black.data(), pictureBytes);
                        if (grainCount > 0)
                        {
                            slots[index % grainCount] = SlotRecord{};
                        }
                    }
                    previous = payload;
                    previousIndex = index;
                    if (enabled)
                    {
                        grain.validSlices = grain.totalSlices;
                        grain.flags = 0;
                        mxlFlowWriterCommitGrain(writer, &grain);
                    }
                    // The snapshot for GET /api/v1/snapshot.png and the preview (§2.5): at the preview
                    // rate while it runs, else twice a second; copied only when the picture changed,
                    // after the commit (the grain is out on time first), into one of three buffers
                    // allocated once (no allocation, no page faults, nothing freed on this thread).
                    auto const now = std::chrono::steady_clock::now();
                    auto const shown = std::make_tuple(stillVersion, generation, output.width, output.height);
                    if (now >= nextSnapshot && shown != snapshotOf)
                    {
                        auto const every = config.previewMode == "webrtc"
                                               ? std::chrono::milliseconds(1000 / std::clamp(state.settings()->previewFps, 1, 30))
                                               : kSnapshotEvery;
                        nextSnapshot = now + std::min<std::chrono::milliseconds>(every, kSnapshotEvery);
                        // A buffer nobody else holds (not the published one, not one a reader still uses).
                        auto free = std::find_if(shots.begin(), shots.end(), [](auto const& shot) { return shot.use_count() == 1; });
                        if (free != shots.end())
                        {
                            snapshotOf = shown;
                            auto& shot = **free;
                            shot.update = ++snapshotNumber;
                            shot.width = output.width;
                            shot.height = output.height;
                            shot.v210.assign(payload, payload + fillBytes);
                            if (output.key)
                            {
                                shot.key.assign(payload + fillBytes, payload + pictureBytes);
                            }
                            else
                            {
                                shot.key.clear();
                            }
                            state.setSnapshot(*free);
                        }
                    }
                    if (enabled)
                    {
                        ++view.frames;
                        metrics.inc("output_frames_total", {});
                    }
                }
                else
                {
                    ++view.missed;
                    metrics.inc("output_frames_missed_total", {});
                }
                if (enabled && mxlGetTime() > mxlIndexToTimestamp(&mxlRate, index + 1))
                {
                    ++view.late;
                    metrics.inc("output_frames_late_total", {});
                }
            }
            else
            {
                // No flow: try again once a second. The domain itself may be gone.
                std::this_thread::sleep_for(std::chrono::seconds(1));
                restoreDomain();
                open();
                index = mxlGetCurrentIndex(&mxlRate);
                continue;
            }
            state.setOutput(view);
            ++index;
            if (auto const mode = state.settings()->mode; mode != announcedMode && (writer != nullptr || !enabled))
            {
                // The MXL flow_def.json keeps the description it was created with; NMOS follows.
                announcedMode = mode;
                std::function<void(OutputFlow const&)> callback;
                {
                    std::lock_guard lock{flowMu};
                    callback = onFlow;
                }
                if (callback)
                {
                    callback(OutputFlow{view.flowId, output.width, output.height, rate, modeTitle(mode), mode, output.key});
                }
            }
        }
        if (writer != nullptr)
        {
            release();
        }
        if (instance != nullptr)
        {
            mxlDestroyInstance(instance);
        }
    }
};

MediaIo::MediaIo(Config config, AppState& state, Metrics& metrics, SimdLevel level)
    : impl_(std::make_unique<Impl>(std::move(config), state, metrics, level))
{
}

MediaIo::~MediaIo()
{
    stop();
}

void MediaIo::start()
{
    impl_->ensureDomain();
    impl_->run.store(true);
    // From here on both threads must move (/livez).
    impl_->state.beatRenderer(mxlGetTime());
    impl_->state.beatWriter(mxlGetTime());
    impl_->renderer = std::thread([this] { impl_->rendererMain(); });
    impl_->writer = std::thread([this] { impl_->writerMain(); });
}

void MediaIo::stop()
{
    impl_->run.store(false);
    if (impl_->renderer.joinable())
    {
        impl_->renderer.join();
    }
    if (impl_->writer.joinable())
    {
        impl_->writer.join();
    }
}

void MediaIo::removeOwnDomain()
{
    auto const& config = impl_->config;
    if (config.outputDomainDir.empty() || isMirrorDomain(config.outputDomainDir))
    {
        return;
    }
    // Only a domain with our id, read now: never another function's domain the setting points at.
    if (readDomainId(config.outputDomainDir).value_or("") != config.outputDomainId)
    {
        logWarn("domain_cleanup_skipped", {{"path", config.outputDomainDir}, {"reason", "its id is not the id of this instance"}});
        return;
    }
    std::error_code ec;
    auto const output = std::filesystem::weakly_canonical(config.outputDomainDir, ec);
    auto const scan = std::filesystem::weakly_canonical(config.scanPath, ec);
    if (output.empty() || output == scan || output == output.root_path())
    {
        logError("domain_cleanup_refused", {{"path", config.outputDomainDir}});
        return;
    }
    for (auto const& entry : std::filesystem::directory_iterator(config.outputDomainDir, ec))
    {
        if (std::filesystem::exists(entry.path() / "domain_def.json", ec))
        {
            logWarn("domain_cleanup_skipped", {{"path", config.outputDomainDir}, {"reason", "it contains another domain"}});
            return;
        }
    }
    if (hasActiveWriter(config.outputDomainDir))
    {
        // Our own writer is released: another process with the same ids (its replacement that
        // started before this one ended) writes here.
        logWarn("domain_cleanup_skipped", {{"path", config.outputDomainDir}, {"reason", "another process writes a flow in it"}});
        return;
    }
    if (removeDomain(config.outputDomainDir))
    {
        logInfo("domain_removed", {{"path", config.outputDomainDir}});
    }
    else
    {
        logWarn("domain_kept", {{"path", config.outputDomainDir}, {"reason", "it has files that are not from MXL"}});
    }
}

std::string MediaIo::domainId() const
{
    return impl_->domainId;
}

void MediaIo::setFlowCallback(std::function<void(OutputFlow const&)> callback)
{
    std::lock_guard lock{impl_->flowMu};
    impl_->onFlow = std::move(callback);
}
} // namespace scopes
