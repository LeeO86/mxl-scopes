#pragma once

#include "scope/analyse.hpp"

#include <algorithm>

namespace scopes::cpu
{
// These helpers are `static`: they are compiled into the AVX2 and AVX-512 units with their
// flags, and an inline function with external linkage could be emitted there and then picked
// by the linker for the baseline code (SIGILL on an older CPU in a build that does not inline).
// The reference step for one v210 group: every pixelStep-th luma sample inside the width,
// odd x into the scratch sub-histogram when the plan has two. The AVX2 engine uses it for
// the groups it does not take in pairs, so both engines share the exact rule.
template <class C>
static inline void analyseGroup(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch)
{
    std::uint16_t y[6];
    unpackGroupLuma(row + 16 * static_cast<std::size_t>(g), y);
    int const x0 = 6 * g;
    for (int i = 0; i < 6; i += plan.pixelStep)
    {
        int const x = x0 + i;
        if (x >= plan.width)
        {
            break;
        }
        auto const idx = plan.rowOffset[y[i]] + plan.columnOf[static_cast<std::size_t>(x)];
        if (plan.twoSubs && (i & 1) != 0)
        {
            ++scratch[idx];
        }
        else
        {
            ++counts[idx];
        }
    }
}

// The four 32-bit words of one v210 group (little endian).
static inline void groupWords(std::uint8_t const* group, std::uint32_t w[4])
{
    for (int i = 0; i < 4; ++i)
    {
        w[i] = static_cast<std::uint32_t>(group[4 * i]) | (static_cast<std::uint32_t>(group[4 * i + 1]) << 8) |
               (static_cast<std::uint32_t>(group[4 * i + 2]) << 16) | (static_cast<std::uint32_t>(group[4 * i + 3]) << 24);
    }
}

// The reference step of `Ycbcr`: luma as analyseGroup into plane 0; chroma sample k (x = 6g + 2k)
// when its co-sited luma sample is taken, Cb into plane 1 and Cr into plane 2, odd k into the
// scratch sub-histogram when the plan has two.
template <class C>
static inline void analyseGroupYcbcr(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch)
{
    std::uint32_t w[4];
    groupWords(row + 16 * static_cast<std::size_t>(g), w);
    auto const f = [&](int word, int shift) { return static_cast<std::uint16_t>((w[word] >> shift) & 0x3ffu); };
    std::uint16_t const y[6] = {f(0, 10), f(1, 0), f(1, 20), f(2, 10), f(3, 0), f(3, 20)};
    std::uint16_t const cb[3] = {f(0, 0), f(1, 10), f(2, 20)};
    std::uint16_t const cr[3] = {f(0, 20), f(2, 0), f(3, 10)};
    auto const cbPlane = plan.planeCells;
    auto const crPlane = 2 * plan.planeCells;
    int const x0 = 6 * g;
    for (int i = 0; i < 6; i += plan.pixelStep)
    {
        int const x = x0 + i;
        if (x >= plan.width)
        {
            break;
        }
        auto const column = plan.columnOf[static_cast<std::size_t>(x)];
        auto* target = plan.twoSubs && (i & 1) != 0 ? scratch : counts;
        ++target[plan.rowOffset[y[i]] + column];
        if ((i & 1) == 0)
        {
            int const k = i / 2;
            auto* chroma = plan.twoSubs && (k & 1) != 0 ? scratch : counts;
            ++chroma[cbPlane + plan.rowOffset[cb[k]] + column];
            ++chroma[crPlane + plan.rowOffset[cr[k]] + column];
        }
    }
}

// The reference step of `Rgb`: every taken luma sample with its co-sited chroma pair (k = i / 2)
// gives R′, G′, B′ (§4.8), clamped to 0..1023 for the bins, into planes 0, 1, 2. Returns the
// pixels with any unclamped component outside the gamut tolerance (§4.7).
template <class C>
static inline int analyseGroupRgb(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch)
{
    std::uint32_t w[4];
    groupWords(row + 16 * static_cast<std::size_t>(g), w);
    auto const f = [&](int word, int shift) { return static_cast<int>((w[word] >> shift) & 0x3ffu); };
    int const y[6] = {f(0, 10), f(1, 0), f(1, 20), f(2, 10), f(3, 0), f(3, 20)};
    int const cb[3] = {f(0, 0), f(1, 10), f(2, 20)};
    int const cr[3] = {f(0, 20), f(2, 0), f(3, 10)};
    auto const clamp10 = [](int v) { return static_cast<std::size_t>(v < 0 ? 0 : v > 1023 ? 1023 : v); };
    auto const outside = [](int v) { return v < kGamutLow || v > kGamutHigh; };
    int out = 0;
    int const x0 = 6 * g;
    for (int i = 0; i < 6; i += plan.pixelStep)
    {
        int const x = x0 + i;
        if (x >= plan.width)
        {
            break;
        }
        int r = 0;
        int gg = 0;
        int b = 0;
        rgbOfYcbcr(y[i], cb[i / 2], cr[i / 2], r, gg, b);
        out += outside(r) || outside(gg) || outside(b) ? 1 : 0;
        auto const column = plan.columnOf[static_cast<std::size_t>(x)];
        auto* target = plan.twoSubs && (i & 1) != 0 ? scratch : counts;
        ++target[plan.rowOffset[clamp10(r)] + column];
        ++target[plan.planeCells + plan.rowOffset[clamp10(gg)] + column];
        ++target[2 * plan.planeCells + plan.rowOffset[clamp10(b)] + column];
    }
    return out;
}

// The reference step of `Yrgb` (1.4): Y′ into plane 0 and R′, G′, B′ (as analyseGroupRgb) into
// planes 1, 2, 3 for every taken luma sample. Every SIMD level takes this step (the increments
// dominate). Returns the pixels out of gamut (§4.7).
template <class C>
static inline int analyseGroupYrgb(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch)
{
    std::uint32_t w[4];
    groupWords(row + 16 * static_cast<std::size_t>(g), w);
    auto const f = [&](int word, int shift) { return static_cast<int>((w[word] >> shift) & 0x3ffu); };
    int const y[6] = {f(0, 10), f(1, 0), f(1, 20), f(2, 10), f(3, 0), f(3, 20)};
    int const cb[3] = {f(0, 0), f(1, 10), f(2, 20)};
    int const cr[3] = {f(0, 20), f(2, 0), f(3, 10)};
    auto const clamp10 = [](int v) { return static_cast<std::size_t>(v < 0 ? 0 : v > 1023 ? 1023 : v); };
    auto const outside = [](int v) { return v < kGamutLow || v > kGamutHigh; };
    int out = 0;
    int const x0 = 6 * g;
    for (int i = 0; i < 6; i += plan.pixelStep)
    {
        int const x = x0 + i;
        if (x >= plan.width)
        {
            break;
        }
        int r = 0;
        int gg = 0;
        int b = 0;
        rgbOfYcbcr(y[i], cb[i / 2], cr[i / 2], r, gg, b);
        out += outside(r) || outside(gg) || outside(b) ? 1 : 0;
        auto const column = plan.columnOf[static_cast<std::size_t>(x)];
        auto* target = plan.twoSubs && (i & 1) != 0 ? scratch : counts;
        ++target[plan.rowOffset[static_cast<std::size_t>(y[i])] + column];
        ++target[plan.planeCells + plan.rowOffset[clamp10(r)] + column];
        ++target[2 * plan.planeCells + plan.rowOffset[clamp10(gg)] + column];
        ++target[3 * plan.planeCells + plan.rowOffset[clamp10(b)] + column];
    }
    return out;
}

// The reference step of `Luma` with the picture colour (§4.4): as analyseGroup, and each taken
// luma sample adds its co-sited pair (k = i / 2) to the Cb and Cr sums of its cell's word.
template <class C>
static inline void analyseGroupLumaPicture(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch, std::uint64_t* sums)
{
    std::uint32_t w[4];
    groupWords(row + 16 * static_cast<std::size_t>(g), w);
    auto const f = [&](int word, int shift) { return static_cast<std::uint32_t>((w[word] >> shift) & 0x3ffu); };
    std::uint32_t const y[6] = {f(0, 10), f(1, 0), f(1, 20), f(2, 10), f(3, 0), f(3, 20)};
    std::uint32_t const cb[3] = {f(0, 0), f(1, 10), f(2, 20)};
    std::uint32_t const cr[3] = {f(0, 20), f(2, 0), f(3, 10)};
    int const x0 = 6 * g;
    for (int i = 0; i < 6; i += plan.pixelStep)
    {
        int const x = x0 + i;
        if (x >= plan.width)
        {
            break;
        }
        auto const idx = plan.rowOffset[y[i]] + plan.columnOf[static_cast<std::size_t>(x)];
        ++(plan.twoSubs && (i & 1) != 0 ? scratch : counts)[idx];
        // Both 32-bit sums in one add: the shift keeps the low one from carrying into the high one.
        sums[plan.sumRowOffset[y[i]] + (plan.columnOf[static_cast<std::size_t>(x)] >> 1)] +=
            (static_cast<std::uint64_t>(cr[i / 2] >> plan.sumShift) << 32) | (cb[i / 2] >> plan.sumShift);
    }
}

// The reference step of `Vector` (§5.3): chroma pair k (x = 6g + 2k) when its co-sited luma
// sample is taken, into the cell of its Cb (column) and Cr (bin) at the zoom, or the trash cell
// outside it; with the picture colour its co-sited Y′ into the cell's sum.
template <class C>
static inline void analyseGroupVector(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, std::uint64_t* sums)
{
    std::uint32_t w[4];
    groupWords(row + 16 * static_cast<std::size_t>(g), w);
    auto const f = [&](int word, int shift) { return static_cast<std::uint32_t>((w[word] >> shift) & 0x3ffu); };
    std::uint32_t const y[3] = {f(0, 10), f(1, 20), f(3, 0)};
    std::uint32_t const cb[3] = {f(0, 0), f(1, 10), f(2, 20)};
    std::uint32_t const cr[3] = {f(0, 20), f(2, 0), f(3, 10)};
    int const x0 = 6 * g;
    for (int k = 0; k < 3; ++k)
    {
        if ((2 * k) % plan.pixelStep != 0)
        {
            continue;
        }
        if (x0 + 2 * k >= plan.width)
        {
            break;
        }
        auto const idx = std::min(plan.rowOffset[cr[k]] + plan.chromaColumn[cb[k]], plan.trashCell);
        ++counts[idx];
        if (sums != nullptr)
        {
            sums[idx] += y[k] >> plan.sumShift;
        }
    }
}

// Returns the pixels out of gamut (`Rgb` only, else 0). `sums`: the picture colour's
// (Histogram::sums), null without it.
template <class C>
static inline int analyseGroupAny(AnalysePlan const& plan, std::uint8_t const* row, int g, C* counts, C* scratch, std::uint64_t* sums = nullptr)
{
    switch (plan.kind)
    {
    case ScopeKind::Ycbcr:
        analyseGroupYcbcr(plan, row, g, counts, scratch);
        return 0;
    case ScopeKind::Rgb:
        return analyseGroupRgb(plan, row, g, counts, scratch);
    case ScopeKind::Yrgb:
        return analyseGroupYrgb(plan, row, g, counts, scratch);
    case ScopeKind::Vector:
        analyseGroupVector(plan, row, g, counts, sums);
        return 0;
    default:
        if (sums != nullptr)
        {
            analyseGroupLumaPicture(plan, row, g, counts, scratch, sums);
        }
        else
        {
            analyseGroup(plan, row, g, counts, scratch);
        }
        return 0;
    }
}

// Folds the odd sub-histogram of a strip into the counts and clears it, in every plane.
template <class C>
static inline void foldStrip(AnalysePlan const& plan, AnalysePlan::Strip const& strip, C* counts, C* scratch)
{
    for (int b = 0; b < plan.bins * plan.planes; ++b)
    {
        auto const row = static_cast<std::size_t>(b) * static_cast<std::size_t>(plan.columns);
        for (auto i = row + static_cast<std::size_t>(strip.col0); i <= row + static_cast<std::size_t>(strip.col1); ++i)
        {
            counts[i] = static_cast<C>(counts[i] + scratch[i]);
            scratch[i] = 0;
        }
    }
}

// Starts loading the strip's bytes of a row a few rows ahead (kPrefetchRows).
static inline void prefetchStrip(AnalysePlan const& plan, AnalysePlan::Strip const& strip, std::uint8_t const* v210, int y)
{
    int const ahead = y + kPrefetchRows * plan.lineStep;
    if (ahead >= plan.height)
    {
        return;
    }
    auto const* row = v210 + static_cast<std::size_t>(ahead) * plan.stride;
    for (int byte = 16 * strip.g0; byte < 16 * strip.g1; byte += 64)
    {
        __builtin_prefetch(row + byte);
    }
    __builtin_prefetch(row + 16 * strip.g1 - 1);
}
} // namespace scopes::cpu
