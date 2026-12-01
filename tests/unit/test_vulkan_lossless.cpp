#include <QtTest>

#include "streaming/video/lossless_codec.h"
#include "streaming/video/lossless_hash.h"
#include "test_vulkan_lossless.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#ifdef Q_OS_LINUX
#include <dlfcn.h>

#if __has_include(<vulkan/vulkan.h>)
#define SDS_HAS_VULKAN_HEADERS 1
#include <vulkan/vulkan.h>
#else
#define SDS_HAS_VULKAN_HEADERS 0
#endif
#endif // Q_OS_LINUX

namespace {

#if defined(Q_OS_LINUX) && SDS_HAS_VULKAN_HEADERS

QByteArray findDecodeSpirv()
{
    QStringList candidates;
    const QString found = QFINDTESTDATA("../../app/shaders/sds_lossless_decode.spv");
    if (!found.isEmpty()) {
        candidates << found;
    }
    const QString envRoot = qEnvironmentVariable("SDS_SOURCE_ROOT");
    if (!envRoot.isEmpty()) {
        candidates << QDir::cleanPath(envRoot + QStringLiteral("/app/shaders/sds_lossless_decode.spv"));
    }
    candidates << QCoreApplication::applicationDirPath() + QStringLiteral("/../../app/shaders/sds_lossless_decode.spv")
               << QCoreApplication::applicationDirPath() + QStringLiteral("/../../../app/shaders/sds_lossless_decode.spv")
               << QStringLiteral("../../app/shaders/sds_lossless_decode.spv")
               << QStringLiteral("app/shaders/sds_lossless_decode.spv")
               << QStringLiteral(":/data/sds_lossless_decode.spv");

    for (const QString& path : candidates) {
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) {
            QByteArray bytes = f.readAll();
            if (!bytes.isEmpty()) {
                return bytes;
            }
        }
    }
    return {};
}

class HeadlessVulkanDecoder
{
public:
    enum class InitResult {
        Ok,
        BadShader,
        NoVulkan,
        NoGpu,
    };

    ~HeadlessVulkanDecoder()
    {
        if (m_Device != VK_NULL_HANDLE && pvkDeviceWaitIdle) {
            pvkDeviceWaitIdle(m_Device);
            destroyBuf(m_PacketBuf);
            destroyBuf(m_DescBuf);
            destroyBuf(m_PrevBuf);
            destroyBuf(m_CurrBuf);
            destroyBuf(m_RowCrcBuf);
            destroyBuf(m_CrcTableBuf);
            if (m_Fence) pvkDestroyFence(m_Device, m_Fence, nullptr);
            if (m_CmdPool) pvkDestroyCommandPool(m_Device, m_CmdPool, nullptr);
            if (m_DescPool) pvkDestroyDescriptorPool(m_Device, m_DescPool, nullptr);
            if (m_Pipeline) pvkDestroyPipeline(m_Device, m_Pipeline, nullptr);
            if (m_PlLayout) pvkDestroyPipelineLayout(m_Device, m_PlLayout, nullptr);
            if (m_Dsl) pvkDestroyDescriptorSetLayout(m_Device, m_Dsl, nullptr);
            pvkDestroyDevice(m_Device, nullptr);
        }
        if (m_Instance != VK_NULL_HANDLE && pvkDestroyInstance) {
            pvkDestroyInstance(m_Instance, nullptr);
        }
        if (m_Lib) {
            dlclose(m_Lib);
        }
    }

    InitResult init(QString* outReason = nullptr)
    {
        const QByteArray bytes = findDecodeSpirv();
        if (bytes.size() < 20 || (bytes.size() % 4) != 0) {
            if (outReason) *outReason = QStringLiteral("Missing or invalid app/shaders/sds_lossless_decode.spv");
            return InitResult::BadShader;
        }
        std::vector<std::uint32_t> spv(static_cast<std::size_t>(bytes.size()) / 4u);
        std::memcpy(spv.data(), bytes.constData(), static_cast<std::size_t>(bytes.size()));
        if (spv[0] != 0x07230203u) {
            if (outReason) *outReason = QStringLiteral("sds_lossless_decode.spv has invalid SPIR-V magic");
            return InitResult::BadShader;
        }

        m_Lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!m_Lib) m_Lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
        if (!m_Lib) {
            if (outReason) *outReason = QStringLiteral("libvulkan.so.1 not available");
            return InitResult::NoVulkan;
        }

        auto getInstProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(m_Lib, "vkGetInstanceProcAddr"));
        if (!getInstProc) {
            if (outReason) *outReason = QStringLiteral("vkGetInstanceProcAddr not found");
            return InitResult::NoVulkan;
        }
        auto pvkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(getInstProc(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!pvkCreateInstance) {
            if (outReason) *outReason = QStringLiteral("vkCreateInstance not found");
            return InitResult::NoVulkan;
        }

        VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "moonlight-vulkan-test", 1, "sds", 1, VK_API_VERSION_1_0 };
        VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr };
        if (pvkCreateInstance(&ici, nullptr, &m_Instance) != VK_SUCCESS) {
            if (outReason) *outReason = QStringLiteral("vkCreateInstance failed (no Vulkan ICD)");
            return InitResult::NoVulkan;
        }

        auto loadI = [&](const char* n) { return getInstProc(m_Instance, n); };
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

        if (!pvkDestroyInstance || !pvkEnumeratePhysicalDevices || !pvkGetPhysicalDeviceProperties ||
            !pvkGetPhysicalDeviceQueueFamilyProperties || !pvkGetPhysicalDeviceMemoryProperties ||
            !pvkCreateDevice || !pvkDestroyDevice || !pvkGetDeviceQueue ||
            !pvkCreateDescriptorSetLayout || !pvkDestroyDescriptorSetLayout ||
            !pvkCreatePipelineLayout || !pvkDestroyPipelineLayout ||
            !pvkCreateShaderModule || !pvkDestroyShaderModule ||
            !pvkCreateComputePipelines || !pvkDestroyPipeline ||
            !pvkCreateDescriptorPool || !pvkDestroyDescriptorPool ||
            !pvkAllocateDescriptorSets || !pvkUpdateDescriptorSets ||
            !pvkCreateCommandPool || !pvkDestroyCommandPool ||
            !pvkAllocateCommandBuffers || !pvkResetCommandBuffer ||
            !pvkBeginCommandBuffer || !pvkEndCommandBuffer ||
            !pvkCmdBindPipeline || !pvkCmdBindDescriptorSets ||
            !pvkCmdPushConstants || !pvkCmdDispatch || !pvkCmdPipelineBarrier ||
            !pvkCreateFence || !pvkDestroyFence || !pvkResetFences || !pvkWaitForFences ||
            !pvkQueueSubmit || !pvkCreateBuffer || !pvkDestroyBuffer ||
            !pvkGetBufferMemoryRequirements || !pvkAllocateMemory || !pvkFreeMemory ||
            !pvkBindBufferMemory || !pvkMapMemory || !pvkUnmapMemory || !pvkDeviceWaitIdle) {
            if (outReason) *outReason = QStringLiteral("Missing required Vulkan entry points");
            return InitResult::NoVulkan;
        }

        std::uint32_t cnt = 0;
        pvkEnumeratePhysicalDevices(m_Instance, &cnt, nullptr);
        if (cnt == 0) {
            if (outReason) *outReason = QStringLiteral("No Vulkan physical devices available");
            return InitResult::NoGpu;
        }
        std::vector<VkPhysicalDevice> pds(cnt);
        pvkEnumeratePhysicalDevices(m_Instance, &cnt, pds.data());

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
                        m_Phys = pd;
                        m_QueueFamily = qi;
                    }
                    break;
                }
            }
        }
        if (m_Phys == VK_NULL_HANDLE) {
            if (outReason) *outReason = QStringLiteral("No non-CPU Vulkan compute GPU available");
            return InitResult::NoGpu;
        }
        pvkGetPhysicalDeviceMemoryProperties(m_Phys, &m_MemProps);

        float prio = 1.f;
        VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, m_QueueFamily, 1, &prio };
        VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr };
        if (pvkCreateDevice(m_Phys, &dci, nullptr, &m_Device) != VK_SUCCESS) {
            if (outReason) *outReason = QStringLiteral("vkCreateDevice failed");
            return InitResult::NoGpu;
        }
        pvkGetDeviceQueue(m_Device, m_QueueFamily, 0, &m_Queue);

        VkDescriptorSetLayoutBinding bindings[6] {};
        for (std::uint32_t i = 0; i < 6; ++i) {
            bindings[i] = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
        }
        VkDescriptorSetLayoutCreateInfo dslci { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 6, bindings };
        if (pvkCreateDescriptorSetLayout(m_Device, &dslci, nullptr, &m_Dsl) != VK_SUCCESS) {
            return InitResult::NoGpu;
        }

        VkPushConstantRange pcr { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) };
        VkPipelineLayoutCreateInfo plci { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &m_Dsl, 1, &pcr };
        if (pvkCreatePipelineLayout(m_Device, &plci, nullptr, &m_PlLayout) != VK_SUCCESS) {
            return InitResult::NoGpu;
        }

        VkShaderModuleCreateInfo smci { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4u, spv.data() };
        VkShaderModule mod = VK_NULL_HANDLE;
        if (pvkCreateShaderModule(m_Device, &smci, nullptr, &mod) != VK_SUCCESS) {
            if (outReason) *outReason = QStringLiteral("vkCreateShaderModule failed");
            return InitResult::BadShader;
        }
        VkComputePipelineCreateInfo cpci {
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr },
            m_PlLayout, VK_NULL_HANDLE, 0
        };
        const VkResult pres = pvkCreateComputePipelines(m_Device, VK_NULL_HANDLE, 1, &cpci, nullptr, &m_Pipeline);
        pvkDestroyShaderModule(m_Device, mod, nullptr);
        if (pres != VK_SUCCESS) {
            if (outReason) *outReason = QStringLiteral("vkCreateComputePipelines failed");
            return InitResult::BadShader;
        }

        VkDescriptorPoolSize psz { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 };
        VkDescriptorPoolCreateInfo dpci { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &psz };
        if (pvkCreateDescriptorPool(m_Device, &dpci, nullptr, &m_DescPool) != VK_SUCCESS) return InitResult::NoGpu;
        VkDescriptorSetAllocateInfo dsai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, m_DescPool, 1, &m_Dsl };
        if (pvkAllocateDescriptorSets(m_Device, &dsai, &m_DescSet) != VK_SUCCESS) return InitResult::NoGpu;

        VkCommandPoolCreateInfo cpci2 { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, m_QueueFamily };
        if (pvkCreateCommandPool(m_Device, &cpci2, nullptr, &m_CmdPool) != VK_SUCCESS) return InitResult::NoGpu;
        VkCommandBufferAllocateInfo cbai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, m_CmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        if (pvkAllocateCommandBuffers(m_Device, &cbai, &m_CmdBuf) != VK_SUCCESS) return InitResult::NoGpu;
        VkFenceCreateInfo fci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0 };
        if (pvkCreateFence(m_Device, &fci, nullptr, &m_Fence) != VK_SUCCESS) return InitResult::NoGpu;

        if (!createBuf(256 * sizeof(std::uint32_t), m_CrcTableBuf)) return InitResult::NoGpu;
        auto* tbl = static_cast<std::uint32_t*>(m_CrcTableBuf.mapped);
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
            tbl[i] = c;
        }
        return InitResult::Ok;
    }

    bool decode(const std::vector<std::uint8_t>& packet,
                std::vector<std::uint8_t>& outBgra,
                sds::lossless::frame_header_t& outHdr,
                bool& outHashOk)
    {
        sds::lossless::parsed_frame_t parsed;
        if (!sds::lossless::parse_frame_packet(packet.data(), packet.size(), parsed)) return false;
        outHdr = parsed.header;

        const bool isKey = (outHdr.flags & sds::lossless::FLAG_KEYFRAME) != 0;
        const int w = outHdr.width;
        const int h = outHdr.height;
        if (!isKey && (!m_HasPrev || w != m_CurW || h != m_CurH)) return false;

        const int tilesX = (w + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const int tilesY = (h + sds::lossless::TILE_SIZE - 1) / sds::lossless::TILE_SIZE;
        const std::size_t totalTiles = static_cast<std::size_t>(tilesX) * static_cast<std::size_t>(tilesY);
        if (isKey && (parsed.header.copy_rect_count != 0 || parsed.header.dirty_tile_count != totalTiles)) return false;

        std::vector<sds::lossless::gpu_tile_desc_t> descs;
        if (!sds::lossless::build_dirty_tile_descs(parsed, packet.data(), descs)) return false;
        if (isKey) {
            for (const auto& d : descs) {
                if (d.mode == static_cast<std::uint32_t>(sds::lossless::tile_mode_e::ycocgr_temporal_rice)) return false;
            }
        }

        const std::size_t frameBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u;
        const std::size_t pktAlign = (packet.size() + 15u) & ~std::size_t(15u);
        const std::size_t descBytes = std::max<std::size_t>(descs.size(), 1) * sizeof(sds::lossless::gpu_tile_desc_t);
        const std::size_t rowBytes = static_cast<std::size_t>(h) * sizeof(std::uint32_t);

        bool rebind = false;
        if (frameBytes > m_CurrBuf.size) {
            if (!createBuf(frameBytes, m_PrevBuf) || !createBuf(frameBytes, m_CurrBuf)) return false;
            rebind = true;
        }
        if (pktAlign > m_PacketBuf.size) {
            if (!createBuf(pktAlign, m_PacketBuf)) return false;
            rebind = true;
        }
        if (descBytes > m_DescBuf.size) {
            if (!createBuf(descBytes, m_DescBuf)) return false;
            rebind = true;
        }
        if (rowBytes > m_RowCrcBuf.size) {
            if (!createBuf(rowBytes, m_RowCrcBuf)) return false;
            rebind = true;
        }
        if (rebind) updateDesc();

        std::memcpy(m_PacketBuf.mapped, packet.data(), packet.size());
        if (!descs.empty()) {
            std::memcpy(m_DescBuf.mapped, descs.data(), descs.size() * sizeof(sds::lossless::gpu_tile_desc_t));
        }

        Push pc {};
        pc.width = outHdr.width;
        pc.height = outHdr.height;
        pc.copy_rect_count = static_cast<std::uint32_t>(std::min<std::size_t>(parsed.copy_rects.size(), sds::lossless::MAX_COPY_RECTS));
        pc.dirty_tile_count = static_cast<std::uint32_t>(descs.size());
        for (std::uint32_t i = 0; i < pc.copy_rect_count; ++i) {
            const auto& r = parsed.copy_rects[i];
            pc.rects[i][0] = static_cast<std::uint32_t>(r.src_x) | (static_cast<std::uint32_t>(r.src_y) << 16);
            pc.rects[i][1] = static_cast<std::uint32_t>(r.dst_x) | (static_cast<std::uint32_t>(r.dst_y) << 16);
            pc.rects[i][2] = static_cast<std::uint32_t>(r.w) | (static_cast<std::uint32_t>(r.h) << 16);
        }

        pvkResetCommandBuffer(m_CmdBuf, 0);
        VkCommandBufferBeginInfo cbi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        pvkBeginCommandBuffer(m_CmdBuf, &cbi);
        pvkCmdBindPipeline(m_CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_Pipeline);
        pvkCmdBindDescriptorSets(m_CmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_PlLayout, 0, 1, &m_DescSet, 0, nullptr);
        if (!isKey) {
            pc.stage = 0;
            pvkCmdPushConstants(m_CmdBuf, m_PlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            pvkCmdDispatch(m_CmdBuf, static_cast<std::uint32_t>(h), 1, 1);
            VkMemoryBarrier bar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
            pvkCmdPipelineBarrier(m_CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &bar, 0, nullptr, 0, nullptr);
        }
        if (!descs.empty()) {
            pc.stage = 1;
            pvkCmdPushConstants(m_CmdBuf, m_PlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            const std::uint32_t gx = static_cast<std::uint32_t>(std::min<std::size_t>(descs.size(), 256u));
            const std::uint32_t gy = static_cast<std::uint32_t>((descs.size() + 255u) / 256u);
            pvkCmdDispatch(m_CmdBuf, gx, gy, 1);
            VkMemoryBarrier bar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT };
            pvkCmdPipelineBarrier(m_CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &bar, 0, nullptr, 0, nullptr);
        }
        if (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            pc.stage = 2;
            pvkCmdPushConstants(m_CmdBuf, m_PlLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            pvkCmdDispatch(m_CmdBuf, (static_cast<std::uint32_t>(h) + 31u) / 32u, 1, 1);
        }
        VkMemoryBarrier endBar { VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT };
        pvkCmdPipelineBarrier(m_CmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &endBar, 0, nullptr, 0, nullptr);
        pvkEndCommandBuffer(m_CmdBuf);

        pvkResetFences(m_Device, 1, &m_Fence);
        VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &m_CmdBuf, 0, nullptr };
        if (pvkQueueSubmit(m_Queue, 1, &si, m_Fence) != VK_SUCCESS) return false;
        if (pvkWaitForFences(m_Device, 1, &m_Fence, VK_TRUE, UINT64_MAX) != VK_SUCCESS) return false;

        outBgra.resize(frameBytes);
        std::memcpy(outBgra.data(), m_CurrBuf.mapped, frameBytes);

        outHashOk = true;
        if (outHdr.hash_algo == sds::lossless::hash_algo_e::crc32c) {
            const auto* rowCrcs = static_cast<const std::uint32_t*>(m_RowCrcBuf.mapped);
            std::uint32_t combined = rowCrcs[0];
            for (int y = 1; y < h; ++y) {
                combined = sds::lossless::crc32c_combine(combined, rowCrcs[y], static_cast<std::uint64_t>(w) * 3ULL);
            }
            const std::uint32_t expected =
                static_cast<std::uint32_t>(outHdr.frame_hash[0]) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[1]) << 8) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[2]) << 16) |
                (static_cast<std::uint32_t>(outHdr.frame_hash[3]) << 24);
            outHashOk = (combined == expected);
        } else if (outHdr.hash_algo == sds::lossless::hash_algo_e::blake3) {
            const auto b3 = sds::lossless::blake3_rgb24_from_bgra(outBgra.data(), w * 4, w, h);
            outHashOk = (b3 == outHdr.frame_hash);
        }

        m_CurW = w;
        m_CurH = h;
        m_HasPrev = true;
        std::swap(m_PrevBuf, m_CurrBuf);
        updateDesc();
        return true;
    }

private:
    struct HostBuf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        std::size_t size = 0;
    };

    struct Push {
        std::uint32_t stage, width, height, copy_rect_count, dirty_tile_count, p0, p1, p2;
        std::uint32_t rects[4][4];
    };

    bool createBuf(std::size_t sz, HostBuf& out)
    {
        destroyBuf(out);
        VkBufferCreateInfo ci { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr };
        if (pvkCreateBuffer(m_Device, &ci, nullptr, &out.buf) != VK_SUCCESS) return false;
        VkMemoryRequirements mr {};
        pvkGetBufferMemoryRequirements(m_Device, out.buf, &mr);
        std::uint32_t mid = UINT32_MAX;
        const VkMemoryPropertyFlags cachedWant =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        const VkMemoryPropertyFlags fallbackWant =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < m_MemProps.memoryTypeCount; ++i) {
            if ((mr.memoryTypeBits & (1u << i)) && (m_MemProps.memoryTypes[i].propertyFlags & cachedWant) == cachedWant) {
                mid = i;
                break;
            }
        }
        if (mid == UINT32_MAX) {
            for (std::uint32_t i = 0; i < m_MemProps.memoryTypeCount; ++i) {
                if ((mr.memoryTypeBits & (1u << i)) && (m_MemProps.memoryTypes[i].propertyFlags & fallbackWant) == fallbackWant) {
                    mid = i;
                    break;
                }
            }
        }
        if (mid == UINT32_MAX) { destroyBuf(out); return false; }
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mid };
        if (pvkAllocateMemory(m_Device, &ai, nullptr, &out.mem) != VK_SUCCESS) { destroyBuf(out); return false; }
        if (pvkBindBufferMemory(m_Device, out.buf, out.mem, 0) != VK_SUCCESS ||
            pvkMapMemory(m_Device, out.mem, 0, sz, 0, &out.mapped) != VK_SUCCESS) {
            destroyBuf(out);
            return false;
        }
        out.size = sz;
        return out.mapped != nullptr;
    }

    void destroyBuf(HostBuf& b)
    {
        if (b.mapped) { pvkUnmapMemory(m_Device, b.mem); b.mapped = nullptr; }
        if (b.buf) { pvkDestroyBuffer(m_Device, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { pvkFreeMemory(m_Device, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
        b.size = 0;
    }

    void updateDesc()
    {
        HostBuf* all[6] = { &m_PacketBuf, &m_DescBuf, &m_PrevBuf, &m_CurrBuf, &m_RowCrcBuf, &m_CrcTableBuf };
        VkDescriptorBufferInfo bi[6] {};
        VkWriteDescriptorSet ws[6] {};
        for (int i = 0; i < 6; ++i) {
            bi[i] = { all[i]->buf, 0, all[i]->size };
            ws[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, m_DescSet, static_cast<std::uint32_t>(i), 0, 1,
                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi[i], nullptr };
        }
        pvkUpdateDescriptorSets(m_Device, 6, ws, 0, nullptr);
    }

    void* m_Lib = nullptr;
    VkInstance m_Instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_Phys = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties m_MemProps {};
    std::uint32_t m_QueueFamily = 0;
    VkDevice m_Device = VK_NULL_HANDLE;
    VkQueue m_Queue = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_Dsl = VK_NULL_HANDLE;
    VkPipelineLayout m_PlLayout = VK_NULL_HANDLE;
    VkPipeline m_Pipeline = VK_NULL_HANDLE;
    VkDescriptorPool m_DescPool = VK_NULL_HANDLE;
    VkDescriptorSet m_DescSet = VK_NULL_HANDLE;
    VkCommandPool m_CmdPool = VK_NULL_HANDLE;
    VkCommandBuffer m_CmdBuf = VK_NULL_HANDLE;
    VkFence m_Fence = VK_NULL_HANDLE;
    HostBuf m_PacketBuf, m_DescBuf, m_PrevBuf, m_CurrBuf, m_RowCrcBuf, m_CrcTableBuf;
    int m_CurW = 0, m_CurH = 0;
    bool m_HasPrev = false;

    PFN_vkDestroyInstance pvkDestroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices pvkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties pvkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pvkGetPhysicalDeviceQueueFamilyProperties = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties pvkGetPhysicalDeviceMemoryProperties = nullptr;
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
};

std::vector<std::uint8_t> makeRichDesktopBgra(int w, int h, int seed)
{
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
            std::uint8_t r = 0, g = 0, b = 0;
            if (y < h / 4) {
                r = 24; g = 42; b = 70;
            } else if (y < h / 2) {
                const int col = ((x / 7) ^ (y / 5) ^ seed) & 7;
                r = static_cast<std::uint8_t>((col & 1) ? 230 : 30);
                g = static_cast<std::uint8_t>((col & 2) ? 220 : 40);
                b = static_cast<std::uint8_t>((col & 4) ? 245 : 35);
            } else if (y < (h * 3) / 4) {
                r = static_cast<std::uint8_t>((x * 255) / std::max(w - 1, 1));
                g = static_cast<std::uint8_t>((y * 255) / std::max(h - 1, 1));
                b = static_cast<std::uint8_t>(((x + y + seed * 13) * 3) & 0xFF);
            } else {
                std::uint32_t v = static_cast<std::uint32_t>(x * 73856093u) ^
                                  static_cast<std::uint32_t>(y * 19349663u) ^
                                  static_cast<std::uint32_t>(seed * 83492791u);
                v ^= (v >> 13); v *= 0x5bd1e995u;
                r = static_cast<std::uint8_t>(v & 0xFFu);
                g = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
                b = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            }
            buf[idx + 0] = b;
            buf[idx + 1] = g;
            buf[idx + 2] = r;
            buf[idx + 3] = static_cast<std::uint8_t>((x + y + seed) & 0xFF);
        }
    }
    return buf;
}

void assertRgb24Match(const std::vector<std::uint8_t>& actual, int aStride,
                      const std::vector<std::uint8_t>& expected, int eStride, int w, int h)
{
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* ra = actual.data() + static_cast<std::size_t>(y) * aStride;
        const std::uint8_t* re = expected.data() + static_cast<std::size_t>(y) * eStride;
        for (int x = 0; x < w; ++x) {
            if (ra[x * 4 + 0] != re[x * 4 + 0] ||
                ra[x * 4 + 1] != re[x * 4 + 1] ||
                ra[x * 4 + 2] != re[x * 4 + 2]) {
                QFAIL(qPrintable(QString("RGB24 mismatch at (%1,%2)").arg(x).arg(y)));
            }
        }
    }
}

#endif // Q_OS_LINUX && SDS_HAS_VULKAN_HEADERS

} // namespace

class VulkanLosslessTest : public QObject
{
    Q_OBJECT

private slots:
    void vulkanGpuComputeDecodeParity()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("Vulkan compute test requires Linux");
#elif !SDS_HAS_VULKAN_HEADERS
        QSKIP("Vulkan headers not available at compile time");
#else
        HeadlessVulkanDecoder gpuDec;
        QString reason;
        const auto initRes = gpuDec.init(&reason);
        if (initRes == HeadlessVulkanDecoder::InitResult::BadShader) {
            QFAIL(qPrintable(reason));
        } else if (initRes != HeadlessVulkanDecoder::InitResult::Ok) {
            QSKIP(qPrintable(reason));
        }

        sds::lossless::cpu_encoder_t cpuEnc(2);
        sds::lossless::cpu_decoder_t cpuDec(2);

        const int w = 1366, h = 768;
        const int stride = w * 4;

        std::vector<std::uint8_t> f1 = makeRichDesktopBgra(w, h, 1);

        // f2: identical RGB with scrambled alpha -> 0 dirty tiles
        std::vector<std::uint8_t> f2 = f1;
        for (std::size_t i = 3; i < f2.size(); i += 4) {
            f2[i] ^= 0x5Au;
        }

        // f3: scroll up by 64 rows + new bottom strip
        std::vector<std::uint8_t> f3 = f1;
        for (int y = 0; y < h - 64; ++y) {
            std::memcpy(f3.data() + static_cast<std::size_t>(y) * stride,
                        f1.data() + static_cast<std::size_t>(y + 64) * stride, stride);
        }
        for (int y = h - 64; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f3[idx + 0] = static_cast<std::uint8_t>(x & 0xFF);
                f3[idx + 1] = static_cast<std::uint8_t>((y * 3) & 0xFF);
                f3[idx + 2] = static_cast<std::uint8_t>(((x ^ y) + 42) & 0xFF);
                f3[idx + 3] = 255;
            }
        }

        // f4: scroll down by 48 rows + BLAKE3 hash
        std::vector<std::uint8_t> f4 = f3;
        for (int y = h - 1; y >= 48; --y) {
            std::memcpy(f4.data() + static_cast<std::size_t>(y) * stride,
                        f3.data() + static_cast<std::size_t>(y - 48) * stride, stride);
        }
        std::vector<std::uint8_t> extra = makeRichDesktopBgra(w, 48, 9);
        std::memcpy(f4.data(), extra.data(), extra.size());

        // f5: non-scrolled subtle +1 delta on a high-entropy noise tile to exercise ycocgr_temporal_rice
        std::vector<std::uint8_t> f5 = f4;
        for (int y = 640; y < 672; ++y) {
            for (int x = 0; x < 32; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * w + x) * 4u;
                f5[idx + 0] = static_cast<std::uint8_t>((f5[idx + 0] + 1u) & 0xFFu);
            }
        }

        const std::vector<std::vector<std::uint8_t>*> frames = { &f1, &f2, &f3, &f4, &f5 };
        const std::array<sds::lossless::hash_algo_e, 5> algos = {
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::crc32c,
            sds::lossless::hash_algo_e::blake3,
            sds::lossless::hash_algo_e::crc32c
        };

        bool sawSolid = false;
        bool sawPalette = false;
        bool sawMedRice = false;
        bool sawTemporalRice = false;
        bool sawRaw = false;

        for (std::size_t fi = 0; fi < frames.size(); ++fi) {
            const auto& frame = *frames[fi];
            const bool key = (fi == 0);
            std::vector<std::uint8_t> pkt;
            sds::lossless::encode_stats_t eStats {};

            QVERIFY(cpuEnc.encode_frame(frame.data(), stride, w, h, fi + 1, (fi + 1) * 16666,
                                        algos[fi], key, pkt, &eStats));

            if (fi == 1) {
                QCOMPARE(eStats.dirty_tiles, 0u);
            } else if (fi == 2 || fi == 3) {
                QVERIFY(eStats.copy_rects >= 1u);
            }

            sawSolid = sawSolid || eStats.solid_tiles > 0;
            sawPalette = sawPalette || eStats.palette_tiles > 0;
            sawMedRice = sawMedRice || eStats.med_rice_tiles > 0;
            sawTemporalRice = sawTemporalRice || eStats.temporal_rice_tiles > 0;
            sawRaw = sawRaw || eStats.raw_tiles > 0;

            sds::lossless::decode_stats_t cpuStats {};
            QVERIFY(cpuDec.decode_frame(pkt.data(), pkt.size(), true, nullptr, &cpuStats));
            QVERIFY(cpuStats.hash_verified);
            QVERIFY(cpuStats.hash_matched);

            std::vector<std::uint8_t> gpuOut;
            sds::lossless::frame_header_t gpuHdr {};
            bool gpuHashOk = false;
            QVERIFY(gpuDec.decode(pkt, gpuOut, gpuHdr, gpuHashOk));
            QVERIFY(gpuHashOk);

            std::vector<std::uint8_t> cpuOut(
                cpuDec.current_bgra(),
                cpuDec.current_bgra() + static_cast<std::size_t>(cpuDec.stride()) * h);
            assertRgb24Match(gpuOut, stride, cpuOut, cpuDec.stride(), w, h);
            assertRgb24Match(gpuOut, stride, frame, stride, w, h);
        }

        QVERIFY(sawSolid);
        QVERIFY(sawPalette);
        QVERIFY(sawMedRice);
        QVERIFY(sawTemporalRice);
        QVERIFY(sawRaw);
#endif
    }

    void malformedKeyframeRejected()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("Vulkan compute test requires Linux");
#elif !SDS_HAS_VULKAN_HEADERS
        QSKIP("Vulkan headers not available at compile time");
#else
        HeadlessVulkanDecoder gpuDec;
        QString reason;
        const auto initRes = gpuDec.init(&reason);
        if (initRes == HeadlessVulkanDecoder::InitResult::BadShader) {
            QFAIL(qPrintable(reason));
        } else if (initRes != HeadlessVulkanDecoder::InitResult::Ok) {
            QSKIP(qPrintable(reason));
        }

        const int w = 128, h = 96;
        const int stride = w * 4;
        std::vector<std::uint8_t> f1(static_cast<std::size_t>(stride) * h, 0x20);
        std::vector<std::uint8_t> f2 = f1;
        f2[0] = 0xEE; f2[1] = 0x11; f2[2] = 0x44;

        sds::lossless::cpu_encoder_t cpuEnc(1);
        std::vector<std::uint8_t> kPkt, dPkt;
        QVERIFY(cpuEnc.encode_frame(f1.data(), stride, w, h, 1, 1000,
                                    sds::lossless::hash_algo_e::crc32c, true, kPkt));
        QVERIFY(cpuEnc.encode_frame(f2.data(), stride, w, h, 2, 2000,
                                    sds::lossless::hash_algo_e::crc32c, false, dPkt));
        QVERIFY(dPkt.size() >= sds::lossless::HEADER_SIZE);
        dPkt[6] |= static_cast<std::uint8_t>(sds::lossless::FLAG_KEYFRAME & 0xFFu);

        std::vector<std::uint8_t> out;
        sds::lossless::frame_header_t hdr {};
        bool hashOk = false;
        QVERIFY(!gpuDec.decode(dPkt, out, hdr, hashOk));
#endif
    }
};

int runVulkanLosslessTests(int argc, char** argv)
{
    VulkanLosslessTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_vulkan_lossless.moc"
