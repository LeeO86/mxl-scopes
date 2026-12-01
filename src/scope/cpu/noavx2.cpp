// Built instead of avx2.cpp and avx512.cpp on a compiler or target without them: the scalar
// reference only.
#include "scope/analyse.hpp"
#include "scope/render.hpp"

namespace scopes
{
bool avx2Compiled()
{
    return false;
}

void analyseAvx2(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist)
{
    analyseScalar(plan, v210, hist);
}

bool avx512Compiled()
{
    return false;
}

void analyseAvx512(AnalysePlan const& plan, std::uint8_t const* v210, Histogram& hist)
{
    analyseScalar(plan, v210, hist);
}

void prepareDisplayAvx2(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay)
{
    prepareDisplay(plan, hist, display, col0, col1, decay, SimdLevel::Scalar);
}

void prepareDisplayAvx512(RenderPlan const& plan, Histogram& hist, DisplayCells& display, int col0, int col1, std::uint32_t decay)
{
    prepareDisplay(plan, hist, display, col0, col1, decay, SimdLevel::Scalar);
}

} // namespace scopes
