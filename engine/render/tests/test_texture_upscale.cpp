// dream/render/texture_upscale.h: sizes, flat areas, range, wrapping, mip averaging.
#include <cstdint>
#include <vector>

#include "dream/render/texture_upscale.h"

#include "doctest.h"

using namespace dream::render;

TEST_CASE("texture upscale: a flat texture stays exactly flat") {
    const std::vector<std::uint32_t> in(8 * 16, 0x80402010u);
    const auto out = upscale_2x(in, 8, 16, false, true);
    REQUIRE(out.size() == 16u * 32u);
    for (auto p : out) CHECK(p == 0x80402010u);
}

TEST_CASE("texture upscale: a hard edge keeps its colours and rings nowhere") {
    std::vector<std::uint32_t> in(16 * 16);
    for (int i = 0; i < 256; ++i) in[static_cast<std::size_t>(i)] = i % 16 < 8 ? 0xFF000000u : 0xFFFFFFFFu;
    const auto out = upscale_2x(in, 16, 16, false, true);
    for (int y = 0; y < 32; ++y) {
        CHECK(out[static_cast<std::size_t>(y * 32 + 4)] == 0xFF000000u);
        CHECK(out[static_cast<std::size_t>(y * 32 + 27)] == 0xFFFFFFFFu);
        for (int x = 1; x < 32; ++x)  // never goes back down across the edge
            CHECK((out[static_cast<std::size_t>(y * 32 + x)] & 255u) >= (out[static_cast<std::size_t>(y * 32 + x - 1)] & 255u));
    }
}

TEST_CASE("texture upscale: wrapping decides what the border blends with") {
    std::vector<std::uint32_t> in(8 * 8, 0xFF000000u);
    for (int y = 0; y < 8; ++y) in[static_cast<std::size_t>(y * 8 + 7)] = 0xFFFFFFFFu;
    CHECK((upscale_2x(in, 8, 8, false, false)[0] & 255u) == 0u);
    CHECK((upscale_2x(in, 8, 8, true, false)[0] & 255u) > 0u);
}

TEST_CASE("texture upscale: mip levels average, and clear texels lend no colour") {
    const std::vector<std::uint32_t> in = {0xFF0000FFu, 0x0000FF00u, 0xFF0000FFu, 0x0000FF00u};
    const auto m = mip_chain(in, 2, 2, 1);
    REQUIRE(m.size() == 1u);
    CHECK(m[0][0] == 0x800000FFu);
    CHECK(mip_chain(std::vector<std::uint32_t>(64 * 32), 64, 32, 8).size() == 2u);
}
