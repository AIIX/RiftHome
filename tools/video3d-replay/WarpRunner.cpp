// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "WarpRunner.hpp"

#include <QString>

#include <cstring>

namespace RiftHome::Video3dReplay
{

namespace
{

const uint32_t kWarpRgba8[] =
#include "video3d_warp_rgba8.spv.h"
    ;
const uint32_t kWarpRgba16f[] =
#include "video3d_warp_rgba16f.spv.h"
    ;

//! video3d_warp.comp's push constants (XrCompositor's WarpParams).
struct Params {
    int32_t pictureSize[2];
    int32_t copySize[2];
    int32_t shiftSize[2];
    float share;
    int32_t mode;
    int32_t film[4];
    int32_t view[4];
    int32_t debug;
    int32_t pad[3];
    int32_t debugRect[4];
};
static_assert(sizeof(Params) == 96);
const uint32_t kResampleRgba8[] =
#include "resample_rgba8.spv.h"
    ;
const uint32_t kResampleRgba16f[] =
#include "resample_rgba16f.spv.h"
    ;
//! resample.comp's push constants (XrCompositor's DownsampleParams).
struct ResampleParams {
    int32_t masterSize[2];
    int32_t shownSize[2];
    uint32_t encoding;
    uint32_t mode;
    uint32_t edges;
    float sharpen;
    float lensCamera[4];
    float lensRadial[4];
    float lensMore[4];
    float focal;
    float feather;
    float pad[2];
    float rowsTurn[4];
    float view[4];
};
static_assert(sizeof(ResampleParams) == 128);

void imageBarrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void memoryBarrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
}

} // namespace

WarpRunner::WarpRunner()
{
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    uint32_t count = 0;
    if (vkCreateInstance(&ici, nullptr, &m_instance) != VK_SUCCESS) {
        m_instance = VK_NULL_HANDLE;
        return;
    }
    if (vkEnumeratePhysicalDevices(m_instance, &count, nullptr) != VK_SUCCESS || count == 0) {
        return;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
    // RIFT_HOME_REPLAY_DEVICE=<part of a name>: that device (a replay on the card the recording ran on), else the first.
    const QString wanted = qEnvironmentVariable("RIFT_HOME_REPLAY_DEVICE");
    m_physical = devices.front();
    for (VkPhysicalDevice device : devices) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(device, &props);
        if (!wanted.isEmpty() && QString::fromUtf8(props.deviceName).contains(wanted, Qt::CaseInsensitive)) {
            m_physical = device;
            break;
        }
    }
    uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &families, nullptr);
    std::vector<VkQueueFamilyProperties> props(families);
    vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &families, props.data());
    uint32_t family = 0;
    while (family < families && !(props[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        ++family;
    }
    if (family == families) {
        return;
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (vkCreateDevice(m_physical, &dci, nullptr, &m_device) != VK_SUCCESS) {
        m_device = VK_NULL_HANDLE;
        return;
    }
    vkGetDeviceQueue(m_device, family, 0, &m_queue);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = family;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkDescriptorSetLayoutBinding bindings[6];
    for (uint32_t i = 0; i < 6; ++i) {
        bindings[i] = {i, i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 6;
    dslci.pBindings = bindings;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Params)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &m_setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    bool ok = vkCreateCommandPool(m_device, &cpci, nullptr, &m_pool) == VK_SUCCESS
        && vkCreateDescriptorSetLayout(m_device, &dslci, nullptr, &m_setLayout) == VK_SUCCESS
        && vkCreatePipelineLayout(m_device, &plci, nullptr, &m_layout) == VK_SUCCESS;
    const std::pair<const uint32_t *, size_t> code[2] = {{kWarpRgba8, sizeof(kWarpRgba8)}, {kWarpRgba16f, sizeof(kWarpRgba16f)}};
    for (int i = 0; ok && i < 2; ++i) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = code[i].second;
        smci.pCode = code[i].first;
        ok = vkCreateShaderModule(m_device, &smci, nullptr, &m_modules[i]) == VK_SUCCESS;
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m_modules[i], "main", nullptr};
        cpi.layout = m_layout;
        ok = ok && vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &cpi, nullptr, &m_pipelines[i]) == VK_SUCCESS;
    }
    // The resample: the full-size eye in, the shown one out.
    VkDescriptorSetLayoutBinding resampleBindings[2];
    for (uint32_t i = 0; i < 2; ++i) {
        resampleBindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo rslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    rslci.bindingCount = 2;
    rslci.pBindings = resampleBindings;
    const VkPushConstantRange resampleRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResampleParams)};
    ok = ok && vkCreateDescriptorSetLayout(m_device, &rslci, nullptr, &m_resampleSetLayout) == VK_SUCCESS;
    VkPipelineLayoutCreateInfo rplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    rplci.setLayoutCount = 1;
    rplci.pSetLayouts = &m_resampleSetLayout;
    rplci.pushConstantRangeCount = 1;
    rplci.pPushConstantRanges = &resampleRange;
    ok = ok && vkCreatePipelineLayout(m_device, &rplci, nullptr, &m_resampleLayout) == VK_SUCCESS;
    const std::pair<const uint32_t *, size_t> resampleCode[2] = {{kResampleRgba8, sizeof(kResampleRgba8)}, {kResampleRgba16f, sizeof(kResampleRgba16f)}};
    for (int i = 0; ok && i < 2; ++i) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = resampleCode[i].second;
        smci.pCode = resampleCode[i].first;
        ok = vkCreateShaderModule(m_device, &smci, nullptr, &m_resampleModules[i]) == VK_SUCCESS;
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m_resampleModules[i], "main", nullptr};
        cpi.layout = m_resampleLayout;
        ok = ok && vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &cpi, nullptr, &m_resamplePipelines[i]) == VK_SUCCESS;
    }
    if (!ok) {
        release();
    }
}

WarpRunner::~WarpRunner()
{
    release();
}

void WarpRunner::release()
{
    if (m_device) {
        vkDeviceWaitIdle(m_device);
        for (int i = 0; i < 2; ++i) {
            vkDestroyPipeline(m_device, m_pipelines[i], nullptr);
            vkDestroyShaderModule(m_device, m_modules[i], nullptr);
            m_pipelines[i] = VK_NULL_HANDLE;
            m_modules[i] = VK_NULL_HANDLE;
            vkDestroyPipeline(m_device, m_resamplePipelines[i], nullptr);
            vkDestroyShaderModule(m_device, m_resampleModules[i], nullptr);
            m_resamplePipelines[i] = VK_NULL_HANDLE;
            m_resampleModules[i] = VK_NULL_HANDLE;
        }
        vkDestroyPipelineLayout(m_device, m_resampleLayout, nullptr);
        vkDestroyDescriptorSetLayout(m_device, m_resampleSetLayout, nullptr);
        m_resampleLayout = VK_NULL_HANDLE;
        m_resampleSetLayout = VK_NULL_HANDLE;
        vkDestroyPipelineLayout(m_device, m_layout, nullptr);
        vkDestroyDescriptorSetLayout(m_device, m_setLayout, nullptr);
        vkDestroyCommandPool(m_device, m_pool, nullptr);
        vkDestroyDevice(m_device, nullptr);
        m_layout = VK_NULL_HANDLE;
        m_setLayout = VK_NULL_HANDLE;
        m_pool = VK_NULL_HANDLE;
        m_device = VK_NULL_HANDLE;
    }
    if (m_instance) {
        vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }
}

QString WarpRunner::deviceName() const
{
    if (!m_physical) {
        return QString();
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(m_physical, &props);
    return QString::fromUtf8(props.deviceName);
}

uint32_t WarpRunner::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(m_physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return 0;
}

bool WarpRunner::makeBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, Buffer &out)
{
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = std::max<VkDeviceSize>(bytes, 16);
    bci.usage = usage;
    if (vkCreateBuffer(m_device, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(m_device, out.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return vkAllocateMemory(m_device, &mai, nullptr, &out.memory) == VK_SUCCESS && vkBindBufferMemory(m_device, out.buffer, out.memory, 0) == VK_SUCCESS
        && vkMapMemory(m_device, out.memory, 0, bci.size, 0, &out.mapped) == VK_SUCCESS;
}

void WarpRunner::freeBuffer(Buffer &b)
{
    if (b.mapped) {
        vkUnmapMemory(m_device, b.memory);
    }
    vkDestroyBuffer(m_device, b.buffer, nullptr);
    vkFreeMemory(m_device, b.memory, nullptr);
    b = Buffer();
}

bool WarpRunner::makeImage(int w, int h, VkFormat format, Image &out)
{
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {uint32_t(w), uint32_t(h), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(m_device, &ici, nullptr, &out.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(m_device, out.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(m_device, &mai, nullptr, &out.memory) != VK_SUCCESS || vkBindImageMemory(m_device, out.image, out.memory, 0) != VK_SUCCESS) {
        return false;
    }
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = out.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(m_device, &vci, nullptr, &out.view) == VK_SUCCESS;
}

void WarpRunner::freeImage(Image &i)
{
    vkDestroyImageView(m_device, i.view, nullptr);
    vkDestroyImage(m_device, i.image, nullptr);
    vkFreeMemory(m_device, i.memory, nullptr);
    i = Image();
}

bool WarpRunner::run(const Input &in, Output &out)
{
    if (!ready() || in.width <= 0 || in.height <= 0 || in.shiftWidth <= 0 || in.shiftHeight <= 0) {
        return false;
    }
    const VkDeviceSize pixels = VkDeviceSize(in.width) * in.height;
    const VkDeviceSize bytesPerPixel = in.half ? 8 : 4;
    const VkFormat format = in.half ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    if (VkDeviceSize(in.pixels.size()) != pixels * bytesPerPixel || in.shift.size() != size_t(in.shiftWidth) * in.shiftHeight) {
        return false;
    }
    const VkDeviceSize debugPixels = VkDeviceSize(std::max(in.debugRect.width(), 0)) * std::max(in.debugRect.height(), 0);
    Image source, eyes[2];
    Buffer staging, shift, keys, guide, debug[2];
    bool ok = makeImage(in.width, in.height, format, source) && makeImage(in.width, in.height, format, eyes[0]) && makeImage(in.width, in.height, format, eyes[1])
        && makeBuffer(pixels * bytesPerPixel * 3, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, staging)
        && makeBuffer(in.shift.size() * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, shift)
        && makeBuffer(pixels * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, keys)
        && makeBuffer(in.shift.size() * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, guide)
        && makeBuffer(debugPixels * 2 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, debug[0])
        && makeBuffer(debugPixels * 2 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, debug[1]);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (ok) {
        std::memcpy(staging.mapped, in.pixels.constData(), size_t(in.pixels.size()));
        std::memcpy(shift.mapped, in.shift.data(), in.shift.size() * 4);
        const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 2;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = sizes;
        ok = vkCreateDescriptorPool(m_device, &dpci, nullptr, &pool) == VK_SUCCESS;
    }
    VkDescriptorSet sets[2] = {};
    if (ok) {
        const VkDescriptorSetLayout layouts[2] = {m_setLayout, m_setLayout};
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = pool;
        dsai.descriptorSetCount = 2;
        dsai.pSetLayouts = layouts;
        ok = vkAllocateDescriptorSets(m_device, &dsai, sets) == VK_SUCCESS;
    }
    for (int e = 0; ok && e < 2; ++e) {
        const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, source.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, eyes[e].view, VK_IMAGE_LAYOUT_GENERAL}};
        const VkDescriptorBufferInfo buffers[4] = {
            {shift.buffer, 0, VK_WHOLE_SIZE}, {keys.buffer, 0, VK_WHOLE_SIZE}, {guide.buffer, 0, VK_WHOLE_SIZE}, {debug[e].buffer, 0, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet writes[6] = {};
        for (uint32_t i = 0; i < 6; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = sets[e];
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (i < 2) {
                writes[i].pImageInfo = &images[i];
            } else {
                writes[i].pBufferInfo = &buffers[i - 2];
            }
        }
        vkUpdateDescriptorSets(m_device, 6, writes, 0, nullptr);
    }
    if (ok) {
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = m_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        ok = vkAllocateCommandBuffers(m_device, &cbai, &cmd) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &begin);
        imageBarrier(cmd, source.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copyIn{};
        copyIn.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyIn.imageExtent = {uint32_t(in.width), uint32_t(in.height), 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyIn);
        imageBarrier(cmd, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        for (Image &eye : eyes) {
            imageBarrier(cmd, eye.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
        const int pipeline = in.half ? 1 : 0;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_pipelines[pipeline]);
        Params params{{in.width, in.height},
                      {in.width, in.height},
                      {in.shiftWidth, in.shiftHeight},
                      0.0f,
                      2,
                      {in.film[0], in.film[1], in.film[2], in.film[3]},
                      {in.view[0], in.view[1], in.view[2], in.view[3]},
                      debugPixels > 0 ? 1 : 0,
                      {0, 0, 0},
                      {in.debugRect.x(), in.debugRect.y(), in.debugRect.width(), in.debugRect.height()}};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0, 1, &sets[0], 0, nullptr);
        vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
        vkCmdDispatch(cmd, uint32_t(in.shiftWidth + 15) / 16, uint32_t(in.shiftHeight + 15) / 16, 1);
        memoryBarrier(cmd);
        for (int e = 0; e < 2; ++e) {
            vkCmdFillBuffer(cmd, keys.buffer, 0, VK_WHOLE_SIZE, 0u);
            memoryBarrier(cmd);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0, 1, &sets[e], 0, nullptr);
            params.share = e == 0 ? -0.5f : 0.5f;
            params.mode = 0;
            vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
            vkCmdDispatch(cmd, uint32_t(in.width + 15) / 16, uint32_t(in.height + 15) / 16, 1);
            memoryBarrier(cmd);
            params.mode = 1;
            vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
            vkCmdDispatch(cmd, uint32_t(in.width + 15) / 16, uint32_t(in.height + 15) / 16, 1);
            memoryBarrier(cmd);
            imageBarrier(cmd, eyes[e].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy copyOut{};
            copyOut.bufferOffset = pixels * bytesPerPixel * VkDeviceSize(1 + e);
            copyOut.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copyOut.imageExtent = {uint32_t(in.width), uint32_t(in.height), 1};
            vkCmdCopyImageToBuffer(cmd, eyes[e].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &copyOut);
        }
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ok = vkQueueSubmit(m_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(m_queue) == VK_SUCCESS;
    }
    if (ok) {
        const char *bytes = static_cast<const char *>(staging.mapped);
        out.left = QByteArray(bytes + pixels * bytesPerPixel, int(pixels * bytesPerPixel));
        out.right = QByteArray(bytes + pixels * bytesPerPixel * 2, int(pixels * bytesPerPixel));
        for (int e = 0; e < 2; ++e) {
            const auto *values = static_cast<const std::array<float, 4> *>(debug[e].mapped);
            out.decisions[e].assign(values, values + debugPixels * 2);
        }
    }
    if (cmd) {
        vkFreeCommandBuffers(m_device, m_pool, 1, &cmd);
    }
    if (pool) {
        vkDestroyDescriptorPool(m_device, pool, nullptr);
    }
    for (Buffer *b : {&staging, &shift, &keys, &guide, &debug[0], &debug[1]}) {
        if (b->buffer) {
            freeBuffer(*b);
        }
    }
    for (Image *i : {&source, &eyes[0], &eyes[1]}) {
        if (i->image) {
            freeImage(*i);
        }
    }
    return ok;
}

bool WarpRunner::resample(const ResampleInput &in, QByteArray &shown)
{
    if (!ready() || in.width <= 0 || in.height <= 0 || in.shownWidth <= 0 || in.shownHeight <= 0) {
        return false;
    }
    const VkDeviceSize bytesPerPixel = in.half ? 8 : 4;
    const VkFormat format = in.half ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    const VkDeviceSize masterBytes = VkDeviceSize(in.width) * in.height * bytesPerPixel;
    const VkDeviceSize shownBytes = VkDeviceSize(in.shownWidth) * in.shownHeight * bytesPerPixel;
    if (VkDeviceSize(in.pixels.size()) != masterBytes) {
        return false;
    }
    // The target as the eye's swapchain image: the shown size and the column and row repeating its edge.
    Image master, target;
    Buffer staging;
    bool ok = makeImage(in.width, in.height, format, master) && makeImage(in.shownWidth + 1, in.shownHeight + 1, format, target)
        && makeBuffer(std::max(masterBytes, shownBytes), VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, staging);
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (ok) {
        std::memcpy(staging.mapped, in.pixels.constData(), size_t(masterBytes));
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpci.maxSets = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &size;
        ok = vkCreateDescriptorPool(m_device, &dpci, nullptr, &pool) == VK_SUCCESS;
    }
    if (ok) {
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &m_resampleSetLayout;
        ok = vkAllocateDescriptorSets(m_device, &dsai, &set) == VK_SUCCESS;
    }
    if (ok) {
        const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, master.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[2] = {};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = m_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        ok = vkAllocateCommandBuffers(m_device, &cbai, &cmd) == VK_SUCCESS;
    }
    if (ok) {
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &begin);
        imageBarrier(cmd, master.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copyIn{};
        copyIn.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyIn.imageExtent = {uint32_t(in.width), uint32_t(in.height), 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, master.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyIn);
        imageBarrier(cmd, master.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        imageBarrier(cmd, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        // As the eye pass pushes them: no lens, no turn (its unused vec4s as it leaves them).
        const ResampleParams params{{in.width, in.height},
                                    {in.shownWidth, in.shownHeight},
                                    in.encoding,
                                    in.mode,
                                    in.edges,
                                    in.sharpen,
                                    {0.0f, 0.0f, 0.0f, 0.0f},
                                    {0.0f, 0.0f, 0.0f, 0.0f},
                                    {0.0f, 0.0f, 0.0f, 0.0f},
                                    0.0f,
                                    0.0f,
                                    {},
                                    {0.0f, 0.0f, 0.0f, 2.0f},
                                    {0.0f, 0.0f, 0.0f, 1.0f}};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resamplePipelines[in.half ? 1 : 0]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, m_resampleLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, m_resampleLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
        vkCmdDispatch(cmd, uint32_t(in.shownWidth + 1 + 15) / 16, uint32_t(in.shownHeight + 1 + 15) / 16, 1);
        imageBarrier(cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy copyOut{};
        copyOut.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copyOut.imageExtent = {uint32_t(in.shownWidth), uint32_t(in.shownHeight), 1};
        vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1, &copyOut);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        ok = vkQueueSubmit(m_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(m_queue) == VK_SUCCESS;
    }
    if (ok) {
        shown = QByteArray(static_cast<const char *>(staging.mapped), qsizetype(shownBytes));
    }
    if (cmd) {
        vkFreeCommandBuffers(m_device, m_pool, 1, &cmd);
    }
    if (pool) {
        vkDestroyDescriptorPool(m_device, pool, nullptr);
    }
    if (staging.buffer) {
        freeBuffer(staging);
    }
    for (Image *i : {&master, &target}) {
        if (i->image) {
            freeImage(*i);
        }
    }
    return ok;
}

} // namespace RiftHome::Video3dReplay
