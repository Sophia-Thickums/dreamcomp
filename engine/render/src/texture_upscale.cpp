// See dream/render/texture_upscale.h.
#include "dream/render/texture_upscale.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <thread>

namespace dream::render {
namespace {

using Texel = std::array<float, 4>;

Texel load(std::uint32_t c) {
    return {static_cast<float>(c & 255u), static_cast<float>((c >> 8) & 255u),
            static_cast<float>((c >> 16) & 255u), static_cast<float>(c >> 24)};
}
std::uint32_t store(const Texel& t) {
    std::uint32_t out = 0;
    for (unsigned i = 0; i < 4; ++i)
        out |= static_cast<std::uint32_t>(std::clamp(t[i] + 0.5f, 0.0f, 255.0f)) << (8 * i);
    return out;
}

// Rows [0, rows) over a few threads when there is enough work to pay for them.
template <class F>
void for_rows(std::uint32_t rows, std::uint32_t columns, F&& f) {
    const unsigned n = rows * columns < 65536u ? 1u : std::clamp(std::thread::hardware_concurrency() / 2, 1u, 6u);
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < n; ++i) pool.emplace_back([&, i] { f(rows * i / n, rows * (i + 1) / n); });
    f(0u, rows / n);
    for (auto& t : pool) t.join();
}

}  // namespace

std::vector<std::uint32_t> upscale_2x(const std::vector<std::uint32_t>& in, std::uint32_t width,
                                      std::uint32_t height, bool wrap, bool sharpen) {
    const int w = static_cast<int>(width), h = static_cast<int>(height);
    auto edge = [wrap](int v, int n) { return wrap ? ((v % n) + n) % n : std::clamp(v, 0, n - 1); };
    // The source with a border of 3 texels, so the loops need no edge cases.
    constexpr int kPad = 3;
    const int pw = w + 2 * kPad;
    std::vector<Texel> src(static_cast<std::size_t>(pw) * static_cast<std::size_t>(h + 2 * kPad));
    std::vector<float> luma(src.size());
    auto at = [pw](int x, int y) { return static_cast<std::size_t>((y + kPad) * pw + x + kPad); };
    for (int y = -kPad; y < h + kPad; ++y)
        for (int x = -kPad; x < w + kPad; ++x) {
            const Texel t = load(in[static_cast<std::size_t>(edge(y, h) * w + edge(x, w))]);
            src[at(x, y)] = t;
            luma[at(x, y)] = 0.3f * t[0] + 0.6f * t[1] + 0.1f * t[2] + 0.5f * t[3];
        }
    // Structure tensor per texel: which way the edge through it runs.
    struct Tensor {
        float xx = 0, xy = 0, yy = 0;
    };
    std::vector<Tensor> tensor(src.size());
    for (int y = -kPad + 1; y < h + kPad - 1; ++y)
        for (int x = -kPad + 1; x < w + kPad - 1; ++x) {
            const float gx = luma[at(x + 1, y)] - luma[at(x - 1, y)];
            const float gy = luma[at(x, y + 1)] - luma[at(x, y - 1)];
            tensor[at(x, y)] = {gx * gx, gx * gy, gy * gy};
        }
    const std::uint32_t ow = width * 2, oh = height * 2;
    std::vector<Texel> mid(static_cast<std::size_t>(ow) * oh);
    for_rows(oh, ow, [&](std::uint32_t y0, std::uint32_t y1) {
        for (std::uint32_t oy = y0; oy < y1; ++oy)
            for (std::uint32_t ox = 0; ox < ow; ++ox) {
                // Output texel centres fall a quarter texel either side of a source centre.
                const float sx = (static_cast<float>(ox) + 0.5f) * 0.5f - 0.5f;
                const float sy = (static_cast<float>(oy) + 0.5f) * 0.5f - 0.5f;
                const int ix = static_cast<int>(std::floor(sx)), iy = static_cast<int>(std::floor(sy));
                const float fx = sx - static_cast<float>(ix), fy = sy - static_cast<float>(iy);
                Tensor t;
                for (int j = 0; j < 2; ++j)
                    for (int i = 0; i < 2; ++i) {
                        const Tensor& s = tensor[at(ix + i, iy + j)];
                        const float k = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
                        t.xx += s.xx * k, t.xy += s.xy * k, t.yy += s.yy * k;
                    }
                // Across the edge: the tensor's larger eigenvector. Coherence 0 (flat or noise)
                // to 1 (one clear direction).
                const float diff = t.xx - t.yy, root = std::sqrt(diff * diff + 4 * t.xy * t.xy);
                const float sum = t.xx + t.yy;
                const float coherence = sum > 40.0f ? root / sum : 0.0f;
                float nx = 1, ny = 0;
                if (root > 1e-3f) {
                    nx = diff >= 0 ? diff + root : 2 * t.xy;
                    ny = diff >= 0 ? 2 * t.xy : root - diff;
                    const float l = std::sqrt(nx * nx + ny * ny);
                    nx = l > 1e-6f ? nx / l : 1, ny = l > 1e-6f ? ny / l : 0;
                }
                const float along = 1.0f - 0.55f * coherence;  // reach further along the edge
                const float across = 1.0f + 0.15f * coherence;
                Texel acc{}, lo, hi;
                lo.fill(255.0f), hi.fill(0.0f);
                float total = 0;
                for (int j = -1; j <= 2; ++j)
                    for (int i = -1; i <= 2; ++i) {
                        const float dx = static_cast<float>(i) - fx, dy = static_cast<float>(j) - fy;
                        const float a = (dx * nx + dy * ny) * across, b = (dy * nx - dx * ny) * along;
                        const float r2 = std::min(a * a + b * b, 4.0f);
                        // Lanczos 2 without trigonometry (the FSR 1 polynomial).
                        const float p = 0.4f * r2 - 1.0f, q = 0.25f * r2 - 1.0f;
                        const float k = (1.5625f * p * p - 0.5625f) * q * q;
                        const Texel& s = src[at(ix + i, iy + j)];
                        for (unsigned c = 0; c < 4; ++c) acc[c] += s[c] * k;
                        total += k;
                        if (i >= 0 && i <= 1 && j >= 0 && j <= 1)
                            for (unsigned c = 0; c < 4; ++c)
                                lo[c] = std::min(lo[c], s[c]), hi[c] = std::max(hi[c], s[c]);
                    }
                Texel& o = mid[static_cast<std::size_t>(oy) * ow + ox];
                for (unsigned c = 0; c < 4; ++c) o[c] = std::clamp(acc[c] / total, lo[c], hi[c]);
            }
    });
    std::vector<std::uint32_t> out(mid.size());
    const int iw = static_cast<int>(ow), ih = static_cast<int>(oh);
    for_rows(oh, ow, [&](std::uint32_t y0, std::uint32_t y1) {
        for (int y = static_cast<int>(y0); y < static_cast<int>(y1); ++y)
            for (int x = 0; x < iw; ++x) {
                auto m = [&](int i, int j) -> const Texel& {
                    return mid[static_cast<std::size_t>(edge(y + j, ih) * iw + edge(x + i, iw))];
                };
                Texel o = m(0, 0);
                if (sharpen) {
                    const Texel &n = m(0, -1), &s = m(0, 1), &e = m(1, 0), &v = m(-1, 0);
                    for (unsigned c = 0; c < 3; ++c) {  // colours only: alpha edges stay put
                        const float lo = std::min({o[c], n[c], s[c], e[c], v[c]});
                        const float hi = std::max({o[c], n[c], s[c], e[c], v[c]});
                        o[c] = std::clamp(o[c] + 0.6f * (o[c] - 0.25f * (n[c] + s[c] + e[c] + v[c])), lo, hi);
                    }
                }
                out[static_cast<std::size_t>(y * iw + x)] = store(o);
            }
    });
    return out;
}

std::vector<std::vector<std::uint32_t>> mip_chain(const std::vector<std::uint32_t>& base,
                                                  std::uint32_t width, std::uint32_t height,
                                                  std::uint32_t stop) {
    std::vector<std::vector<std::uint32_t>> out;
    const std::vector<std::uint32_t>* from = &base;
    out.reserve(16);
    while (width / 2 >= stop && height / 2 >= stop && width >= 2 && height >= 2) {
        const std::uint32_t w = width / 2, h = height / 2;
        std::vector<std::uint32_t> level(static_cast<std::size_t>(w) * h);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                Texel sum{}, weighted{};
                for (std::uint32_t k = 0; k < 4; ++k) {
                    const Texel t = load((*from)[static_cast<std::size_t>(2 * y + (k >> 1)) * width + 2 * x + (k & 1)]);
                    for (unsigned c = 0; c < 4; ++c) sum[c] += t[c], weighted[c] += t[c] * t[3];
                }
                Texel o;
                for (unsigned c = 0; c < 3; ++c) o[c] = sum[3] > 0 ? weighted[c] / sum[3] : sum[c] / 4;
                o[3] = sum[3] / 4;
                level[static_cast<std::size_t>(y) * w + x] = store(o);
            }
        out.push_back(std::move(level));
        from = &out.back();
        width = w, height = h;
    }
    return out;
}

}  // namespace dream::render
