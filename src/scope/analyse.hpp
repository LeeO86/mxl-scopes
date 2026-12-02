#pragma once

#include <algorithm>
#include <array>
#include <span>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "media/v210.hpp"

namespace scopes
{
// The vectorscope (§5.3) at zoom 1 shows 1200 chroma codes across its plot: 600 from the centre to
// the edge, so the 100 % targets (magenta and green 534 codes from the centre in BT.709) and every
// code 0..1023 fit.
inline constexpr int kVectorCodes = 1200;

// Column-strip width in plot columns (SPECIFICATION §4.3), fixed at 64 by the M0 numbers
// (IMPLEMENTATION_PLAN.md): best or within 6 % of the best of 64, 128 and 512 in every case.
inline constexpr int kDefaultStripColumns = 64;

// What the analyse step counts (SPECIFICATION §5.1). `Luma`: one plane, Y′. `Ycbcr`: three
// planes, Y′, Cb, Cr (the chroma samples at their co-sited luma x). `Rgb`: three planes, R′, G′,
// B′ from each luma sample and its co-sited chroma pair (§4.8). A parade shows the planes side
// by side, an overlay in one panel; the counts are the same. `Vector`: one plane, the Cb/Cr 2D
// histogram of the vectorscope (§5.3): columns are Cb, bins are Cr.
enum class ScopeKind
{
    Luma,
    Ycbcr,
    Rgb,
    Vector,
    // §5.1 (1.4): four planes, Y′ and R′, G′, B′ (the yRGB parade).
    Yrgb,
};
// The most histogram planes of a mode (the yRGB parade).
inline constexpr int kMaxPlanes = 4;

ScopeKind scopeKindOf(std::string const& mode);
struct AnalysePlan;
// §4.4: per plane and histogram column, the weight × 256 that gives each column the same share
// of samples: round(256 × mean / samples of the column), the mean over the columns with samples.
// Luma planes count the taken luma samples, the YCbCr parade's chroma planes the taken chroma
// samples. Empty for the vectorscope and for planes whose columns all have the same samples.
std::array<std::vector<std::uint16_t>, kMaxPlanes> columnWeights(AnalysePlan const& plan);
inline int planesOf(ScopeKind kind)
{
    return kind == ScopeKind::Luma || kind == ScopeKind::Vector ? 1 : kind == ScopeKind::Yrgb ? 4 : 3;
}

// §4.8: BT.709 narrow range Y′CbCr -> R′G′B′ in the Y code scale, Q13 coefficients, rounded,
// not clamped (the unclamped value is the gamut measurement's). The SIMD code uses the same
// integer formula, so every path is bit-exact.
inline constexpr int kQ13CrR = 12613;
inline constexpr int kQ13CbG = 1500;
inline constexpr int kQ13CrG = 3749;
inline constexpr int kQ13CbB = 14862;
// §4.7, EBU R 103: an R′G′B′ component is in gamut from −5 % to 105 % of 64..940, codes 20..984
// (rounded).
inline constexpr int kGamutLow = 20;
inline constexpr int kGamutHigh = 984;
static inline void rgbOfYcbcr(int y, int cb, int cr, int& r, int& g, int& b)
{
    int const yy = y << 13;
    int const db = cb - 512;
    int const dr = cr - 512;
    r = (yy + kQ13CrR * dr + 4096) >> 13;
    g = (yy - kQ13CbG * db - kQ13CrG * dr + 4096) >> 13;
    b = (yy + kQ13CbB * db + 4096) >> 13;
}

// Everything the analyse step needs, built once per input format and settings change.
// Every backend uses the same plan, so the counts are the same (§3.2).
struct AnalysePlan
{
    int width = 0;
    int height = 0;
    std::size_t stride = 0;
    int lineStep = 1;
    int pixelStep = 1;
    ScopeKind kind = ScopeKind::Luma;
    // Planes of `columns` × `bins` cells each, one after the other (Y′ or Y′ Cb Cr or R′ G′ B′).
    int planes = 1;
    std::size_t planeCells = 0;
    // Histogram size: `columns` × `bins`, bin-major: the columns of one bin are contiguous, so
    // the renderer reads it line by line and a strip touches few cache lines per bin.
    int columns = 0;
    int bins = 0;
    // Two sub-histograms (even and odd input x) against store-forwarding stalls (§4.3).
    bool twoSubs = false;
    // Per input x: the column, floor(x × columns / width).
    std::vector<std::uint32_t> columnOf;
    // Per 10-bit code: the bin (code × bins) >> 10 (codes 0..1023 are the visible range,
    // §4.3) and its offset bin × columns. A cell is rowOffset[code] + columnOf[x].
    // `Vector`: the bin of a Cr code at the zoom (rowOffset) and the column of a Cb code
    // (chromaColumn); a cell is min(rowOffset[cr] + chromaColumn[cb], trashCell): a code outside
    // the zoomed range is `trashCell` in both, so its sample goes to the trash cell.
    std::array<std::uint16_t, 1024> binOf{};
    std::array<std::uint32_t, 1024> rowOffset{};
    std::array<std::uint32_t, 1024> chromaColumn{};
    // `Vector`: the zoom (1, 2, 5) and the cell after the plot that takes the samples outside it;
    // the trace step never draws it and clears it. 0 for the other kinds (no trash cell).
    int zoom = 1;
    std::uint32_t trashCell = 0;
    // The picture trace colour (§4.4): `sums` 32-bit sums in a 64-bit word (`Luma`: Cb in the low
    // half and Cr in the high half of each sample's co-sited pair, so one add takes both, a word
    // per two cells of a bin: columns 2j and 2j + 1, the two pixels of a 4:2:2 chroma sample;
    // `Vector`: the co-sited Y′, a word per cell, the trash cell's too). Each code >> sumShift so
    // that the largest sum of an update fits 31 bits. A luma sample's word is
    // sumRowOffset[code] + column / 2 (`sumColumns` words a bin), a vectorscope sample's its
    // cell. 0 without the picture colour.
    int sums = 0;
    int sumShift = 0;
    int sumColumns = 0;
    std::array<std::uint32_t, 1024> sumRowOffset{};
    struct Strip
    {
        int g0 = 0;     // first v210 group
        int g1 = 0;     // one past the last group
        int col0 = 0;   // first column touched
        int col1 = 0;   // last column touched
    };
    std::vector<Strip> strips;
    // Strip workers: part k analyses strips [partStart[k], partStart[k + 1]); no histogram column
    // spans two parts. One part: {0, strips.size()}.
    std::vector<int> partStart;
    // v210 groups whose six samples all lie inside the width.
    int fullGroups = 0;
    // SIMD order of the columns: per group, lanes {0, 1, 3, 4} and {-, 2, -, 5} (AVX2 loads two
    // groups, AVX-512 four).
    std::vector<std::uint32_t> simdOffA;
    std::vector<std::uint32_t> simdOffB;
    // `Ycbcr`: per group and v210 word (4 entries a group) the plane offset plus the column of
    // the sample at bit 0, 10 and 20 of the word (Cb0 Y1 Cr1 Y4, Y0 Cb1 Y3 Cr2, Cr0 Y2 Cb2 Y5).
    std::vector<std::uint32_t> simdOffW0;
    std::vector<std::uint32_t> simdOffW10;
    std::vector<std::uint32_t> simdOffW20;
    // Samples analysed per frame and the largest possible count of one cell, per plane; `samples`
    // and `maxCellCount` are plane 0's and the largest of all planes.
    std::array<std::uint64_t, kMaxPlanes> planeSamples{};
    std::array<std::uint32_t, kMaxPlanes> planeMaxCell{};
    std::uint64_t samples = 0;
    std::uint32_t maxCellCount = 0;
    // 32-bit cells: the counts of the grains one update holds could pass 16 bits (§4.3).
    bool wide = false;
};

// Integer counts only (§3.2). 16-bit cells, or 32-bit ones when the plan is `wide`; only the
// vectors of the plan's width are used. `scratch` is the odd-x sub-histogram, all zero between
// calls.
struct Histogram
{
    int columns = 0;
    int bins = 0;
    int planes = 1;
    bool wide = false;
    std::vector<std::uint16_t> counts;
    std::vector<std::uint16_t> scratch;
    std::vector<std::uint32_t> counts32;
    std::vector<std::uint32_t> scratch32;
    // The picture colour's sum words (AnalysePlan::sums), else empty.
    std::vector<std::uint64_t> sums;
    // Cells after the planes (the vectorscope's trash cell), not part of cells().
    std::size_t extra = 0;
    // Pixels of the counted grains with an R′G′B′ component out of gamut (`Rgb`, §4.7).
    std::uint64_t outOfGamut = 0;

    void reset(AnalysePlan const& plan);
    // All cells (and sub-histograms) to zero.
    void clear();
    [[nodiscard]] std::size_t cells() const
    {
        auto const n = wide ? counts32.size() : counts.size();
        return n > extra ? n - extra : 0;
    }
    [[nodiscard]] std::size_t scratchCells() const
    {
        return wide ? scratch32.size() : scratch.size();
    }
    template <class C>
    [[nodiscard]] C* data()
    {
        if constexpr (sizeof(C) == 4)
        {
            return counts32.data();
        }
        else
        {
            return counts.data();
        }
    }
    template <class C>
    [[nodiscard]] C* scratchData()
    {
        if constexpr (sizeof(C) == 4)
        {
            return scratch32.data();
        }
        else
        {
            return scratch.data();
        }
    }
    [[nodiscard]] std::uint32_t at(int column, int bin, int plane = 0) const
    {
        auto const i = (static_cast<std::size_t>(plane) * static_cast<std::size_t>(bins) + static_cast<std::size_t>(bin)) * static_cast<std::size_t>(columns) +
                       static_cast<std::size_t>(column);
        return wide ? counts32[i] : counts[i];
    }
};

// A plan whose cells could pass 32 bits.
struct CellOverflow : std::invalid_argument
{
    using std::invalid_argument::invalid_argument;
};

// `grains`: the grains one update adds up; the plan is `wide` when their counts could pass 16
// bits. `parts`: the strip workers that share the strips (AnalysePlan::partStart). Throws CellOverflow when they could pass 32 bits, std::invalid_argument for other
// invalid values. `zoom`: the vectorscope's (1, 2, 5). `picture`: the per-cell sums of the
// picture trace colour (`Luma` and `Vector` only).
AnalysePlan makeAnalysePlan(int width, int height, std::size_t stride, int lineStep, int pixelStep, int columns, int bins,
    int stripColumns = kDefaultStripColumns, ScopeKind kind = ScopeKind::Luma, int grains = 1, int parts = 1, int zoom = 1, bool picture = false);

// Strips [begin, end) of a plan; end −1 is the last. A strip worker analyses one range: the
// ranges of the workers share no histogram column (ScopeEngine splits them so).
struct StripRange
{
    int begin = 0;
    int end = -1;
};
inline std::span<AnalysePlan::Strip const> stripsOf(AnalysePlan const& plan, StripRange range)
{
    auto const n = static_cast<int>(plan.strips.size());
    int const end = range.end < 0 ? n : std::min(range.end, n);
    int const begin = std::min(std::max(0, range.begin), end);
    return std::span<AnalysePlan::Strip const>(plan.strips).subspan(static_cast<std::size_t>(begin), static_cast<std::size_t>(end - begin));
}

// Rows ahead of the current one that the analyse loops prefetch: a strip reads a few cache
// lines per row with a stride above 4 KiB, which the hardware prefetcher does not follow.
inline constexpr int kPrefetchRows = 6;

// Adds one frame to `hist` (every kind; the plan says which). The counts must be zero before the
// first frame of an update. Returns the pixels with an R′G′B′ component out of gamut (`Rgb`; §4.7),
// else 0.
std::uint64_t analyseScalar(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range = {});
// AVX2 version, byte-identical counts. Only call it when the CPU has AVX2 (cpu/dispatch.hpp).
std::uint64_t analyseAvx2(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range = {});
bool avx2Compiled();
// AVX-512 (F) version, four groups per load, byte-identical counts. Only with AVX-512.
std::uint64_t analyseAvx512(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist, StripRange range = {});
bool avx512Compiled();
} // namespace scopes
