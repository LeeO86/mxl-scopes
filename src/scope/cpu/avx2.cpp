// The AVX2 analyse step (SPECIFICATION §4.9): one 256-bit load is two v210 groups (12 luma
// samples). Shifts and masks extract the samples, a 32-bit multiply bins them, an add places
// them in their column, and a scalar loop increments the cells. No gathers (§3.2).
// This file is compiled with -mavx2 -mfma; it is only called after the run-time check.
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
// Buffer positions of the samples of one group pair, by pixel step: lanes 0..7 hold
// x = {0, 1, 3, 4, 6, 7, 9, 10}, lanes 9, 11, 13, 15 hold x = {2, 5, 8, 11}.
template <int PS>
struct Lanes;
template <>
struct Lanes<1>
{
    static constexpr int even[] = {0, 3, 4, 7, 9, 13};
    static constexpr int odd[] = {1, 2, 5, 6, 11, 15};
};
template <>
struct Lanes<2>
{
    static constexpr int even[] = {0, 3, 4, 7, 9, 13};
    static constexpr int odd[] = {-1};
};
template <>
struct Lanes<3>
{
    static constexpr int even[] = {0, 4};
    static constexpr int odd[] = {2, 6};
};
template <>
struct Lanes<6>
{
    static constexpr int even[] = {0, 4};
    static constexpr int odd[] = {-1};
};

constexpr int kChunkPairs = 32;

// PIC: the picture colour (§4.4); each sample also adds its co-sited Cb and Cr (>> sumShift) to
// its cell's sum word, the lanes moved next to the luma lanes as in Avx2V (permCbA ... shiftCrB)
// and paired into the 64-bit words (Cr << 32 | Cb) in vector registers.
template <class C, int PS, bool TWO, bool PIC = false>
void analyseRows(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    auto* counts = hist.data<C>();
    auto* scratch = hist.scratchData<C>();
    auto* sums = hist.sums.data();
    alignas(32) std::uint32_t buffer[16 * kChunkPairs];
    alignas(32) std::uint64_t sumBuffer[PIC ? 16 * kChunkPairs : 1];

    __m128i const sumShift = _mm_cvtsi32_si128(plan.sumShift);
    auto const chroma = [&](__m256i words, __m256i perm, __m256i shift) {
        return _mm256_srl_epi32(_mm256_and_si256(_mm256_srlv_epi32(_mm256_permutevar8x32_epi32(words, perm), shift), _mm256_set1_epi32(0x3ff)), sumShift);
    };
    __m256i const mask = _mm256_set1_epi32(0x3ff);
    __m256i const shiftA = _mm256_setr_epi32(10, 0, 10, 0, 10, 0, 10, 0);
    __m256i const bins = _mm256_set1_epi32(plan.bins);
    __m256i const columns = _mm256_set1_epi32(plan.columns);
    auto const* offA = plan.simdOffA.data();
    auto const* offB = plan.simdOffB.data();
    for (auto const& strip : stripsOf(plan, range))
    {
        // Whole pairs of full groups; the rest of the strip goes through the reference step.
        int const pairEnd = std::min(strip.g1, plan.fullGroups);
        int const pairs = pairEnd > strip.g0 ? (pairEnd - strip.g0) / 2 : 0;
        int const tail = strip.g0 + 2 * pairs;
        for (int y = 0; y < plan.height; y += plan.lineStep)
        {
            auto const* row = v210 + static_cast<std::size_t>(y) * plan.stride;
            cpu::prefetchStrip(plan, strip, v210, y);
            for (int p0 = 0; p0 < pairs; p0 += kChunkPairs)
            {
                int const n = std::min(kChunkPairs, pairs - p0);
                for (int p = 0; p < n; ++p)
                {
                    int const g = strip.g0 + 2 * (p0 + p);
                    __m256i const words = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(row + 16 * static_cast<std::size_t>(g)));
                    __m256i const a = _mm256_and_si256(_mm256_srlv_epi32(words, shiftA), mask);
                    __m256i const b = _mm256_and_si256(_mm256_srli_epi32(words, 20), mask);
                    // Cell = ((code × bins) >> 10) × columns + column, as AnalysePlan::rowOffset.
                    // Every factor fits 16 bits: vpmaddwd (one uop) gives the exact products.
                    __m256i const binA = _mm256_madd_epi16(_mm256_srli_epi32(_mm256_madd_epi16(a, bins), 10), columns);
                    __m256i const binB = _mm256_madd_epi16(_mm256_srli_epi32(_mm256_madd_epi16(b, bins), 10), columns);
                    __m256i const idxA = _mm256_add_epi32(binA, _mm256_loadu_si256(reinterpret_cast<__m256i const*>(offA + 4 * static_cast<std::size_t>(g))));
                    __m256i const idxB = _mm256_add_epi32(binB, _mm256_loadu_si256(reinterpret_cast<__m256i const*>(offB + 4 * static_cast<std::size_t>(g))));
                    _mm256_store_si256(reinterpret_cast<__m256i*>(buffer + 16 * p), idxA);
                    _mm256_store_si256(reinterpret_cast<__m256i*>(buffer + 16 * p + 8), idxB);
                    if constexpr (PIC)
                    {
                        // Lanes 0..7 of a (Cb, Cr) pair of vectors -> eight words in lane order.
                        auto const words64 = [&](__m256i cb, __m256i cr, std::uint64_t* out) {
                            __m256i const low = _mm256_unpacklo_epi32(cb, cr);  // 0 1 | 4 5
                            __m256i const high = _mm256_unpackhi_epi32(cb, cr); // 2 3 | 6 7
                            _mm256_store_si256(reinterpret_cast<__m256i*>(out), _mm256_permute2x128_si256(low, high, 0x20));
                            _mm256_store_si256(reinterpret_cast<__m256i*>(out + 4), _mm256_permute2x128_si256(low, high, 0x31));
                        };
                        words64(chroma(words, _mm256_setr_epi32(0, 0, 1, 2, 4, 4, 5, 6), _mm256_setr_epi32(0, 0, 10, 20, 0, 0, 10, 20)),
                            chroma(words, _mm256_setr_epi32(0, 0, 2, 3, 4, 4, 6, 7), _mm256_setr_epi32(20, 20, 0, 10, 20, 20, 0, 10)), sumBuffer + 16 * p);
                        words64(chroma(words, _mm256_setr_epi32(0, 1, 0, 2, 4, 5, 4, 6), _mm256_setr_epi32(0, 10, 0, 20, 0, 10, 0, 20)),
                            chroma(words, _mm256_setr_epi32(0, 2, 0, 3, 4, 6, 4, 7), _mm256_setr_epi32(0, 0, 0, 10, 0, 0, 0, 10)), sumBuffer + 16 * p + 8);
                    }
                }
                for (int p = 0; p < n; ++p)
                {
                    auto const* lane = buffer + 16 * p;
                    // The sum word of lane k's sample (both 32-bit sums in one add, as the scalar step).
                    auto const sum = [&](int k) {
                        if constexpr (PIC)
                        {
                            // An even column count (analyseAvx2): the word is the cell / 2.
                            sums[lane[k] >> 1] += sumBuffer[16 * p + k];
                        }
                    };
                    for (int k : Lanes<PS>::even)
                    {
                        ++counts[lane[k]];
                        sum(k);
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
                            sum(k);
                        }
                    }
                }
            }
            for (int g = tail; g < strip.g1; ++g)
            {
                if constexpr (PIC)
                {
                    cpu::analyseGroupLumaPicture(plan, row, g, counts, scratch, sums);
                }
                else
                {
                    cpu::analyseGroup(plan, row, g, counts, scratch);
                }
            }
        }
        if constexpr (TWO)
        {
            cpu::foldStrip(plan, strip, counts, scratch);
        }
    }
}

// Vector traits of the three-plane kernels (cpu/multi.hpp): two groups per load.
struct Avx2V
{

    using Reg = __m256i;
    // The gamut count (§4.7) in vector lanes: a lane set is all ones where its bit is set.
    using LaneSet = Reg;
    static LaneSet lanes(std::uint32_t bits)
    {
        auto const on = [&](int i) { return (bits >> i) & 1u ? -1 : 0; };
        return _mm256_setr_epi32(on(0), on(1), on(2), on(3), on(4), on(5), on(6), on(7));
    }
    // Adds 1 to the lanes of `valid` where any of r, g, b is below `low` or above `high`.
    static void countOutside(Reg& acc, Reg r, Reg g, Reg b, Reg low, Reg high, LaneSet valid)
    {
        Reg const most = _mm256_max_epi32(_mm256_max_epi32(r, g), b);
        Reg const least = _mm256_min_epi32(_mm256_min_epi32(r, g), b);
        Reg const out = _mm256_or_si256(_mm256_cmpgt_epi32(most, high), _mm256_cmpgt_epi32(low, least));
        acc = _mm256_sub_epi32(acc, _mm256_and_si256(out, valid));
    }
    static std::uint64_t sumLanes(Reg acc)
    {
        alignas(32) std::uint32_t v[8];
        _mm256_store_si256(reinterpret_cast<__m256i*>(v), acc);
        std::uint64_t sum = 0;
        for (auto x : v)
        {
            sum += x;
        }
        return sum;
    }
    static constexpr int kGroups = 2;
    static constexpr int kChunk = 32;
    static Reg set1(int v)
    {
        return _mm256_set1_epi32(v);
    }
    static Reg loadu(void const* p)
    {
        return _mm256_loadu_si256(static_cast<__m256i const*>(p));
    }
    static void store(std::uint32_t* p, Reg v)
    {
        _mm256_store_si256(reinterpret_cast<__m256i*>(p), v);
    }
    static Reg and_(Reg a, Reg b)
    {
        return _mm256_and_si256(a, b);
    }
    static Reg add(Reg a, Reg b)
    {
        return _mm256_add_epi32(a, b);
    }
    static Reg sub(Reg a, Reg b)
    {
        return _mm256_sub_epi32(a, b);
    }
    static Reg mullo(Reg a, Reg b)
    {
        return _mm256_mullo_epi32(a, b);
    }
    // a × b for lanes that hold values 0..32767 (high halves zero): one vpmaddwd instead of the
    // two-µop vpmulld, the same 32-bit product.
    static Reg mulU16(Reg a, Reg b)
    {
        return _mm256_madd_epi16(a, b);
    }
    // a × b for a signed `a` in −32768..32767 (its high half is cleared first) and a constant `b`
    // in 0..32767: one vpmaddwd, the exact signed product.
    static Reg mulSmall(Reg a, Reg b)
    {
        return _mm256_madd_epi16(_mm256_and_si256(a, _mm256_set1_epi32(0xffff)), b);
    }
    // a × ca + b × cb for 16-bit signed a, b, ca, cb: one vpmaddwd on (a, b) pairs.
    static Reg dot2(Reg a, Reg b, int ca, int cb)
    {
        Reg const pairs = _mm256_blend_epi16(a, _mm256_slli_epi32(b, 16), 0xaa);
        return _mm256_madd_epi16(pairs, _mm256_set1_epi32(static_cast<int>((static_cast<std::uint32_t>(cb) << 16) | (static_cast<std::uint32_t>(ca) & 0xffffu))));
    }
    static Reg srli(Reg a, int n)
    {
        return _mm256_srli_epi32(a, n);
    }
    static Reg slli(Reg a, int n)
    {
        return _mm256_slli_epi32(a, n);
    }
    static Reg srai(Reg a, int n)
    {
        return _mm256_srai_epi32(a, n);
    }
    static Reg srlv(Reg a, Reg n)
    {
        return _mm256_srlv_epi32(a, n);
    }
    static Reg min(Reg a, Reg b)
    {
        return _mm256_min_epi32(a, b);
    }
    static Reg max(Reg a, Reg b)
    {
        return _mm256_max_epi32(a, b);
    }
    static Reg permute(Reg words, Reg index)
    {
        return _mm256_permutevar8x32_epi32(words, index);
    }
    // Per group: Y0 Y1 Y3 Y4 (A), the chroma pair of each (k = 0, 0, 1, 2), and for B (lanes 1
    // and 3: Y2, Y5) the pairs k = 1 and 2.
    static Reg shiftYA()
    {
        return _mm256_setr_epi32(10, 0, 10, 0, 10, 0, 10, 0);
    }
    static Reg permCbA()
    {
        return _mm256_setr_epi32(0, 0, 1, 2, 4, 4, 5, 6);
    }
    static Reg shiftCbA()
    {
        return _mm256_setr_epi32(0, 0, 10, 20, 0, 0, 10, 20);
    }
    static Reg permCrA()
    {
        return _mm256_setr_epi32(0, 0, 2, 3, 4, 4, 6, 7);
    }
    static Reg shiftCrA()
    {
        return _mm256_setr_epi32(20, 20, 0, 10, 20, 20, 0, 10);
    }
    static Reg permCbB()
    {
        return _mm256_setr_epi32(0, 1, 0, 2, 4, 5, 4, 6);
    }
    static Reg shiftCbB()
    {
        return _mm256_setr_epi32(0, 10, 0, 20, 0, 10, 0, 20);
    }
    static Reg permCrB()
    {
        return _mm256_setr_epi32(0, 2, 0, 3, 4, 6, 4, 7);
    }
    static Reg shiftCrB()
    {
        return _mm256_setr_epi32(0, 0, 0, 10, 0, 0, 0, 10);
    }
};

template <int PS, bool PIC>
void analyseStep(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    if (plan.wide)
    {
        if (plan.twoSubs)
        {
            analyseRows<std::uint32_t, PS, true, PIC>(plan, v210, hist, range);
        }
        else
        {
            analyseRows<std::uint32_t, PS, false, PIC>(plan, v210, hist, range);
        }
    }
    else if (plan.twoSubs)
    {
        analyseRows<std::uint16_t, PS, true, PIC>(plan, v210, hist, range);
    }
    else
    {
        analyseRows<std::uint16_t, PS, false, PIC>(plan, v210, hist, range);
    }
}

template <bool PIC>
void analyseLuma(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    switch (plan.pixelStep)
    {
    case 1:
        analyseStep<1, PIC>(plan, v210, hist, range);
        break;
    case 2:
        analyseStep<2, PIC>(plan, v210, hist, range);
        break;
    case 3:
        analyseStep<3, PIC>(plan, v210, hist, range);
        break;
    default:
        analyseStep<6, PIC>(plan, v210, hist, range);
        break;
    }
}
} // namespace

bool avx2Compiled()
{
    return true;
}

std::uint64_t analyseAvx2(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range)
{
    // The vectorscope takes the scalar step on every level: three samples a group, the increments
    // dominate (IMPLEMENTATION_PLAN.md deviation 27).
    if (plan.kind == ScopeKind::Vector || plan.kind == ScopeKind::Yrgb)
    {
        return analyseScalar(plan, v210, hist, range);
    }
    if (std::uint64_t outOfGamut = 0; cpu::analyseMulti<Avx2V>(plan, v210, hist, range, outOfGamut))
    {
        return outOfGamut;
    }
    if (plan.sums > 0)
    {
        // The sum word of a cell is cell / 2 only with an even column count; an odd one (an input
        // narrower than the plot, of an odd width) takes the scalar step.
        if (plan.columns % 2 != 0)
        {
            return analyseScalar(plan, v210, hist, range);
        }
        analyseLuma<true>(plan, v210, hist, range);
    }
    else
    {
        analyseLuma<false>(plan, v210, hist, range);
    }
    return 0;
}

namespace
{
// The display cells pass (trace_steps.hpp displayRow) with AVX2, the same values:
// 16-bit cells 16 at a time in 16-bit lanes, 32-bit cells 8 at a time. Per vector of cells:
//   1. all of the row, its six neighbours and the glow zero: zeros (most of a plot is empty);
//   2. the gap: per cell the nearest lit neighbour below (a1, a2, a3) and above and how far
//      each is, with compare masks (all ones where a cell is empty) instead of branches; an empty
//      cell between two at most `gap` empty rows apart gets the smaller of the two;
//   3. to display units (× scale, cut at bound), then the column weight (v × w) >> 8, at least
//      1 for a lit cell;
//   4. cut at `top`; the afterglow in 32-bit lanes: max(v × 8, glow × decay >> 12).
struct Avx2Display
{
    std::size_t operator()(DisplayRowArgs<std::uint16_t> const& a, std::size_t x0, std::size_t x1) const
    {
        __m256i const zero = _mm256_setzero_si256();
        __m256i const one = _mm256_set1_epi16(1);
        __m256i const limit = _mm256_set1_epi16(static_cast<short>(a.gap + 2));
        __m256i const bound = _mm256_set1_epi16(static_cast<short>(a.bound));
        __m256i const boundRaw = _mm256_set1_epi16(static_cast<short>(a.boundRaw));
        __m256i const scale = _mm256_set1_epi16(static_cast<short>(a.scale));
        __m256i const top = _mm256_set1_epi16(static_cast<short>(a.top));
        __m256i const decay = _mm256_set1_epi32(static_cast<int>(a.decay12));
        auto const load = [](std::uint16_t const* p) { return _mm256_loadu_si256(reinterpret_cast<__m256i const*>(p)); };
        std::size_t c = x0;
        for (; c + 16 <= x1; c += 16)
        {
            __m256i v = load(a.r + c);
            __m256i a1 = zero, a2 = zero, a3 = zero, b1 = zero, b2 = zero, b3 = zero;
            __m256i any = v;
            if (a.gap > 0)
            {
                a1 = load(a.lo1 + c);
                a2 = load(a.lo2 + c);
                a3 = load(a.lo3 + c);
                b1 = load(a.hi1 + c);
                b2 = load(a.hi2 + c);
                b3 = load(a.hi3 + c);
                any = _mm256_or_si256(any, _mm256_or_si256(_mm256_or_si256(a1, a2), _mm256_or_si256(a3, _mm256_or_si256(b1, _mm256_or_si256(b2, b3)))));
            }
            __m256i g0 = zero, g1 = zero;
            if (a.glow != nullptr)
            {
                g0 = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(a.glow + c));
                g1 = _mm256_loadu_si256(reinterpret_cast<__m256i const*>(a.glow + c + 8));
                any = _mm256_or_si256(any, _mm256_or_si256(g0, g1));
            }
            if (_mm256_testz_si256(any, any))
            {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.d + c), zero);
                continue;
            }
            if (a.gap > 0)
            {
                // za = all ones where the neighbour is empty. below = a1, else a2, else a3.
                __m256i const za1 = _mm256_cmpeq_epi16(a1, zero);
                __m256i const za12 = _mm256_and_si256(za1, _mm256_cmpeq_epi16(a2, zero));
                __m256i const za123 = _mm256_and_si256(za12, _mm256_cmpeq_epi16(a3, zero));
                __m256i const below = _mm256_or_si256(a1, _mm256_and_si256(za1, _mm256_or_si256(a2, _mm256_and_si256(za12, a3))));
                __m256i const zb1 = _mm256_cmpeq_epi16(b1, zero);
                __m256i const zb12 = _mm256_and_si256(zb1, _mm256_cmpeq_epi16(b2, zero));
                __m256i const zb123 = _mm256_and_si256(zb12, _mm256_cmpeq_epi16(b3, zero));
                __m256i const above = _mm256_or_si256(b1, _mm256_and_si256(zb1, _mm256_or_si256(b2, _mm256_and_si256(zb12, b3))));
                // The distances: 1, plus one per empty neighbour on the way (a mask is −1).
                __m256i const db = _mm256_sub_epi16(_mm256_sub_epi16(_mm256_sub_epi16(one, za1), za12), za123);
                __m256i const da = _mm256_sub_epi16(_mm256_sub_epi16(_mm256_sub_epi16(one, zb1), zb12), zb123);
                // da + db − 1 <= gap, i.e. gap + 2 > da + db; only an empty cell is filled.
                __m256i const near = _mm256_cmpgt_epi16(limit, _mm256_add_epi16(da, db));
                __m256i const fill = _mm256_and_si256(_mm256_min_epu16(below, above), near);
                v = _mm256_or_si256(v, _mm256_and_si256(fill, _mm256_cmpeq_epi16(v, zero)));
            }
            // To display units: min(v, boundRaw) × scale (fits 16 bits), then at most bound.
            v = _mm256_min_epu16(_mm256_mullo_epi16(_mm256_min_epu16(v, boundRaw), scale), bound);
            if (a.weight != nullptr)
            {
                // (v × w) >> 8 from the low and high halves of the 32-bit product; above 16 bits
                // it is at least `top` anyway: 0xffff.
                __m256i const w = load(a.weight + c);
                __m256i const lo = _mm256_mullo_epi16(v, w);
                __m256i const hi = _mm256_mulhi_epu16(v, w);
                __m256i const over = _mm256_cmpeq_epi16(_mm256_srli_epi16(hi, 8), zero);
                __m256i weighted = _mm256_or_si256(_mm256_slli_epi16(hi, 8), _mm256_srli_epi16(lo, 8));
                weighted = _mm256_or_si256(weighted, _mm256_andnot_si256(over, _mm256_set1_epi16(-1)));
                weighted = _mm256_max_epu16(weighted, one);
                v = _mm256_andnot_si256(_mm256_cmpeq_epi16(v, zero), weighted);
            }
            v = _mm256_min_epu16(v, top);
            if (a.glow != nullptr)
            {
                // 32-bit lanes for the glow: shown = max(v × 8, glow × decay >> 12), v = (shown + 4) >> 3.
                __m256i v0 = _mm256_cvtepu16_epi32(_mm256_castsi256_si128(v));
                __m256i v1 = _mm256_cvtepu16_epi32(_mm256_extracti128_si256(v, 1));
                __m256i const s0 = _mm256_max_epu32(_mm256_slli_epi32(v0, 3), _mm256_srli_epi32(_mm256_mullo_epi32(g0, decay), 12));
                __m256i const s1 = _mm256_max_epu32(_mm256_slli_epi32(v1, 3), _mm256_srli_epi32(_mm256_mullo_epi32(g1, decay), 12));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.glow + c), s0);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.glow + c + 8), s1);
                v0 = _mm256_srli_epi32(_mm256_add_epi32(s0, _mm256_set1_epi32(4)), 3);
                v1 = _mm256_srli_epi32(_mm256_add_epi32(s1, _mm256_set1_epi32(4)), 3);
                // packus works per 128-bit lane: put the four 64-bit quarters back in order.
                v = _mm256_permute4x64_epi64(_mm256_packus_epi32(v0, v1), 0xd8);
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.d + c), v);
        }
        return c;
    }

    std::size_t operator()(DisplayRowArgs<std::uint32_t> const& a, std::size_t x0, std::size_t x1) const
    {
        // 32-bit cells (an update that does not fit 16 bits): the same steps, 8 cells at a time.
        __m256i const zero = _mm256_setzero_si256();
        __m256i const one = _mm256_set1_epi32(1);
        __m256i const limit = _mm256_set1_epi32(static_cast<int>(a.gap + 2));
        __m256i const bound = _mm256_set1_epi32(static_cast<int>(a.bound));
        __m256i const boundRaw = _mm256_set1_epi32(static_cast<int>(a.boundRaw));
        __m256i const scale = _mm256_set1_epi32(static_cast<int>(a.scale));
        __m256i const top = _mm256_set1_epi32(static_cast<int>(a.top));
        __m256i const decay = _mm256_set1_epi32(static_cast<int>(a.decay12));
        auto const load = [](std::uint32_t const* p) { return _mm256_loadu_si256(reinterpret_cast<__m256i const*>(p)); };
        std::size_t c = x0;
        for (; c + 8 <= x1; c += 8)
        {
            __m256i v = load(a.r + c);
            __m256i a1 = zero, a2 = zero, a3 = zero, b1 = zero, b2 = zero, b3 = zero;
            __m256i any = v;
            if (a.gap > 0)
            {
                a1 = load(a.lo1 + c);
                a2 = load(a.lo2 + c);
                a3 = load(a.lo3 + c);
                b1 = load(a.hi1 + c);
                b2 = load(a.hi2 + c);
                b3 = load(a.hi3 + c);
                any = _mm256_or_si256(any, _mm256_or_si256(_mm256_or_si256(a1, a2), _mm256_or_si256(a3, _mm256_or_si256(b1, _mm256_or_si256(b2, b3)))));
            }
            __m256i g = zero;
            if (a.glow != nullptr)
            {
                g = load(a.glow + c);
                any = _mm256_or_si256(any, g);
            }
            if (_mm256_testz_si256(any, any))
            {
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.d + c), zero);
                continue;
            }
            if (a.gap > 0)
            {
                __m256i const za1 = _mm256_cmpeq_epi32(a1, zero);
                __m256i const za12 = _mm256_and_si256(za1, _mm256_cmpeq_epi32(a2, zero));
                __m256i const za123 = _mm256_and_si256(za12, _mm256_cmpeq_epi32(a3, zero));
                __m256i const below = _mm256_or_si256(a1, _mm256_and_si256(za1, _mm256_or_si256(a2, _mm256_and_si256(za12, a3))));
                __m256i const zb1 = _mm256_cmpeq_epi32(b1, zero);
                __m256i const zb12 = _mm256_and_si256(zb1, _mm256_cmpeq_epi32(b2, zero));
                __m256i const zb123 = _mm256_and_si256(zb12, _mm256_cmpeq_epi32(b3, zero));
                __m256i const above = _mm256_or_si256(b1, _mm256_and_si256(zb1, _mm256_or_si256(b2, _mm256_and_si256(zb12, b3))));
                __m256i const db = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_sub_epi32(one, za1), za12), za123);
                __m256i const da = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_sub_epi32(one, zb1), zb12), zb123);
                __m256i const near = _mm256_cmpgt_epi32(limit, _mm256_add_epi32(da, db));
                __m256i const fill = _mm256_and_si256(_mm256_min_epu32(below, above), near);
                v = _mm256_or_si256(v, _mm256_and_si256(fill, _mm256_cmpeq_epi32(v, zero)));
            }
            v = _mm256_min_epu32(_mm256_mullo_epi32(_mm256_min_epu32(v, boundRaw), scale), bound);
            if (a.weight != nullptr)
            {
                // v <= bound <= 65535 and w <= 65535: the product fits 32 bits.
                __m256i const w = _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<__m128i const*>(a.weight + c)));
                __m256i const weighted = _mm256_max_epu32(_mm256_srli_epi32(_mm256_mullo_epi32(v, w), 8), one);
                v = _mm256_andnot_si256(_mm256_cmpeq_epi32(v, zero), weighted);
            }
            v = _mm256_min_epu32(v, top);
            if (a.glow != nullptr)
            {
                __m256i const shown = _mm256_max_epu32(_mm256_slli_epi32(v, 3), _mm256_srli_epi32(_mm256_mullo_epi32(g, decay), 12));
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.glow + c), shown);
                v = _mm256_srli_epi32(_mm256_add_epi32(shown, _mm256_set1_epi32(4)), 3);
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(a.d + c), v);
        }
        return c;
    }
};
} // namespace

// The display cells pass (src/scope/trace_steps.hpp) with the
// AVX2 step above.
void prepareDisplayAvx2(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay)
{
    prepareDisplayChecked(plan, hist, display, col0, col1, decay, Avx2Display{});
}
} // namespace scopes
