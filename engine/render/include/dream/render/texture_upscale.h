// Larger versions of the guest's own textures, made as they are decoded (dreamcomp).
//
// Not a texture pack: nothing is authored or shipped, the source is the texture in video memory.
// Each doubling resamples along the local edge direction (the idea of AMD's FSR 1 EASU, written
// for the CPU), limited to the range of the nearest texels so nothing rings, then sharpens
// lightly. It removes the stair steps and blur of a 64-256 texel texture filling a large screen;
// it cannot invent detail the artists did not draw.
#pragma once

#include <cstdint>
#include <vector>

namespace dream::render {

// RGBA8888, row 0 at the top. `wrap`: the texture repeats, so its opposite edges are neighbours.
std::vector<std::uint32_t> upscale_2x(const std::vector<std::uint32_t>& in, std::uint32_t width,
                                      std::uint32_t height, bool wrap, bool sharpen);

// The levels below `base` by 2x2 averaging, colours weighted by alpha, until one side is `stop`.
std::vector<std::vector<std::uint32_t>> mip_chain(const std::vector<std::uint32_t>& base,
                                                  std::uint32_t width, std::uint32_t height,
                                                  std::uint32_t stop);

}  // namespace dream::render
