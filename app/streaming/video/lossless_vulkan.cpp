#include "lossless_vulkan.h"

#ifdef Q_OS_LINUX

#include "lossless_hash.h"
#include "path.h"
#include "streaming/streamutils.h"

#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#if __has_include(<vulkan/vulkan.h>)
#define SDS_HAS_VULKAN_HEADERS 1
#include <vulkan/vulkan.h>
#else
#define SDS_HAS_VULKAN_HEADERS 0
#endif

#if SDL_VERSION_ATLEAST(2, 0, 6) && __has_include(<SDL_vulkan.h>)
#define SDS_HAS_SDL_VULKAN 1
#include <SDL_vulkan.h>
#else
#define SDS_HAS_SDL_VULKAN 0
#endif

namespace {

constexpr int kMaxFramesInFlight = 2;
constexpr int kVideoSlotCount = 4;

} // namespace

struct LosslessVulkanRenderer::Impl
{
#if SDS_HAS_VULKAN_HEADERS
    void* lib = nullptr;
    PFN_vkGetInstanceProcAddr getInstProc = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps {};
    std::uint32_t queueFamily = 0;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    QMutex queueMutex;

    // Compute decode resources
    VkDescriptorSetLayout computeDsl = VK_NULL_HANDLE;
    VkPipelineLayout computePlLayout = VK_NULL_HANDLE;
    VkPipeline computePipeline = VK_NULL_HANDLE;
    VkDescriptorPool computeDescPool = VK_NULL_HANDLE;
    VkDescriptorSet computeDescSet = VK_NULL_HANDLE;

    // Decode thread command submission (used by GPU compute and CPU->VkImage upload)
    VkCommandPool decodeCmdPool = VK_NULL_HANDLE;
    VkCommandBuffer decodeCmdBuf = VK_NULL_HANDLE;
    VkFence decodeFence = VK_NULL_HANDLE;

    struct HostBuf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        std::size_t size = 0;
    };
    HostBuf packetBuf, descBuf, prevBuf, currBuf, rowCrcBuf, crcTableBuf, cpuUploadBuf;
    int curW = 0, curH = 0;
    bool hasPrev = false;

    // Swapchain & graphics present resources
    SDL_Window* window = nullptr;
    bool enableVsync = false;
    bool swapchainDirty = false;
    std::vector<std::uint32_t> vertSpv;
    std::vector<std::uint32_t> fragSpv;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR swapchainColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D swapchainExtent {0, 0};
    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainImageViews;
    std::vector<VkFramebuffer> swapchainFramebuffers;
    VkRenderPass renderPass = VK_NULL_HANDLE;

    VkDescriptorSetLayout presentDsl = VK_NULL_HANDLE;
    VkPipelineLayout presentPlLayout = VK_NULL_HANDLE;
    VkPipeline presentPipelineOpaque = VK_NULL_HANDLE;
    VkPipeline presentPipelineAlpha = VK_NULL_HANDLE;
    VkSampler samplerNearest = VK_NULL_HANDLE;
    VkSampler samplerLinear = VK_NULL_HANDLE;
    VkDescriptorPool presentDescPool = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kMaxFramesInFlight> renderVideoDescSets {};
    std::array<std::array<VkDescriptorSet, Overlay::OverlayMax>, kMaxFramesInFlight> renderOverlayDescSets {};

    VkCommandPool renderCmdPool = VK_NULL_HANDLE;
    std::array<VkCommandBuffer, kMaxFramesInFlight> renderCmdBufs {};
    std::array<VkSemaphore, kMaxFramesInFlight> imageAvailableSemaphores {};
    std::vector<VkSemaphore> renderFinishedSemaphores;
    std::array<VkFence, kMaxFramesInFlight> inFlightFences {};
    int frameSlot = 0;

    struct VideoSlot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        int w = 0;
        int h = 0;
    };
    QMutex videoMutex;
    std::array<VideoSlot, kVideoSlotCount> videoSlots {};
    int latestVideoIdx = -1;
    std::array<int, kMaxFramesInFlight> inFlightVideoIdx {{-1, -1}};

    struct OverlaySlot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        HostBuf staging;
        int w = 0;
        int h = 0;
        bool uploadPending = false;
    };
    std::array<OverlaySlot, Overlay::OverlayMax> overlaySlots {};

    // Core Vulkan function pointers
    PFN_vkCreateInstance pvkCreateInstance = nullptr;
    PFN_vkDestroyInstance pvkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices pvkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties pvkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pvkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties pvkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties pvkEnumerateDeviceExtensionProperties = nullptr;
    PFN_vkCreateDevice pvkCreateDevice = nullptr;
    PFN_vkDestroyDevice pvkDestroyDevice = nullptr;
    PFN_vkGetDeviceQueue pvkGetDeviceQueue = nullptr;
    PFN_vkCreateDescriptorSetLayout pvkCreateDescriptorSetLayout = nullptr;
    PFN_vkDestroyDescriptorSetLayout pvkDestroyDescriptorSetLayout = nullptr;
    PFN_vkCreatePipelineLayout pvkCreatePipelineLayout = nullptr;
    PFN_vkDestroyPipelineLayout pvkDestroyPipelineLayout = nullptr;
    PFN_vkCreateShaderModule pvkCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule pvkDestroyShaderModule = nullptr;
    PFN_vkCreateComputePipelines pvkCreateComputePipelines = nullptr;
    PFN_vkDestroyPipeline pvkDestroyPipeline = nullptr;
    PFN_vkCreateDescriptorPool pvkCreateDescriptorPool = nullptr;
    PFN_vkDestroyDescriptorPool pvkDestroyDescriptorPool = nullptr;
    PFN_vkAllocateDescriptorSets pvkAllocateDescriptorSets = nullptr;
    PFN_vkUpdateDescriptorSets pvkUpdateDescriptorSets = nullptr;
    PFN_vkCreateCommandPool pvkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool pvkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers pvkAllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer pvkResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer pvkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer pvkEndCommandBuffer = nullptr;
    PFN_vkCmdBindPipeline pvkCmdBindPipeline = nullptr;
    PFN_vkCmdBindDescriptorSets pvkCmdBindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants pvkCmdPushConstants = nullptr;
    PFN_vkCmdDispatch pvkCmdDispatch = nullptr;
    PFN_vkCmdPipelineBarrier pvkCmdPipelineBarrier = nullptr;
    PFN_vkCreateFence pvkCreateFence = nullptr;
    PFN_vkDestroyFence pvkDestroyFence = nullptr;
    PFN_vkResetFences pvkResetFences = nullptr;
    PFN_vkWaitForFences pvkWaitForFences = nullptr;
    PFN_vkQueueSubmit pvkQueueSubmit = nullptr;
    PFN_vkCreateBuffer pvkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer pvkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements pvkGetBufferMemoryRequirements = nullptr;
    PFN_vkAllocateMemory pvkAllocateMemory = nullptr;
    PFN_vkFreeMemory pvkFreeMemory = nullptr;
    PFN_vkBindBufferMemory pvkBindBufferMemory = nullptr;
    PFN_vkMapMemory pvkMapMemory = nullptr;
    PFN_vkUnmapMemory pvkUnmapMemory = nullptr;
    PFN_vkDeviceWaitIdle pvkDeviceWaitIdle = nullptr;

    // Surface / Swapchain / Graphics function pointers
    PFN_vkDestroySurfaceKHR pvkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR pvkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR pvkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR pvkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR pvkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
    PFN_vkCreateSwapchainKHR pvkCreateSwapchainKHR = nullptr;
    PFN_vkDestroySwapchainKHR pvkDestroySwapchainKHR = nullptr;
    PFN_vkGetSwapchainImagesKHR pvkGetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR pvkAcquireNextImageKHR = nullptr;
    PFN_vkQueuePresentKHR pvkQueuePresentKHR = nullptr;
    PFN_vkCreateImage pvkCreateImage = nullptr;
    PFN_vkDestroyImage pvkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements pvkGetImageMemoryRequirements = nullptr;
    PFN_vkBindImageMemory pvkBindImageMemory = nullptr;
    PFN_vkCreateImageView pvkCreateImageView = nullptr;
    PFN_vkDestroyImageView pvkDestroyImageView = nullptr;
    PFN_vkCreateSampler pvkCreateSampler = nullptr;
    PFN_vkDestroySampler pvkDestroySampler = nullptr;
    PFN_vkCreateRenderPass pvkCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass pvkDestroyRenderPass = nullptr;
    PFN_vkCreateFramebuffer pvkCreateFramebuffer = nullptr;
    PFN_vkDestroyFramebuffer pvkDestroyFramebuffer = nullptr;
    PFN_vkCreateGraphicsPipelines pvkCreateGraphicsPipelines = nullptr;
    PFN_vkCreateSemaphore pvkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore pvkDestroySemaphore = nullptr;
    PFN_vkCmdCopyBufferToImage pvkCmdCopyBufferToImage = nullptr;
    PFN_vkCmdBeginRenderPass pvkCmdBeginRenderPass = nullptr;
    PFN_vkCmdEndRenderPass pvkCmdEndRenderPass = nullptr;
    PFN_vkCmdSetViewport pvkCmdSetViewport = nullptr;
    PFN_vkCmdSetScissor pvkCmdSetScissor = nullptr;
    PFN_vkCmdDraw pvkCmdDraw = nullptr;

    struct Push {
        std::uint32_t stage, width, height, copy_rect_count, dirty_tile_count, p0, p1, p2;
        std::uint32_t rects[4][4];
    };

    ~Impl()
    {
        if (device != VK_NULL_HANDLE && pvkDeviceWaitIdle) {
            pvkDeviceWaitIdle(device);

            for (auto& ov : overlaySlots) {
                destroyImage(ov.image, ov.view, ov.mem);
                destroyBuf(ov.staging);
                ov.w = ov.h = 0;
            }
            for (auto& slot : videoSlots) {
                destroyImage(slot.image, slot.view, slot.mem);
                slot.w = slot.h = 0;
            }

            destroyBuf(cpuUploadBuf);
            destroyBuf(packetBuf);
            destroyBuf(descBuf);
            destroyBuf(prevBuf);
            destroyBuf(currBuf);
            destroyBuf(rowCrcBuf);
            destroyBuf(crcTableBuf);

#if SDS_HAS_SDL_VULKAN
            destroySwapchainObjects();
            destroyPresentPipelines();
#endif

            for (int i = 0; i < kMaxFramesInFlight; ++i) {
                if (inFlightFences[i] && pvkDestroyFence) {
                    pvkDestroyFence(device, inFlightFences[i], nullptr);
                    inFlightFences[i] = VK_NULL_HANDLE;
                }
                if (imageAvailableSemaphores[i] && pvkDestroySemaphore) {
                    pvkDestroySemaphore(device, imageAvailableSemaphores[i], nullptr);
                    imageAvailableSemaphores[i] = VK_NULL_HANDLE;
                }
            }

            if (renderCmdPool && pvkDestroyCommandPool) pvkDestroyCommandPool(device, renderCmdPool, nullptr);
            if (presentDescPool && pvkDestroyDescriptorPool) pvkDestroyDescriptorPool(device, presentDescPool, nullptr);
            if (samplerNearest && pvkDestroySampler) pvkDestroySampler(device, samplerNearest, nullptr);
            if (samplerLinear && pvkDestroySampler) pvkDestroySampler(device, samplerLinear, nullptr);
            if (presentPlLayout && pvkDestroyPipelineLayout) pvkDestroyPipelineLayout(device, presentPlLayout, nullptr);
            if (presentDsl && pvkDestroyDescriptorSetLayout) pvkDestroyDescriptorSetLayout(device, presentDsl, nullptr);
            if (renderPass && pvkDestroyRenderPass) pvkDestroyRenderPass(device, renderPass, nullptr);

            if (decodeFence && pvkDestroyFence) pvkDestroyFence(device, decodeFence, nullptr);
            if (decodeCmdPool && pvkDestroyCommandPool) pvkDestroyCommandPool(device, decodeCmdPool, nullptr);
            if (computeDescPool && pvkDestroyDescriptorPool) pvkDestroyDescriptorPool(device, computeDescPool, nullptr);
            if (computePipeline && pvkDestroyPipeline) pvkDestroyPipeline(device, computePipeline, nullptr);
            if (computePlLayout && pvkDestroyPipelineLayout) pvkDestroyPipelineLayout(device, computePlLayout, nullptr);
            if (computeDsl && pvkDestroyDescriptorSetLayout) pvkDestroyDescriptorSetLayout(device, computeDsl, nullptr);

            pvkDestroyDevice(device, nullptr);
        }
        if (surface != VK_NULL_HANDLE && pvkDestroySurfaceKHR && instance != VK_NULL_HANDLE) {
            pvkDestroySurfaceKHR(instance, surface, nullptr);
        }
        if (instance != VK_NULL_HANDLE && pvkDestroyInstance) {
            pvkDestroyInstance(instance, nullptr);
        }
        if (lib) {
            dlclose(lib);
        }
    }

    static bool loadSpirv(const char* name, std::vector<std::uint32_t>& outSpv)
    {
        // Built-in copy only: SPIR-V planted in a user-writable folder must never run.
        QByteArray bytes = Path::readBuiltinDataFile(QString::fromLatin1(name));
        if (bytes.size() < 20 || (bytes.size() % 4) != 0) {
            return false;
        }
        outSpv.resize(static_cast<std::size_t>(bytes.size()) / 4u);
        std::memcpy(outSpv.data(), bytes.constData(), static_cast<std::size_t>(bytes.size()));
        return outSpv[0] == 0x07230203u;
    }

    bool loadCoreInstanceProcs()
    {
        auto loadI = [&](const char* n) { return getInstProc(instance, n); };
        pvkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(loadI("vkDestroyInstance"));
        pvkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(loadI("vkEnumeratePhysicalDevices"));
        pvkGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(loadI("vkGetPhysicalDeviceProperties"));
        pvkGetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(loadI("vkGetPhysicalDeviceQueueFamilyProperties"));
        pvkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(loadI("vkGetPhysicalDeviceMemoryProperties"));
        pvkCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(loadI("vkCreateDevice"));
        pvkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(loadI("vkDestroyDevice"));
        pvkGetDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(loadI("vkGetDeviceQueue"));
        pvkCreateDescriptorSetLayout = reinterpret_cast<PFN_vkCreateDescriptorSetLayout>(loadI("vkCreateDescriptorSetLayout"));
        pvkDestroyDescriptorSetLayout = reinterpret_cast<PFN_vkDestroyDescriptorSetLayout>(loadI("vkDestroyDescriptorSetLayout"));
        pvkCreatePipelineLayout = reinterpret_cast<PFN_vkCreatePipelineLayout>(loadI("vkCreatePipelineLayout"));
        pvkDestroyPipelineLayout = reinterpret_cast<PFN_vkDestroyPipelineLayout>(loadI("vkDestroyPipelineLayout"));
        pvkCreateShaderModule = reinterpret_cast<PFN_vkCreateShaderModule>(loadI("vkCreateShaderModule"));
        pvkDestroyShaderModule = reinterpret_cast<PFN_vkDestroyShaderModule>(loadI("vkDestroyShaderModule"));
        pvkCreateComputePipelines = reinterpret_cast<PFN_vkCreateComputePipelines>(loadI("vkCreateComputePipelines"));
        pvkDestroyPipeline = reinterpret_cast<PFN_vkDestroyPipeline>(loadI("vkDestroyPipeline"));
        pvkCreateDescriptorPool = reinterpret_cast<PFN_vkCreateDescriptorPool>(loadI("vkCreateDescriptorPool"));
        pvkDestroyDescriptorPool = reinterpret_cast<PFN_vkDestroyDescriptorPool>(loadI("vkDestroyDescriptorPool"));
        pvkAllocateDescriptorSets = reinterpret_cast<PFN_vkAllocateDescriptorSets>(loadI("vkAllocateDescriptorSets"));
        pvkUpdateDescriptorSets = reinterpret_cast<PFN_vkUpdateDescriptorSets>(loadI("vkUpdateDescriptorSets"));
        pvkCreateCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(loadI("vkCreateCommandPool"));
        pvkDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(loadI("vkDestroyCommandPool"));
        pvkAllocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(loadI("vkAllocateCommandBuffers"));
        pvkResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(loadI("vkResetCommandBuffer"));
        pvkBeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(loadI("vkBeginCommandBuffer"));
        pvkEndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(loadI("vkEndCommandBuffer"));
        pvkCmdBindPipeline = reinterpret_cast<PFN_vkCmdBindPipeline>(loadI("vkCmdBindPipeline"));
        pvkCmdBindDescriptorSets = reinterpret_cast<PFN_vkCmdBindDescriptorSets>(loadI("vkCmdBindDescriptorSets"));
        pvkCmdPushConstants = reinterpret_cast<PFN_vkCmdPushConstants>(loadI("vkCmdPushConstants"));
        pvkCmdDispatch = reinterpret_cast<PFN_vkCmdDispatch>(loadI("vkCmdDispatch"));
        pvkCmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(loadI("vkCmdPipelineBarrier"));
        pvkCreateFence = reinterpret_cast<PFN_vkCreateFence>(loadI("vkCreateFence"));
        pvkDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(loadI("vkDestroyFence"));
        pvkResetFences = reinterpret_cast<PFN_vkResetFences>(loadI("vkResetFences"));
        pvkWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(loadI("vkWaitForFences"));
        pvkQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(loadI("vkQueueSubmit"));
        pvkCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(loadI("vkCreateBuffer"));
        pvkDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(loadI("vkDestroyBuffer"));
        pvkGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(loadI("vkGetBufferMemoryRequirements"));
        pvkAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(loadI("vkAllocateMemory"));
        pvkFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(loadI("vkFreeMemory"));
        pvkBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(loadI("vkBindBufferMemory"));
        pvkMapMemory = reinterpret_cast<PFN_vkMapMemory>(loadI("vkMapMemory"));
        pvkUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(loadI("vkUnmapMemory"));
        pvkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(loadI("vkDeviceWaitIdle"));

        return pvkDestroyInstance && pvkEnumeratePhysicalDevices && pvkGetPhysicalDeviceProperties &&
               pvkGetPhysicalDeviceQueueFamilyProperties && pvkGetPhysicalDeviceMemoryProperties &&
               pvkCreateDevice && pvkDestroyDevice && pvkGetDeviceQueue &&
               pvkCreateDescriptorSetLayout && pvkDestroyDescriptorSetLayout &&
               pvkCreatePipelineLayout && pvkDestroyPipelineLayout &&
               pvkCreateShaderModule && pvkDestroyShaderModule &&
               pvkCreateComputePipelines && pvkDestroyPipeline &&
               pvkCreateDescriptorPool && pvkDestroyDescriptorPool &&
               pvkAllocateDescriptorSets && pvkUpdateDescriptorSets &&
               pvkCreateCommandPool && pvkDestroyCommandPool &&
               pvkAllocateCommandBuffers && pvkResetCommandBuffer &&
               pvkBeginCommandBuffer && pvkEndCommandBuffer &&
               pvkCmdBindPipeline && pvkCmdBindDescriptorSets &&
               pvkCmdPushConstants && pvkCmdDispatch && pvkCmdPipelineBarrier &&
               pvkCreateFence && pvkDestroyFence && pvkResetFences && pvkWaitForFences &&
               pvkQueueSubmit && pvkCreateBuffer && pvkDestroyBuffer &&
               pvkGetBufferMemoryRequirements && pvkAllocateMemory && pvkFreeMemory &&
               pvkBindBufferMemory && pvkMapMemory && pvkUnmapMemory && pvkDeviceWaitIdle;
    }

    bool loadSwapchainInstanceProcs()
    {
        auto loadI = [&](const char* n) { return getInstProc(instance, n); };
        pvkEnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(loadI("vkEnumerateDeviceExtensionProperties"));
        pvkDestroySurfaceKHR = reinterpret_cast<PFN_vkDestroySurfaceKHR>(loadI("vkDestroySurfaceKHR"));
        pvkGetPhysicalDeviceSurfaceSupportKHR = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(loadI("vkGetPhysicalDeviceSurfaceSupportKHR"));
        pvkGetPhysicalDeviceSurfaceCapabilitiesKHR = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(loadI("vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
        pvkGetPhysicalDeviceSurfaceFormatsKHR = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(loadI("vkGetPhysicalDeviceSurfaceFormatsKHR"));
        pvkGetPhysicalDeviceSurfacePresentModesKHR = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(loadI("vkGetPhysicalDeviceSurfacePresentModesKHR"));
        pvkCreateSwapchainKHR = reinterpret_cast<PFN_vkCreateSwapchainKHR>(loadI("vkCreateSwapchainKHR"));
        pvkDestroySwapchainKHR = reinterpret_cast<PFN_vkDestroySwapchainKHR>(loadI("vkDestroySwapchainKHR"));
        pvkGetSwapchainImagesKHR = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(loadI("vkGetSwapchainImagesKHR"));
        pvkAcquireNextImageKHR = reinterpret_cast<PFN_vkAcquireNextImageKHR>(loadI("vkAcquireNextImageKHR"));
        pvkQueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(loadI("vkQueuePresentKHR"));
        pvkCreateImage = reinterpret_cast<PFN_vkCreateImage>(loadI("vkCreateImage"));
        pvkDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(loadI("vkDestroyImage"));
        pvkGetImageMemoryRequirements = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(loadI("vkGetImageMemoryRequirements"));
        pvkBindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(loadI("vkBindImageMemory"));
        pvkCreateImageView = reinterpret_cast<PFN_vkCreateImageView>(loadI("vkCreateImageView"));
        pvkDestroyImageView = reinterpret_cast<PFN_vkDestroyImageView>(loadI("vkDestroyImageView"));
        pvkCreateSampler = reinterpret_cast<PFN_vkCreateSampler>(loadI("vkCreateSampler"));
        pvkDestroySampler = reinterpret_cast<PFN_vkDestroySampler>(loadI("vkDestroySampler"));
        pvkCreateRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(loadI("vkCreateRenderPass"));
        pvkDestroyRenderPass = reinterpret_cast<PFN_vkDestroyRenderPass>(loadI("vkDestroyRenderPass"));
        pvkCreateFramebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(loadI("vkCreateFramebuffer"));
        pvkDestroyFramebuffer = reinterpret_cast<PFN_vkDestroyFramebuffer>(loadI("vkDestroyFramebuffer"));
        pvkCreateGraphicsPipelines = reinterpret_cast<PFN_vkCreateGraphicsPipelines>(loadI("vkCreateGraphicsPipelines"));
        pvkCreateSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(loadI("vkCreateSemaphore"));
        pvkDestroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(loadI("vkDestroySemaphore"));
        pvkCmdCopyBufferToImage = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(loadI("vkCmdCopyBufferToImage"));
        pvkCmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(loadI("vkCmdBeginRenderPass"));
        pvkCmdEndRenderPass = reinterpret_cast<PFN_vkCmdEndRenderPass>(loadI("vkCmdEndRenderPass"));
        pvkCmdSetViewport = reinterpret_cast<PFN_vkCmdSetViewport>(loadI("vkCmdSetViewport"));
        pvkCmdSetScissor = reinterpret_cast<PFN_vkCmdSetScissor>(loadI("vkCmdSetScissor"));
        pvkCmdDraw = reinterpret_cast<PFN_vkCmdDraw>(loadI("vkCmdDraw"));

        return pvkEnumerateDeviceExtensionProperties && pvkDestroySurfaceKHR &&
               pvkGetPhysicalDeviceSurfaceSupportKHR && pvkGetPhysicalDeviceSurfaceCapabilitiesKHR &&
               pvkGetPhysicalDeviceSurfaceFormatsKHR && pvkGetPhysicalDeviceSurfacePresentModesKHR &&
               pvkCreateSwapchainKHR && pvkDestroySwapchainKHR && pvkGetSwapchainImagesKHR &&
               pvkAcquireNextImageKHR && pvkQueuePresentKHR &&
               pvkCreateImage && pvkDestroyImage && pvkGetImageMemoryRequirements && pvkBindImageMemory &&
               pvkCreateImageView && pvkDestroyImageView &&
               pvkCreateSampler && pvkDestroySampler &&
               pvkCreateRenderPass && pvkDestroyRenderPass &&
               pvkCreateFramebuffer && pvkDestroyFramebuffer &&
               pvkCreateGraphicsPipelines &&
               pvkCreateSemaphore && pvkDestroySemaphore &&
               pvkCmdCopyBufferToImage &&
               pvkCmdBeginRenderPass && pvkCmdEndRenderPass &&
               pvkCmdSetViewport && pvkCmdSetScissor && pvkCmdDraw;
    }

    bool openVulkanLoader(PFN_vkGetInstanceProcAddr sdlProcAddr)
    {
        if (sdlProcAddr) {
            getInstProc = sdlProcAddr;
        } else {
            lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
            if (!lib) {
                lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
            }
            if (!lib) {
                return false;
            }
            getInstProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        }
        if (!getInstProc) {
            return false;
        }
        pvkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(getInstProc(VK_NULL_HANDLE, "vkCreateInstance"));
        return pvkCreateInstance != nullptr;
    }

    bool initComputePipeline()
    {
        std::vector<std::uint32_t> spv;
        if (!loadSpirv("sds_lossless_decode.spv", spv)) {
            return false;
        }

        VkDescriptorSetLayoutBinding bindings[6] {};
        for (std::uint32_t i = 0; i < 6; ++i) {
            bindings[i] = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        }
        VkDescriptorSetLayoutCreateInfo dslci { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 6, bindings };
        if (pvkCreateDescriptorSetLayout(device, &dslci, nullptr, &computeDsl) != VK_SUCCESS) {
            return false;
        }

        VkPushConstantRange pcr { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) };
        VkPipelineLayoutCreateInfo plci { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &computeDsl, 1, &pcr };
        if (pvkCreatePipelineLayout(device, &plci, nullptr, &computePlLayout) != VK_SUCCESS) {
            return false;
        }

        VkShaderModuleCreateInfo smci { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4u, spv.data() };
        VkShaderModule mod = VK_NULL_HANDLE;
        if (pvkCreateShaderModule(device, &smci, nullptr, &mod) != VK_SUCCESS) {
            return false;
        }
        VkComputePipelineCreateInfo cpci {
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr },
            computePlLayout, VK_NULL_HANDLE, 0
        };
        VkResult pres = pvkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &computePipeline);
        pvkDestroyShaderModule(device, mod, nullptr);
        if (pres != VK_SUCCESS) {
            return false;
        }

        VkDescriptorPoolSize psz { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 };
        VkDescriptorPoolCreateInfo dpci { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &psz };
        if (pvkCreateDescriptorPool(device, &dpci, nullptr, &computeDescPool) != VK_SUCCESS) {
            return false;
        }
        VkDescriptorSetAllocateInfo dsai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, computeDescPool, 1, &computeDsl };
        if (pvkAllocateDescriptorSets(device, &dsai, &computeDescSet) != VK_SUCCESS) {
            return false;
        }

        if (!createBuf(256 * sizeof(std::uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, crcTableBuf)) {
            return false;
        }
        auto* tbl = static_cast<std::uint32_t*>(crcTableBuf.mapped);
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
            }
            tbl[i] = c;
        }
        return true;
    }

    bool initDecodeCommandObjects()
    {
        VkCommandPoolCreateInfo cpci { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, queueFamily };
        if (pvkCreateCommandPool(device, &cpci, nullptr, &decodeCmdPool) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo cbai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, decodeCmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        if (pvkAllocateCommandBuffers(device, &cbai, &decodeCmdBuf) != VK_SUCCESS) {
            return false;
        }
        VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0 };
        return pvkCreateFence(device, &fci, nullptr, &decodeFence) == VK_SUCCESS;
    }

    bool initComputeOnly()
    {
        if (!openVulkanLoader(nullptr)) {
            return false;
        }

        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "moonlight-lossless", 1, "sds", 1, VK_API_VERSION_1_0 };
        VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr };
        if (pvkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
            return false;
        }
        if (!loadCoreInstanceProcs()) {
            return false;
        }

        std::uint32_t cnt = 0;
        pvkEnumeratePhysicalDevices(instance, &cnt, nullptr);
        if (cnt == 0) {
            return false;
        }
        std::vector<VkPhysicalDevice> pds(cnt);
        pvkEnumeratePhysicalDevices(instance, &cnt, pds.data());
        int bestScore = -1;
        for (auto pd : pds) {
            VkPhysicalDeviceProperties props {};
            pvkGetPhysicalDeviceProperties(pd, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            std::uint32_t qc = 0;
            pvkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, nullptr);
            std::vector<VkQueueFamilyProperties> qps(qc);
            pvkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, qps.data());
            for (std::uint32_t qi = 0; qi < qc; ++qi) {
                if (qps[qi].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    const int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 3
                                    : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 2 : 1;
                    if (score > bestScore) {
                        bestScore = score;
                        phys = pd;
                        queueFamily = qi;
                    }
                    break;
                }
            }
        }
        if (!phys) {
            return false;
        }
        pvkGetPhysicalDeviceMemoryProperties(phys, &memProps);

        float prio = 1.f;
        VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, queueFamily, 1, &prio };
        VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr };
        if (pvkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) {
            return false;
        }
        pvkGetDeviceQueue(device, queueFamily, 0, &queue);

        return initDecodeCommandObjects() && initComputePipeline();
    }

#if SDS_HAS_SDL_VULKAN
    bool supportsSwapchainExtension(VkPhysicalDevice pd) const
    {
        std::uint32_t extCount = 0;
        if (pvkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, nullptr) != VK_SUCCESS || extCount == 0) {
            return false;
        }
        std::vector<VkExtensionProperties> exts(extCount);
        if (pvkEnumerateDeviceExtensionProperties(pd, nullptr, &extCount, exts.data()) != VK_SUCCESS) {
            return false;
        }
        for (const auto& ext : exts) {
            if (std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0) {
                return true;
            }
        }
        return false;
    }

    bool initSwapchainMode(SDL_Window* win, bool vsync, bool& outComputeReady)
    {
        outComputeReady = false;
        window = win;
        enableVsync = vsync;
        if (!window) {
            return false;
        }
        if (!loadSpirv("sds_lossless_present_vert.spv", vertSpv) ||
            !loadSpirv("sds_lossless_present_frag.spv", fragSpv)) {
            return false;
        }

        unsigned int extCount = 0;
        if (!SDL_Vulkan_GetInstanceExtensions(window, &extCount, nullptr) || extCount == 0) {
            return false;
        }
        std::vector<const char*> instExts(extCount);
        if (!SDL_Vulkan_GetInstanceExtensions(window, &extCount, instExts.data())) {
            return false;
        }
        bool hasKhrSurface = false;
        for (const char* e : instExts) {
            if (e && std::strcmp(e, VK_KHR_SURFACE_EXTENSION_NAME) == 0) {
                hasKhrSurface = true;
                break;
            }
        }
        if (!hasKhrSurface) {
            instExts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        }

        auto sdlGetProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
        if (!openVulkanLoader(sdlGetProc)) {
            return false;
        }

        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "moonlight-lossless", 1, "sds", 1, VK_API_VERSION_1_0 };
        VkInstanceCreateInfo ici {
            VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr,
            static_cast<std::uint32_t>(instExts.size()), instExts.data()
        };
        if (pvkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
            return false;
        }
        if (!loadCoreInstanceProcs() || !loadSwapchainInstanceProcs()) {
            return false;
        }

        if (!SDL_Vulkan_CreateSurface(window, instance, &surface) || surface == VK_NULL_HANDLE) {
            return false;
        }

        std::uint32_t cnt = 0;
        pvkEnumeratePhysicalDevices(instance, &cnt, nullptr);
        if (cnt == 0) {
            return false;
        }
        std::vector<VkPhysicalDevice> pds(cnt);
        pvkEnumeratePhysicalDevices(instance, &cnt, pds.data());
        int bestScore = -1;
        for (auto pd : pds) {
            VkPhysicalDeviceProperties props {};
            pvkGetPhysicalDeviceProperties(pd, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
                continue;
            }
            if (!supportsSwapchainExtension(pd)) {
                continue;
            }
            std::uint32_t fmtCount = 0;
            std::uint32_t pmCount = 0;
            if (pvkGetPhysicalDeviceSurfaceFormatsKHR(pd, surface, &fmtCount, nullptr) != VK_SUCCESS || fmtCount == 0 ||
                pvkGetPhysicalDeviceSurfacePresentModesKHR(pd, surface, &pmCount, nullptr) != VK_SUCCESS || pmCount == 0) {
                continue;
            }
            std::uint32_t qc = 0;
            pvkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, nullptr);
            std::vector<VkQueueFamilyProperties> qps(qc);
            pvkGetPhysicalDeviceQueueFamilyProperties(pd, &qc, qps.data());
            for (std::uint32_t qi = 0; qi < qc; ++qi) {
                const VkQueueFlags reqFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
                if ((qps[qi].queueFlags & reqFlags) != reqFlags) {
                    continue;
                }
                VkBool32 surfSupport = VK_FALSE;
                if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, qi, surface, &surfSupport) != VK_SUCCESS || surfSupport != VK_TRUE) {
                    continue;
                }
                const int score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 3
                                : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? 2 : 1;
                if (score > bestScore) {
                    bestScore = score;
                    phys = pd;
                    queueFamily = qi;
                }
                break;
            }
        }
        if (!phys) {
            return false;
        }
        pvkGetPhysicalDeviceMemoryProperties(phys, &memProps);

        float prio = 1.f;
        const char* devExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, queueFamily, 1, &prio };
        VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 1, devExts, nullptr };
        if (pvkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) {
            return false;
        }
        pvkGetDeviceQueue(device, queueFamily, 0, &queue);

        if (!initDecodeCommandObjects() || !initPresentObjects() || !recreateSwapchain()) {
            return false;
        }

        outComputeReady = initComputePipeline();
        return true;
    }

    bool initPresentObjects()
    {
        VkDescriptorSetLayoutBinding binding {
            0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr
        };
        VkDescriptorSetLayoutCreateInfo dslci {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &binding
        };
        if (pvkCreateDescriptorSetLayout(device, &dslci, nullptr, &presentDsl) != VK_SUCCESS) {
            return false;
        }

        VkPushConstantRange pcr { VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) * 4 };
        VkPipelineLayoutCreateInfo plci {
            VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &presentDsl, 1, &pcr
        };
        if (pvkCreatePipelineLayout(device, &plci, nullptr, &presentPlLayout) != VK_SUCCESS) {
            return false;
        }

        auto makeSampler = [&](VkFilter filter, VkSamplerMipmapMode mipMode, VkSampler& out) -> bool {
            VkSamplerCreateInfo sci {
                VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0,
                filter, filter, mipMode,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                0.0f, VK_FALSE, 1.0f, VK_FALSE, VK_COMPARE_OP_NEVER,
                0.0f, 0.0f, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_FALSE
            };
            return pvkCreateSampler(device, &sci, nullptr, &out) == VK_SUCCESS;
        };
        if (!makeSampler(VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST, samplerNearest) ||
            !makeSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR, samplerLinear)) {
            return false;
        }

        const std::uint32_t totalSets = static_cast<std::uint32_t>(kMaxFramesInFlight * (1 + Overlay::OverlayMax));
        VkDescriptorPoolSize psz { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, totalSets };
        VkDescriptorPoolCreateInfo dpci {
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, totalSets, 1, &psz
        };
        if (pvkCreateDescriptorPool(device, &dpci, nullptr, &presentDescPool) != VK_SUCCESS) {
            return false;
        }
        std::vector<VkDescriptorSetLayout> layouts(totalSets, presentDsl);
        std::vector<VkDescriptorSet> sets(totalSets, VK_NULL_HANDLE);
        VkDescriptorSetAllocateInfo dsai {
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, presentDescPool, totalSets, layouts.data()
        };
        if (pvkAllocateDescriptorSets(device, &dsai, sets.data()) != VK_SUCCESS) {
            return false;
        }
        std::size_t idx = 0;
        for (int f = 0; f < kMaxFramesInFlight; ++f) {
            renderVideoDescSets[f] = sets[idx++];
            for (int o = 0; o < Overlay::OverlayMax; ++o) {
                renderOverlayDescSets[f][o] = sets[idx++];
            }
        }

        VkCommandPoolCreateInfo cpci {
            VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, queueFamily
        };
        if (pvkCreateCommandPool(device, &cpci, nullptr, &renderCmdPool) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo cbai {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, renderCmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            static_cast<std::uint32_t>(kMaxFramesInFlight)
        };
        if (pvkAllocateCommandBuffers(device, &cbai, renderCmdBufs.data()) != VK_SUCCESS) {
            return false;
        }

        VkSemaphoreCreateInfo sci { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0 };
        VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT };
        for (int i = 0; i < kMaxFramesInFlight; ++i) {
            if (pvkCreateSemaphore(device, &sci, nullptr, &imageAvailableSemaphores[i]) != VK_SUCCESS ||
                pvkCreateFence(device, &fci, nullptr, &inFlightFences[i]) != VK_SUCCESS) {
                return false;
            }
        }
        return true;
    }

    void destroyPresentPipelines()
    {
        if (presentPipelineOpaque && pvkDestroyPipeline) {
            pvkDestroyPipeline(device, presentPipelineOpaque, nullptr);
            presentPipelineOpaque = VK_NULL_HANDLE;
        }
        if (presentPipelineAlpha && pvkDestroyPipeline) {
            pvkDestroyPipeline(device, presentPipelineAlpha, nullptr);
            presentPipelineAlpha = VK_NULL_HANDLE;
        }
    }

    bool createPresentRenderPassAndPipelines(VkFormat fmt)
    {
        destroyPresentPipelines();
        if (renderPass && pvkDestroyRenderPass) {
            pvkDestroyRenderPass(device, renderPass, nullptr);
            renderPass = VK_NULL_HANDLE;
        }

        VkAttachmentDescription colorAtt {};
        colorAtt.format = fmt;
        colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
        colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        colorAtt.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentReference colorRef { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription subpass {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;

        VkSubpassDependency dep {};
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.dstSubpass = 0;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.srcAccessMask = 0;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        VkRenderPassCreateInfo rpci {
            VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &colorAtt, 1, &subpass, 1, &dep
        };
        if (pvkCreateRenderPass(device, &rpci, nullptr, &renderPass) != VK_SUCCESS) {
            return false;
        }

        VkShaderModuleCreateInfo vsmci {
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4u, vertSpv.data()
        };
        VkShaderModuleCreateInfo fsmci {
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4u, fragSpv.data()
        };
        VkShaderModule vmod = VK_NULL_HANDLE;
        VkShaderModule fmod = VK_NULL_HANDLE;
        if (pvkCreateShaderModule(device, &vsmci, nullptr, &vmod) != VK_SUCCESS ||
            pvkCreateShaderModule(device, &fsmci, nullptr, &fmod) != VK_SUCCESS) {
            if (vmod) pvkDestroyShaderModule(device, vmod, nullptr);
            if (fmod) pvkDestroyShaderModule(device, fmod, nullptr);
            return false;
        }

        VkPipelineShaderStageCreateInfo stages[2] {};
        stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vmod, "main", nullptr };
        stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fmod, "main", nullptr };

        VkPipelineVertexInputStateCreateInfo vi { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr };
        VkPipelineInputAssemblyStateCreateInfo ia { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE };
        VkPipelineViewportStateCreateInfo vp { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr };

        VkPipelineRasterizationStateCreateInfo rs {};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms {};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        const VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dyn { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates };

        auto buildPipe = [&](bool blend, VkPipeline& out) -> bool {
            VkPipelineColorBlendAttachmentState att {};
            att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            if (blend) {
                att.blendEnable = VK_TRUE;
                att.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                att.colorBlendOp = VK_BLEND_OP_ADD;
                att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                att.alphaBlendOp = VK_BLEND_OP_ADD;
            }
            VkPipelineColorBlendStateCreateInfo cb {};
            cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cb.attachmentCount = 1;
            cb.pAttachments = &att;

            VkGraphicsPipelineCreateInfo gpci {};
            gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            gpci.stageCount = 2;
            gpci.pStages = stages;
            gpci.pVertexInputState = &vi;
            gpci.pInputAssemblyState = &ia;
            gpci.pViewportState = &vp;
            gpci.pRasterizationState = &rs;
            gpci.pMultisampleState = &ms;
            gpci.pColorBlendState = &cb;
            gpci.pDynamicState = &dyn;
            gpci.layout = presentPlLayout;
            gpci.renderPass = renderPass;
            gpci.subpass = 0;

            return pvkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &out) == VK_SUCCESS;
        };

        const bool ok = buildPipe(false, presentPipelineOpaque) && buildPipe(true, presentPipelineAlpha);
        pvkDestroyShaderModule(device, vmod, nullptr);
        pvkDestroyShaderModule(device, fmod, nullptr);
        return ok;
    }

    void destroySwapchainObjects()
    {
        for (auto s : renderFinishedSemaphores) {
            if (s && pvkDestroySemaphore) pvkDestroySemaphore(device, s, nullptr);
        }
        renderFinishedSemaphores.clear();
        for (auto fb : swapchainFramebuffers) {
            if (fb && pvkDestroyFramebuffer) pvkDestroyFramebuffer(device, fb, nullptr);
        }
        swapchainFramebuffers.clear();
        for (auto iv : swapchainImageViews) {
            if (iv && pvkDestroyImageView) pvkDestroyImageView(device, iv, nullptr);
        }
        swapchainImageViews.clear();
        swapchainImages.clear();
        if (swapchain && pvkDestroySwapchainKHR) {
            pvkDestroySwapchainKHR(device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
    }

    VkSurfaceFormatKHR chooseSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats) const
    {
        if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
            return { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        }
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                return f;
            }
        }
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM) {
                return f;
            }
        }
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_A8B8G8R8_UNORM_PACK32) {
                return f;
            }
        }
        return formats[0];
    }

    VkPresentModeKHR choosePresentMode(const std::vector<VkPresentModeKHR>& modes) const
    {
        if (enableVsync) {
            return VK_PRESENT_MODE_FIFO_KHR;
        }
        auto hasMode = [&](VkPresentModeKHR target) {
            return std::find(modes.begin(), modes.end(), target) != modes.end();
        };
        if (hasMode(VK_PRESENT_MODE_MAILBOX_KHR)) {
            return VK_PRESENT_MODE_MAILBOX_KHR;
        }
        if (hasMode(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            return VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        return VK_PRESENT_MODE_FIFO_KHR;
    }

    bool recreateSwapchain()
    {
        VkSurfaceCapabilitiesKHR caps {};
        if (pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps) != VK_SUCCESS) {
            return false;
        }

        VkExtent2D extent {};
        if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.height != UINT32_MAX) {
            extent = caps.currentExtent;
        } else {
            int dw = 0, dh = 0;
            SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
            if (dw <= 0 || dh <= 0) {
                return false;
            }
            extent.width = std::clamp(static_cast<std::uint32_t>(dw), caps.minImageExtent.width, caps.maxImageExtent.width);
            extent.height = std::clamp(static_cast<std::uint32_t>(dh), caps.minImageExtent.height, caps.maxImageExtent.height);
        }
        if (extent.width == 0 || extent.height == 0) {
            return false;
        }

        std::uint32_t fmtCount = 0;
        pvkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmtCount, nullptr);
        if (fmtCount == 0) {
            return false;
        }
        std::vector<VkSurfaceFormatKHR> formats(fmtCount);
        pvkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &fmtCount, formats.data());

        std::uint32_t pmCount = 0;
        pvkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmCount, nullptr);
        if (pmCount == 0) {
            return false;
        }
        std::vector<VkPresentModeKHR> modes(pmCount);
        pvkGetPhysicalDeviceSurfacePresentModesKHR(phys, surface, &pmCount, modes.data());

        const VkSurfaceFormatKHR surfFmt = chooseSurfaceFormat(formats);
        const VkPresentModeKHR presMode = choosePresentMode(modes);

        std::uint32_t imgCount = std::max(caps.minImageCount + 1u, 2u);
        if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) {
            imgCount = caps.maxImageCount;
        }

        VkCompositeAlphaFlagBitsKHR compAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        const VkCompositeAlphaFlagBitsKHR alphaCandidates[4] = {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        };
        for (auto cand : alphaCandidates) {
            if (caps.supportedCompositeAlpha & cand) {
                compAlpha = cand;
                break;
            }
        }

        {
            QMutexLocker qlk(&queueMutex);
            pvkDeviceWaitIdle(device);
        }

        if (renderPass == VK_NULL_HANDLE || swapchainFormat != surfFmt.format) {
            if (!createPresentRenderPassAndPipelines(surfFmt.format)) {
                return false;
            }
        }

        for (auto s : renderFinishedSemaphores) {
            if (s && pvkDestroySemaphore) pvkDestroySemaphore(device, s, nullptr);
        }
        renderFinishedSemaphores.clear();
        for (auto fb : swapchainFramebuffers) {
            if (fb && pvkDestroyFramebuffer) pvkDestroyFramebuffer(device, fb, nullptr);
        }
        swapchainFramebuffers.clear();
        for (auto iv : swapchainImageViews) {
            if (iv && pvkDestroyImageView) pvkDestroyImageView(device, iv, nullptr);
        }
        swapchainImageViews.clear();
        swapchainImages.clear();

        VkSwapchainKHR oldSwap = swapchain;
        VkSwapchainCreateInfoKHR sci {};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = surface;
        sci.minImageCount = imgCount;
        sci.imageFormat = surfFmt.format;
        sci.imageColorSpace = surfFmt.colorSpace;
        sci.imageExtent = extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                             ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                             : caps.currentTransform;
        sci.compositeAlpha = compAlpha;
        sci.presentMode = presMode;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = oldSwap;

        VkSwapchainKHR newSwap = VK_NULL_HANDLE;
        const VkResult cres = pvkCreateSwapchainKHR(device, &sci, nullptr, &newSwap);
        if (oldSwap != VK_NULL_HANDLE) {
            pvkDestroySwapchainKHR(device, oldSwap, nullptr);
        }
        if (cres != VK_SUCCESS || newSwap == VK_NULL_HANDLE) {
            swapchain = VK_NULL_HANDLE;
            return false;
        }
        swapchain = newSwap;
        swapchainFormat = surfFmt.format;
        swapchainColorSpace = surfFmt.colorSpace;
        swapchainExtent = extent;

        std::uint32_t actualCount = 0;
        pvkGetSwapchainImagesKHR(device, swapchain, &actualCount, nullptr);
        if (actualCount == 0) {
            return false;
        }
        swapchainImages.resize(actualCount);
        pvkGetSwapchainImagesKHR(device, swapchain, &actualCount, swapchainImages.data());

        swapchainImageViews.resize(actualCount, VK_NULL_HANDLE);
        swapchainFramebuffers.resize(actualCount, VK_NULL_HANDLE);
        renderFinishedSemaphores.resize(actualCount, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo semCi { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0 };

        for (std::uint32_t i = 0; i < actualCount; ++i) {
            VkImageViewCreateInfo ivci {};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = swapchainImages[i];
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = swapchainFormat;
            ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            if (pvkCreateImageView(device, &ivci, nullptr, &swapchainImageViews[i]) != VK_SUCCESS) {
                return false;
            }
            VkFramebufferCreateInfo fbci {
                VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, renderPass,
                1, &swapchainImageViews[i], extent.width, extent.height, 1
            };
            if (pvkCreateFramebuffer(device, &fbci, nullptr, &swapchainFramebuffers[i]) != VK_SUCCESS) {
                return false;
            }
            if (pvkCreateSemaphore(device, &semCi, nullptr, &renderFinishedSemaphores[i]) != VK_SUCCESS) {
                return false;
            }
        }

        swapchainDirty = false;
        return true;
    }
#endif // SDS_HAS_SDL_VULKAN

    std::uint32_t findMemoryType(std::uint32_t typeBits, VkMemoryPropertyFlags want) const
    {
        for (std::uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                return i;
            }
        }
        return UINT32_MAX;
    }

    bool createBuf(std::size_t sz, VkBufferUsageFlags usage, HostBuf& out)
    {
        destroyBuf(out);
        VkBufferCreateInfo ci {
            VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr
        };
        if (pvkCreateBuffer(device, &ci, nullptr, &out.buf) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr {};
        pvkGetBufferMemoryRequirements(device, out.buf, &mr);
        std::uint32_t mid = findMemoryType(mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (mid == UINT32_MAX) {
            mid = findMemoryType(mr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        }
        if (mid == UINT32_MAX) {
            destroyBuf(out);
            return false;
        }
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mid };
        if (pvkAllocateMemory(device, &ai, nullptr, &out.mem) != VK_SUCCESS) {
            destroyBuf(out);
            return false;
        }
        if (pvkBindBufferMemory(device, out.buf, out.mem, 0) != VK_SUCCESS ||
            pvkMapMemory(device, out.mem, 0, sz, 0, &out.mapped) != VK_SUCCESS) {
            destroyBuf(out);
            return false;
        }
        out.size = sz;
        return out.mapped != nullptr;
    }

    void destroyBuf(HostBuf& b)
    {
        if (b.mapped) {
            pvkUnmapMemory(device, b.mem);
            b.mapped = nullptr;
        }
        if (b.buf) {
            pvkDestroyBuffer(device, b.buf, nullptr);
            b.buf = VK_NULL_HANDLE;
        }
        if (b.mem) {
            pvkFreeMemory(device, b.mem, nullptr);
            b.mem = VK_NULL_HANDLE;
        }
        b.size = 0;
    }

    void destroyImage(VkImage& img, VkImageView& view, VkDeviceMemory& mem)
    {
        if (view && pvkDestroyImageView) {
            pvkDestroyImageView(device, view, nullptr);
            view = VK_NULL_HANDLE;
        }
        if (img && pvkDestroyImage) {
            pvkDestroyImage(device, img, nullptr);
            img = VK_NULL_HANDLE;
        }
        if (mem && pvkFreeMemory) {
            pvkFreeMemory(device, mem, nullptr);
            mem = VK_NULL_HANDLE;
        }
    }

    bool ensureImage(int w, int h, VkImage& img, VkImageView& view, VkDeviceMemory& mem, int& curImgW, int& curImgH)
    {
        if (img != VK_NULL_HANDLE && view != VK_NULL_HANDLE && curImgW == w && curImgH == h) {
            return true;
        }
        destroyImage(img, view, mem);
        curImgW = 0;
        curImgH = 0;
        if (w <= 0 || h <= 0) {
            return false;
        }

        VkImageCreateInfo ici {};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_B8G8R8A8_UNORM;
        ici.extent = { static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (pvkCreateImage(device, &ici, nullptr, &img) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr {};
        pvkGetImageMemoryRequirements(device, img, &mr);
        std::uint32_t mid = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mid == UINT32_MAX) {
            mid = findMemoryType(mr.memoryTypeBits, 0);
        }
        if (mid == UINT32_MAX) {
            destroyImage(img, view, mem);
            return false;
        }
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mid };
        if (pvkAllocateMemory(device, &ai, nullptr, &mem) != VK_SUCCESS ||
            pvkBindImageMemory(device, img, mem, 0) != VK_SUCCESS) {
            destroyImage(img, view, mem);
            return false;
        }

        VkImageViewCreateInfo ivci {};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_B8G8R8A8_UNORM;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (pvkCreateImageView(device, &ivci, nullptr, &view) != VK_SUCCESS) {
            destroyImage(img, view, mem);
            return false;
        }

        curImgW = w;
        curImgH = h;
        return true;
    }

    void updateComputeDesc()
    {
        HostBuf* all[6] = { &packetBuf, &descBuf, &prevBuf, &currBuf, &rowCrcBuf, &crcTableBuf };
        VkDescriptorBufferInfo bi[6] {};
        VkWriteDescriptorSet ws[6] {};
        for (int i = 0; i < 6; ++i) {
            bi[i] = { all[i]->buf, 0, all[i]->size };
            ws[i] = {
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, computeDescSet, static_cast<std::uint32_t>(i), 0, 1,
                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi[i], nullptr
            };
        }
        pvkUpdateDescriptorSets(device, 6, ws, 0, nullptr);
    }

    void updatePresentDesc(VkDescriptorSet set, VkImageView view, VkSampler samp)
    {
        VkDescriptorImageInfo ii { samp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet ws {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, nullptr, nullptr
        };
        pvkUpdateDescriptorSets(device, 1, &ws, 0, nullptr);
    }

    void cmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer srcBuf, VkImage dstImg, int w, int h)
    {
        VkImageMemoryBarrier toDst {
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            dstImg, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        };
        pvkCmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, nullptr, 0, nullptr, 1, &toDst);

        VkBufferImageCopy region {};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;
        region.bufferImageHeight = 0;
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageOffset = { 0, 0, 0 };
        region.imageExtent = { static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1 };
        pvkCmdCopyBufferToImage(cmd, srcBuf, dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier toRead {
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            dstImg, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
        };
        pvkCmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr, 1, &toRead);
    }

    int acquireWriteVideoSlot()
    {
        QMutexLocker lock(&videoMutex);
        for (int i = 0; i < kVideoSlotCount; ++i) {
            if (i != latestVideoIdx && i != inFlightVideoIdx[0] && i != inFlightVideoIdx[1]) {
                return i;
            }
        }
        return -1;
    }

    bool decode(const std::uint8_t* packet,
                std::size_t len,
                const sds::lossless::frame_header_t& hdr,
                bool verifyHash,
                bool copyToSwapchainSlot,
                bool& outHashOk,
                std::uint64_t& outHashUs)
    {
        sds::lossless::parsed_frame_t parsed;
        if (!sds::lossless::parse_frame_packet(packet, len, parsed)) {
            return false;
        }
        const bool isKey = (hdr.flags & sds::lossless::FLAG_KEYFRAME) != 0;
        const int w = hdr.width;
        const int h = hdr.height;
        if (!isKey && (!hasPrev || w != curW || h != curH)) {
            return false;
        }

        const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        if (isKey && (parsed.header.copy_rect_count != 0 || parsed.header.dirty_tile_count != totalTiles)) {
            return false;
        }

        std::vector<sds::lossless::gpu_tile_desc_t> descs;
        if (!sds::lossless::build_dirty_tile_descs(parsed, packet, descs)) {
            return false;
        }
        if (isKey) {
            for (const auto& d : descs) {
                if (d.mode == static_cast<std::uint32_t>(sds::lossless::tile_mode_e::ycocgr_temporal_rice)) {
                    return false;
                }
            }
        }

        const std::size_t frameBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        const std::size_t pktAlign = (len + 15u) & ~std::size_t(15u);
        const std::size_t descBytes = std::max<std::size_t>(descs.size(), 1) * 32u;
        const std::size_t rowBytes = static_cast<std::size_t>(h) * sizeof(std::uint32_t);
        const VkBufferUsageFlags frameBufUsage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | (copyToSwapchainSlot ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0);

        bool rebind = false;
        if (frameBytes > currBuf.size) {
            if (!createBuf(frameBytes, frameBufUsage, prevBuf) ||
                !createBuf(frameBytes, frameBufUsage, currBuf)) {
                return false;
            }
            rebind = true;
        }
        if (pktAlign > packetBuf.size) {
            if (!createBuf(pktAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, packetBuf)) {
                return false;
            }
            rebind = true;
        }
        if (descBytes > descBuf.size) {
            if (!createBuf(descBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, descBuf)) {
                return false;
            }
            rebind = true;
        }
        if (rowBytes > rowCrcBuf.size) {
            if (!createBuf(rowBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, rowCrcBuf)) {
                return false;
            }
            rebind = true;
        }
        if (rebind) {
            updateComputeDesc();
        }

        int writeIdx = -1;
        if (copyToSwapchainSlot) {
            writeIdx = acquireWriteVideoSlot();
            if (writeIdx < 0) {
                return false;
            }
            auto& slot = videoSlots[writeIdx];
            if (!ensureImage(w, h, slot.image, slot.view, slot.mem, slot.w, slot.h)) {
                return false;
            }
        }

        std::memcpy(packetBuf.mapped, packet, len);
        if (!descs.empty()) {
            std::memcpy(descBuf.mapped, descs.data(), descs.size() * sizeof(sds::lossless::gpu_tile_desc_t));
        }

        Push pc {};
        pc.width = hdr.width;
        pc.height = hdr.height;
        pc.copy_rect_count = static_cast<std::uint32_t>(std::min<std::size_t>(parsed.copy_rects.size(), sds::lossless::MAX_COPY_RECTS));
        pc.dirty_tile_count = static_cast<std::uint32_t>(descs.size());
        for (std::uint32_t i = 0; i < pc.copy_rect_count; ++i) {
            const auto& r = parsed.copy_rects[i];
            pc.rects[i][0] = static_cast<std::uint32_t>(r.src_x) | (static_cast<std::uint32_t>(r.src_y) << 16);
            pc.rects[i][1] = static_cast<std::uint32_t>(r.dst_x) | (static_cast<std::uint32_t>(r.dst_y) << 16);
            pc.rects[i][2] = static_cast<std::uint32_t>(r.w) | (static_cast<std::uint32_t>(r.h) << 16);
        }

        pvkResetCommandBuffer(decodeCmdBuf, 0);
        VkCommandBufferBeginInfo cbi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        pvkBeginCommandBuffer(decodeCmdBuf, &cbi);
        pvkCmdBindPipeline(decodeCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);
        pvkCmdBindDescriptorSets(decodeCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, computePlLayout, 0, 1, &computeDescSet, 0, nullptr);
        if (!isKey) {
            pc.stage = 0;
            pvkCmdPushConstants(decodeCmdBuf, computePlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            pvkCmdDispatch(decodeCmdBuf, static_cast<std::uint32_t>(h), 1, 1);
            VkMemoryBarrier bar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
            pvkCmdPipelineBarrier(decodeCmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &bar, 0, nullptr, 0, nullptr);
        }
        if (!descs.empty()) {
            pc.stage = 1;
            pvkCmdPushConstants(decodeCmdBuf, computePlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            const std::uint32_t gx = static_cast<std::uint32_t>(std::min<std::size_t>(descs.size(), 256u));
            const std::uint32_t gy = static_cast<std::uint32_t>((descs.size() + 255u) / 256u);
            pvkCmdDispatch(decodeCmdBuf, gx, gy, 1);
            VkMemoryBarrier bar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT };
            pvkCmdPipelineBarrier(decodeCmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &bar, 0, nullptr, 0, nullptr);
        }
        if (verifyHash && hdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            pc.stage = 2;
            pvkCmdPushConstants(decodeCmdBuf, computePlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            pvkCmdDispatch(decodeCmdBuf, (static_cast<std::uint32_t>(h) + 31u) / 32u, 1, 1);
        }

        if (copyToSwapchainSlot && writeIdx >= 0) {
            VkMemoryBarrier endBar {
                VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT
            };
            pvkCmdPipelineBarrier(decodeCmdBuf,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                  0, 1, &endBar, 0, nullptr, 0, nullptr);
            cmdCopyBufferToImage(decodeCmdBuf, currBuf.buf, videoSlots[writeIdx].image, w, h);
        } else {
            VkMemoryBarrier endBar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
            pvkCmdPipelineBarrier(decodeCmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &endBar, 0, nullptr, 0, nullptr);
        }
        pvkEndCommandBuffer(decodeCmdBuf);

        {
            QMutexLocker qlk(&queueMutex);
            pvkResetFences(device, 1, &decodeFence);
            VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &decodeCmdBuf, 0, nullptr };
            if (pvkQueueSubmit(queue, 1, &si, decodeFence) != VK_SUCCESS) {
                return false;
            }
        }
        if (pvkWaitForFences(device, 1, &decodeFence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            return false;
        }

        QElapsedTimer htimer;
        htimer.start();
        outHashOk = true;
        if (verifyHash && hdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            const auto* rowCrcs = static_cast<const std::uint32_t*>(rowCrcBuf.mapped);
            const std::uint32_t combined = sds::lossless::crc32c_combine_rows(
                rowCrcs, static_cast<std::size_t>(h), static_cast<std::uint64_t>(w) * 3ULL);
            const std::uint32_t expected =
                static_cast<std::uint32_t>(hdr.frame_hash[0]) |
                (static_cast<std::uint32_t>(hdr.frame_hash[1]) << 8) |
                (static_cast<std::uint32_t>(hdr.frame_hash[2]) << 16) |
                (static_cast<std::uint32_t>(hdr.frame_hash[3]) << 24);
            outHashOk = (combined == expected);
        } else if (verifyHash && hdr.hash_algo == sds::lossless::hash_algo_e::blake3) {
            const auto b3 = sds::lossless::blake3_rgb24_from_bgra(
                static_cast<const std::uint8_t*>(currBuf.mapped), w * 4, w, h);
            outHashOk = (b3 == hdr.frame_hash);
        }
        outHashUs = static_cast<std::uint64_t>(htimer.nsecsElapsed() / 1000);

        curW = w;
        curH = h;
        hasPrev = true;
        std::swap(prevBuf, currBuf);
        updateComputeDesc();

        if (copyToSwapchainSlot && writeIdx >= 0) {
            QMutexLocker vlk(&videoMutex);
            latestVideoIdx = writeIdx;
        }
        return true;
    }

    bool uploadCpuFrameToSlot(const std::uint8_t* bgra, int stride, int w, int h)
    {
        if (!bgra || w <= 0 || h <= 0 || stride < w * 4) {
            return false;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(w) * 4u;
        const std::size_t frameBytes = rowBytes * static_cast<std::size_t>(h);
        if (frameBytes > cpuUploadBuf.size) {
            if (!createBuf(frameBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, cpuUploadBuf)) {
                return false;
            }
        }
        const int writeIdx = acquireWriteVideoSlot();
        if (writeIdx < 0) {
            return false;
        }
        auto& slot = videoSlots[writeIdx];
        if (!ensureImage(w, h, slot.image, slot.view, slot.mem, slot.w, slot.h)) {
            return false;
        }

        if (stride == static_cast<int>(rowBytes)) {
            std::memcpy(cpuUploadBuf.mapped, bgra, frameBytes);
        } else {
            auto* dst = static_cast<std::uint8_t*>(cpuUploadBuf.mapped);
            for (int y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<std::size_t>(y) * rowBytes,
                            bgra + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride),
                            rowBytes);
            }
        }

        pvkResetCommandBuffer(decodeCmdBuf, 0);
        VkCommandBufferBeginInfo cbi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        pvkBeginCommandBuffer(decodeCmdBuf, &cbi);
        cmdCopyBufferToImage(decodeCmdBuf, cpuUploadBuf.buf, slot.image, w, h);
        pvkEndCommandBuffer(decodeCmdBuf);

        {
            QMutexLocker qlk(&queueMutex);
            pvkResetFences(device, 1, &decodeFence);
            VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &decodeCmdBuf, 0, nullptr };
            if (pvkQueueSubmit(queue, 1, &si, decodeFence) != VK_SUCCESS) {
                return false;
            }
        }
        if (pvkWaitForFences(device, 1, &decodeFence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            return false;
        }

        QMutexLocker vlk(&videoMutex);
        latestVideoIdx = writeIdx;
        return true;
    }

#if SDS_HAS_SDL_VULKAN
    void waitOtherRenderSlotsIdle(int currentSlot)
    {
        for (int i = 0; i < kMaxFramesInFlight; ++i) {
            if (i != currentSlot && inFlightFences[i] != VK_NULL_HANDLE) {
                pvkWaitForFences(device, 1, &inFlightFences[i], VK_TRUE, UINT64_MAX);
                QMutexLocker vlk(&videoMutex);
                inFlightVideoIdx[i] = -1;
            }
        }
    }

    void updateOverlaysMainThread(Overlay::OverlayManager* overlayManager,
                                  std::atomic<bool>* dirtyFlags,
                                  int currentSlot)
    {
        bool waitedOtherSlots = false;
        for (int i = 0; i < Overlay::OverlayMax; ++i) {
            const auto type = static_cast<Overlay::OverlayType>(i);
            if (!dirtyFlags[i].exchange(false, std::memory_order_acq_rel)) {
                continue;
            }
            auto& ov = overlaySlots[i];
            if (!overlayManager || !overlayManager->isOverlayEnabled(type)) {
                if (ov.image != VK_NULL_HANDLE) {
                    if (!waitedOtherSlots) {
                        waitOtherRenderSlotsIdle(currentSlot);
                        waitedOtherSlots = true;
                    }
                    destroyImage(ov.image, ov.view, ov.mem);
                    ov.w = ov.h = 0;
                    ov.uploadPending = false;
                }
                continue;
            }
            SDL_Surface* surf = overlayManager->getUpdatedOverlaySurface(type);
            if (!surf) {
                continue;
            }
            if (surf->w <= 0 || surf->h <= 0) {
                SDL_FreeSurface(surf);
                continue;
            }
            if (surf->format && surf->format->format != SDL_PIXELFORMAT_BGRA32) {
                SDL_Surface* conv = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_BGRA32, 0);
                SDL_FreeSurface(surf);
                surf = conv;
                if (!surf) {
                    continue;
                }
            }

            const std::size_t rowBytes = static_cast<std::size_t>(surf->w) * 4u;
            const std::size_t totalBytes = rowBytes * static_cast<std::size_t>(surf->h);
            if (!waitedOtherSlots) {
                waitOtherRenderSlotsIdle(currentSlot);
                waitedOtherSlots = true;
            }
            if (totalBytes > ov.staging.size) {
                if (!createBuf(totalBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, ov.staging)) {
                    SDL_FreeSurface(surf);
                    continue;
                }
            }
            if (!ensureImage(surf->w, surf->h, ov.image, ov.view, ov.mem, ov.w, ov.h)) {
                SDL_FreeSurface(surf);
                continue;
            }

            if (SDL_MUSTLOCK(surf)) {
                SDL_LockSurface(surf);
            }
            const auto* src = static_cast<const std::uint8_t*>(surf->pixels);
            auto* dst = static_cast<std::uint8_t*>(ov.staging.mapped);
            if (surf->pitch == static_cast<int>(rowBytes)) {
                std::memcpy(dst, src, totalBytes);
            } else {
                for (int y = 0; y < surf->h; ++y) {
                    std::memcpy(dst + static_cast<std::size_t>(y) * rowBytes,
                                src + static_cast<std::size_t>(y) * static_cast<std::size_t>(surf->pitch),
                                rowBytes);
                }
            }
            if (SDL_MUSTLOCK(surf)) {
                SDL_UnlockSurface(surf);
            }
            SDL_FreeSurface(surf);
            ov.uploadPending = true;
        }
    }

    void renderFrame(Overlay::OverlayManager* overlayManager, std::atomic<bool>* dirtyFlags)
    {
        if (!window) {
            return;
        }
        int dw = 0, dh = 0;
        SDL_Vulkan_GetDrawableSize(window, &dw, &dh);
        if (dw <= 0 || dh <= 0) {
            return;
        }
        if (swapchain == VK_NULL_HANDLE || swapchainDirty ||
            dw != static_cast<int>(swapchainExtent.width) ||
            dh != static_cast<int>(swapchainExtent.height)) {
            if (!recreateSwapchain()) {
                return;
            }
        }
        if (swapchainExtent.width == 0 || swapchainExtent.height == 0) {
            return;
        }

        const int slot = frameSlot;
        if (pvkWaitForFences(device, 1, &inFlightFences[slot], VK_TRUE, UINT64_MAX) != VK_SUCCESS) {
            return;
        }
        {
            QMutexLocker vlk(&videoMutex);
            inFlightVideoIdx[slot] = -1;
        }

        updateOverlaysMainThread(overlayManager, dirtyFlags, slot);

        std::uint32_t imageIndex = 0;
        VkResult acq = pvkAcquireNextImageKHR(
            device, swapchain, UINT64_MAX, imageAvailableSemaphores[slot], VK_NULL_HANDLE, &imageIndex);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            swapchainDirty = true;
            if (!recreateSwapchain()) {
                return;
            }
            acq = pvkAcquireNextImageKHR(
                device, swapchain, UINT64_MAX, imageAvailableSemaphores[slot], VK_NULL_HANDLE, &imageIndex);
        }
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            swapchainDirty = true;
            return;
        }

        int rIdx = -1;
        int vw = 0, vh = 0;
        VkImageView videoView = VK_NULL_HANDLE;
        {
            QMutexLocker vlk(&videoMutex);
            rIdx = latestVideoIdx;
            if (rIdx >= 0 && videoSlots[rIdx].view != VK_NULL_HANDLE) {
                inFlightVideoIdx[slot] = rIdx;
                vw = videoSlots[rIdx].w;
                vh = videoSlots[rIdx].h;
                videoView = videoSlots[rIdx].view;
            }
        }

        const int outW = static_cast<int>(swapchainExtent.width);
        const int outH = static_cast<int>(swapchainExtent.height);
        float videoRectNdc[4] {};
        bool drawVideo = false;
        if (videoView != VK_NULL_HANDLE && vw > 0 && vh > 0 && outW > 0 && outH > 0) {
            SDL_Rect src { 0, 0, vw, vh };
            SDL_Rect dst { 0, 0, outW, outH };
            StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
            videoRectNdc[0] = (2.0f * dst.x) / static_cast<float>(outW) - 1.0f;
            videoRectNdc[1] = (2.0f * dst.y) / static_cast<float>(outH) - 1.0f;
            videoRectNdc[2] = (2.0f * (dst.x + dst.w)) / static_cast<float>(outW) - 1.0f;
            videoRectNdc[3] = (2.0f * (dst.y + dst.h)) / static_cast<float>(outH) - 1.0f;
            const bool exact1to1 = (dst.w == vw && dst.h == vh);
            updatePresentDesc(renderVideoDescSets[slot], videoView, exact1to1 ? samplerNearest : samplerLinear);
            drawVideo = true;
        }

        for (int i = 0; i < Overlay::OverlayMax; ++i) {
            const auto type = static_cast<Overlay::OverlayType>(i);
            if (overlayManager && overlayManager->isOverlayEnabled(type) && overlaySlots[i].view != VK_NULL_HANDLE) {
                updatePresentDesc(renderOverlayDescSets[slot][i], overlaySlots[i].view, samplerNearest);
            }
        }

        VkCommandBuffer cmd = renderCmdBufs[slot];
        pvkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo cbi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        pvkBeginCommandBuffer(cmd, &cbi);

        for (int i = 0; i < Overlay::OverlayMax; ++i) {
            auto& ov = overlaySlots[i];
            if (ov.uploadPending && ov.image != VK_NULL_HANDLE && ov.staging.buf != VK_NULL_HANDLE) {
                cmdCopyBufferToImage(cmd, ov.staging.buf, ov.image, ov.w, ov.h);
                ov.uploadPending = false;
            }
        }

        VkClearValue clearVal {};
        clearVal.color.float32[0] = 0.0f;
        clearVal.color.float32[1] = 0.0f;
        clearVal.color.float32[2] = 0.0f;
        clearVal.color.float32[3] = 1.0f;

        VkRenderPassBeginInfo rpbi {
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr,
            renderPass, swapchainFramebuffers[imageIndex],
            { {0, 0}, swapchainExtent }, 1, &clearVal
        };
        pvkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp { 0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f };
        VkRect2D scissor { {0, 0}, swapchainExtent };
        pvkCmdSetViewport(cmd, 0, 1, &vp);
        pvkCmdSetScissor(cmd, 0, 1, &scissor);

        if (drawVideo) {
            pvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPipelineOpaque);
            pvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPlLayout, 0, 1, &renderVideoDescSets[slot], 0, nullptr);
            pvkCmdPushConstants(cmd, presentPlLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(videoRectNdc), videoRectNdc);
            pvkCmdDraw(cmd, 4, 1, 0, 0);
        }

        for (int i = 0; i < Overlay::OverlayMax; ++i) {
            const auto type = static_cast<Overlay::OverlayType>(i);
            const auto& ov = overlaySlots[i];
            if (overlayManager && overlayManager->isOverlayEnabled(type) && ov.view != VK_NULL_HANDLE && ov.w > 0 && ov.h > 0) {
                const SDL_Rect r = (type == Overlay::OverlayStatusUpdate)
                    ? SDL_Rect { outW - ov.w - 10, outH - ov.h - 10, ov.w, ov.h }
                    : SDL_Rect { 10, 10, ov.w, ov.h };
                const float ovRectNdc[4] = {
                    (2.0f * r.x) / static_cast<float>(outW) - 1.0f,
                    (2.0f * r.y) / static_cast<float>(outH) - 1.0f,
                    (2.0f * (r.x + r.w)) / static_cast<float>(outW) - 1.0f,
                    (2.0f * (r.y + r.h)) / static_cast<float>(outH) - 1.0f,
                };
                pvkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPipelineAlpha);
                pvkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPlLayout, 0, 1, &renderOverlayDescSets[slot][i], 0, nullptr);
                pvkCmdPushConstants(cmd, presentPlLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(ovRectNdc), ovRectNdc);
                pvkCmdDraw(cmd, 4, 1, 0, 0);
            }
        }

        pvkCmdEndRenderPass(cmd);
        pvkEndCommandBuffer(cmd);

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &imageAvailableSemaphores[slot];
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &renderFinishedSemaphores[imageIndex];

        VkResult subRes = VK_SUCCESS;
        VkResult presRes = VK_SUCCESS;
        {
            QMutexLocker qlk(&queueMutex);
            pvkResetFences(device, 1, &inFlightFences[slot]);
            subRes = pvkQueueSubmit(queue, 1, &si, inFlightFences[slot]);
            if (subRes == VK_SUCCESS) {
                VkPresentInfoKHR pi {};
                pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &renderFinishedSemaphores[imageIndex];
                pi.swapchainCount = 1;
                pi.pSwapchains = &swapchain;
                pi.pImageIndices = &imageIndex;
                presRes = pvkQueuePresentKHR(queue, &pi);
            }
        }

        if (subRes != VK_SUCCESS) {
            {
                QMutexLocker vlk(&videoMutex);
                inFlightVideoIdx[slot] = -1;
            }
            pvkDestroyFence(device, inFlightFences[slot], nullptr);
            VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT };
            pvkCreateFence(device, &fci, nullptr, &inFlightFences[slot]);
            swapchainDirty = true;
            return;
        }

        if (acq == VK_SUBOPTIMAL_KHR || presRes == VK_ERROR_OUT_OF_DATE_KHR || presRes == VK_SUBOPTIMAL_KHR) {
            swapchainDirty = true;
        }
        frameSlot = (frameSlot + 1) % kMaxFramesInFlight;
    }
#endif // SDS_HAS_SDL_VULKAN
#endif // SDS_HAS_VULKAN_HEADERS
};

LosslessVulkanRenderer::~LosslessVulkanRenderer()
{
    delete m_Impl;
    m_Impl = nullptr;
}

bool LosslessVulkanRenderer::initialize(SDL_Window* window,
                                        int width,
                                        int height,
                                        bool enableVsync,
                                        Overlay::OverlayManager* overlayManager,
                                        bool preferGpuCompute)
{
    m_OverlayManager = overlayManager;
    m_StreamWidth = width;
    m_StreamHeight = height;
    m_CpuDecoder.set_expected_size(width, height);
    m_SwapchainActive = false;
    m_GpuReady = false;
    m_UsingGpuCompute = false;
    for (int i = 0; i < Overlay::OverlayMax; ++i) {
        m_OverlayDirty[i].store(overlayManager != nullptr, std::memory_order_release);
    }

#if SDS_HAS_VULKAN_HEADERS && SDS_HAS_SDL_VULKAN
    m_Impl = new Impl();
    bool computeReady = false;
    if (m_Impl->initSwapchainMode(window, enableVsync, computeReady)) {
        m_SwapchainActive = true;
        m_GpuReady = computeReady;
        m_UsingGpuCompute = preferGpuCompute && m_GpuReady;
        return true;
    }
    delete m_Impl;
    m_Impl = nullptr;
#endif

    // Native Vulkan swapchain failed or unavailable: fall back to SDL presenter + optional Vulkan compute
    if (!m_Presenter.initialize(window, width, height, enableVsync, overlayManager, false)) {
        return false;
    }
#if SDS_HAS_VULKAN_HEADERS
    m_Impl = new Impl();
    m_GpuReady = m_Impl->initComputeOnly();
    if (!m_GpuReady) {
        delete m_Impl;
        m_Impl = nullptr;
    }
#endif
    m_UsingGpuCompute = preferGpuCompute && m_GpuReady;
    return true;
}

void LosslessVulkanRenderer::setStreamSize(int width, int height)
{
    m_StreamWidth = width;
    m_StreamHeight = height;
    m_CpuDecoder.set_expected_size(width, height);
#if SDS_HAS_VULKAN_HEADERS
    if (m_Impl) {
        m_Impl->hasPrev = false;
    }
#endif
    m_Presenter.setStreamSize(width, height);
}

bool LosslessVulkanRenderer::presentPacket(const std::uint8_t* packet,
                                           std::size_t len,
                                           const sds::lossless::frame_header_t& hdr,
                                           bool useGpuCompute,
                                           bool verifyHash,
                                           bool& outHashOk,
                                           std::uint64_t& outDecodeUs,
                                           std::uint64_t& outHashUs)
{
    if (!matchesStreamSize(hdr, m_StreamWidth, m_StreamHeight)) {
        outHashOk = false;
        return false;
    }
#if SDS_HAS_VULKAN_HEADERS
    if (m_SwapchainActive && m_Impl) {
        if (useGpuCompute && m_GpuReady) {
            QElapsedTimer timer;
            timer.start();
            m_UsingGpuCompute = true;
            if (m_Impl->decode(packet, len, hdr, verifyHash, true, outHashOk, outHashUs)) {
                outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
                return true;
            }
        }

        m_UsingGpuCompute = false;
        m_Impl->hasPrev = false;

        QElapsedTimer timer;
        timer.start();
        sds::lossless::decode_stats_t stats {};
        if (!m_CpuDecoder.decode_frame(packet, len, verifyHash, nullptr, &stats)) {
            outHashOk = false;
            outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
            outHashUs = 0;
            return false;
        }
        outHashOk = (!verifyHash || hdr.hash_algo == sds::lossless::hash_algo_e::none) ? true : stats.hash_matched;
        outHashUs = stats.hash_us;

        const bool uploaded = m_Impl->uploadCpuFrameToSlot(
            m_CpuDecoder.current_bgra(), m_CpuDecoder.stride(), m_CpuDecoder.width(), m_CpuDecoder.height());
        outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
        return uploaded;
    }

    if (useGpuCompute && m_GpuReady && m_Impl) {
        QElapsedTimer timer;
        timer.start();
        m_UsingGpuCompute = true;
        if (m_Impl->decode(packet, len, hdr, verifyHash, false, outHashOk, outHashUs)) {
            outDecodeUs = static_cast<std::uint64_t>(timer.nsecsElapsed() / 1000);
            // note: decode swapped prevBuf <-> currBuf; prevBuf holds newly decoded frame
            bool dummyHashOk = true;
            std::uint64_t dummyUs = 0;
            return m_Presenter.presentRawBgra(
                static_cast<const std::uint8_t*>(m_Impl->prevBuf.mapped),
                hdr.width * 4,
                hdr.width,
                hdr.height,
                hdr,
                false,
                dummyHashOk,
                dummyUs);
        }
    }
    if (m_Impl) {
        m_Impl->hasPrev = false;
    }
#else
    (void)useGpuCompute;
#endif
    return m_Presenter.presentPacket(packet, len, hdr, false, verifyHash, outHashOk, outDecodeUs, outHashUs);
}

void LosslessVulkanRenderer::renderOnMainThread()
{
#if SDS_HAS_VULKAN_HEADERS && SDS_HAS_SDL_VULKAN
    if (m_SwapchainActive && m_Impl) {
        m_Impl->renderFrame(m_OverlayManager, m_OverlayDirty);
        return;
    }
#endif
    m_Presenter.renderOnMainThread();
}

bool LosslessVulkanRenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    if (!m_SwapchainActive) {
        return m_Presenter.notifyWindowChanged(info);
    }
#if SDS_HAS_VULKAN_HEADERS && SDS_HAS_SDL_VULKAN
    auto unhandled = info->stateChangeFlags;
    unhandled &= ~WINDOW_STATE_CHANGE_SIZE;
    unhandled &= ~WINDOW_STATE_CHANGE_DISPLAY;
    if ((info->stateChangeFlags & WINDOW_STATE_CHANGE_SIZE) && m_Impl) {
        m_Impl->swapchainDirty = true;
    }
    return unhandled == 0;
#else
    (void)info;
    return true;
#endif
}

void LosslessVulkanRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    if (m_SwapchainActive) {
        if (type >= 0 && type < Overlay::OverlayMax) {
            m_OverlayDirty[type].store(true, std::memory_order_release);
        }
        return;
    }
    m_Presenter.notifyOverlayUpdated(type);
}

#endif
