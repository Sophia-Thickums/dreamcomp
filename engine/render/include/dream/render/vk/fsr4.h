// FSR 4 upscaling (dreamcomp).
//
// The machine-learning upscaler of AMD's FidelityFX SDK, reached through the FidelityFX API: a
// provider library (fsr4up-vk's `amd_fidelityfx_upscaler_vk.so`, built from AMD's own Windows
// DLL — its shaders and initializer data for the FP8 network on RDNA 4, or the INT8 networks
// elsewhere) answers ffxCreateContext / ffxDispatch for the upscale effect. This is the host
// side of that call: the context, the images the dispatch reads, and the one dispatch per
// presented frame.
//
// What the provider is given each frame: the offscreen colour (R8G8B8A8_UNORM, the frame the
// renderer drew), the depth attachment (copied here into the R32_SFLOAT image the provider
// reads, with fsr4_depth.comp), and an all-zero motion-vector field. The Dreamcast hardware has
// no motion vectors and the engine keeps no camera matrices, so the upscaler's own temporal
// handling and the depth carry the movement; that is the known limitation of this first cut.
// The output is an R8G8B8A8_UNORM image at the size the frame is drawn on screen, shown with
// Presenter::draw_view the way the offscreen target was.
//
// The provider needs a device created with the features and extensions the engine enables only
// when the device offers them (Context: caps().fsr4). Without those create() fails with the
// reason in error() and the caller keeps the engine's own present path.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <vulkan/vulkan.h>

namespace dream::render::vk {

class Context;
class Offscreen;

class Fsr4 {
public:
    Fsr4();
    ~Fsr4();
    Fsr4(const Fsr4&) = delete;
    Fsr4& operator=(const Fsr4&) = delete;

    // Whether the device was created with the features the provider needs (caps().fsr4).
    static bool supported(const Context& ctx) noexcept;

    // Prepares the upscaler for pictures of render_w x render_h upscaled to out_w x out_h (the
    // rectangle of the window the presenter draws the frame in). Cheap when the context for
    // that shape is already there. `library` names the provider library; empty tries
    // DREAM_FSR4_LIB, DREAM_FSR4_DIR, the executable's folder and then the working directory
    // for amd_fidelityfx_upscaler_vk.so.
    bool create(Context& ctx, std::uint32_t render_w, std::uint32_t render_h,
                std::uint32_t out_w, std::uint32_t out_h, const std::string& library = {});
    void destroy();
    bool ready() const noexcept;
    bool matches(std::uint32_t render_w, std::uint32_t render_h, std::uint32_t out_w,
                 std::uint32_t out_h) const noexcept;

    // Records one upscale into `cmd` (outside a render pass; the frame it reads was submitted to
    // the same queue before). `reset` drops the temporal history — the first frame, or after
    // the upscale was not run for a while. Afterwards output_view() holds the upscaled picture
    // in SHADER_READ_ONLY_OPTIMAL, ready for Presenter::draw_view.
    bool dispatch(VkCommandBuffer cmd, const Offscreen& frame, bool reset);

    VkImageView output_view() const noexcept;
    std::uint32_t output_width() const noexcept;
    std::uint32_t output_height() const noexcept;
    const std::string& error() const noexcept { return error_; }

private:
    struct State;
    std::unique_ptr<State> s_;
    std::string error_;
};

}  // namespace dream::render::vk
