// The AVX-512 analyse step: the AVX2 step of avx2.cpp on 512-bit registers, one load is four
// v210 groups (24 luma samples). Only AVX-512F instructions; no gathers or scatters (§3.2).
// Compiled with -mavx512f; it is only called after the run-time check (cpu/dispatch.hpp).
#include "scope/analyse.hpp"
#include "scope/trace_steps.hpp"
#include "scope/cpu/group.hpp"
#include "scope/cpu/multi.hpp"

#include <immintrin.h>

#include <algorithm>

namespace scopes
{
namespace
{
// Buffer positions of the samples of one group quad, by pixel step: group k has x = {0, 1, 3, 4}
// in lanes 4k..4k+3 and x = {2, 5} in lanes 16 + 4k + 1 and 16 + 4k + 3.
template <int PS>
struct Lanes;
template <>
struct Lanes<1>
{
    static constexpr int even[] = {0, 3, 17, 4, 7, 21, 8, 11, 25, 12, 15, 29};
    static constexpr int odd[] = {1, 2, 19, 5, 6, 23, 9, 10, 27, 13, 14, 31};
};
template <>
struct Lanes<2>
{
    static constexpr int even[] = {0, 3, 17, 4, 7, 21, 8, 11, 25, 12, 15, 29};
    static constexpr int odd[] = {-1};
};
template <>
struct Lanes<3>
{
    static constexpr int even[] = {0, 4, 8, 12};
    static constexpr int odd[] = {2, 6, 10, 14};
};
template <>
struct Lanes<6>
{
    static constexpr int even[] = {0, 4, 8, 12};
    static constexpr int odd[] = {-1};
};

constexpr int kChunkQuads = 16;

template <class C, int PS, bool TWO>
void analyseRows(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    auto* counts = hist.data<C>();
    auto* scratch = hist.scratchData<C>();
    alignas(64) std::uint32_t buffer[32 * kChunkQuads];
    __m512i const mask = _mm512_set1_epi32(0x3ff);
    __m512i const shiftA = _mm512_setr_epi32(10, 0, 10, 0, 10, 0, 10, 0, 10, 0, 10, 0, 10, 0, 10, 0);
    __m512i const bins = _mm512_set1_epi32(plan.bins);
    __m512i const columns = _mm512_set1_epi32(plan.columns);
    auto const* offA = plan.simdOffA.data();
    auto const* offB = plan.simdOffB.data();
    for (auto const& strip : stripsOf(plan, range))
    {
        // Whole quads of full groups; the rest of the strip goes through the reference step.
        int const quadEnd = std::min(strip.g1, plan.fullGroups);
        int const quads = quadEnd > strip.g0 ? (quadEnd - strip.g0) / 4 : 0;
        int const tail = strip.g0 + 4 * quads;
        for (int y = 0; y < plan.height; y += plan.lineStep)
        {
            auto const* row = v210 + static_cast<std::size_t>(y) * plan.stride;
            cpu::prefetchStrip(plan, strip, v210, y);
            for (int q0 = 0; q0 < quads; q0 += kChunkQuads)
            {
                int const n = std::min(kChunkQuads, quads - q0);
                for (int q = 0; q < n; ++q)
                {
                    int const g = strip.g0 + 4 * (q0 + q);
                    __m512i const words = _mm512_loadu_si512(row + 16 * static_cast<std::size_t>(g));
                    __m512i const a = _mm512_and_si512(_mm512_srlv_epi32(words, shiftA), mask);
                    __m512i const b = _mm512_and_si512(_mm512_srli_epi32(words, 20), mask);
                    // Cell = ((code × bins) >> 10) × columns + column, as AnalysePlan::rowOffset.
                    __m512i const cellA = _mm512_mullo_epi32(_mm512_srli_epi32(_mm512_mullo_epi32(a, bins), 10), columns);
                    __m512i const cellB = _mm512_mullo_epi32(_mm512_srli_epi32(_mm512_mullo_epi32(b, bins), 10), columns);
                    __m512i const idxA = _mm512_add_epi32(cellA, _mm512_loadu_si512(offA + 4 * static_cast<std::size_t>(g)));
                    __m512i const idxB = _mm512_add_epi32(cellB, _mm512_loadu_si512(offB + 4 * static_cast<std::size_t>(g)));
                    _mm512_store_si512(buffer + 32 * q, idxA);
                    _mm512_store_si512(buffer + 32 * q + 16, idxB);
                }
                for (int q = 0; q < n; ++q)
                {
                    auto const* lane = buffer + 32 * q;
                    for (int k : Lanes<PS>::even)
                    {
                        ++counts[lane[k]];
                    }
                    if constexpr (Lanes<PS>::odd[0] >= 0)
                    {
                        for (int k : Lanes<PS>::odd)
                        {
                            if constexpr (TWO)
                            {
                                ++scratch[lane[k]];
                            }
                            else
                            {
                                ++counts[lane[k]];
                            }
                        }
                    }
                }
            }
            for (int g = tail; g < strip.g1; ++g)
            {
                cpu::analyseGroup(plan, row, g, counts, scratch);
            }
        }
        if constexpr (TWO)
        {
            cpu::foldStrip(plan, strip, counts, scratch);
        }
    }
}

// Vector traits of the three-plane kernels (cpu/multi.hpp): four groups per load.
struct Avx512V
{

    using Reg = __m512i;
    // The gamut count (§4.7) in vector lanes: a lane set is a mask.
    using LaneSet = __mmask16;
    static LaneSet lanes(std::uint32_t bits)
    {
        return static_cast<__mmask16>(bits & 0xffffu);
    }
    // Adds 1 to the lanes of `valid` where any of r, g, b is below `low` or above `high`.
    static void countOutside(Reg& acc, Reg r, Reg g, Reg b, Reg low, Reg high, LaneSet valid)
    {
        Reg const most = _mm512_max_epi32(_mm512_max_epi32(r, g), b);
        Reg const least = _mm512_min_epi32(_mm512_min_epi32(r, g), b);
        __mmask16 const out = static_cast<__mmask16>((_mm512_cmpgt_epi32_mask(most, high) | _mm512_cmpgt_epi32_mask(low, least)) & valid);
        acc = _mm512_mask_add_epi32(acc, out, acc, _mm512_set1_epi32(1));
    }
    static std::uint64_t sumLanes(Reg acc)
    {
        alignas(64) std::uint32_t v[16];
        _mm512_store_si512(v, acc);
        std::uint64_t sum = 0;
        for (auto x : v)
        {
            sum += x;
        }
        return sum;
    }
    static constexpr int kGroups = 4;
    static constexpr int kChunk = 16;
    static Reg set1(int v)
    {
        return _mm512_set1_epi32(v);
    }
    static Reg loadu(void const* p)
    {
        return _mm512_loadu_si512(p);
    }
    static void store(std::uint32_t* p, Reg v)
    {
        _mm512_store_si512(p, v);
    }
    static Reg and_(Reg a, Reg b)
    {
        return _mm512_and_si512(a, b);
    }
    static Reg add(Reg a, Reg b)
    {
        return _mm512_add_epi32(a, b);
    }
    static Reg sub(Reg a, Reg b)
    {
        return _mm512_sub_epi32(a, b);
    }
    static Reg mullo(Reg a, Reg b)
    {
        return _mm512_mullo_epi32(a, b);
    }
    // AVX-512F has no vpmaddwd (that is AVX-512BW): the 32-bit multiply, same products.
    static Reg mulU16(Reg a, Reg b)
    {
        return _mm512_mullo_epi32(a, b);
    }
    static Reg mulSmall(Reg a, Reg b)
    {
        return _mm512_mullo_epi32(a, b);
    }
    static Reg dot2(Reg a, Reg b, int ca, int cb)
    {
        return _mm512_add_epi32(_mm512_mullo_epi32(a, _mm512_set1_epi32(ca)), _mm512_mullo_epi32(b, _mm512_set1_epi32(cb)));
    }
    static Reg srli(Reg a, unsigned n)
    {
        return _mm512_srli_epi32(a, n);
    }
    static Reg slli(Reg a, unsigned n)
    {
        return _mm512_slli_epi32(a, n);
    }
    static Reg srai(Reg a, unsigned n)
    {
        return _mm512_srai_epi32(a, n);
    }
    static Reg srlv(Reg a, Reg n)
    {
        return _mm512_srlv_epi32(a, n);
    }
    static Reg min(Reg a, Reg b)
    {
        return _mm512_min_epi32(a, b);
    }
    static Reg max(Reg a, Reg b)
    {
        return _mm512_max_epi32(a, b);
    }
    static Reg permute(Reg words, Reg index)
    {
        return _mm512_permutexvar_epi32(index, words);
    }
    // The AVX2 patterns (Avx2V in avx2.cpp) for four groups: word w of group j is lane 4j + w.
    static Reg pattern(int a, int b, int c, int d, bool perGroup)
    {
        int const o = perGroup ? 4 : 0;
        return _mm512_setr_epi32(a, b, c, d, a + o, b + o, c + o, d + o, a + 2 * o, b + 2 * o, c + 2 * o, d + 2 * o, a + 3 * o, b + 3 * o, c + 3 * o, d + 3 * o);
    }
    static Reg shiftYA()
    {
        return pattern(10, 0, 10, 0, false);
    }
    static Reg permCbA()
    {
        return pattern(0, 0, 1, 2, true);
    }
    static Reg shiftCbA()
    {
        return pattern(0, 0, 10, 20, false);
    }
    static Reg permCrA()
    {
        return pattern(0, 0, 2, 3, true);
    }
    static Reg shiftCrA()
    {
        return pattern(20, 20, 0, 10, false);
    }
    static Reg permCbB()
    {
        return pattern(0, 1, 0, 2, true);
    }
    static Reg shiftCbB()
    {
        return pattern(0, 10, 0, 20, false);
    }
    static Reg permCrB()
    {
        return pattern(0, 2, 0, 3, true);
    }
    static Reg shiftCrB()
    {
        return pattern(0, 0, 0, 10, false);
    }
};

template <int PS>
void analyseStep(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    if (plan.wide)
    {
        if (plan.twoSubs)
        {
            analyseRows<std::uint32_t, PS, true>(plan, v210, hist, range);
        }
        else
        {
            analyseRows<std::uint32_t, PS, false>(plan, v210, hist, range);
        }
    }
    else if (plan.twoSubs)
    {
        analyseRows<std::uint16_t, PS, true>(plan, v210, hist, range);
    }
    else
    {
        analyseRows<std::uint16_t, PS, false>(plan, v210, hist, range);
    }
}
} // namespace

bool avx512Compiled()
{
    return true;
}

std::uint64_t analyseAvx512(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    // The vectorscope takes the scalar step on every level, the luma picture colour the AVX2 step
    // (an AVX-512 CPU has AVX2; IMPLEMENTATION_PLAN.md deviation 27).
    if (plan.kind == ScopeKind::Vector || plan.kind == ScopeKind::Yrgb)
    {
        return analyseScalar(plan, v210, hist, range);
    }
    if (plan.sums > 0)
    {
        return analyseAvx2(plan, v210, hist, range);
    }
    if (std::uint64_t outOfGamut = 0; cpu::analyseMulti<Avx512V>(plan, v210, hist, range, outOfGamut))
    {
        return outOfGamut;
    }
    switch (plan.pixelStep)
    {
    case 1:
        analyseStep<1>(plan, v210, hist, range);
        break;
    case 2:
        analyseStep<2>(plan, v210, hist, range);
        break;
    case 3:
        analyseStep<3>(plan, v210, hist, range);
        break;
    default:
        analyseStep<6>(plan, v210, hist, range);
        break;
    }
    return 0;
}

namespace
{
// The display cells pass (trace_steps.hpp displayRow) with AVX-512F, the same values: 16 cells at
// a time in 32-bit lanes (AVX-512F has no 16-bit compares; 16-bit cells are widened on load and
// narrowed on store). The steps of the AVX2 step (avx2.cpp), with mask registers: k = the
// lanes where a neighbour is empty, and the distances counted with masked adds.
struct Avx512Display
{
    template <class C>
    std::size_t operator()(DisplayRowArgs<C> const& a, std::size_t x0, std::size_t x1) const
    {
        __m512i const zero = _mm512_setzero_si512();
        __m512i const one = _mm512_set1_epi32(1);
        __m512i const bound = _mm512_set1_epi32(static_cast<int>(a.bound));
        __m512i const top = _mm512_set1_epi32(static_cast<int>(a.top));
        __m512i const decay = _mm512_set1_epi32(static_cast<int>(a.decay12));
        // 16 cells as 32-bit lanes.
        auto const load = [](C const* p) {
            if constexpr (sizeof(C) == 2)
            {
                return _mm512_cvtepu16_epi32(_mm256_loadu_si256(reinterpret_cast<__m256i const*>(p)));
            }
            else
            {
                return _mm512_loadu_si512(p);
            }
        };
        auto const store = [](C* p, __m512i v) {
            if constexpr (sizeof(C) == 2)
            {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(p), _mm512_cvtepi32_epi16(v));
            }
            else
            {
                _mm512_storeu_si512(p, v);
            }
        };
        std::size_t c = x0;
        for (; c + 16 <= x1; c += 16)
        {
            __m512i v = load(a.r + c);
            __m512i a1 = zero, a2 = zero, a3 = zero, b1 = zero, b2 = zero, b3 = zero;
            __m512i any = v;
            if (a.gap > 0)
            {
                a1 = load(a.lo1 + c);
                a2 = load(a.lo2 + c);
                a3 = load(a.lo3 + c);
                b1 = load(a.hi1 + c);
                b2 = load(a.hi2 + c);
                b3 = load(a.hi3 + c);
                any = _mm512_or_si512(_mm512_or_si512(_mm512_or_si512(any, a1), _mm512_or_si512(a2, a3)), _mm512_or_si512(b1, _mm512_or_si512(b2, b3)));
            }
            __m512i g = zero;
            if (a.glow != nullptr)
            {
                g = _mm512_loadu_si512(a.glow + c);
                any = _mm512_or_si512(any, g);
            }
            if (_mm512_test_epi32_mask(any, any) == 0)
            {
                store(a.d + c, zero);
                continue;
            }
            if (a.gap > 0)
            {
                // The nearest lit neighbour below and above (k: empty lanes) and their distances.
                __mmask16 const za1 = _mm512_cmpeq_epi32_mask(a1, zero);
                __mmask16 const za12 = za1 & _mm512_cmpeq_epi32_mask(a2, zero);
                __mmask16 const za123 = za12 & _mm512_cmpeq_epi32_mask(a3, zero);
                __m512i const below = _mm512_mask_mov_epi32(a1, za1, _mm512_mask_mov_epi32(a2, za12, a3));
                __mmask16 const zb1 = _mm512_cmpeq_epi32_mask(b1, zero);
                __mmask16 const zb12 = zb1 & _mm512_cmpeq_epi32_mask(b2, zero);
                __mmask16 const zb123 = zb12 & _mm512_cmpeq_epi32_mask(b3, zero);
                __m512i const above = _mm512_mask_mov_epi32(b1, zb1, _mm512_mask_mov_epi32(b2, zb12, b3));
                __m512i db = _mm512_mask_add_epi32(one, za1, one, one);
                db = _mm512_mask_add_epi32(db, za12, db, one);
                db = _mm512_mask_add_epi32(db, za123, db, one);
                __m512i da = _mm512_mask_add_epi32(one, zb1, one, one);
                da = _mm512_mask_add_epi32(da, zb12, da, one);
                da = _mm512_mask_add_epi32(da, zb123, da, one);
                // An empty cell with da + db − 1 <= gap empty rows between its neighbours.
                __mmask16 const fill = _mm512_cmple_epu32_mask(_mm512_sub_epi32(_mm512_add_epi32(da, db), one), _mm512_set1_epi32(static_cast<int>(a.gap))) &
                                       _mm512_cmpeq_epi32_mask(v, zero);
                v = _mm512_mask_mov_epi32(v, fill, _mm512_min_epu32(below, above));
            }
            v = _mm512_min_epu32(_mm512_mullo_epi32(_mm512_min_epu32(v, _mm512_set1_epi32(static_cast<int>(a.boundRaw))), _mm512_set1_epi32(static_cast<int>(a.scale))), bound);
            if (a.weight != nullptr)
            {
                // v <= bound <= 65535 and w <= 65535: the product fits 32 bits; at least 1.
                __m512i const w = _mm512_cvtepu16_epi32(_mm256_loadu_si256(reinterpret_cast<__m256i const*>(a.weight + c)));
                __m512i const weighted = _mm512_max_epu32(_mm512_srli_epi32(_mm512_mullo_epi32(v, w), 8), one);
                v = _mm512_maskz_mov_epi32(_mm512_test_epi32_mask(v, v), weighted);
            }
            v = _mm512_min_epu32(v, top);
            if (a.glow != nullptr)
            {
                // shown = max(v × 8, glow × decay >> 12), v = (shown + 4) >> 3.
                __m512i const shown = _mm512_max_epu32(_mm512_slli_epi32(v, 3), _mm512_srli_epi32(_mm512_mullo_epi32(g, decay), 12));
                _mm512_storeu_si512(a.glow + c, shown);
                v = _mm512_srli_epi32(_mm512_add_epi32(shown, _mm512_set1_epi32(4)), 3);
            }
            store(a.d + c, v);
        }
        return c;
    }
};
} // namespace

// The display cells pass (src/scope/trace_steps.hpp) with the
// AVX-512 step above.
void prepareDisplayAvx512(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay)
{
    prepareDisplayChecked(plan, hist, display, col0, col1, decay, Avx512Display{});
}
} // namespace scopes
