// See context.h.
#include "dream/render/vk/context.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace dream::render::vk {

namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                              VkDebugUtilsMessageTypeFlagsEXT,
                                              const VkDebugUtilsMessengerCallbackDataEXT* data,
                                              void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        std::fprintf(stderr, "vulkan: %s\n", data->pMessage);
    return VK_FALSE;
}

bool has_extension(const std::vector<VkExtensionProperties>& all, const char* name) {
    for (const auto& e : all)
        if (std::strcmp(e.extensionName, name) == 0)
            return true;
    return false;
}

}  // namespace

Context::~Context() {
    destroy();
}

bool Context::create(const std::vector<const char*>& surface_extensions, bool want_validation) {
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "dream-recomp";
    // dreamcomp: the FSR 4 provider (fsr4.h) needs Vulkan 1.3 features. Ask for 1.3 when the
    // loader has it; an older loader keeps the 1.1 the engine was written for.
    app.apiVersion = VK_API_VERSION_1_1;
    if (auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
            vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"))) {
        std::uint32_t version = VK_API_VERSION_1_1;
        if (enumerate(&version) == VK_SUCCESS && version >= VK_API_VERSION_1_3)
            app.apiVersion = VK_API_VERSION_1_3;
    }
    api_version_ = app.apiVersion;

    std::uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());

    std::vector<const char*> extensions = surface_extensions;
    VkInstanceCreateFlags flags = 0;
    // MoltenVK is a portability driver: a Vulkan loader from 1.3.216 on will not enumerate it
    // unless the application says it accepts portability drivers.
    if (has_extension(available, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    if (want_validation && has_extension(available, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
        extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    else
        want_validation = false;

    const char* kValidation = "VK_LAYER_KHRONOS_validation";
    std::vector<const char*> layers;
    if (want_validation) {
        std::uint32_t layer_count = 0;
        vkEnumerateInstanceLayerProperties(&layer_count, nullptr);
        std::vector<VkLayerProperties> props(layer_count);
        vkEnumerateInstanceLayerProperties(&layer_count, props.data());
        for (const auto& l : props)
            if (std::strcmp(l.layerName, kValidation) == 0)
                layers.push_back(kValidation);
    }

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.flags = flags;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    ici.ppEnabledExtensionNames = extensions.data();
    ici.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.data();
    if (vkCreateInstance(&ici, nullptr, &instance_) != VK_SUCCESS) {
        error_ = "vkCreateInstance failed (no Vulkan driver?)";
        return false;
    }

    if (want_validation) {
        auto create_messenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
        if (create_messenger) {
            VkDebugUtilsMessengerCreateInfoEXT dci{};
            dci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                  VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            dci.pfnUserCallback = debug_callback;
            create_messenger(instance_, &dci, nullptr, &debug_);
        }
    }

    if (!pick_device()) {
        destroy();
        return false;
    }
    return true;
}

bool Context::pick_device() {
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    if (count == 0) {
        error_ = "no Vulkan device";
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());

    // Prefer a device that can do per-pixel transparency, then a discrete one.
    int best_score = -1;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(d, &props);
        VkPhysicalDeviceFeatures features{};
        vkGetPhysicalDeviceFeatures(d, &features);
        int score = 0;
        if (features.fragmentStoresAndAtomics)
            score += 4;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            score += 2;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            score += 1;
        if (score > best_score) {
            best_score = score;
            physical_ = d;
        }
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_, &props);
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(physical_, &features);
    caps_.device_name = props.deviceName;
    caps_.max_texture_size = props.limits.maxImageDimension2D;
    caps_.fragment_stores_and_atomics = features.fragmentStoresAndAtomics;
    caps_.independent_blend = features.independentBlend;
    caps_.sampler_anisotropy = features.samplerAnisotropy;

    std::uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> device_exts(ext_count);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &ext_count, device_exts.data());
    caps_.fragment_shader_interlock =
        has_extension(device_exts, "VK_EXT_fragment_shader_interlock");

    // dreamcomp: the FSR 4 upscaler provider (fsr4.h) needs these device extensions and the
    // features below enabled on the device. They are asked for only when the device offers
    // every one of them; a device without them keeps the engine's own present path and
    // caps().fsr4 says so.
    const bool fsr4_exts =
        api_version_ >= VK_API_VERSION_1_3 &&
        has_extension(device_exts, "VK_KHR_cooperative_matrix") &&
        has_extension(device_exts, "VK_EXT_shader_float8") &&
        has_extension(device_exts, "VK_KHR_compute_shader_derivatives") &&
        has_extension(device_exts, "VK_EXT_shader_image_atomic_int64");
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR fcm{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT ff8{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT fi64{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR fcsd{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    void** tail = &query.pNext;
    auto chain = [&tail](void* s) {
        *tail = s;
        tail = reinterpret_cast<void**>(&reinterpret_cast<VkBaseOutStructure*>(s)->pNext);
    };
    if (fsr4_exts) {
        chain(&f11);
        chain(&f12);
        chain(&f13);
        chain(&fcm);
        chain(&ff8);
        chain(&fi64);
        chain(&fcsd);
    }
    vkGetPhysicalDeviceFeatures2(physical_, &query);
    const bool fsr4 =
        fsr4_exts && f11.storageBuffer16BitAccess && f11.variablePointers &&
        f11.variablePointersStorageBuffer && f12.shaderInt8 && f12.shaderFloat16 &&
        f12.vulkanMemoryModel && f13.subgroupSizeControl && fcm.cooperativeMatrix &&
        ff8.shaderFloat8 && ff8.shaderFloat8CooperativeMatrix && fcsd.computeDerivativeGroupLinear &&
        fi64.shaderImageInt64Atomics && features.shaderInt16 && features.shaderInt64 &&
        features.shaderStorageImageWriteWithoutFormat && features.shaderStorageImageExtendedFormats;

    std::vector<const char*> enabled{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    // Required by the specification whenever the device is a portability driver (MoltenVK).
    if (has_extension(device_exts, "VK_KHR_portability_subset"))
        enabled.push_back("VK_KHR_portability_subset");
    if (fsr4) {
        enabled.push_back("VK_KHR_cooperative_matrix");
        enabled.push_back("VK_EXT_shader_float8");
        enabled.push_back("VK_KHR_compute_shader_derivatives");
        enabled.push_back("VK_EXT_shader_image_atomic_int64");
        if (has_extension(device_exts, "VK_KHR_push_descriptor"))
            enabled.push_back("VK_KHR_push_descriptor");
    }
#ifdef _WIN32
    // dreamcomp: sharing images with D3D11, for presenting through DXGI (dxgi_present.h).
    if (has_extension(device_exts, "VK_KHR_external_memory_win32") &&
        has_extension(device_exts, "VK_KHR_win32_keyed_mutex")) {
        enabled.push_back("VK_KHR_external_memory_win32");
        enabled.push_back("VK_KHR_win32_keyed_mutex");
        caps_.win32_interop = true;
    }
#endif

    std::uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &family_count, families.data());
    bool found = false;
    for (std::uint32_t i = 0; i < family_count; ++i) {
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            queue_family_ = i;
            found = true;
            break;
        }
    }
    if (!found) {
        error_ = "no graphics queue";
        return false;
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;

    VkPhysicalDeviceFeatures wanted{};
    wanted.fragmentStoresAndAtomics = features.fragmentStoresAndAtomics;
    wanted.independentBlend = features.independentBlend;
    wanted.samplerAnisotropy = features.samplerAnisotropy;
    if (fsr4) {
        // dreamcomp: the FSR 4 provider's list (fsr4.h). f11..fcsd were queried above.
        wanted.shaderInt16 = VK_TRUE;
        wanted.shaderInt64 = VK_TRUE;
        wanted.shaderStorageImageWriteWithoutFormat = VK_TRUE;
        wanted.shaderStorageImageExtendedFormats = VK_TRUE;
        f11.storageBuffer16BitAccess = VK_TRUE;
        f11.variablePointers = VK_TRUE;
        f11.variablePointersStorageBuffer = VK_TRUE;
        f12.shaderInt8 = VK_TRUE;
        f12.shaderFloat16 = VK_TRUE;
        f12.vulkanMemoryModel = VK_TRUE;
        f13.subgroupSizeControl = VK_TRUE;
        fcm.cooperativeMatrix = VK_TRUE;
        ff8.shaderFloat8 = VK_TRUE;
        ff8.shaderFloat8CooperativeMatrix = VK_TRUE;
        fi64.shaderImageInt64Atomics = VK_TRUE;
        fcsd.computeDerivativeGroupLinear = VK_TRUE;
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
    dci.ppEnabledExtensionNames = enabled.data();
    if (fsr4) {
        // The 1.0 features ride in the same chain (a pNext of VkPhysicalDeviceFeatures2 and
        // pEnabledFeatures cannot both be given).
        query.features = wanted;
        dci.pNext = &query;
        dci.pEnabledFeatures = nullptr;
    } else {
        dci.pEnabledFeatures = &wanted;
    }
    if (vkCreateDevice(physical_, &dci, nullptr, &device_) != VK_SUCCESS) {
        error_ = "vkCreateDevice failed";
        return false;
    }
    caps_.fsr4 = fsr4;
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
    return true;
}

void Context::destroy() {
    if (device_) {
        vkDeviceWaitIdle(device_);
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (debug_) {
        auto destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy_messenger)
            destroy_messenger(instance_, debug_, nullptr);
        debug_ = VK_NULL_HANDLE;
    }
    if (instance_) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
    physical_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
}

}  // namespace dream::render::vk
