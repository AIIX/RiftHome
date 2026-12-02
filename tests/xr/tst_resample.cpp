// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// The resample pass (src/xr/shaders/resample.comp) run on a Vulkan device (lavapipe where there is no GPU): the
// twice-as-big copy, without and with sharpening (a live room's soft camera picture).
#include <QFloat16>
#include <QtTest>

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

const uint32_t kResampleRgba16f[] =
#include "resample_rgba16f.spv.h"
    ;
//! resample.comp's push constants (XrCompositor's DownsampleParams).
struct Params {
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
static_assert(sizeof(Params) == 128);

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const
    {
        VkPhysicalDeviceMemoryProperties props;
        vkGetPhysicalDeviceMemoryProperties(physical, &props);
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) {
                return i;
            }
        }
        return 0;
    }
};

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

Image makeImage(const Gpu &gpu, int w, int h)
{
    Image out;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici.extent = {uint32_t(w), uint32_t(h), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    vkCreateImage(gpu.device, &ici, nullptr, &out.image);
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(gpu.device, out.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = gpu.memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    vkAllocateMemory(gpu.device, &mai, nullptr, &out.memory);
    vkBindImageMemory(gpu.device, out.image, out.memory, 0);
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = out.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCreateImageView(gpu.device, &vci, nullptr, &out.view);
    return out;
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to)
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

/*!
 * The resample pass on @p input (@p w x @p h, one value a pixel, grey, linear), twice as big, sharpened by @p sharpen:
 * the output's values (2w x 2h).
 */
std::vector<float> enlarge(const Gpu &gpu, const std::vector<float> &input, int w, int h, float sharpen, const Params *lens = nullptr)
{
    const int factor = lens && lens->rowsTurn[3] == 1.0f ? 1 : 2; // through a lens at the same size
    const int ow = factor * w, oh = factor * h;
    Image master = makeImage(gpu, w, h), target = makeImage(gpu, ow, oh);
    // A host-visible buffer for the way in and out.
    const VkDeviceSize bytes = VkDeviceSize(ow) * oh * 8;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    vkCreateBuffer(gpu.device, &bci, nullptr, &buffer);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(gpu.device, buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = gpu.memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkDeviceMemory bufferMemory = VK_NULL_HANDLE;
    vkAllocateMemory(gpu.device, &mai, nullptr, &bufferMemory);
    vkBindBufferMemory(gpu.device, buffer, bufferMemory, 0);
    void *mapped = nullptr;
    vkMapMemory(gpu.device, bufferMemory, 0, bytes, 0, &mapped);
    auto *halves = static_cast<qfloat16 *>(mapped);
    for (int i = 0; i < w * h; ++i) {
        const qfloat16 v(input[size_t(i)]);
        halves[i * 4 + 0] = v;
        halves[i * 4 + 1] = v;
        halves[i * 4 + 2] = v;
        halves[i * 4 + 3] = qfloat16(1.0f);
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(kResampleRgba16f);
    smci.pCode = kResampleRgba16f;
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(gpu.device, &smci, nullptr, &module);
    const VkDescriptorSetLayoutBinding bindings[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                      {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 2;
    dslci.pBindings = bindings;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(gpu.device, &dslci, nullptr, &setLayout);
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Params)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    vkCreatePipelineLayout(gpu.device, &plci, nullptr, &layout);
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    cpci.layout = layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateComputePipelines(gpu.device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline);
    const VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &poolSize;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    vkCreateDescriptorPool(gpu.device, &dpci, nullptr, &descriptorPool);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descriptorPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(gpu.device, &dsai, &set);
    const VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, master.view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &infos[i];
    }
    vkUpdateDescriptorSets(gpu.device, 2, writes, 0, nullptr);

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = gpu.pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(gpu.device, &cbai, &cmd);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cmd, &begin);
    barrier(cmd, master.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy in{};
    in.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    in.imageExtent = {uint32_t(w), uint32_t(h), 1};
    vkCmdCopyBufferToImage(cmd, buffer, master.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &in);
    barrier(cmd, master.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    barrier(cmd, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    Params params{{w, h}, {ow, oh}, 0u, 1u, 0u, sharpen, {}, {}, {}, 0.0f, 0.0f, {}, {}};
    if (lens) {
        params = *lens;
        params.masterSize[0] = w;
        params.masterSize[1] = h;
        params.shownSize[0] = ow;
        params.shownSize[1] = oh;
        params.mode = 2u;
    }
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    vkCmdDispatch(cmd, uint32_t(ow + 15) / 16, uint32_t(oh + 15) / 16, 1);
    barrier(cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy out{};
    out.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    out.imageExtent = {uint32_t(ow), uint32_t(oh), 1};
    vkCmdCopyImageToBuffer(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &out);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(gpu.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(gpu.queue);

    std::vector<float> result(size_t(ow) * oh);
    for (size_t i = 0; i < result.size(); ++i) {
        result[i] = float(halves[i * 4]);
    }
    vkUnmapMemory(gpu.device, bufferMemory);
    vkDestroyPipeline(gpu.device, pipeline, nullptr);
    vkDestroyPipelineLayout(gpu.device, layout, nullptr);
    vkDestroyDescriptorPool(gpu.device, descriptorPool, nullptr);
    vkDestroyDescriptorSetLayout(gpu.device, setLayout, nullptr);
    vkDestroyShaderModule(gpu.device, module, nullptr);
    vkDestroyBuffer(gpu.device, buffer, nullptr);
    vkFreeMemory(gpu.device, bufferMemory, nullptr);
    for (Image *image : {&master, &target}) {
        vkDestroyImageView(gpu.device, image->view, nullptr);
        vkDestroyImage(gpu.device, image->image, nullptr);
        vkFreeMemory(gpu.device, image->memory, nullptr);
    }
    return result;
}

} // namespace

class TestResample : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &ai;
        uint32_t count = 0;
        if (vkCreateInstance(&ici, nullptr, &m_gpu.instance) != VK_SUCCESS || vkEnumeratePhysicalDevices(m_gpu.instance, &count, nullptr) != VK_SUCCESS
            || count == 0) {
            QSKIP("no Vulkan device here");
        }
        count = 1;
        vkEnumeratePhysicalDevices(m_gpu.instance, &count, &m_gpu.physical);
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = 0;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        QCOMPARE(vkCreateDevice(m_gpu.physical, &dci, nullptr, &m_gpu.device), VK_SUCCESS);
        vkGetDeviceQueue(m_gpu.device, 0, 0, &m_gpu.queue);
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        vkCreateCommandPool(m_gpu.device, &cpci, nullptr, &m_gpu.pool);
    }

    void cleanupTestCase()
    {
        if (m_gpu.device) {
            vkDestroyCommandPool(m_gpu.device, m_gpu.pool, nullptr);
            vkDestroyDevice(m_gpu.device, nullptr);
        }
        if (m_gpu.instance) {
            vkDestroyInstance(m_gpu.instance, nullptr);
        }
    }

    /*!
     * A soft edge (a camera's: 0.2 to 0.8, a blurred step) made twice as big: sharpened, it is steeper; never beyond the
     * values around it (no halo); the flat parts as they were; unsharpened as before (the window copies' Lanczos-2).
     */
    /*!
     * Twice as big through a lens (a camera's picture made a pinhole's). A lens without distortion, its optical axis in
     * the middle and the pinhole's focal length its own: the plain enlarged copy. A strong barrel (k1 -0.3, its axis off
     * the middle, a little tangential): each output pixel has the value of the camera's picture where its ray falls by
     * the rational model (a picture whose value is its x, then its y: within a tenth of a pixel); beyond it, clear.
     */
    void throughALens()
    {
        constexpr int w = 64, h = 40;
        std::vector<float> across(size_t(w) * h), down(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                across[size_t(y) * w + x] = float(x) / 100.0f;
                down[size_t(y) * w + x] = float(y) / 100.0f;
            }
        }
        Params none{};
        none.lensCamera[0] = none.lensCamera[1] = 50.0f;
        none.lensCamera[2] = (w - 1) / 2.0f;
        none.lensCamera[3] = (h - 1) / 2.0f;
        none.focal = 50.0f;
        const std::vector<float> plain = enlarge(m_gpu, across, w, h, 0.0f);
        const std::vector<float> straight = enlarge(m_gpu, across, w, h, 0.0f, &none);
        for (size_t i = 0; i < plain.size(); ++i) {
            QVERIFY2(std::abs(plain[i] - straight[i]) < 1e-3f, qPrintable(QStringLiteral("%1: %2 vs %3").arg(i).arg(plain[i]).arg(straight[i])));
        }
        Params barrel = none;
        barrel.lensCamera[0] = 40.0f;
        barrel.lensCamera[1] = 41.0f;
        barrel.lensCamera[2] = 33.0f;
        barrel.lensCamera[3] = 18.5f;
        barrel.lensRadial[0] = -0.3f; // k1
        barrel.lensRadial[3] = 0.05f; // k4
        barrel.lensMore[2] = 0.002f; // p1
        barrel.lensMore[3] = -0.001f; // p2
        barrel.focal = 36.0f;
        const std::vector<float> xs = enlarge(m_gpu, across, w, h, 0.0f, &barrel);
        const std::vector<float> ys = enlarge(m_gpu, down, w, h, 0.0f, &barrel);
        int checked = 0, outside = 0;
        for (int oy = 0; oy < 2 * h; ++oy) {
            for (int ox = 0; ox < 2 * w; ++ox) {
                const double cx = (ox + 0.5) / 2.0 - 0.5, cy = (oy + 0.5) / 2.0 - 0.5;
                const double x = (cx - (w - 1) / 2.0) / barrel.focal, y = (cy - (h - 1) / 2.0) / barrel.focal;
                const double r2 = x * x + y * y;
                const double f = (1.0 + barrel.lensRadial[0] * r2) / (1.0 + barrel.lensRadial[3] * r2);
                const double p1 = barrel.lensMore[2], p2 = barrel.lensMore[3];
                const double u = barrel.lensCamera[0] * (x * f + 2.0 * p1 * x * y + p2 * (r2 + 2.0 * x * x)) + barrel.lensCamera[2];
                const double v = barrel.lensCamera[1] * (y * f + p1 * (r2 + 2.0 * y * y) + 2.0 * p2 * x * y) + barrel.lensCamera[3];
                const size_t i = size_t(oy) * 2 * w + ox;
                if (u < -0.5 || v < -0.5 || u > w - 0.5 || v > h - 0.5) {
                    QCOMPARE(xs[i], 0.0f);
                    ++outside;
                    continue;
                }
                if (u < 2.0 || v < 2.0 || u > w - 3.0 || v > h - 3.0) {
                    continue; // its taps reach the clamped edge
                }
                QVERIFY2(std::abs(xs[i] * 100.0f - float(u)) < 0.1f && std::abs(ys[i] * 100.0f - float(v)) < 0.1f,
                         qPrintable(QStringLiteral("(%1, %2): %3, %4 for %5, %6").arg(ox).arg(oy).arg(xs[i] * 100.0f).arg(ys[i] * 100.0f).arg(u).arg(v)));
                ++checked;
            }
        }
        QVERIFY2(checked > 4000 && outside > 0, qPrintable(QStringLiteral("%1 checked, %2 outside").arg(checked).arg(outside)));
    }

    /*!
     * A rolling shutter through the lens pass: the camera turning right while its rows are read (top first, 0.2 rad over
     * them), a vertical line straight ahead lies further left in each later row of its picture. Taken back row by row,
     * the line is straight up the middle again (its value, the picture's distance from it, about 0 down the middle
     * column); without it, it leans.
     */
    /*!
     * Through a lens at the picture's own size (one already finer than the display): without distortion, its axis in the
     * middle and the pinhole's focal length its own, the picture as it was.
     */
    void throughALensAtItsOwnSize()
    {
        constexpr int w = 48, h = 32;
        std::vector<float> picture(size_t(w) * h);
        for (int i = 0; i < w * h; ++i) {
            picture[size_t(i)] = float((i * 37) % 101) / 100.0f;
        }
        Params lens{};
        lens.lensCamera[0] = lens.lensCamera[1] = 40.0f;
        lens.lensCamera[2] = (w - 1) / 2.0f;
        lens.lensCamera[3] = (h - 1) / 2.0f;
        lens.focal = 40.0f;
        lens.rowsTurn[3] = 1.0f;
        const std::vector<float> same = enlarge(m_gpu, picture, w, h, 0.0f, &lens);
        QCOMPARE(same.size(), picture.size());
        for (size_t i = 0; i < same.size(); ++i) {
            QVERIFY2(std::abs(same[i] - picture[i]) < 2e-3f, qPrintable(QStringLiteral("%1: %2 vs %3").arg(i).arg(same[i]).arg(picture[i])));
        }
    }

    /*!
     * Shown in front of the eyes: the camera turned since the picture was taken (0.1 rad about its own y), each pixel
     * takes the picture where its ray was then (a picture whose value is its x: the middle 40 tan 0.1 pixels on);
     * turned half round, nothing of it is in view.
     */
    void shownInFrontTurnedBack()
    {
        if (!m_gpu.device) {
            QSKIP("no Vulkan device here");
        }
        constexpr int w = 64, h = 48;
        std::vector<float> picture(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                picture[size_t(y) * w + x] = float(x) * 0.01f;
            }
        }
        Params lens{};
        lens.lensCamera[0] = lens.lensCamera[1] = 40.0f;
        lens.lensCamera[2] = (w - 1) / 2.0f;
        lens.lensCamera[3] = (h - 1) / 2.0f;
        lens.focal = 40.0f;
        lens.rowsTurn[3] = 1.0f;
        const float a = 0.1f;
        lens.view[1] = std::sin(a / 2.0f);
        lens.view[3] = std::cos(a / 2.0f);
        const std::vector<float> turned = enlarge(m_gpu, picture, w, h, 0.0f, &lens);
        const int cx = w / 2, cy = h / 2;
        const float expected = (float(cx) + 40.0f * std::tan(a)) * 0.01f; // the pixel right of the middle (cx = 31.5 + 0.5)
        QVERIFY2(std::abs(turned[size_t(cy) * w + cx] - expected) < 3e-3f, qPrintable(QStringLiteral("%1 vs %2").arg(turned[size_t(cy) * w + cx]).arg(expected)));
        lens.view[1] = 1.0f;
        lens.view[3] = 0.0f;
        const std::vector<float> behind = enlarge(m_gpu, picture, w, h, 0.0f, &lens);
        QCOMPARE(*std::max_element(behind.begin(), behind.end()), 0.0f);
    }

    void rollingShutterTakenBack()
    {
        constexpr int w = 64, h = 48;
        constexpr float f = 50.0f, cx = (w - 1) / 2.0f, cy = (h - 1) / 2.0f, turn = 0.2f;
        std::vector<float> picture(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            const float s = (y + 0.5f) / h - 0.5f;
            const float line = cx - f * std::tan(turn * s); // where the line was when this row was read
            for (int x = 0; x < w; ++x) {
                picture[size_t(y) * w + x] = 0.5f + (float(x) - line) / 100.0f;
            }
        }
        Params lens{};
        lens.lensCamera[0] = lens.lensCamera[1] = f;
        lens.lensCamera[2] = cx;
        lens.lensCamera[3] = cy;
        lens.focal = f;
        lens.rowsTurn[1] = turn; // about the camera's y (down): turning right
        const std::vector<float> back = enlarge(m_gpu, picture, w, h, 0.0f, &lens);
        lens.rowsTurn[1] = 0.0f;
        const std::vector<float> leaning = enlarge(m_gpu, picture, w, h, 0.0f, &lens);
        float most = 0.0f, leaned = 0.0f;
        for (int oy = 8; oy < 2 * h - 8; ++oy) {
            // The middle column, between output pixels w - 1 and w (twice as big): their mean.
            const size_t i = size_t(oy) * 2 * w + size_t(w - 1);
            most = std::max(most, std::abs((back[i] + back[i + 1]) / 2.0f - 0.5f) * 100.0f);
            leaned = std::max(leaned, std::abs((leaning[i] + leaning[i + 1]) / 2.0f - 0.5f) * 100.0f);
        }
        QVERIFY2(most < 0.15f, qPrintable(QStringLiteral("taken back: %1 px off the middle at most").arg(most)));
        QVERIFY2(leaned > 3.0f, qPrintable(QStringLiteral("not taken back: %1 px").arg(leaned)));
    }

    void sharpenedEdgeIsSteeperWithoutHalo()
    {
        constexpr int w = 32, h = 8;
        std::vector<float> input(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                // A camera's soft edge: a step blurred (an S curve about three pixels wide).
                input[size_t(y) * w + x] = 0.2f + 0.6f / (1.0f + std::exp(-(float(x) - 16.0f) / 1.2f));
            }
        }
        const std::vector<float> plain = enlarge(m_gpu, input, w, h, 0.0f);
        const std::vector<float> sharp = enlarge(m_gpu, input, w, h, 1.0f);
        const int ow = 2 * w, row = 2 * (h / 2) * ow; // a middle row
        const auto steepest = [&](const std::vector<float> &v) {
            float most = 0.0f;
            for (int x = 1; x < ow; ++x) {
                most = std::max(most, std::abs(v[size_t(row + x)] - v[size_t(row + x - 1)]));
            }
            return most;
        };
        // The edge's width: the pixels between 10 % and 90 % of the rise.
        const auto width = [&](const std::vector<float> &v) {
            int n = 0;
            for (int x = 0; x < ow; ++x) {
                n += v[size_t(row + x)] > 0.26f && v[size_t(row + x)] < 0.74f ? 1 : 0;
            }
            return n;
        };
        QString both;
        for (int x = 24; x < 42; ++x) {
            both += QStringLiteral(" %1/%2").arg(plain[size_t(row + x)], 0, 'f', 3).arg(sharp[size_t(row + x)], 0, 'f', 3);
        }
        qInfo().noquote() << "plain/sharpened around the edge:" << both << "| width" << width(plain) << "->" << width(sharp)
                          << "| steepest" << steepest(plain) << "->" << steepest(sharp);
        QVERIFY(steepest(sharp) > steepest(plain));
        QVERIFY2(width(sharp) * 10 <= width(plain) * 8, qPrintable(QStringLiteral("%1 vs %2").arg(width(sharp)).arg(width(plain)))); // a fifth narrower
        for (int x = 0; x < ow; ++x) {
            const float v = sharp[size_t(row + x)];
            QVERIFY2(v >= 0.2f - 0.002f && v <= 0.8f + 0.002f, qPrintable(QStringLiteral("x %1: %2").arg(x).arg(v)));
        }
        // Far from the edge, flat: as it was.
        QVERIFY(std::abs(sharp[size_t(row + 6)] - 0.2f) < 0.002f);
        QVERIFY(std::abs(sharp[size_t(row + ow - 6)] - 0.8f) < 0.002f);
        QVERIFY(std::abs(plain[size_t(row + 6)] - 0.2f) < 0.002f);
    }

private:
    Gpu m_gpu;
};

QTEST_GUILESS_MAIN(TestResample)
#include "tst_resample.moc"
