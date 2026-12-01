#include <doctest/doctest.h>

#include "config/config.hpp"
#include "media/patterns.hpp"
#include "media/v210.hpp"
#include "scope/cpu/dispatch.hpp"
#include "scope/engine.hpp"
#include "scope/render.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

// 1.4: the display cells (§4.4: gaps of 8-bit content closed, the columns weighted, the
// afterglow), the yRGB parade, the split layout (§5.2) and the vectorscope's centre box (§5.3).

using namespace scopes;

namespace
{
InputFormat const kHd{1920, 1080, v210RowBytes(1920)};

// A vertical ramp of 8-bit content in 10 bits: every line one level, codes 64, 68, ... 940
// (multiples of 4), chroma `cb`, `cr`.
std::vector<std::uint8_t> eightBitRamp(int cb = 512, int cr = 512)
{
    Frame422 frame;
    frame.allocate(1920, 1080);
    for (int y = 0; y < 1080; ++y)
    {
        auto const code = static_cast<std::uint16_t>(64 + 4 * (y * 219 / 1079));
        for (int x = 0; x < 1920; ++x)
        {
            frame.y[static_cast<std::size_t>(y) * 1920 + static_cast<std::size_t>(x)] = code;
        }
        for (int x = 0; x < 960; ++x)
        {
            frame.cb[static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(cb);
            frame.cr[static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(cr);
        }
    }
    return packPattern(frame);
}

// Every line at code `level` except line `line`, which is at `at`.
std::vector<std::uint8_t> oneLine(int level, int line, int at)
{
    auto frame = makePattern("flat", 1920, 1080, level);
    for (int x = 0; x < 1920; ++x)
    {
        frame.y[static_cast<std::size_t>(line) * 1920 + static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(at);
    }
    return packPattern(frame);
}

struct Painted
{
    ScopeEngine engine{SimdLevel::Scalar};
    ScopePainter painter;
    std::vector<TraceGroup> trace;
    explicit Painted(DisplaySettings const& settings)
    {
        engine.configure(kHd, settings, 1920, 1080);
        painter.configure(engine.paintParams());
    }
    // One update of `frame`; the display cells after it.
    DisplayCells const& paint(std::vector<std::uint8_t> const& frame, double elapsedMs = -1)
    {
        Histogram hist;
        engine.analyse(frame.data(), hist);
        painter.trace(hist, "", "", trace, 1, nullptr, elapsedMs);
        return painter.display();
    }
    [[nodiscard]] std::uint32_t cell(DisplayCells const& display, int bin, int column) const
    {
        auto const i = static_cast<std::size_t>(bin) * static_cast<std::size_t>(painter.renderPlan().columns) + static_cast<std::size_t>(column);
        return display.cells16.empty() ? display.cells32[i] : display.cells16[i];
    }
};
} // namespace

TEST_CASE("display: 8-bit content draws continuous code rows, not every 4th")
{
    Painted p{DisplaySettings{}};
    auto const& plan = p.painter.renderPlan();
    REQUIRE(plan.bins == 994);
    CHECK(plan.bridgeGap == 3);
    auto const frame = eightBitRamp();
    Histogram raw;
    p.engine.analyse(frame.data(), raw);
    auto const& display = p.paint(frame);
    int const lo = (64 * plan.bins) >> 10;
    int const hi = (940 * plan.bins) >> 10;
    for (int column : {0, 1, 700, plan.columns - 1})
    {
        CAPTURE(column);
        int rawLit = 0;
        int shown = 0;
        for (int b = lo; b <= hi; ++b)
        {
            rawLit += raw.counts[static_cast<std::size_t>(b) * static_cast<std::size_t>(plan.columns) + static_cast<std::size_t>(column)] != 0 ? 1 : 0;
            shown += p.cell(display, b, column) != 0 ? 1 : 0;
        }
        // The counts light every 4th code's row; the display every row between 0 and 700 mV.
        CHECK(rawLit < (hi - lo + 1) / 3);
        CHECK(shown == hi - lo + 1);
    }
    // Rows outside the picture's codes stay empty (only gaps between lit rows are closed).
    CHECK(p.cell(display, lo - 2, 5) == 0);
    CHECK(p.cell(display, hi + 5, 5) == 0);
}

TEST_CASE("display: a gap wider than one 8-bit step stays open")
{
    // Two lines 8 codes apart (two 8-bit steps): about 7 empty rows, more than bridgeGap.
    auto frame = makePattern("flat", 1920, 1080, 400);
    for (int x = 0; x < 1920; ++x)
    {
        frame.y[static_cast<std::size_t>(5) * 1920 + static_cast<std::size_t>(x)] = 408;
    }
    Painted p{DisplaySettings{}};
    auto const& display = p.paint(packPattern(frame));
    auto const& plan = p.painter.renderPlan();
    int const a = (400 * plan.bins) >> 10;
    int const b = (408 * plan.bins) >> 10;
    REQUIRE(b - a > 4);
    CHECK(p.cell(display, a, 10) != 0);
    CHECK(p.cell(display, b, 10) != 0);
    CHECK(p.cell(display, (a + b) / 2, 10) == 0);
}

TEST_CASE("display: every column gets the same share of samples (1920 samples in 1722 columns)")
{
    Painted p{DisplaySettings{}};
    auto const& plan = p.painter.renderPlan();
    REQUIRE(plan.columns == 1722);
    REQUIRE(plan.columnWeight[0].size() == 1722u);
    // One line at 512 over black: one sample per column on most columns, two on every ninth or
    // so; displayed, every column has the same value.
    auto const& display = p.paint(oneLine(64, 300, 512));
    int const bin = (512 * plan.bins) >> 10;
    std::uint32_t const first = p.cell(display, bin, 0);
    CHECK(first > 0);
    for (int c = 0; c < plan.columns; ++c)
    {
        CHECK(p.cell(display, bin, c) == first);
    }
    // The weights: light columns above 256, heavy ones below, none zero.
    auto const [least, most] = std::minmax_element(plan.columnWeight[0].begin(), plan.columnWeight[0].end());
    CHECK(*least > 100);
    CHECK(*least < 256);
    CHECK(*most > 256);
}

TEST_CASE("display: the afterglow fades by half every SCOPES_AFTERGLOW_MS, off at 0")
{
    DisplaySettings settings;
    settings.afterglowMs = 100;
    Painted p{settings};
    auto const& plan = p.painter.renderPlan();
    int const a = (512 * plan.bins) >> 10;
    int const b = (300 * plan.bins) >> 10;
    auto const first = p.paint(packPattern(makePattern("flat", 1920, 1080, 512)), 40);
    std::uint32_t const full = p.cell(first, a, 100);
    REQUIRE(full > 4);
    // The next update has nothing at 512: the old trace shows at half after one half-life.
    auto const& next = p.paint(packPattern(makePattern("flat", 1920, 1080, 300)), 100);
    CHECK(p.cell(next, b, 100) == full);
    CHECK(std::abs(static_cast<int>(p.cell(next, a, 100)) - static_cast<int>(full / 2)) <= 1);
    // After a pause of more than 2 s it starts again.
    auto const& later = p.paint(packPattern(makePattern("flat", 1920, 1080, 300)), 2500);
    CHECK(p.cell(later, a, 100) == 0);
    // Off: each update shows only its own counts.
    Painted off{DisplaySettings{}};
    off.paint(packPattern(makePattern("flat", 1920, 1080, 512)), 40);
    auto const& alone = off.paint(packPattern(makePattern("flat", 1920, 1080, 300)), 40);
    CHECK(off.cell(alone, a, 100) == 0);
}

TEST_CASE("display: the same pictures with strip workers and with the picture colour")
{
    auto const frame = eightBitRamp(700, 400);
    for (auto const* colour : {"green", "picture"})
    {
        CAPTURE(colour);
        DisplaySettings settings;
        settings.traceColor = colour;
        ScopeEngine one(SimdLevel::Scalar);
        ScopeEngine three(SimdLevel::Scalar, kDefaultStripColumns, 3);
        one.configure(kHd, settings, 1920, 1080);
        three.configure(kHd, settings, 1920, 1080);
        std::vector<std::uint8_t> a(one.packedSize());
        std::vector<std::uint8_t> b(three.packedSize());
        one.analyse(frame.data());
        one.render("", "", a.data());
        three.analyse(frame.data());
        three.render("", "", b.data());
        CHECK(a == b);
        if (std::string(colour) == "picture")
        {
            // A closed gap takes its neighbour's colour: every trace pixel of the ramp keeps the
            // ramp's chroma side (Cb above, Cr below neutral), none the colour of a zero sum.
            Frame422 picture;
            picture.allocate(1920, 1080);
            unpackV210(a.data(), v210RowBytes(1920), picture);
            auto const& plan = one.renderPlan();
            auto const& layout = plan.layout;
            int const x = layout.plotX + 600;
            int traced = 0;
            for (int y = layout.plotY; y < layout.plotY + layout.plotH; ++y)
            {
                // Graticule rows are grey; they are not trace.
                bool const graticule = std::any_of(plan.plotGraticule.begin(), plan.plotGraticule.end(),
                    [&](GraticulePixel const& px) { return (px.x == x || px.x == x + 1) && px.row == y; });
                auto const i = static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x) / 2;
                if (!graticule && picture.y[static_cast<std::size_t>(y) * 1920 + static_cast<std::size_t>(x)] > 200)
                {
                    ++traced;
                    CHECK(picture.cb[i] > 512);
                    CHECK(picture.cr[i] < 512);
                }
            }
            CHECK(traced > 600);
        }
    }
}

TEST_CASE("yRGB parade: four panels, Y′ and R′G′B′; every SIMD level gives the reference counts")
{
    DisplaySettings settings;
    settings.mode = "yrgb-parade";
    CHECK(panelCount("yrgb-parade") == 4);
    auto const frame = packPattern(makePattern("scene", 1920, 1080, 512));
    ScopeEngine scalar(SimdLevel::Scalar);
    scalar.configure(kHd, settings, 1920, 1080);
    REQUIRE(scalar.analysePlan().planes == 4);
    REQUIRE(scalar.renderPlan().layout.panels == 4);
    scalar.analyse(frame.data());
    for (auto level : {SimdLevel::Avx2, SimdLevel::Avx512})
    {
        if ((level == SimdLevel::Avx2 && !(avx2Compiled() && cpuHasAvx2())) || (level == SimdLevel::Avx512 && !(avx512Compiled() && cpuHasAvx512())))
        {
            continue;
        }
        for (int threads : {1, 3})
        {
            CAPTURE(threads);
            ScopeEngine simd(level, kDefaultStripColumns, threads);
            simd.configure(kHd, settings, 1920, 1080);
            simd.analyse(frame.data());
            CHECK(simd.histogram().counts == scalar.histogram().counts);
            CHECK(simd.histogram().outOfGamut == scalar.histogram().outOfGamut);
        }
    }
    // Plane 0 is Y′: a flat grey is one row at its code in the Y panel, and in R, G and B.
    ScopeEngine grey(SimdLevel::Scalar);
    grey.configure(kHd, settings, 1920, 1080);
    grey.analyse(packPattern(makePattern("flat", 1920, 1080, 502)).data());
    auto const& plan = grey.analysePlan();
    auto const bin = static_cast<std::size_t>(plan.binOf[502]);
    for (int p = 0; p < 4; ++p)
    {
        CAPTURE(p);
        auto const cell = static_cast<std::size_t>(p) * plan.planeCells + bin * static_cast<std::size_t>(plan.columns) + 10;
        CHECK(grey.histogram().counts[cell] > 0);
    }
    // The measurements: the luma values and the gamut share.
    std::vector<std::uint8_t> out(grey.packedSize());
    grey.render("", "", out.data());
    CHECK(grey.measurements().lumaMean.has_value());
    CHECK(grey.measurements().rgbOutOfGamut.has_value());
}

TEST_CASE("split layout: the mode left, the vectorscope right, one picture")
{
    DisplaySettings settings;
    settings.layout = "split";
    settings.splitRatio = 67;
    int const at = splitBoundary(1920, 67);
    CHECK(at % 6 == 0);
    CHECK(at == 1284);
    auto const frame = packPattern(makePattern("scene", 1920, 1080, 512));
    ScopeEngine engine(SimdLevel::Scalar);
    engine.configure(kHd, settings, 1920, 1080);
    REQUIRE(engine.splitScope() != nullptr);
    CHECK(engine.paintParams().settings.mode == "luma");
    auto const& left = engine.renderPlan().layout;
    auto const& right = engine.splitScope()->renderPlan().layout;
    CHECK(left.plotX + left.plotW <= at);
    CHECK(right.plotX >= at);
    CHECK(right.plotX + right.plotW <= 1920);
    CHECK(right.square);
    // The trace groups: ours left of the boundary, the vectorscope's right of it.
    std::vector<TraceGroup> groups;
    engine.analyse(frame.data());
    engine.trace("Caption", "", groups);
    bool leftTrace = false;
    bool rightTrace = false;
    auto const rowBytes = v210RowBytes(1920);
    for (auto const& g : groups)
    {
        auto const x = static_cast<int>(g.offset % rowBytes) / 16 * 6;
        leftTrace = leftTrace || x < at;
        rightTrace = rightTrace || x >= at;
    }
    CHECK(leftTrace);
    CHECK(rightTrace);
    // The still picture: ours left of the boundary, the vectorscope's right of it; trace groups
    // over it give the render; strip workers give the same bytes.
    std::vector<std::uint8_t> composed(engine.stillShared()->begin(), engine.stillShared()->end());
    applyTrace(groups, composed.data());
    std::vector<std::uint8_t> rendered(engine.packedSize());
    engine.analyse(frame.data());
    engine.render("Caption", "", rendered.data());
    CHECK(composed == rendered);
    ScopeEngine threaded(SimdLevel::Scalar, kDefaultStripColumns, 3);
    threaded.configure(kHd, settings, 1920, 1080);
    std::vector<std::uint8_t> again(threaded.packedSize());
    threaded.analyse(frame.data());
    threaded.render("Caption", "", again.data());
    CHECK(again == rendered);
    // Back to one scope: a still picture of its own (another version).
    auto const splitVersion = engine.stillVersion();
    settings.layout = "single";
    engine.configure(kHd, settings, 1920, 1080);
    CHECK(engine.splitScope() == nullptr);
    CHECK(engine.stillVersion() != splitVersion);
}

TEST_CASE("vectorscope: the centre box grows with the zoom, at 1× the size of the target boxes")
{
    for (int zoom : {1, 2, 5})
    {
        CAPTURE(zoom);
        DisplaySettings settings;
        settings.mode = "vectorscope";
        settings.vectorZoom = zoom;
        ScopeEngine engine(SimdLevel::Scalar);
        engine.configure(kHd, settings, 1920, 1080);
        auto const& plan = engine.renderPlan();
        auto const& layout = plan.layout;
        int const side = layout.panelW;
        int const box = std::max(3, static_cast<int>(std::lround(side / 100.0)));
        int const half = std::min(box * zoom, side / 2 - 2 * layout.textScale * settings.graticuleWidth - 2);
        // The box's top edge: graticule pixels half a box above the centre, left and right of the Cr
        // axis, and none a few pixels further out on that row.
        int const cx = layout.plotX + side / 2;
        int const top = layout.plotY + side / 2 - half;
        auto lit = [&](int x, int y) {
            for (int dy = -1; dy <= 1; ++dy)
            {
                for (auto const& px : plan.plotGraticule)
                {
                    if (px.x == x && px.row == y + dy)
                    {
                        return true;
                    }
                }
            }
            return false;
        };
        CHECK(lit(cx - half / 2, top));
        CHECK(lit(cx + half / 2, top));
    }
}

TEST_CASE("config: afterglow, split layout and the yRGB parade (1.4)")
{
    auto const defaults = loadConfig({}, {});
    CHECK(defaults.display.afterglowMs == 160);
    CHECK(defaults.display.layout == "single");
    CHECK(defaults.display.splitRatio == 67);
    auto const set = loadConfig({{"SCOPES_AFTERGLOW_MS", "0"}, {"SCOPES_LAYOUT", "split"}, {"SCOPES_SPLIT_RATIO", "80"}, {"SCOPES_MODE", "yrgb-parade"}}, {});
    CHECK(set.display.afterglowMs == 0);
    CHECK(set.display.layout == "split");
    CHECK(set.display.splitRatio == 80);
    CHECK(set.display.mode == "yrgb-parade");
    CHECK_THROWS_AS(loadConfig({{"SCOPES_AFTERGLOW_MS", "2001"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"SCOPES_SPLIT_RATIO", "49"}}, {}), ConfigError);
    CHECK_THROWS_AS(loadConfig({{"SCOPES_LAYOUT", "quad"}}, {}), ConfigError);
}

TEST_CASE("SIMD render: every level draws the same bytes as the scalar trace step")
{
    // The trace steps (src/scope/trace_steps.hpp) per SIMD level: the display cells (gap, weights,
    // afterglow; 16- and 32-bit cells) and the trace (every mode, picture colour, key, split).
    std::vector<SimdLevel> levels;
    if (avx2Compiled() && cpuHasAvx2())
    {
        levels.push_back(SimdLevel::Avx2);
    }
    if (avx512Compiled() && cpuHasAvx512())
    {
        levels.push_back(SimdLevel::Avx512);
    }
    if (levels.empty())
    {
        MESSAGE("no SIMD level on this CPU or build: skipped");
        return;
    }
    std::vector<std::vector<std::uint8_t>> frames = {eightBitRamp(700, 400), packPattern(makePattern("scene", 1920, 1080, 512)),
        packPattern(makePattern("bars75", 1920, 1080, 512)), packPattern(makePattern("random", 1920, 1080, 0, 7))};
    struct Case
    {
        char const* mode;
        char const* colour;
        bool key;
        char const* layout;
        int frames; // frames per update: 40 makes 32-bit cells
        int zoom = 1;
    };
    for (auto const& c : {Case{"luma", "green", false, "single", 1}, Case{"luma", "picture", false, "single", 1}, Case{"luma", "green", true, "single", 1},
             Case{"ycbcr-parade", "green", false, "single", 1}, Case{"rgb-parade", "green", true, "single", 1}, Case{"yrgb-parade", "green", false, "single", 1},
             Case{"rgb-overlay", "green", false, "single", 1}, Case{"ycbcr-overlay", "green", true, "single", 1}, Case{"vectorscope", "green", false, "single", 1},
             Case{"vectorscope", "picture", true, "single", 1}, Case{"vectorscope", "green", false, "single", 1, 5}, Case{"luma", "green", false, "split", 1}, Case{"luma", "green", false, "single", 40},
             Case{"rgb-parade", "green", false, "single", 40}})
    {
        CAPTURE(c.mode);
        CAPTURE(c.colour);
        CAPTURE(c.key);
        CAPTURE(c.layout);
        CAPTURE(c.frames);
        CAPTURE(c.zoom);
        DisplaySettings settings;
        settings.mode = c.mode;
        settings.vectorZoom = c.zoom;
        settings.traceColor = c.colour;
        settings.layout = c.layout;
        InputFormat input = kHd;
        input.frames = c.frames;
        auto const run = [&](SimdLevel level) {
            ScopeEngine engine(level);
            engine.configure(input, settings, 1920, 1080, c.key);
            std::vector<std::uint8_t> all;
            for (auto const& frame : frames)
            {
                std::vector<std::uint8_t> out(engine.packedSize());
                engine.analyse(frame.data());
                engine.render("Caption", "", out.data());
                all.insert(all.end(), out.begin(), out.end());
            }
            return all;
        };
        auto const reference = run(SimdLevel::Scalar);
        for (auto level : levels)
        {
            CAPTURE(simdName(level));
            CHECK(run(level) == reference);
        }
    }
    // The afterglow with fixed update intervals, 16- and 32-bit cells: the display cells and the
    // trace groups of each update equal the scalar step's.
    for (int framesPerUpdate : {1, 40})
    {
        CAPTURE(framesPerUpdate);
        DisplaySettings settings;
        settings.afterglowMs = 120;
        InputFormat input = kHd;
        input.frames = framesPerUpdate;
        auto const run = [&](SimdLevel level) {
            ScopeEngine engine(level);
            engine.configure(input, settings, 1920, 1080);
            ScopePainter painter;
            painter.setLevel(level);
            painter.configure(engine.paintParams());
            std::vector<std::uint8_t> all;
            for (auto const& frame : frames)
            {
                Histogram hist;
                engine.analyse(frame.data(), hist);
                std::vector<TraceGroup> trace;
                painter.trace(hist, "", "", trace, 1, nullptr, 40);
                auto const& d = painter.display();
                auto const* bytes = d.cells16.empty() ? reinterpret_cast<std::uint8_t const*>(d.cells32.data()) : reinterpret_cast<std::uint8_t const*>(d.cells16.data());
                auto const size = d.cells16.empty() ? 4 * d.cells32.size() : 2 * d.cells16.size();
                all.insert(all.end(), bytes, bytes + size);
                auto const* groups = reinterpret_cast<std::uint8_t const*>(trace.data());
                all.insert(all.end(), groups, groups + trace.size() * sizeof(TraceGroup));
            }
            return all;
        };
        auto const reference = run(SimdLevel::Scalar);
        for (auto level : levels)
        {
            CAPTURE(simdName(level));
            CHECK(run(level) == reference);
        }
    }
}

TEST_CASE("display: 8-bit content spreads each hit over its step: an even trace, the counts kept")
{
    // A picture with large flat areas at a few 8-bit levels (high codes) and a ramp: the content
    // is 8 bits, so a flat level is 4 rows of the same value, not one bright row and three
    // filled ones.
    auto frame = makePattern("flat", 1920, 1080, 64);
    for (int y = 0; y < 1080; ++y)
    {
        auto const code = static_cast<std::uint16_t>(y < 540 ? 64 + 4 * (y * 219 / 539) : 800 + 4 * ((y - 540) / 135));
        for (int x = 0; x < 1920; ++x)
        {
            frame.y[static_cast<std::size_t>(y) * 1920 + static_cast<std::size_t>(x)] = code;
        }
    }
    Painted p{DisplaySettings{}};
    auto const& plan = p.painter.renderPlan();
    REQUIRE(plan.unitScale == 4);
    auto const& display = p.paint(packPattern(frame));
    CHECK(p.painter.display().eightBit[0]);
    // The flat level 800: its step's codes 800..803 show the same value (one code each).
    std::uint32_t const level = p.cell(display, (800 * plan.bins) >> 10, 30);
    CHECK(level > 0);
    for (int code = 800; code <= 803; ++code)
    {
        int const b = (code * plan.bins) >> 10;
        if (plan.stepLast[static_cast<std::size_t>(b)] < 0)
        {
            CHECK(p.cell(display, b, 30) == level);
        }
    }
    // 10-bit content (a 10-bit ramp) is not spread.
    Painted ten{DisplaySettings{}};
    ten.paint(packPattern(makePattern("ramp", 1920, 1080, 512)));
    CHECK_FALSE(ten.painter.display().eightBit[0]);
}

TEST_CASE("vectorscope: at 5x the cells between neighbouring chroma codes are closed (no dot lattice)")
{
    // Every Cb and Cr code from 480 to 540 (10 bits): at zoom 5 one code is about two cells, so
    // without the closing every second cell would be empty.
    Frame422 frame;
    frame.allocate(1920, 1080);
    std::fill(frame.y.begin(), frame.y.end(), static_cast<std::uint16_t>(400));
    for (int y = 0; y < 1080; ++y)
    {
        for (int x = 0; x < 960; ++x)
        {
            frame.cb[static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(480 + x * 61 / 960);
            frame.cr[static_cast<std::size_t>(y) * 960 + static_cast<std::size_t>(x)] = static_cast<std::uint16_t>(480 + y * 61 / 1080);
        }
    }
    DisplaySettings settings;
    settings.mode = "vectorscope";
    settings.vectorZoom = 5;
    Painted p{settings};
    auto const& plan = p.painter.renderPlan();
    REQUIRE(plan.bridgeGapH >= 1);
    auto const& display = p.paint(packPattern(frame));
    auto const cellOf = [&](int code, int cells) { return ((code - 512) * 5 + kVectorCodes / 2) * cells / kVectorCodes; };
    int empty = 0;
    int total = 0;
    for (int b = cellOf(482, plan.bins); b <= cellOf(538, plan.bins); ++b)
    {
        for (int c = cellOf(482, plan.columns); c <= cellOf(538, plan.columns); ++c)
        {
            ++total;
            empty += p.cell(display, b, c) == 0 ? 1 : 0;
        }
    }
    CHECK(total > 100);
    CHECK(empty == 0);
}
