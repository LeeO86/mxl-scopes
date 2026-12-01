#include "scope/analyse.hpp"

#include "scope/cpu/group.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace scopes
{
ScopeKind scopeKindOf(std::string const& mode)
{
    if (mode == "ycbcr-parade" || mode == "ycbcr-overlay")
    {
        return ScopeKind::Ycbcr;
    }
    if (mode == "rgb-parade" || mode == "rgb-overlay")
    {
        return ScopeKind::Rgb;
    }
    if (mode == "vectorscope")
    {
        return ScopeKind::Vector;
    }
    if (mode == "yrgb-parade")
    {
        return ScopeKind::Yrgb;
    }
    return ScopeKind::Luma;
}

void Histogram::reset(AnalysePlan const& plan)
{
    columns = plan.columns;
    bins = plan.bins;
    planes = plan.planes;
    wide = plan.wide;
    extra = plan.trashCell != 0 ? 1 : 0;
    auto const cells = plan.planeCells * static_cast<std::size_t>(plan.planes) + extra;
    counts.assign(wide ? 0 : cells, 0);
    scratch.assign(!wide && plan.twoSubs ? cells : 0, 0);
    counts32.assign(wide ? cells : 0, 0);
    scratch32.assign(wide && plan.twoSubs ? cells : 0, 0);
    sums.assign(plan.sums > 0 ? static_cast<std::size_t>(plan.bins) * static_cast<std::size_t>(plan.sumColumns) + extra : 0, 0);
    outOfGamut = 0;
}

void Histogram::clear()
{
    std::fill(counts.begin(), counts.end(), std::uint16_t{0});
    std::fill(scratch.begin(), scratch.end(), std::uint16_t{0});
    std::fill(counts32.begin(), counts32.end(), 0u);
    std::fill(scratch32.begin(), scratch32.end(), 0u);
    std::fill(sums.begin(), sums.end(), std::uint64_t{0});
    outOfGamut = 0;
}

AnalysePlan makeAnalysePlan(int width, int height, std::size_t stride, int lineStep, int pixelStep, int columns, int bins, int stripColumns, ScopeKind kind,
    int grains, int parts, int zoom, bool picture)
{
    if (parts < 1 || grains < 1 || width < 1 || height < 1 || columns < 1 || bins < 1 || bins > 1024 || stride < v210RowBytes(width) || lineStep < 1 || pixelStep < 1 ||
        6 % pixelStep != 0 || stripColumns < 1 || zoom < 1 || (kind == ScopeKind::Vector && columns > 1024))
    {
        throw std::invalid_argument("invalid analyse plan");
    }
    bool const vector = kind == ScopeKind::Vector;
    AnalysePlan plan;
    plan.width = width;
    plan.height = height;
    plan.stride = stride;
    plan.lineStep = lineStep;
    plan.pixelStep = pixelStep;
    plan.columns = columns;
    plan.bins = bins;
    plan.kind = kind;
    plan.planes = planesOf(kind);
    plan.planeCells = static_cast<std::size_t>(columns) * static_cast<std::size_t>(bins);
    // §4.3: two sub-histograms when at least two input samples fall into one column. Not for the
    // vectorscope: its cells do not follow x, so a strip would fold the whole histogram.
    plan.twoSubs = !vector && width / columns >= 2;
    plan.columnOf.resize(static_cast<std::size_t>(width));
    std::vector<int> col(static_cast<std::size_t>(width));
    for (int x = 0; x < width; ++x)
    {
        col[static_cast<std::size_t>(x)] = static_cast<int>((static_cast<std::int64_t>(x) * columns) / width);
        plan.columnOf[static_cast<std::size_t>(x)] = static_cast<std::uint32_t>(col[static_cast<std::size_t>(x)]);
    }
    for (int v = 0; v < 1024; ++v)
    {
        plan.binOf[static_cast<std::size_t>(v)] = static_cast<std::uint16_t>((v * bins) >> 10);
        plan.rowOffset[static_cast<std::size_t>(v)] = static_cast<std::uint32_t>(plan.binOf[static_cast<std::size_t>(v)]) * static_cast<std::uint32_t>(columns);
    }
    if (vector)
    {
        // §5.3: the code's distance from 512 times the zoom, from the plot's edge: q = (v − 512) ×
        // zoom + 600, column (Cb) or bin (Cr) q × size / 1200; outside 0..1199 the sample goes to
        // the trash cell after the plot.
        plan.zoom = zoom;
        plan.trashCell = static_cast<std::uint32_t>(plan.planeCells);
        for (int v = 0; v < 1024; ++v)
        {
            int const q = (v - 512) * zoom + kVectorCodes / 2;
            bool const inside = q >= 0 && q < kVectorCodes;
            auto const i = static_cast<std::size_t>(v);
            plan.chromaColumn[i] = inside ? static_cast<std::uint32_t>(q * columns / kVectorCodes) : plan.trashCell;
            plan.rowOffset[i] = inside ? static_cast<std::uint32_t>(q * bins / kVectorCodes) * static_cast<std::uint32_t>(columns) : plan.trashCell;
        }
    }
    int const groups = (width + 5) / 6;
    plan.fullGroups = width / 6;
    for (int g = 0; g < groups;)
    {
        AnalysePlan::Strip strip;
        strip.g0 = g;
        strip.col0 = col[static_cast<std::size_t>(6 * g)];
        // Whole quads of groups, so the AVX2 engine (pairs) and the AVX-512 engine (quads) take
        // every strip in full loads.
        int end = std::min(groups, g + 4);
        auto lastCol = [&](int group) { return col[static_cast<std::size_t>(std::min(width - 1, 6 * group + 5))]; };
        // The vectorscope: one strip, whole lines (its cells do not follow x).
        while (end < groups && (vector || lastCol(std::min(groups, end + 4) - 1) < strip.col0 + stripColumns))
        {
            end = std::min(groups, end + 4);
        }
        strip.g1 = end;
        strip.col1 = lastCol(end - 1);
        plan.strips.push_back(strip);
        g = end;
    }
    // Strip workers (SCOPES_THREADS): `parts` ranges of strips of about equal size whose
    // boundaries start a new histogram column, so no cell is shared between two workers. A strip
    // across such a boundary is split there; the other strips stay as they are.
    // The vectorscope's cells do not follow x, so its one strip stays with the first worker; the
    // other parts are empty (deviation 27).
    plan.partStart.assign(1, 0);
    for (int k = 1; k < parts; ++k)
    {
        if (vector)
        {
            plan.partStart.push_back(static_cast<int>(plan.strips.size()));
            continue;
        }
        if (static_cast<std::size_t>(plan.partStart.back()) >= plan.strips.size())
        {
            // The earlier parts took every strip: this one is empty.
            plan.partStart.push_back(static_cast<int>(plan.strips.size()));
            continue;
        }
        int cut = std::max(groups * k / parts, plan.strips[static_cast<std::size_t>(plan.partStart.back())].g0);
        // With the picture colour a cut also starts an even column: columns 2j and 2j + 1 share a
        // sum word.
        while (cut < groups && cut > 0 &&
               (col[static_cast<std::size_t>(6 * cut - 1)] == col[static_cast<std::size_t>(6 * cut)] || (picture && kind == ScopeKind::Luma && (col[static_cast<std::size_t>(6 * cut)] & 1) != 0)))
        {
            ++cut;
        }
        auto it = std::find_if(plan.strips.begin(), plan.strips.end(), [&](AnalysePlan::Strip const& st) { return st.g1 > cut; });
        if (cut >= groups || it == plan.strips.end())
        {
            plan.partStart.push_back(static_cast<int>(plan.strips.size()));
            continue;
        }
        if (it->g0 < cut)
        {
            AnalysePlan::Strip tail = *it;
            tail.g0 = cut;
            tail.col0 = col[static_cast<std::size_t>(6 * cut)];
            it->g1 = cut;
            it->col1 = col[static_cast<std::size_t>(6 * cut - 1)];
            it = plan.strips.insert(it + 1, tail);
        }
        plan.partStart.push_back(static_cast<int>(it - plan.strips.begin()));
    }
    plan.partStart.push_back(static_cast<int>(plan.strips.size()));
    plan.simdOffA.assign(static_cast<std::size_t>(groups) * 4u + 16u, 0);
    plan.simdOffB.assign(static_cast<std::size_t>(groups) * 4u + 16u, 0);
    for (int g = 0; g < plan.fullGroups; ++g)
    {
        auto const off = [&](int i) { return plan.columnOf[static_cast<std::size_t>(6 * g + i)]; };
        auto* a = plan.simdOffA.data() + 4 * static_cast<std::size_t>(g);
        auto* b = plan.simdOffB.data() + 4 * static_cast<std::size_t>(g);
        a[0] = off(0);
        a[1] = off(1);
        a[2] = off(3);
        a[3] = off(4);
        b[1] = off(2);
        b[3] = off(5);
    }
    if (kind == ScopeKind::Ycbcr)
    {
        auto const cb = static_cast<std::uint32_t>(plan.planeCells);
        auto const cr = static_cast<std::uint32_t>(2 * plan.planeCells);
        plan.simdOffW0.assign(plan.simdOffA.size(), 0);
        plan.simdOffW10.assign(plan.simdOffA.size(), 0);
        plan.simdOffW20.assign(plan.simdOffA.size(), 0);
        for (int g = 0; g < plan.fullGroups; ++g)
        {
            auto const off = [&](int i) { return plan.columnOf[static_cast<std::size_t>(6 * g + i)]; };
            auto* w0 = plan.simdOffW0.data() + 4 * static_cast<std::size_t>(g);
            auto* w10 = plan.simdOffW10.data() + 4 * static_cast<std::size_t>(g);
            auto* w20 = plan.simdOffW20.data() + 4 * static_cast<std::size_t>(g);
            // Word 0: Cb0 Y0 Cr0; word 1: Y1 Cb1 Y2; word 2: Cr1 Y3 Cb2; word 3: Y4 Cr2 Y5.
            w0[0] = cb + off(0);
            w10[0] = off(0);
            w20[0] = cr + off(0);
            w0[1] = off(1);
            w10[1] = cb + off(2);
            w20[1] = off(2);
            w0[2] = cr + off(2);
            w10[2] = off(3);
            w20[2] = cb + off(4);
            w0[3] = off(4);
            w10[3] = cr + off(4);
            w20[3] = off(5);
        }
    }
    // Samples per frame and per column, for each plane. Chroma sample k of a group (x = 6g + 2k)
    // is taken when its co-sited luma sample is (§4.2).
    auto const rows = static_cast<std::uint64_t>((height + lineStep - 1) / lineStep);
    std::vector<std::uint32_t> perColumn(static_cast<std::size_t>(columns), 0);
    std::vector<std::uint32_t> perColumnChroma(static_cast<std::size_t>(columns), 0);
    std::uint64_t perRow = 0;
    std::uint64_t perRowChroma = 0;
    for (int x = 0; x < width; ++x)
    {
        if ((x % 6) % pixelStep == 0)
        {
            ++perRow;
            ++perColumn[static_cast<std::size_t>(col[static_cast<std::size_t>(x)])];
            if ((x % 2) == 0)
            {
                ++perRowChroma;
                ++perColumnChroma[static_cast<std::size_t>(col[static_cast<std::size_t>(x)])];
            }
        }
    }
    // The vectorscope counts chroma pairs, all of a flat picture in one cell.
    auto const maxLuma = vector ? perRowChroma * rows : static_cast<std::uint64_t>(*std::max_element(perColumn.begin(), perColumn.end())) * rows;
    auto const maxChroma = static_cast<std::uint64_t>(*std::max_element(perColumnChroma.begin(), perColumnChroma.end())) * rows;
    auto const maxUpdate = maxLuma * static_cast<std::uint64_t>(grains);
    if (maxUpdate > 0xffffffffull)
    {
        throw CellOverflow("a histogram cell could exceed 32 bits (" + std::to_string(maxUpdate) + ")");
    }
    plan.wide = maxUpdate > 65535;
    if (picture && (kind == ScopeKind::Luma || vector))
    {
        // §4.4 picture colour: Cb and Cr per two luma cells, Y′ per two vectorscope cells; the
        // codes are shifted right until the largest sum of an update (two cells) fits 31 bits (the
        // trace step reads it as a signed 32-bit value).
        // The vectorscope keeps a word per cell (its pixel pairs are one cell), the luma waveform
        // one per two columns.
        plan.sums = vector ? 1 : 2;
        plan.sumColumns = vector ? columns : (columns + 1) / 2;
        while (((vector ? 1 : 2) * maxUpdate * (1023u >> plan.sumShift)) > 0x7fffffffull)
        {
            ++plan.sumShift;
        }
        for (std::size_t v = 0; v < 1024; ++v)
        {
            plan.sumRowOffset[v] = plan.binOf[v] * static_cast<std::uint32_t>(plan.sumColumns);
        }
    }
    for (int p = 0; p < plan.planes; ++p)
    {
        bool const chroma = (kind == ScopeKind::Ycbcr && p > 0) || vector;
        plan.planeSamples[static_cast<std::size_t>(p)] = (chroma ? perRowChroma : perRow) * rows;
        plan.planeMaxCell[static_cast<std::size_t>(p)] = static_cast<std::uint32_t>(chroma && !vector ? maxChroma : maxLuma);
    }
    plan.samples = plan.planeSamples[0];
    plan.maxCellCount = *std::max_element(plan.planeMaxCell.begin(), plan.planeMaxCell.begin() + plan.planes);
    return plan;
}

namespace
{
template <class C>
std::uint64_t analyseScalarCells(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    std::uint64_t out = 0;
    auto* counts = hist.data<C>();
    auto* scratch = hist.scratchData<C>();
    auto* sums = plan.sums > 0 ? hist.sums.data() : nullptr;
    for (auto const& strip : stripsOf(plan, range))
    {
        for (int y = 0; y < plan.height; y += plan.lineStep)
        {
            auto const* row = v210 + static_cast<std::size_t>(y) * plan.stride;
            cpu::prefetchStrip(plan, strip, v210, y);
            for (int g = strip.g0; g < strip.g1; ++g)
            {
                out += static_cast<std::uint64_t>(cpu::analyseGroupAny(plan, row, g, counts, scratch, sums));
            }
        }
        if (plan.twoSubs)
        {
            cpu::foldStrip(plan, strip, counts, scratch);
        }
    }
    return out;
}
} // namespace

std::uint64_t analyseScalar(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    return plan.wide ? analyseScalarCells<std::uint32_t>(plan, v210, hist, range) : analyseScalarCells<std::uint16_t>(plan, v210, hist, range);
}
} // namespace scopes

namespace scopes
{
std::array<std::vector<std::uint16_t>, kMaxPlanes> columnWeights(AnalysePlan const& plan)
{
    std::array<std::vector<std::uint16_t>, kMaxPlanes> weights;
    if (plan.kind == ScopeKind::Vector || plan.columns <= 0 || plan.width <= 0)
    {
        return weights;
    }
    auto const columns = static_cast<std::size_t>(plan.columns);
    // Samples per column of one line: luma (every taken x) and chroma (taken even x).
    std::vector<std::uint32_t> luma(columns, 0);
    std::vector<std::uint32_t> chroma(columns, 0);
    for (int x = 0; x < plan.width; ++x)
    {
        if ((x % 6) % plan.pixelStep != 0)
        {
            continue;
        }
        auto const c = plan.columnOf[static_cast<std::size_t>(x)];
        ++luma[c];
        if (x % 2 == 0)
        {
            ++chroma[c];
        }
    }
    auto const weigh = [&](std::vector<std::uint32_t> const& count) {
        std::uint64_t total = 0;
        std::uint32_t used = 0;
        std::uint32_t lo = UINT32_MAX;
        std::uint32_t hi = 0;
        for (auto const n : count)
        {
            if (n > 0)
            {
                total += n;
                ++used;
                lo = std::min(lo, n);
                hi = std::max(hi, n);
            }
        }
        std::vector<std::uint16_t> w;
        if (used == 0 || lo == hi)
        {
            return w;
        }
        double const mean = static_cast<double>(total) / used;
        w.resize(columns, 256);
        for (std::size_t c = 0; c < columns; ++c)
        {
            if (count[c] > 0)
            {
                w[c] = static_cast<std::uint16_t>(std::clamp<long>(std::lround(256.0 * mean / count[c]), 1, 65535));
            }
        }
        return w;
    };
    weights[0] = weigh(luma);
    if (plan.kind == ScopeKind::Ycbcr)
    {
        weights[1] = weigh(chroma);
        weights[2] = weights[1];
    }
    else
    {
        // R′G′B′ (and the yRGB parade's Y′) come from every taken luma sample.
        for (int p = 1; p < plan.planes; ++p)
        {
            weights[static_cast<std::size_t>(p)] = weights[0];
        }
    }
    return weights;
}
} // namespace scopes
