#pragma once

// The trace step of the render (SPECIFICATION §2.3, §4.4): display cells, intensity tables,
// colours, graticule behind the trace and v210 packing of the groups with a trace. render.cpp
// (baseline x86-64) runs all of it; the SIMD units src/scope/cpu/avx2.cpp (-mavx2) and
// avx512.cpp (-mavx512f) include it for the display cells pass, which they run with their own
// vector step (DisplayRowArgs) and displayRow for the rest of a row: the same cells on every
// level. (The trace step compiled for AVX2 or AVX-512 measured no faster: its table lookups and
// per-group packing do not vectorise, so it stays baseline.) Everything here has internal linkage
// (an unnamed namespace): a function compiled with AVX2 must never be picked by the linker for the
// baseline code.

#include "scope/render.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace scopes
{
namespace
{
// Rounded (d × i) / 1023 for a signed difference d; the same on every backend.
inline int scale1023(int d, int i)
{
    return d >= 0 ? (d * i + 511) / 1023 : -((-d * i + 511) / 1023);
}

inline std::uint16_t blend(int under, int over, int alpha)
{
    return static_cast<std::uint16_t>((under * (1023 - alpha) + over * alpha + 511) / 1023);
}

// The graticule pixels of one plot row over the row's samples (x relative to the row start).
inline void blendGraticuleRow(RenderPlan const& plan, int r, std::uint16_t* ys, std::uint16_t* cbs, std::uint16_t* crs, std::uint16_t* as)
{
    auto const begin = plan.graticuleStart[static_cast<std::size_t>(r)];
    auto const end = plan.graticuleStart[static_cast<std::size_t>(r) + 1];
    for (auto i = begin; i < end; ++i)
    {
        auto const& g = plan.plotGraticule[i];
        ys[g.x] = blend(ys[g.x], g.luma, g.alpha);
        if (as != nullptr)
        {
            as[g.x] = std::max(as[g.x], g.alpha);
        }
        if ((g.x & 1) == 0)
        {
            cbs[g.x / 2] = blend(cbs[g.x / 2], g.cb, g.alpha);
            crs[g.x / 2] = blend(crs[g.x / 2], g.cr, g.alpha);
        }
    }
}
} // namespace

namespace
{
inline void put32(std::uint8_t* dst, std::uint32_t word)
{
    if constexpr (std::endian::native == std::endian::little)
    {
        std::memcpy(dst, &word, sizeof(word));
    }
    else
    {
        for (int i = 0; i < 4; ++i)
        {
            dst[i] = static_cast<std::uint8_t>((word >> (8 * i)) & 0xff);
        }
    }
}

inline std::uint32_t word3(std::uint32_t a, std::uint32_t b, std::uint32_t c)
{
    return a | (b << 10) | (c << 20);
}
} // namespace

namespace
{
// The picture colours of one panel row (§4.4), for the pixel pairs of its groups with a trace, in
// order; 4:2:2 has one chroma per pair, so a pair's colour is its two cells' sums over their
// counts. Its luma is lifted to kPictureLumaFloor (adding grey keeps the hue), then the colour is
// brightened to the brightest of its hue and saturation (the largest R′G′B′ component at 100 %)
// and scaled by the intensity of each pixel like the other trace colours (the pair's chroma by
// their mean); an empty cell (intensity 0) comes out as background. Single-precision IEEE maths
// in baseline code (no FMA, no fast-math), so every engine path draws the same bytes. The pairs
// of the whole row go through one loop without branches or tables, which the compiler
// vectorises: per group their dependency chains (two divisions) would not overlap.
struct PictureRow
{
    // Per pair: its sum word's two cells' counts (at least 1) and sums (each below 2^31,
    // AnalysePlan::sumShift), both pixels' intensities;
    // the vectorscope's Cb of both pixels (summed). Out: both pixels' Y′ − 64 and the chroma.
    std::vector<std::int32_t> count, lo, hi, level0, level1, cbOf;
    std::vector<std::int32_t> y0, y1, cb, cr;
    int pairs = 0;
    void size(int n)
    {
        for (auto* v : {&count, &lo, &hi, &level0, &level1, &cbOf, &y0, &y1, &cb, &cr})
        {
            v->resize(static_cast<std::size_t>(n));
        }
    }
};

// The colour loop over `pairs` pairs (see PictureRow). Free of the plan and with restrict
// buffers, so the compiler vectorises it.
template <bool VECTOR>
void pairColours(float step, float bias, float rowY, float rowCr, std::int32_t const* __restrict count, std::int32_t const* __restrict loSum,
    std::int32_t const* __restrict hiSum, std::int32_t const* __restrict level0,
    std::int32_t const* __restrict level1, std::int32_t const* __restrict cbOf, std::int32_t* __restrict outY0, std::int32_t* __restrict outY1,
    std::int32_t* __restrict outCb, std::int32_t* __restrict outCr, int pairs)
{
    for (int k = 0; k < pairs; ++k)
    {
        float const scale = step / static_cast<float>(count[k]);
        float const lo = static_cast<float>(loSum[k]);
        // In codes: Y′ − 64 of 876, chroma of 896 (the BT.709 matrix scaled by 876 / 896).
        // Truncation is the floor here: every value is positive.
        float yy = rowY;
        float pb = 0.5f * static_cast<float>(cbOf[k]);
        float pr = rowCr;
        if constexpr (VECTOR)
        {
            // Clamped as an integer: a float min and max keep the loop from being vectorised.
            yy = static_cast<float>(std::clamp(static_cast<std::int32_t>(lo * scale + bias), kPictureLumaFloor, 940) - 64);
        }
        else
        {
            float const hi = static_cast<float>(hiSum[k]);
            pb = static_cast<float>(static_cast<std::int32_t>(lo * scale + bias) - 512);
            pr = static_cast<float>(static_cast<std::int32_t>(hi * scale + bias) - 512);
        }
        // The largest of R′, G′, B′ (BT.709); at least yy, as Y′ is their weighted mean.
        float const top = yy + std::max(std::max(1.5397f * pr, -0.183143f * pb - 0.457675f * pr), 1.81418f * pb);
        float const unit = (876.0f / 1023.0f) / top;
        float const w0 = static_cast<float>(level0[k]) * unit;
        float const w1 = static_cast<float>(level1[k]) * unit;
        float const pair = 0.5f * (w0 + w1);
        // Rounded to the nearest code (halves up): every value is above −1024.
        outY0[k] = static_cast<std::int32_t>(yy * w0 + 1024.5f) - 1024;
        outY1[k] = static_cast<std::int32_t>(yy * w1 + 1024.5f) - 1024;
        outCb[k] = static_cast<std::int32_t>(pb * pair + 1024.5f) - 1024;
        outCr[k] = static_cast<std::int32_t>(pr * pair + 1024.5f) - 1024;
    }
}

template <bool VECTOR>
void pictureColours(RenderPlan const& plan, int r, PictureRow& p)
{
    // The mean code of a sum: sums of code >> sumShift, so × 2^sumShift and half a step back.
    float const step = static_cast<float>(1 << plan.sumShift);
    float const bias = (step - 1.0f) / 2.0f + 0.5f;
    float const rowY = VECTOR ? 0.0f : static_cast<float>(std::clamp<int>(plan.pictureY[static_cast<std::size_t>(r)], kPictureLumaFloor, 940) - 64);
    float const rowCr = VECTOR ? static_cast<float>(plan.pictureCr[static_cast<std::size_t>(r)]) : 0.0f;
    pairColours<VECTOR>(step, bias, rowY, rowCr, p.count.data(), p.lo.data(), p.hi.data(), p.level0.data(), p.level1.data(),
        p.cbOf.data(), p.y0.data(), p.y1.data(), p.cb.data(), p.cr.data(), p.pairs);
}

// Gathers the pairs of the row's groups with a trace (the groups panelRow draws, in its order)
// and computes their colours. `cells` are the row's cells per pixel, `raw` the bin's histogram
// row, `sumLine` its sum words (AnalysePlan::sums); a pair takes the word of its first pixel's
// column and that word's counts (the luma waveform's two cells, the vectorscope's one). With `clearSums` the
// words of those groups are cleared here (each pixel its own column, the row the bin's only one).
template <class C>
void pictureRow(RenderPlan const& plan, PanelPlan const& panel, C const* cells, C const* raw, std::uint64_t* sumLine, int r, bool clearSums, PictureRow& p)
{
    int const groups = plan.layout.panelW / 6;
    auto const& intensity = plan.planeIntensity[static_cast<std::size_t>(panel.plane)];
    auto const top = plan.planeMax[static_cast<std::size_t>(panel.plane)];
    p.size(3 * groups + 8);
    p.pairs = 0;
    for (int g = 0; g < groups; ++g)
    {
        std::uint32_t any = 0;
        for (int i = 0; i < 6; ++i)
        {
            any |= cells[6 * g + i];
        }
        if (any == 0)
        {
            continue;
        }
        for (int k = 0; k < 3; ++k)
        {
            int const a = 6 * g + 2 * k;
            int const column = plan.identityColumns ? a : static_cast<int>(plan.columnOf[static_cast<std::size_t>(a)]);
            // The vectorscope: the cell's own word (both pixels show it); luma: the word of two.
            int const j = plan.vector ? column : column / 2;
            auto const word = sumLine[j];
            int const cells2 = plan.vector ? static_cast<int>(raw[j]) : static_cast<int>(raw[2 * j]) + (2 * j + 1 < plan.columns ? static_cast<int>(raw[2 * j + 1]) : 0);
            auto const n = static_cast<std::size_t>(p.pairs++);
            // At least 1 here: with max(1, ·) in the loop the compiler branches around the division.
            p.count[n] = std::max(1, cells2);
            p.lo[n] = static_cast<std::int32_t>(word & 0x7fffffffu);
            p.hi[n] = static_cast<std::int32_t>((word >> 32) & 0x7fffffffu);
            p.level0[n] = intensity[std::min<std::uint32_t>(cells[a], top)];
            p.level1[n] = intensity[std::min<std::uint32_t>(cells[a + 1], top)];
            p.cbOf[n] = plan.vector ? plan.pictureCb[static_cast<std::size_t>(a)] + plan.pictureCb[static_cast<std::size_t>(a + 1)] : 0;
        }
        if (clearSums)
        {
            std::memset(sumLine + 3 * g, 0, 3 * sizeof(std::uint64_t));
        }
    }
    if (plan.vector)
    {
        pictureColours<true>(plan, r, p);
    }
    else
    {
        pictureColours<false>(plan, r, p);
    }
}

// The cells of one panel row -> its trace groups (graticule behind the trace). Groups without
// counts keep the still picture's bytes. `lines` holds the plane rows of the panel: one, or
// three for the overlay. PICTURE: the picture colour (pictureRow with `sumLine`, `r`,
// `clearSums` and the `picture` buffers). Returns true when the row got a trace group.
template <bool OVERLAY, class C, bool PICTURE = false>
bool panelRow(RenderPlan const& plan, PanelPlan const& panel, C const* const* lines, std::uint32_t& gi, std::uint32_t gend, std::size_t rowOffset,
    std::vector<TraceGroup>& trace, std::uint64_t* sumLine = nullptr, int r = 0, bool clearSums = false, PictureRow* picture = nullptr, C const* raw = nullptr)
{
    std::size_t pair = 0;
    if constexpr (PICTURE)
    {
        pictureRow(plan, panel, lines[0], raw, sumLine, r, clearSums, *picture);
    }
    auto const& layout = plan.layout;
    int const groups = layout.panelW / 6;
    auto const traceBefore = trace.size();
    bool lastEmpty = true;
    auto const& colour = plan.colours[static_cast<std::size_t>(panel.colour)];
    // The cells of eight groups (48) of every plane of the panel are zero.
    auto const eightEmpty = [&](int g) {
        std::uint64_t any = 0;
        for (int p = 0; p < (OVERLAY ? 3 : 1); ++p)
        {
            std::uint64_t words[6 * sizeof(C)];
            std::memcpy(words, lines[p] + 6 * g, sizeof(words));
            for (auto const word : words)
            {
                any |= word;
            }
        }
        return any == 0;
    };
    // The six cells of group g of plane p are zero.
    auto const groupEmpty = [&](int p, int g) {
        if constexpr (sizeof(C) == 2)
        {
            std::uint64_t head = 0;
            std::uint32_t tail = 0;
            std::memcpy(&head, lines[p] + 6 * g, sizeof(head));
            std::memcpy(&tail, lines[p] + 6 * g + 4, sizeof(tail));
            return (head | tail) == 0;
        }
        else
        {
            std::uint64_t words[3];
            std::memcpy(words, lines[p] + 6 * g, sizeof(words));
            return (words[0] | words[1] | words[2]) == 0;
        }
    };
    for (int g = 0; g < groups; ++g)
    {
        // In an empty stretch, skip eight empty groups (48 cells, 96 bytes) at a time; inside
        // a trace (a noisy picture) the check would only cost.
        while (lastEmpty && g + 8 <= groups && eightEmpty(g))
        {
            g += 8;
            while (gi < gend && plan.plotGraticule[gi].x < panel.x + 6 * g)
            {
                ++gi;
            }
        }
        if (g >= groups)
        {
            break;
        }
        int const x0 = panel.x + 6 * g;
        if constexpr (OVERLAY)
        {
            lastEmpty = groupEmpty(0, g) && groupEmpty(1, g) && groupEmpty(2, g);
        }
        else
        {
            lastEmpty = groupEmpty(0, g);
        }
        if (lastEmpty)
        {
            // No trace: the still bytes are right, graticule included.
            while (gi < gend && plan.plotGraticule[gi].x < x0 + 6)
            {
                ++gi;
            }
            continue;
        }
        std::uint16_t y[6];
        std::uint16_t cb[3];
        std::uint16_t cr[3];
        // Trace intensity per pixel (the brightest plane of the overlay): the trace's opacity
        // over the graticule behind it.
        std::uint16_t level[6] = {};
        for (int i = 0; i < 6; ++i)
        {
            for (int p = 0; p < (OVERLAY ? 3 : 1); ++p)
            {
                auto const plane = static_cast<std::size_t>(OVERLAY ? p : panel.plane);
                level[i] = std::max(level[i], plan.planeIntensity[plane][std::min<std::uint32_t>(lines[p][6 * g + i], plan.planeMax[plane])]);
            }
        }
        // The key (§7): max(background alpha, trace intensity), the graticule's alpha under it.
        std::uint16_t a[6] = {};
        if (plan.key)
        {
            for (int i = 0; i < 6; ++i)
            {
                a[i] = std::max(plan.bgAlpha, level[i]);
            }
        }
        if constexpr (OVERLAY)
        {
            // Sums of the three planes' contributions (× 64) per pixel; chroma from the pair.
            std::int32_t ys[6];
            std::int32_t cbs[6];
            std::int32_t crs[6];
            for (int i = 0; i < 6; ++i)
            {
                auto const& r = plan.overlayColour[0][std::min<std::uint32_t>(lines[0][6 * g + i], plan.planeMax[0])];
                auto const& gg = plan.overlayColour[1][std::min<std::uint32_t>(lines[1][6 * g + i], plan.planeMax[1])];
                auto const& b = plan.overlayColour[2][std::min<std::uint32_t>(lines[2][6 * g + i], plan.planeMax[2])];
                ys[i] = r.y + gg.y + b.y;
                cbs[i] = r.cb + gg.cb + b.cb;
                crs[i] = r.cr + gg.cr + b.cr;
            }
            for (int i = 0; i < 6; ++i)
            {
                y[i] = static_cast<std::uint16_t>(std::clamp(kBackgroundY + ((ys[i] + 32) >> 6), 4, 1019));
            }
            for (int k = 0; k < 3; ++k)
            {
                cb[k] = static_cast<std::uint16_t>(std::clamp(kBackgroundC + ((cbs[2 * k] + cbs[2 * k + 1] + 64) >> 7), 4, 1019));
                cr[k] = static_cast<std::uint16_t>(std::clamp(kBackgroundC + ((crs[2 * k] + crs[2 * k + 1] + 64) >> 7), 4, 1019));
            }
        }
        else if constexpr (PICTURE)
        {
            // The next three pairs of the row's colours (pictureRow, the same groups in order).
            for (int k = 0; k < 3; ++k, ++pair)
            {
                y[2 * k] = static_cast<std::uint16_t>(kBackgroundY + picture->y0[pair]);
                y[2 * k + 1] = static_cast<std::uint16_t>(kBackgroundY + picture->y1[pair]);
                cb[k] = static_cast<std::uint16_t>(std::clamp(kBackgroundC + picture->cb[pair], 4, 1019));
                cr[k] = static_cast<std::uint16_t>(std::clamp(kBackgroundC + picture->cr[pair], 4, 1019));
            }
        }
        else
        {
            for (int p = 0; p < 6; p += 2)
            {
                // intensity[0] is 0: no branch on empty cells.
                int const i0 = level[p];
                int const i1 = level[p + 1];
                y[p] = colour.y[static_cast<std::size_t>(i0)];
                y[p + 1] = colour.y[static_cast<std::size_t>(i1)];
                auto const mean = static_cast<std::size_t>((i0 + i1 + 1) >> 1);
                cb[p / 2] = colour.cb[mean];
                cr[p / 2] = colour.cr[mean];
            }
        }
        // The graticule behind the trace: the trace covers it by its intensity, so a trace on a
        // line (a black picture on the 0 % line) stays visible. The graticule is neutral like
        // the background (only the luma changes), except the vectorscope's hue ring, whose
        // chroma the pixel pair's trace covers by its mean intensity.
        for (; gi < gend && plan.plotGraticule[gi].x < x0 + 6; ++gi)
        {
            auto const& gp = plan.plotGraticule[gi];
            int const at = gp.x - x0;
            a[at] = std::max(a[at], gp.alpha);
            if (gp.over)
            {
                // A vectorscope box (§5.3): over the trace by its own alpha, neutral.
                y[at] = blend(y[at], gp.luma, gp.alpha);
                if ((at & 1) == 0)
                {
                    cb[at / 2] = blend(cb[at / 2], kBackgroundC, gp.alpha);
                    cr[at / 2] = blend(cr[at / 2], kBackgroundC, gp.alpha);
                }
                continue;
            }
            int const under = blend(kBackgroundY, gp.luma, gp.alpha) - kBackgroundY;
            y[at] = static_cast<std::uint16_t>(std::clamp(y[at] + scale1023(under, 1023 - level[at]), 4, 1019));
            if ((at & 1) == 0 && (gp.cb != kBackgroundC || gp.cr != kBackgroundC))
            {
                int const cover = 1023 - ((level[at] + level[at + 1] + 1) >> 1);
                int const k = at / 2;
                cb[k] = static_cast<std::uint16_t>(std::clamp(cb[k] + scale1023(blend(kBackgroundC, gp.cb, gp.alpha) - kBackgroundC, cover), 4, 1019));
                cr[k] = static_cast<std::uint16_t>(std::clamp(cr[k] + scale1023(blend(kBackgroundC, gp.cr, gp.alpha) - kBackgroundC, cover), 4, 1019));
            }
        }
        TraceGroup group;
        group.offset = static_cast<std::uint32_t>(rowOffset + 16 * static_cast<std::size_t>(x0 / 6));
        put32(group.bytes, word3(cb[0], y[0], cr[0]));
        put32(group.bytes + 4, word3(y[1], cb[1], y[2]));
        put32(group.bytes + 8, word3(cr[1], y[3], cb[2]));
        put32(group.bytes + 12, word3(y[4], cr[2], y[5]));
        if (plan.key)
        {
            auto const row = rowOffset / v210RowBytes(layout.width);
            group.keyOffset = static_cast<std::uint32_t>(plan.fillBytes + row * alphaRowBytes(layout.width) + 4 * static_cast<std::size_t>(x0 / 3));
            put32(group.key, word3(a[0], a[1], a[2]));
            put32(group.key + 4, word3(a[3], a[4], a[5]));
        }
        trace.push_back(group);
    }
    return trace.size() != traceBefore;
}
} // namespace

namespace
{
// The samples of one histogram row. 16-bit cells add in 32-bit lanes (at most 3840 × 65535 fits),
// which the compiler vectorises; 32-bit cells in 64 bits.
template <class C>
std::uint64_t rowSum(C const* cells, int columns)
{
    using Acc = std::conditional_t<sizeof(C) == 2, std::uint32_t, std::uint64_t>;
    Acc sum = 0;
    for (int c = 0; c < columns; ++c)
    {
        sum += cells[c];
    }
    return sum;
}

// One row of display cells (prepareDisplay), [c0, c1). Branch-free per cell, so the compiler
// vectorises it (baseline code: every engine path gets the same bytes). `lo1..3` and `hi1..3`
// are the rows of bin − k and bin + k (zeros past the plot).
template <class C, bool BRIDGE, bool WEIGHT, bool GLOW>
void displayRow(C const* __restrict r, C const* __restrict lo1, C const* __restrict lo2, C const* __restrict lo3, C const* __restrict hi1,
    C const* __restrict hi2, C const* __restrict hi3, std::uint16_t const* __restrict weight, std::uint32_t* __restrict glow, C* __restrict d,
    std::size_t c0, std::size_t c1, std::uint32_t gap, std::uint32_t boundRaw, std::uint32_t scale, std::uint32_t bound, std::uint32_t top, std::uint32_t decay)
{
    for (std::size_t c = c0; c < c1; ++c)
    {
        std::uint32_t v = r[c];
        if constexpr (BRIDGE)
        {
            // The nearest lit cell on each side and how far it is (4: none within 3), in plain
            // arithmetic (z = 1 for an empty cell) so the loop has no branches.
            std::uint32_t const a1 = lo1[c], a2 = lo2[c], a3 = lo3[c];
            std::uint32_t const b1 = hi1[c], b2 = hi2[c], b3 = hi3[c];
            std::uint32_t const za1 = a1 == 0, za2 = a2 == 0, za3 = a3 == 0;
            std::uint32_t const zb1 = b1 == 0, zb2 = b2 == 0, zb3 = b3 == 0;
            std::uint32_t const below = a1 + za1 * a2 + za1 * za2 * a3;
            std::uint32_t const db = 1 + za1 + za1 * za2 + za1 * za2 * za3;
            std::uint32_t const above = b1 + zb1 * b2 + zb1 * zb2 * b3;
            std::uint32_t const da = 1 + zb1 + zb1 * zb2 + zb1 * zb2 * zb3;
            // Empty rows between them: da + db − 1; only an empty cell is filled.
            std::uint32_t const fill = std::min(below, above) & (0u - static_cast<std::uint32_t>(da + db <= gap + 1));
            v |= fill & (0u - static_cast<std::uint32_t>(v == 0));
        }
        // To display units (× scale; cut at boundRaw first so it fits 16 bits), then cut at
        // `bound`: counts at or above it weigh to the table's end anyway, and the weight fits
        // 32 bits.
        v = std::min(std::min(v, boundRaw) * scale, bound);
        if constexpr (WEIGHT)
        {
            // At least 1: a column never loses a single sample.
            std::uint32_t const weighted = std::max<std::uint32_t>(1u, (v * weight[c]) >> 8);
            v = weighted & (0u - static_cast<std::uint32_t>(v != 0));
        }
        v = std::min(v, top);
        if constexpr (GLOW)
        {
            // ×8 in 32 bits: v <= 65535 (the tables' largest count), decay Q12.
            std::uint32_t const faded = (glow[c] * decay) >> 12;
            std::uint32_t const shown = std::max(v << 3, faded);
            glow[c] = shown;
            v = (shown + 4u) >> 3;
        }
        d[c] = static_cast<C>(v);
    }
}

// One row of the display cells pass, for a SIMD step (src/scope/cpu/avx2.cpp, avx512.cpp): the
// row and its three neighbours on each side, the weights (null: none), the glow (null: off), the
// output, and the numbers of displayRow. `bridge`: gap > 0.
template <class C>
struct DisplayRowArgs
{
    C const* r;
    C const* lo1;
    C const* lo2;
    C const* lo3;
    C const* hi1;
    C const* hi2;
    C const* hi3;
    std::uint16_t const* weight;
    std::uint32_t* glow;
    C* d;
    std::uint32_t gap;
    // The counts × scale are display units (1 when the row already is); boundRaw = bound / scale
    // rounded up.
    std::uint32_t boundRaw;
    std::uint32_t scale;
    std::uint32_t bound;
    std::uint32_t top;
    std::uint32_t decay12;
};

// The scalar level has no SIMD step: displayRow does every column.
struct NoSimdDisplay
{
    template <class C>
    std::size_t operator()(DisplayRowArgs<C> const&, std::size_t x0, std::size_t) const
    {
        return x0;
    }
};

// `simd(args, x0, x1)` does the columns it can from x0 and returns the first one it left;
// displayRow does the rest (the same values).
template <class C, class Simd = NoSimdDisplay>
void prepareDisplayCells(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay, Simd simd = {})
{
    auto const columns = static_cast<std::size_t>(plan.columns);
    auto const planeCells = columns * static_cast<std::size_t>(plan.bins);
    C const* raw = hist.data<C>();
    C* out = display.data<C>();
    C* source = sizeof(C) == 4 ? reinterpret_cast<C*>(display.source32.data()) : reinterpret_cast<C*>(display.source16.data());
    std::uint32_t* glow = display.glow.empty() ? nullptr : display.glow.data();
    std::vector<C> zero(columns, 0);
    auto const gap = static_cast<std::uint32_t>(plan.bridgeGap);
    auto const c0 = static_cast<std::size_t>(col0);
    auto const c1 = static_cast<std::size_t>(col1);
    // Q16 -> Q12 for the 32-bit glow arithmetic.
    std::uint32_t const decay12 = (decay + 8) >> 4;
    for (int p = 0; p < plan.planes; ++p)
    {
        auto const i = static_cast<std::size_t>(p);
        // The tables stop at 65532 (16-bit cells, the glow's 32-bit arithmetic, and a multiple
        // of 4, so bound / scale × scale never passes it).
        constexpr std::uint32_t kBoundMax = 65532;
        auto const top = std::min<std::uint32_t>(plan.planeMax[i], kBoundMax);
        auto const* weight = plan.columnWeight[i].size() == columns ? plan.columnWeight[i].data() : nullptr;
        // The count from which every column weighs to `top` or more: top × 256 / the smallest weight.
        std::uint32_t bound = top;
        if (weight != nullptr)
        {
            auto const least = std::max<std::uint32_t>(1, *std::min_element(weight, weight + columns));
            bound = static_cast<std::uint32_t>(std::min<std::uint64_t>(kBoundMax, (static_cast<std::uint64_t>(top) * 256 + least - 1) / least));
            bound = std::max(bound, top);
        }
        C const* rawPlane = raw + i * planeCells;
        auto const rawRow = [&](int b) { return b < 0 || b >= plan.bins ? zero.data() : rawPlane + static_cast<std::size_t>(b) * columns; };
        // The counts in display units, columns [c0, c1) of every bin (the steps below read their
        // neighbour rows, so all bins first):
        //   - waveform, 8-bit content: each code of a bin gets the count of its 8-bit step's bin
        //     (a hit spread over the 4 codes of its step, a quarter each: the 4-row pattern of
        //     8-bit content becomes an even trace, the sum stays); a bin of two codes their mean;
        //   - vectorscope with bridgeGapH: the cells between neighbouring codes along the row
        //     closed (as displayRow does along the column), so the zoom shows no dot lattice;
        //   - any other plane is read as it is and scaled to display units in the steps.
        bool const eight = display.eightBit[i];
        auto const gapH = static_cast<std::uint32_t>(plan.bridgeGapH);
        // A plane whose cells change before the steps below (an 8-bit spread, the vectorscope's
        // rows joined) goes through `source`; else the steps read the counts and scale them.
        bool const sourced = eight || (plan.vector && gapH > 0);
        C const* plane = sourced ? source + i * planeCells : rawPlane;
        for (int b = 0; sourced && b < plan.bins; ++b)
        {
            C const* r = rawRow(b);
            C* s = source + i * planeCells + static_cast<std::size_t>(b) * columns;
            if (plan.vector)
            {
                for (std::size_t c = c0; c < c1; ++c)
                {
                    std::uint32_t v = r[c];
                    if (v == 0)
                    {
                        // The nearest lit cell left and right within 3 and how far each is.
                        std::uint32_t left = 0, right = 0;
                        std::uint32_t dl = 4, dr = 4;
                        for (std::uint32_t k = 3; k >= 1; --k)
                        {
                            if (c >= k && r[c - k] != 0)
                            {
                                left = r[c - k];
                                dl = k;
                            }
                            if (c + k < columns && r[c + k] != 0)
                            {
                                right = r[c + k];
                                dr = k;
                            }
                        }
                        v = dl + dr - 1 <= gapH ? std::min(left, right) : 0u;
                    }
                    s[c] = static_cast<C>(v);
                }
                continue;
            }
            auto const first = plan.stepFirst[static_cast<std::size_t>(b)];
            auto const last = plan.stepLast[static_cast<std::size_t>(b)];
            C const* a = rawRow(first);
            if (last < 0)
            {
                std::copy(a + c0, a + c1, s + c0);
            }
            else
            {
                // A bin of two codes shows their mean (a count per code, like every row).
                C const* z = rawRow(last);
                for (std::size_t c = c0; c < c1; ++c)
                {
                    s[c] = static_cast<C>((static_cast<std::uint64_t>(a[c]) + z[c] + 1) >> 1);
                }
            }
        }
        // Display units per count of a row: 1 for a spread plane (its cells are units already)
        // and the vectorscope, else unitScale, half of it for a bin of two codes (a count per
        // code: those rows are not brighter than the others).
        auto const scaleOf = [&](int b) {
            if (sourced || plan.vector)
            {
                return 1u;
            }
            auto const unit = static_cast<std::uint32_t>(plan.unitScale);
            return plan.stepLast[static_cast<std::size_t>(b)] >= 0 ? std::max(1u, unit / 2) : unit;
        };
        auto const row = [&](int b) { return b < 0 || b >= plan.bins ? zero.data() : plane + static_cast<std::size_t>(b) * columns; };
        for (int b = 0; b < plan.bins; ++b)
        {
            C const* r = row(b);
            auto const offset = i * planeCells + static_cast<std::size_t>(b) * columns;
            C* d = out + offset;
            std::uint32_t* g = glow != nullptr ? glow + offset : nullptr;
            C const* const lo1 = row(b - 1);
            C const* const lo2 = row(b - 2);
            C const* const lo3 = row(b - 3);
            C const* const hi1 = row(b + 1);
            C const* const hi2 = row(b + 2);
            C const* const hi3 = row(b + 3);
            // The SIMD step first (whole vectors), displayRow for the rest of the row.
            std::uint32_t const scale = scaleOf(b);
            std::uint32_t const boundRaw = (bound + scale - 1) / scale;
            std::size_t const done = simd(DisplayRowArgs<C>{r, lo1, lo2, lo3, hi1, hi2, hi3, weight, g, d, gap, boundRaw, scale, bound, top, decay12}, c0, c1);
            auto const run = [&]<bool BRIDGE, bool WEIGHT>() {
                // Most of a waveform's plot is empty: a block of 32 cells whose own, neighbour and
                // glow values are all zero is zero.
                constexpr std::size_t kBlock = 32;
                for (std::size_t x0 = done; x0 < c1; x0 += kBlock)
                {
                    std::size_t const x1 = std::min(c1, x0 + kBlock);
                    std::uint32_t any = 0;
                    for (std::size_t c = x0; c < x1; ++c)
                    {
                        any |= static_cast<std::uint32_t>(r[c]) | (BRIDGE ? static_cast<std::uint32_t>(lo1[c] | lo2[c] | lo3[c] | hi1[c] | hi2[c] | hi3[c]) : 0u) |
                               (g != nullptr ? g[c] : 0u);
                    }
                    if (any == 0)
                    {
                        std::fill(d + x0, d + x1, C{0});
                        continue;
                    }
                    if (g != nullptr)
                    {
                        displayRow<C, BRIDGE, WEIGHT, true>(r, lo1, lo2, lo3, hi1, hi2, hi3, weight, g, d, x0, x1, gap, boundRaw, scale, bound, top, decay12);
                    }
                    else
                    {
                        displayRow<C, BRIDGE, WEIGHT, false>(r, lo1, lo2, lo3, hi1, hi2, hi3, weight, g, d, x0, x1, gap, boundRaw, scale, bound, top, decay12);
                    }
                }
            };
            if (gap > 0 && weight != nullptr)
            {
                run.template operator()<true, true>();
            }
            else if (gap > 0)
            {
                run.template operator()<true, false>();
            }
            else if (weight != nullptr)
            {
                run.template operator()<false, true>();
            }
            else
            {
                run.template operator()<false, false>();
            }
            if (p == 0 && plan.picture && !plan.vector)
            {
                // A pair that shows a value without samples of its own needs a colour: its sum
                // word is zero (cleared after the last update), so the mean would be code 0.
                // The nearest lit pair of the column within the gap gives its mean (count 1),
                // else neutral (512).
                std::uint64_t* sums = hist.sums.data();
                auto const sumColumns = static_cast<std::size_t>(plan.sumColumns);
                auto const pairCount = [&](C const* cells, std::size_t j) {
                    return static_cast<std::uint32_t>(cells[2 * j]) + (2 * j + 1 < columns ? static_cast<std::uint32_t>(cells[2 * j + 1]) : 0u);
                };
                for (std::size_t j = c0 / 2; j < (c1 + 1) / 2 && j < sumColumns; ++j)
                {
                    bool const shown = d[2 * j] != 0 || (2 * j + 1 < columns && d[2 * j + 1] != 0);
                    if (!shown || pairCount(rawRow(b), j) != 0)
                    {
                        continue;
                    }
                    std::uint64_t word = 0;
                    bool found = false;
                    // Within the gap, and within an 8-bit step's spread.
                    int const reach = std::max(static_cast<int>(gap), eight ? 3 : 0);
                    for (int k = 1; k <= reach && !found; ++k)
                    {
                        for (int bb : {b - k, b + k})
                        {
                            if (bb < 0 || bb >= plan.bins)
                            {
                                continue;
                            }
                            auto const n = pairCount(rawRow(bb), j);
                            if (n != 0)
                            {
                                auto const w = sums[static_cast<std::size_t>(bb) * sumColumns + j];
                                auto const lo = ((w & 0x7fffffffu) + n / 2) / n;
                                auto const hi = (((w >> 32) & 0x7fffffffu) + n / 2) / n;
                                word = (hi << 32) | lo;
                                found = true;
                                break;
                            }
                        }
                    }
                    if (!found)
                    {
                        std::uint64_t const neutral = 512u >> plan.sumShift;
                        word = (neutral << 32) | neutral;
                    }
                    sums[static_cast<std::size_t>(b) * sumColumns + j] = word;
                }
            }
        }
    }
}

template <class C>
void collectTraceCells(RenderPlan const& plan, Histogram& hist, std::vector<TraceGroup>& trace, int rowBegin, int rowEnd, BinTotals* totals, DisplayCells const* display)
{
    auto const& layout = plan.layout;
    auto const planeCells = static_cast<std::size_t>(plan.columns) * static_cast<std::size_t>(plan.bins);
    auto const rowBytes = v210RowBytes(layout.width);
    std::array<std::vector<C>, kMaxPlanes> sampled;
    // The vectorscope's clip at the hue ring (§5.3) works on the sampled row: cells outside it
    // read as empty there, so no trace is drawn (the histogram keeps them until it is cleared).
    bool const clip = !plan.clipBegin.empty();
    bool const sample = !plan.identityColumns || clip;
    if (sample)
    {
        for (int p = 0; p < plan.planes; ++p)
        {
            sampled[static_cast<std::size_t>(p)].resize(static_cast<std::size_t>(layout.panelW) + 8);
        }
    }
    // The picture colour's sums: one word per cell, next to the counts of plane 0.
    bool const pictureColour = plan.picture;
    PictureRow picture;
    // Every plot row shows its own bin and column (the usual case up to 1080 lines): a row whose
    // cells are all zero need not be cleared.
    bool const inlineClear = plan.identityColumns && plan.bins == layout.plotH && !clip;
    for (int r = rowBegin; r < rowEnd; ++r)
    {
        auto const row = static_cast<std::size_t>(layout.plotY + r);
        auto const bin = plan.binOfRow[static_cast<std::size_t>(r)];
        C* rows[kMaxPlanes] = {};
        C const* lines[kMaxPlanes] = {};
        for (int p = 0; p < plan.planes; ++p)
        {
            auto const i = static_cast<std::size_t>(p);
            rows[i] = hist.data<C>() + i * planeCells + static_cast<std::size_t>(bin) * static_cast<std::size_t>(plan.columns);
            // The intensities come from the display cells when there are any (§4.4).
            lines[i] = display != nullptr ? display->data<C>() + i * planeCells + static_cast<std::size_t>(bin) * static_cast<std::size_t>(plan.columns) : rows[i];
            if (sample)
            {
                int const begin = clip ? plan.clipBegin[static_cast<std::size_t>(r)] : 0;
                int const end = clip ? plan.clipEnd[static_cast<std::size_t>(r)] : layout.panelW;
                auto* out = sampled[i].data();
                std::fill(out, out + begin, C{0});
                for (int px = begin; px < end; ++px)
                {
                    out[px] = lines[i][plan.identityColumns ? static_cast<std::uint32_t>(px) : plan.columnOf[static_cast<std::size_t>(px)]];
                }
                std::fill(out + end, out + layout.panelW, C{0});
                lines[i] = out;
            }
        }
        std::uint64_t* sumRow = pictureColour ? hist.sums.data() + static_cast<std::size_t>(bin) * static_cast<std::size_t>(plan.sumColumns) : nullptr;
        if (totals != nullptr && (r == 0 || plan.binOfRow[static_cast<std::size_t>(r) - 1] != bin))
        {
            // The first plot row of this bin: its samples over all columns (§4.7).
            for (int p = 0; p < plan.planes; ++p)
            {
                totals->plane[static_cast<std::size_t>(p)][bin] = rowSum(rows[static_cast<std::size_t>(p)], plan.columns);
            }
        }
        auto gi = plan.graticuleStart[static_cast<std::size_t>(r)];
        auto const gend = plan.graticuleStart[static_cast<std::size_t>(r) + 1];
        bool had[kMaxPlanes] = {};
        for (auto const& panel : plan.panels)
        {
            while (gi < gend && plan.plotGraticule[gi].x < panel.x)
            {
                ++gi;
            }
            if (plan.overlay)
            {
                if (panelRow<true, C>(plan, panel, lines, gi, gend, rowBytes * row, trace))
                {
                    had[0] = had[1] = had[2] = true;
                }
            }
            else if (pictureColour)
            {
                had[0] = panelRow<false, C, true>(plan, panel, lines, gi, gend, rowBytes * row, trace, sumRow, r, inlineClear, &picture, rows[0]) || had[0];
            }
            else if (panelRow<false, C>(plan, panel, lines + panel.plane, gi, gend, rowBytes * row, trace))
            {
                had[panel.plane] = true;
            }
        }
        // Clear the bin once the last plot row that shows it is drawn; a row without a trace has
        // only zeros and is not written.
        if (r + 1 == layout.plotH || plan.binOfRow[static_cast<std::size_t>(r) + 1] != bin)
        {
            for (int p = 0; p < plan.planes; ++p)
            {
                if (!inlineClear || had[p])
                {
                    std::memset(rows[p], 0, sizeof(C) * static_cast<std::size_t>(plan.columns));
                    if (p == 0 && sumRow != nullptr && !inlineClear)
                    {
                        std::memset(sumRow, 0, sizeof(std::uint64_t) * static_cast<std::size_t>(plan.sumColumns));
                    }
                }
            }
        }
    }
    // The vectorscope's trash cell (samples outside the zoomed plot) after its last row.
    if (hist.extra > 0 && rowEnd == layout.plotH)
    {
        auto const trash = static_cast<std::size_t>(plan.planes) * planeCells;
        hist.data<C>()[trash] = 0;
        if (pictureColour)
        {
            hist.sums[static_cast<std::size_t>(plan.bins) * static_cast<std::size_t>(plan.sumColumns)] = 0;
        }
    }
}
} // namespace
namespace
{
// The two steps for the cell width of the histogram, after the checks of prepareDisplay and
// collectTrace (render.cpp); each SIMD unit has its copy.
template <class Simd = NoSimdDisplay>
void prepareDisplayChecked(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay, Simd simd = {})
{
    if (hist.wide)
    {
        prepareDisplayCells<std::uint32_t>(plan, hist, display, col0, col1, decay, simd);
    }
    else
    {
        prepareDisplayCells<std::uint16_t>(plan, hist, display, col0, col1, decay, simd);
    }
}

inline void collectTraceChecked(RenderPlan const& plan, Histogram& hist, std::vector<TraceGroup>& trace, int rowBegin, int rowEnd, BinTotals* totals,
    DisplayCells const* display)
{
    if (hist.wide)
    {
        collectTraceCells<std::uint32_t>(plan, hist, trace, rowBegin, rowEnd, totals, display);
    }
    else
    {
        collectTraceCells<std::uint16_t>(plan, hist, trace, rowBegin, rowEnd, totals, display);
    }
}
} // namespace
} // namespace scopes
