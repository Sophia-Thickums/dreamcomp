// See fsr4.h.
#include "dream/render/vk/fsr4.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "dream/render/vk/context.h"
#include "dream/render/vk/offscreen.h"
#include "dream/render/vk/resources.h"

// AMD's headers mark their entry points dllexport, which is not C++ on anything but Windows;
// here they are only called through the provider's function pointers.
#if !defined(_WIN32)
#define __declspec(x)
#endif
#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_upscale.h"
#include "vk/ffx_api_vk.h"

#include "fsr4_depth_comp.h"

#if defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace dream::render::vk {

namespace {

constexpr const char* kLibraryName = "amd_fidelityfx_upscaler_vk.so";

// The provider library, loaded once per process and shared by every Fsr4 instance (the dynamic
// loader returns the same copy anyway, and the provider keeps global state).
struct Provider {
    void* handle = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    std::string path;
    std::string error;
    bool tried = false;
};

Provider& provider(const std::string& library) {
    static Provider p;
    if (p.tried)
        return p;
    p.tried = true;
#if defined(__linux__)
    std::vector<std::string> candidates;
    if (!library.empty())
        candidates.push_back(library);
    if (const char* e = std::getenv("DREAM_FSR4_LIB"); e && *e)
        candidates.push_back(e);
    if (const char* e = std::getenv("DREAM_FSR4_DIR"); e && *e)
        candidates.push_back(std::string(e) + "/" + kLibraryName);
    char exe[4096];
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = 0;
        std::string path(exe);
        const auto slash = path.find_last_of('/');
        if (slash != std::string::npos)
            candidates.push_back(path.substr(0, slash + 1) + kLibraryName);
    }
    candidates.push_back(std::string("./") + kLibraryName);
    for (const std::string& c : candidates) {
        p.handle = dlopen(c.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (p.handle) {
            p.path = c;
            break;
        }
    }
    if (!p.handle) {
        p.error = std::string("the FSR 4 provider library (") + kLibraryName +
                  ") was not found; set DREAM_FSR4_LIB to its path";
        return p;
    }
    p.create = reinterpret_cast<PfnFfxCreateContext>(dlsym(p.handle, "ffxCreateContext"));
    p.destroy = reinterpret_cast<PfnFfxDestroyContext>(dlsym(p.handle, "ffxDestroyContext"));
    p.query = reinterpret_cast<PfnFfxQuery>(dlsym(p.handle, "ffxQuery"));
    p.dispatch = reinterpret_cast<PfnFfxDispatch>(dlsym(p.handle, "ffxDispatch"));
    if (!p.create || !p.destroy || !p.query || !p.dispatch) {
        p.error = std::string(p.path) + " lacks the FidelityFX API entry points";
        dlclose(p.handle);
        p.handle = nullptr;
        return p;
    }
#else
    (void)library;
    p.error = "the FSR 4 provider is only loaded on Linux";
#endif
    return p;
}

void fsr4_message(std::uint32_t type, const wchar_t* message) {
    if (!message)
        return;
    char text[512] = {};
    std::wcstombs(text, message, sizeof text - 1);
    std::fprintf(stderr, "fsr4: %s: %s\n",
                 type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", text);
}

// A caller image as the FidelityFX API describes it. inputs are in GENERAL and read with the
// generic read state, the output is written as a UAV; the provider leaves the layouts it is
// told the images are already in.
FfxApiResource resource(VkImage image, VkFormat format, std::uint32_t w, std::uint32_t h,
                        bool write) {
    FfxApiResourceDescription d{};
    d.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    d.format = ffxApiGetSurfaceFormatVK(format);
    d.width = w;
    d.height = h;
    d.depth = 1;
    d.mipCount = 1;
    d.flags = FFX_API_RESOURCE_FLAGS_NONE;
    d.usage = write ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY;
    return ffxApiGetResourceVK(reinterpret_cast<void*>(image), d,
                               write ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS
                                     : FFX_API_RESOURCE_STATE_GENERIC_READ);
}

}  // namespace

// Everything an upscaler instance owns; defined here so the FidelityFX headers stay out of
// fsr4.h (the rest of the engine does not need them).
struct Fsr4::State {
    Context* ctx = nullptr;
    Provider* prov = nullptr;
    ffxContext context = nullptr;
    std::uint64_t version_id = 0;
    VkDeviceContext device_context{};
    // The descriptions the context is made from. The provider keeps pointers into them until
    // ffxDestroyContext, so they live here for the whole life of the context.
    ffxCreateBackendVKDesc backend{};
    ffxOverrideVersion over{};
    ffxCreateContextDescUpscaleVersion version{};
    ffxCreateContextDescUpscale upscale{};

    std::uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    AttachmentImage output;  // R8G8B8A8_UNORM at out size: what the presenter draws
    AttachmentImage motion;  // R16G16_SFLOAT at render size, all zero
    AttachmentImage depth;   // R32_SFLOAT at render size: the frame's depth, copied

    // fsr4_depth.comp: the frame's depth attachment -> depth
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout depth_set_layout = VK_NULL_HANDLE;
    VkDescriptorPool depth_pool = VK_NULL_HANDLE;
    VkDescriptorSet depth_set = VK_NULL_HANDLE;
    VkPipelineLayout depth_layout = VK_NULL_HANDLE;
    VkPipeline depth_pipeline = VK_NULL_HANDLE;
    VkShaderModule depth_module = VK_NULL_HANDLE;
    VkImageView sampled_view = VK_NULL_HANDLE;  // the attachment view depth_set reads

    std::chrono::steady_clock::time_point last{};
    bool have_last = false;
};

Fsr4::Fsr4() = default;

Fsr4::~Fsr4() {
    destroy();
}

bool Fsr4::supported(const Context& ctx) noexcept {
    return ctx.caps().fsr4;
}

bool Fsr4::ready() const noexcept {
    return s_ && s_->context != nullptr;
}

bool Fsr4::matches(std::uint32_t render_w, std::uint32_t render_h, std::uint32_t out_w,
                   std::uint32_t out_h) const noexcept {
    return ready() && s_->render_w == render_w && s_->render_h == render_h &&
           s_->out_w == out_w && s_->out_h == out_h;
}

VkImageView Fsr4::output_view() const noexcept {
    return s_ ? s_->output.view() : VK_NULL_HANDLE;
}

std::uint32_t Fsr4::output_width() const noexcept {
    return s_ ? s_->out_w : 0;
}

std::uint32_t Fsr4::output_height() const noexcept {
    return s_ ? s_->out_h : 0;
}

void Fsr4::destroy() {
    if (!s_)
        return;
    State& st = *s_;
    if (st.ctx && st.ctx->device()) {
        VkDevice dev = st.ctx->device();
        vkDeviceWaitIdle(dev);
        if (st.context && st.prov && st.prov->destroy)
            st.prov->destroy(&st.context, nullptr);
        st.context = nullptr;
        if (st.depth_pipeline)
            vkDestroyPipeline(dev, st.depth_pipeline, nullptr);
        if (st.depth_layout)
            vkDestroyPipelineLayout(dev, st.depth_layout, nullptr);
        if (st.depth_module)
            vkDestroyShaderModule(dev, st.depth_module, nullptr);
        if (st.depth_pool)
            vkDestroyDescriptorPool(dev, st.depth_pool, nullptr);  // frees depth_set
        if (st.depth_set_layout)
            vkDestroyDescriptorSetLayout(dev, st.depth_set_layout, nullptr);
        if (st.sampler)
            vkDestroySampler(dev, st.sampler, nullptr);
        // The AttachmentImages release their own images and views.
        st.output.destroy();
        st.motion.destroy();
        st.depth.destroy();
    }
    s_.reset();
}

bool Fsr4::create(Context& ctx, std::uint32_t render_w, std::uint32_t render_h, std::uint32_t out_w,
                  std::uint32_t out_h, const std::string& library) {
    if (matches(render_w, render_h, out_w, out_h))
        return true;
    destroy();
    error_.clear();
    if (!ctx.caps().fsr4) {
        error_ = "this device does not have the features the FSR 4 upscaler needs";
        return false;
    }
    if (render_w == 0 || render_h == 0 || out_w == 0 || out_h == 0) {
        error_ = "the FSR 4 upscaler needs a non-empty size";
        return false;
    }
    Provider& p = provider(library);
    if (!p.handle) {
        error_ = p.error;
        return false;
    }

    s_ = std::make_unique<State>();
    State& st = *s_;
    st.ctx = &ctx;
    st.prov = &p;
    st.device_context = VkDeviceContext{ctx.device(), ctx.physical_device(), &vkGetDeviceProcAddr};

    // What the provider offers this device: the newest FSR 4 (4.x) it lists. Picking it
    // explicitly keeps an older provider from standing in silently.
    {
        ffxQueryDescGetVersions versions{};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        versions.device = &st.device_context;
        std::uint64_t count = 0;
        versions.outputCount = &count;
        if (p.query(nullptr, &versions.header) != FFX_API_RETURN_OK || count == 0) {
            error_ = "the FSR 4 provider lists no upscaler for this device";
            s_.reset();
            return false;
        }
        std::vector<std::uint64_t> ids(count);
        std::vector<const char*> names(count);
        versions.versionIds = ids.data();
        versions.versionNames = names.data();
        if (p.query(nullptr, &versions.header) != FFX_API_RETURN_OK) {
            error_ = "the FSR 4 provider's upscaler list could not be read";
            s_.reset();
            return false;
        }
        unsigned best[3] = {0, 0, 0};
        std::string listed;
        for (std::uint64_t i = 0; i < count; ++i) {
            const char* name = names[i] ? names[i] : "";
            listed += (listed.empty() ? "" : ", ") + std::string(name);
            unsigned v[3] = {0, 0, 0};
            std::sscanf(name, "%u.%u.%u", &v[0], &v[1], &v[2]);
            if (v[0] == 4 &&
                (!st.version_id || v[1] > best[1] || (v[1] == best[1] && v[2] > best[2]))) {
                std::memcpy(best, v, sizeof best);
                st.version_id = ids[i];
            }
        }
        if (!st.version_id) {
            error_ = "the FSR 4 provider has no FSR 4 upscaler for this device (it lists: " +
                     listed + ")";
            s_.reset();
            return false;
        }
    }

    st.backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    st.backend.deviceContext = st.device_context;
    st.over.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
    st.over.versionId = st.version_id;
    st.over.header.pNext = &st.backend.header;
    st.version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    st.version.version = FFX_UPSCALER_VERSION;
    st.version.header.pNext = &st.over.header;
    st.upscale.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    st.upscale.header.pNext = &st.version.header;
    // The frame is an 8-bit perceptual (gamma-encoded) picture and the PowerVR's depth is 1
    // nearest: the upscaler is told both.
    st.upscale.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    st.upscale.maxRenderSize = {render_w, render_h};
    st.upscale.maxUpscaleSize = {out_w, out_h};
    st.upscale.fpMessage = &fsr4_message;

    const ffxReturnCode_t r = p.create(&st.context, &st.upscale.header, nullptr);
    if (r != FFX_API_RETURN_OK || !st.context) {
        st.context = nullptr;
        error_ = "the FSR 4 provider could not create its upscaler (error " +
                 std::to_string(static_cast<unsigned>(r)) + ")";
        s_.reset();
        return false;
    }

    st.render_w = render_w;
    st.render_h = render_h;
    st.out_w = out_w;
    st.out_h = out_h;

    // The upscaled frame: storage (the provider writes it) and sampled (the presenter draws it).
    if (!st.output.create(ctx, VK_FORMAT_R8G8B8A8_UNORM, {out_w, out_h},
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT)) {
        error_ = "could not create the FSR 4 output image";
        destroy();
        return false;
    }
    if (!st.motion.create(ctx, VK_FORMAT_R16G16_SFLOAT, {render_w, render_h},
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT)) {
        error_ = "could not create the FSR 4 motion-vector image";
        destroy();
        return false;
    }
    if (!st.depth.create(ctx, VK_FORMAT_R32_SFLOAT, {render_w, render_h},
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT)) {
        error_ = "could not create the FSR 4 depth image";
        destroy();
        return false;
    }

    // ---- fsr4_depth.comp: sampler + storage image, 8x8 -------------------------------------
    VkDevice dev = ctx.device();
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(dev, &sci, nullptr, &st.sampler) != VK_SUCCESS) {
        error_ = "could not create the FSR 4 depth sampler";
        destroy();
        return false;
    }
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(dev, &dslci, nullptr, &st.depth_set_layout) != VK_SUCCESS) {
        error_ = "could not create the FSR 4 depth descriptor layout";
        destroy();
        return false;
    }
    VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
                                     {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 2;
    dpci.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(dev, &dpci, nullptr, &st.depth_pool) != VK_SUCCESS) {
        error_ = "could not create the FSR 4 depth descriptor pool";
        destroy();
        return false;
    }
    VkDescriptorSetAllocateInfo dsai{};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = st.depth_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &st.depth_set_layout;
    if (vkAllocateDescriptorSets(dev, &dsai, &st.depth_set) != VK_SUCCESS) {
        error_ = "could not allocate the FSR 4 depth descriptor set";
        destroy();
        return false;
    }
    {
        // The storage image is fixed: depth_ is ours.
        VkDescriptorImageInfo dii{VK_NULL_HANDLE, st.depth.view(), VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = st.depth_set;
        write.dstBinding = 1;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &dii;
        vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);
    }
    VkShaderModuleCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = sizeof fsr4_depth_comp;
    smci.pCode = fsr4_depth_comp;
    if (vkCreateShaderModule(dev, &smci, nullptr, &st.depth_module) != VK_SUCCESS) {
        error_ = "could not load the FSR 4 depth shader";
        destroy();
        return false;
    }
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 2 * sizeof(std::uint32_t)};
    VkPipelineLayoutCreateInfo plci{};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &st.depth_set_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(dev, &plci, nullptr, &st.depth_layout) != VK_SUCCESS) {
        error_ = "could not create the FSR 4 depth pipeline layout";
        destroy();
        return false;
    }
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = st.depth_module;
    cpci.stage.pName = "main";
    cpci.layout = st.depth_layout;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &st.depth_pipeline) !=
        VK_SUCCESS) {
        error_ = "could not create the FSR 4 depth pipeline";
        destroy();
        return false;
    }

    // ---- the motion-vector image: filled with zero once, left in GENERAL -------------------
    {
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = ctx.queue_family();
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        auto fail = [&](const char* what) {
            if (pool)
                vkDestroyCommandPool(dev, pool, nullptr);
            error_ = what;
            destroy();
            return false;
        };
        if (vkCreateCommandPool(dev, &pci, nullptr, &pool) != VK_SUCCESS)
            return fail("could not create a command pool for the FSR 4 motion image");
        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(dev, &cai, &cmd) != VK_SUCCESS)
            return fail("could not allocate a command buffer for the FSR 4 motion image");
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = st.motion.image();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        const VkClearColorValue zero{};
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, st.motion.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
                             &rng);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (vkQueueSubmit(ctx.queue(), 1, &si, VK_NULL_HANDLE) != VK_SUCCESS)
            return fail("could not submit the FSR 4 motion image clear");
        vkQueueWaitIdle(ctx.queue());
        vkDestroyCommandPool(dev, pool, nullptr);
    }

    return true;
}

bool Fsr4::dispatch(VkCommandBuffer cmd, const Offscreen& frame, bool reset) {
    if (!ready() || !cmd)
        return false;
    State& st = *s_;
    const std::uint32_t rw = st.render_w, rh = st.render_h;

    // 1. The frame's depth attachment for sampling. It was written by the render pass in the
    //    frame's own submission, before this command buffer on the same queue.
    {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = frame.depth_image();
        b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    // 2. The provider's depth input: GENERAL, to be written (its old contents are discarded).
    {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = st.depth.image();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    // 3. The depth copy: depth attachment -> depth.
    if (frame.depth_sample_view() != st.sampled_view) {
        VkDescriptorImageInfo dii{st.sampler, frame.depth_sample_view(),
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = st.depth_set;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &dii;
        vkUpdateDescriptorSets(st.ctx->device(), 1, &write, 0, nullptr);
        st.sampled_view = frame.depth_sample_view();
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, st.depth_pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, st.depth_layout, 0, 1,
                            &st.depth_set, 0, nullptr);
    const std::uint32_t dims[2] = {rw, rh};
    vkCmdPushConstants(cmd, st.depth_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dims, dims);
    vkCmdDispatch(cmd, (rw + 7) / 8, (rh + 7) / 8, 1);

    // 4. The rendered frame for the provider's reads: GENERAL.
    {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                          VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = frame.color_image();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &b);
    }
    // 5. The output for the provider's writes: GENERAL (its old contents are discarded).
    {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = st.output.image();
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    // 6. The upscale itself.
    const auto now = std::chrono::steady_clock::now();
    float frame_ms = 16.667f;
    if (st.have_last)
        frame_ms = std::chrono::duration<float, std::milli>(now - st.last).count();
    st.last = now;
    st.have_last = true;

    ffxDispatchDescUpscale up{};
    up.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    up.commandList = reinterpret_cast<void*>(cmd);
    up.color = resource(frame.color_image(), VK_FORMAT_R8G8B8A8_UNORM, rw, rh, false);
    up.depth = resource(st.depth.image(), VK_FORMAT_R32_SFLOAT, rw, rh, false);
    up.motionVectors = resource(st.motion.image(), VK_FORMAT_R16G16_SFLOAT, rw, rh, false);
    up.output = resource(st.output.image(), VK_FORMAT_R8G8B8A8_UNORM, st.out_w, st.out_h, true);
    up.jitterOffset = {0.0f, 0.0f};
    up.motionVectorScale = {1.0f, 1.0f};
    up.renderSize = {rw, rh};
    up.upscaleSize = {st.out_w, st.out_h};
    up.enableSharpening = false;
    up.sharpness = 0.0f;
    up.frameTimeDelta = frame_ms;
    up.preExposure = 1.0f;
    up.reset = reset;
    up.cameraNear = 0.1f;
    up.cameraFar = 1000.0f;
    up.cameraFovAngleVertical = 1.0f;
    up.viewSpaceToMetersFactor = 1.0f;
    up.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

    const ffxReturnCode_t r = st.prov->dispatch(&st.context, &up.header);
    if (r != FFX_API_RETURN_OK) {
        error_ = "the FSR 4 provider's dispatch failed (error " +
                 std::to_string(static_cast<unsigned>(r)) + ")";
        return false;
    }

    // 7. The output for the presenter's sampling, and the frame back in its resting layout.
    VkImageMemoryBarrier after[2]{};
    after[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    after[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    after[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    after[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    after[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    after[0].srcQueueFamilyIndex = after[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    after[0].image = st.output.image();
    after[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    after[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    after[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    after[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    after[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    after[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    after[1].srcQueueFamilyIndex = after[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    after[1].image = frame.color_image();
    after[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2,
                         after);
    // 8. The frame's depth attachment back in its resting layout, so the next render pass or a
    //    second upscale of the same frame finds it where it expects it.
    {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = frame.depth_image();
        b.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    }
    return true;
}

}  // namespace dream::render::vk
