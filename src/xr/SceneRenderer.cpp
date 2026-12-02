// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/SceneRenderer.hpp"

#include <QLoggingCategory>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

Q_DECLARE_LOGGING_CATEGORY(lcXr)

namespace RiftHome::Xr
{

namespace
{

const uint32_t kVertexShader[] =
#include "scene_vert.spv.h"
    ;
const uint32_t kFragmentShader[] =
#include "scene_frag.spv.h"
    ;

constexpr VkSampleCountFlagBits kSamples = VK_SAMPLE_COUNT_4_BIT;
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT;
constexpr float kNear = 0.05f;
constexpr int kMaxActiveTargets = 8;

using Room::Mat4;

struct Vertex {
    float position[3];
    float normal[3];
    float uv0[2];
    float uv1[2];
    float tangent[4];
};

//! The scene shaders' Frame uniform block (std140).
struct FrameData {
    float viewProjection[4][16]; //!< the eyes, then their mirror images
    float eye[4][4];
    float skyFromWorld[16];
    float irradiance[9][4];
    float lightDirection[2][4];
    float lightColour[2][4];
    float params[4];
    float mirror[4];
    float eyeRight[2][4];
    float eyeUp[2][4];
    float params2[4];
};
static_assert(sizeof(FrameData) == 704);

//! A material as the fragment shader reads it (std430).
struct MaterialData {
    float baseColor[4];
    float emissive[4];
    float pbr[4];
    float misc[4];
    float textures[10][4];
};
static_assert(sizeof(MaterialData) == 224);

struct Push {
    int32_t eye;
    int32_t node;
    int32_t material;
    int32_t firstVertex;
    int32_t morphBase;
    int32_t vertexCount;
    int32_t targetCount;
    int32_t pass; //!< 0 drawn, 1 the mirror itself, 2 into the mirror image
    int32_t targets[8];
    float weights[8];
};
static_assert(sizeof(Push) == 96);

Mat4 fromPose(const Spatial::Pose &pose)
{
    return Mat4::fromTrs({pose.position.x, pose.position.y, pose.position.z}, {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                         {1.0f, 1.0f, 1.0f});
}

//! OpenXR's field of view as Vulkan's clip space (y down), depth reversed with no far plane: 1 at kNear, 0 at infinity.
Mat4 projection(const EyeView &view)
{
    const float left = std::tan(view.angleLeft);
    const float right = std::tan(view.angleRight);
    const float up = std::tan(view.angleUp);
    const float down = std::tan(view.angleDown);
    const float width = right - left;
    const float height = down - up;
    Mat4 r;
    r.m = {};
    r.m[0] = 2.0f / width;
    r.m[8] = (right + left) / width;
    r.m[5] = 2.0f / height;
    r.m[9] = (up + down) / height;
    r.m[10] = 0.0f;
    r.m[11] = -1.0f;
    r.m[14] = kNear;
    return r;
}

//! The inverse transpose of @p m's upper 3x3 (normals' matrix), in a Mat4; its determinant's sign in @p mirrored.
Mat4 normalMatrix(const Mat4 &m, bool *mirrored)
{
    const float a = m.m[0], b = m.m[4], c = m.m[8];
    const float d = m.m[1], e = m.m[5], f = m.m[9];
    const float g = m.m[2], h = m.m[6], i = m.m[10];
    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    *mirrored = det < 0.0f;
    const float s = std::fabs(det) > 1e-20f ? 1.0f / det : 0.0f;
    // The inverse's transpose: the cofactors over the determinant.
    Mat4 n;
    n.m = {(e * i - f * h) * s, -(b * i - c * h) * s, (b * f - c * e) * s, 0,
           -(d * i - f * g) * s, (a * i - c * g) * s, -(a * f - c * d) * s, 0,
           (d * h - e * g) * s, -(a * h - b * g) * s, (a * e - b * d) * s, 0,
           0, 0, 0, 1};
    return n;
}

void toMaterial(const Room::Material &m, MaterialData &out)
{
    std::memcpy(out.baseColor, m.baseColor.data(), sizeof(out.baseColor));
    out.emissive[0] = m.emissive[0];
    out.emissive[1] = m.emissive[1];
    out.emissive[2] = m.emissive[2];
    out.emissive[3] = m.emissiveStrength;
    out.pbr[0] = m.metallic;
    out.pbr[1] = m.roughness;
    out.pbr[2] = m.normalScale;
    out.pbr[3] = m.occlusionStrength;
    out.misc[0] = m.alphaCutoff;
    out.misc[1] = m.ior;
    out.misc[2] = m.alphaMode == Room::AlphaMode::Mask ? 1.0f : m.alphaMode == Room::AlphaMode::Blend ? 2.0f : 0.0f;
    out.misc[3] = m.unlit ? 1.0f : 0.0f;
    const Room::TextureRef *textureSlots[5] = {&m.baseColorTexture, &m.metallicRoughnessTexture, &m.normalTexture, &m.occlusionTexture, &m.emissiveTexture};
    for (int s = 0; s < 5; ++s) {
        const std::array<float, 6> t = textureSlots[s]->matrix();
        out.textures[s * 2][0] = t[0];
        out.textures[s * 2][1] = t[1];
        out.textures[s * 2][2] = t[2];
        out.textures[s * 2][3] = textureSlots[s]->texCoord == 1 ? 1.0f : 0.0f;
        out.textures[s * 2 + 1][0] = t[3];
        out.textures[s * 2 + 1][1] = t[4];
        out.textures[s * 2 + 1][2] = t[5];
        out.textures[s * 2 + 1][3] = 0.0f;
    }
}

VkSamplerAddressMode addressMode(int wrap)
{
    switch (wrap) {
    case 33071:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 33648:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

//! E5B9G9R9 back to RGB (for a GPU that cannot sample it: the sky as 16-bit floats instead).
void unpackRgb9e5(uint32_t v, float *rgb)
{
    const float scale = std::exp2(float(int(v >> 27) - 15 - 9));
    rgb[0] = float(v & 511u) * scale;
    rgb[1] = float((v >> 9) & 511u) * scale;
    rgb[2] = float((v >> 18) & 511u) * scale;
}

uint16_t toHalf(float f)
{
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int exponent = int((x >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = x & 0x7fffffu;
    if (exponent <= 0) {
        return uint16_t(sign);
    }
    if (exponent >= 31) {
        return uint16_t(sign | 0x7bffu);
    }
    mantissa += 0x1000u; // round
    if (mantissa & 0x800000u) {
        mantissa = 0;
        return uint16_t(sign | (uint32_t(exponent + 1) << 10));
    }
    return uint16_t(sign | (uint32_t(exponent) << 10) | (mantissa >> 13));
}

} // namespace

uint32_t SceneRenderer::memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(m_physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool SceneRenderer::createAttachment(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, Attachment &out,
                                     VkSampleCountFlagBits samples)
{
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {m_width, m_height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if (vkCreateImage(m_device, &ici, nullptr, &out.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(m_device, out.image, &req);
    uint32_t type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT);
    if (type == UINT32_MAX) {
        type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (type == UINT32_MAX || vkAllocateMemory(m_device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindImageMemory(m_device, out.image, out.memory, 0);
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = out.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0, 1, 0, 1};
    return vkCreateImageView(m_device, &ivci, nullptr, &out.view) == VK_SUCCESS;
}

bool SceneRenderer::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, Buffer &out)
{
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = std::max<VkDeviceSize>(size, 16);
    bci.usage = usage | (hostVisible ? 0 : VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (vkCreateBuffer(m_device, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(m_device, out.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memoryType(req.memoryTypeBits, hostVisible ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                                     : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(m_device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindBufferMemory(m_device, out.buffer, out.memory, 0);
    if (hostVisible && vkMapMemory(m_device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS) {
        return false;
    }
    return true;
}

bool SceneRenderer::beginOnce(VkCommandBuffer &cmd)
{
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = m_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(m_device, &cbai, &cmd) != VK_SUCCESS) {
        return false;
    }
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(cmd, &cbbi) == VK_SUCCESS;
}

bool SceneRenderer::endOnce(VkCommandBuffer cmd)
{
    vkEndCommandBuffer(cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(m_device, &fci, nullptr, &fence);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    const bool ok = vkQueueSubmit(m_queue, 1, &submit, fence) == VK_SUCCESS && vkWaitForFences(m_device, 1, &fence, VK_TRUE, 30'000'000'000ull) == VK_SUCCESS;
    vkDestroyFence(m_device, fence, nullptr);
    vkFreeCommandBuffers(m_device, m_pool, 1, &cmd);
    return ok;
}

bool SceneRenderer::upload(const void *data, VkDeviceSize size, Buffer &target)
{
    Buffer staging;
    if (!createBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, staging)) {
        return false;
    }
    std::memcpy(staging.mapped, data, size_t(size));
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ok = beginOnce(cmd);
    if (ok) {
        const VkBufferCopy region{0, 0, size};
        vkCmdCopyBuffer(cmd, staging.buffer, target.buffer, 1, &region);
        ok = endOnce(cmd);
    }
    vkDestroyBuffer(m_device, staging.buffer, nullptr);
    vkFreeMemory(m_device, staging.memory, nullptr);
    return ok;
}

bool SceneRenderer::uploadImage(VkFormat format, int width, int height, const std::vector<const void *> &levels, const std::vector<VkDeviceSize> &sizes,
                                Texture &out)
{
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {uint32_t(width), uint32_t(height), 1};
    ici.mipLevels = uint32_t(levels.size());
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vkCreateImage(m_device, &ici, nullptr, &out.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(m_device, out.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(m_device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindImageMemory(m_device, out.image, out.memory, 0);
    VkDeviceSize total = 0;
    for (const VkDeviceSize s : sizes) {
        total += (s + 15) & ~VkDeviceSize(15);
    }
    Buffer staging;
    if (!createBuffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, staging)) {
        return false;
    }
    std::vector<VkBufferImageCopy> regions;
    VkDeviceSize offset = 0;
    for (size_t l = 0; l < levels.size(); ++l) {
        std::memcpy(static_cast<char *>(staging.mapped) + offset, levels[l], size_t(sizes[l]));
        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(l), 0, 1};
        region.imageExtent = {uint32_t(std::max(1, width >> l)), uint32_t(std::max(1, height >> l)), 1};
        regions.push_back(region);
        offset += (sizes[l] + 15) & ~VkDeviceSize(15);
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ok = beginOnce(cmd);
    if (ok) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = out.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, uint32_t(levels.size()), 0, 1};
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        vkCmdCopyBufferToImage(cmd, staging.buffer, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        ok = endOnce(cmd);
    }
    vkDestroyBuffer(m_device, staging.buffer, nullptr);
    vkFreeMemory(m_device, staging.memory, nullptr);
    if (!ok) {
        return false;
    }
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = out.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, uint32_t(levels.size()), 0, 1};
    return vkCreateImageView(m_device, &ivci, nullptr, &out.view) == VK_SUCCESS;
}

VkSampler SceneRenderer::sampler(const Room::Texture *texture, bool sky)
{
    const int wrapS = sky ? 10497 : texture ? texture->wrapS : 10497;
    const int wrapT = sky ? 33071 : texture ? texture->wrapT : 10497;
    const bool nearest = texture && texture->nearest;
    const auto key = std::make_tuple(wrapS, wrapT, nearest, sky);
    if (const auto it = m_samplers.find(key); it != m_samplers.end()) {
        return it->second;
    }
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = addressMode(wrapS);
    sci.addressModeV = addressMode(wrapT);
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    // Surfaces seen at a slant (the water, the ground) stay sharp: anisotropic filtering where the GPU offers it.
    sci.anisotropyEnable = m_anisotropy && !sky ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy = 8.0f;
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(m_device, &sci, nullptr, &s);
    m_samplers[key] = s;
    return s;
}

bool SceneRenderer::createMirror(uint32_t width, uint32_t height)
{
    m_reflectionWidth = width;
    m_reflectionHeight = height;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 2;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vkCreateImage(m_device, &ici, nullptr, &m_reflection.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(m_device, m_reflection.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(m_device, &mai, nullptr, &m_reflection.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindImageMemory(m_device, m_reflection.image, m_reflection.memory, 0);
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = m_reflection.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.format = ici.format;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
    if (vkCreateImageView(m_device, &ivci, nullptr, &m_reflection.view) != VK_SUCCESS) {
        return false;
    }
    for (uint32_t eye = 0; eye < 2; ++eye) {
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, eye, 1};
        if (vkCreateImageView(m_device, &ivci, nullptr, &m_reflectionLayers[eye]) != VK_SUCCESS) {
            return false;
        }
    }
    if (m_mirrorDraw < 0) {
        // No mirror: never drawn into, only bound (and in a layout that may be sampled).
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (!beginOnce(cmd)) {
            return false;
        }
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = m_reflection.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        return endOnce(cmd);
    }
    // The mirror image's pass: one sample (the water ripples it anyway), 16-bit float (linear, highlights kept),
    // read by the water right after.
    VkAttachmentDescription attachments[2]{};
    attachments[0] = {0, VK_FORMAT_R16G16B16A16_SFLOAT, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE,
                      VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    attachments[1] = {0, kDepthFormat, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference colourRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colourRef;
    subpass.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency dependencies[2]{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependencies[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 2;
    rpci.pAttachments = attachments;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = 2;
    rpci.pDependencies = dependencies;
    if (vkCreateRenderPass(m_device, &rpci, nullptr, &m_reflectionPass) != VK_SUCCESS) {
        return false;
    }
    for (size_t eye = 0; eye < 2; ++eye) {
        if (!createAttachment(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, m_reflectionDepth[eye], VK_SAMPLE_COUNT_1_BIT)) {
            return false;
        }
        const VkImageView views[2] = {m_reflectionLayers[eye], m_reflectionDepth[eye].view};
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fci.renderPass = m_reflectionPass;
        fci.attachmentCount = 2;
        fci.pAttachments = views;
        fci.width = width;
        fci.height = height;
        fci.layers = 1;
        if (vkCreateFramebuffer(m_device, &fci, nullptr, &m_reflectionFramebuffers[eye]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

bool SceneRenderer::init(VkPhysicalDevice physical, VkDevice device, VkQueue queue, VkCommandPool pool, VkFormat format, uint32_t width,
                         uint32_t height, const std::array<std::vector<VkImage>, 2> &images, const Room::PreparedRoom &room)
{
    m_physical = physical;
    m_device = device;
    m_queue = queue;
    m_pool = pool;
    m_width = width;
    m_height = height;
    const auto fail = [this](const char *what) {
        qCWarning(lcXr) << "room scene: not drawn (" << what << ")";
        destroy();
        return false;
    };
    // Anisotropic filtering only where the device was made with it (Rift Home's device enables no features yet).
    m_anisotropy = false;

    // Multisampled colour and depth, resolved into the eye's swapchain image.
    VkAttachmentDescription attachments[3]{};
    attachments[0] = {0, format, kSamples, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    attachments[1] = {0, kDepthFormat, kSamples, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    attachments[2] = {0, format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference colourRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    const VkAttachmentReference resolveRef{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colourRef;
    subpass.pResolveAttachments = &resolveRef;
    subpass.pDepthStencilAttachment = &depthRef;
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = 3;
    rpci.pAttachments = attachments;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = 1;
    rpci.pDependencies = &dependency;
    if (vkCreateRenderPass(device, &rpci, nullptr, &m_renderPass) != VK_SUCCESS) {
        return fail("render pass");
    }
    for (int eye = 0; eye < 2; ++eye) {
        if (!createAttachment(format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, m_colour[size_t(eye)])
            || !createAttachment(kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, m_depth[size_t(eye)])) {
            return fail("attachments");
        }
        for (VkImage image : images[size_t(eye)]) {
            VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            ivci.image = image;
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = format;
            ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            if (vkCreateImageView(device, &ivci, nullptr, &view) != VK_SUCCESS) {
                return fail("swapchain views");
            }
            m_targetViews[size_t(eye)].push_back(view);
            const VkImageView views[3] = {m_colour[size_t(eye)].view, m_depth[size_t(eye)].view, view};
            VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fci.renderPass = m_renderPass;
            fci.attachmentCount = 3;
            fci.pAttachments = views;
            fci.width = width;
            fci.height = height;
            fci.layers = 1;
            VkFramebuffer framebuffer = VK_NULL_HANDLE;
            if (vkCreateFramebuffer(device, &fci, nullptr, &framebuffer) != VK_SUCCESS) {
                return fail("framebuffers");
            }
            m_framebuffers[size_t(eye)].push_back(framebuffer);
        }
    }

    // Geometry: every primitive of every node drawn, in one vertex and one index buffer; morph targets' deltas in one
    // storage buffer.
    const Room::Scene &scene = room.scene;
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<float> morph;
    std::vector<bool> drawn(scene.nodes.size(), false);
    const std::function<void(int)> mark = [&](int i) {
        drawn[size_t(i)] = true;
        for (const int c : scene.nodes[size_t(i)].children) {
            mark(c);
        }
    };
    for (const int root : scene.roots) {
        mark(root);
    }
    m_baseMaterials = scene.materials;
    const int defaultMaterial = int(m_baseMaterials.size());
    m_baseMaterials.push_back(Room::Material{}); // glTF's default: white, metallic 1, roughness 1
    struct Placed {
        int32_t vertexOffset;
        uint32_t firstIndex;
        int morphBase;
    };
    std::map<std::pair<int, int>, Placed> placed; // (mesh, primitive): a mesh drawn by several nodes is uploaded once
    for (size_t n = 0; n < scene.nodes.size(); ++n) {
        const int meshIndex = scene.nodes[n].mesh;
        if (!drawn[n] || meshIndex < 0) {
            continue;
        }
        const Room::Mesh &mesh = scene.meshes[size_t(meshIndex)];
        for (size_t pi = 0; pi < mesh.primitives.size(); ++pi) {
            const Room::Primitive &p = mesh.primitives[pi];
            const size_t count = p.vertexCount();
            auto it = placed.find({meshIndex, int(pi)});
            if (it == placed.end()) {
                Placed at{int32_t(vertices.size()), uint32_t(indices.size()), int(morph.size() / 4)};
                for (size_t v = 0; v < count; ++v) {
                    Vertex vx{};
                    std::copy_n(&p.positions[v * 3], 3, vx.position);
                    std::copy_n(&p.normals[v * 3], 3, vx.normal);
                    std::copy_n(&p.uv0[v * 2], 2, vx.uv0);
                    std::copy_n(&p.uv1[v * 2], 2, vx.uv1);
                    if (!p.tangents.empty()) {
                        std::copy_n(&p.tangents[v * 4], 4, vx.tangent);
                        if (vx.tangent[3] == 0.0f) {
                            vx.tangent[3] = 1.0f;
                        }
                    }
                    vertices.push_back(vx);
                }
                indices.insert(indices.end(), p.indices.begin(), p.indices.end());
                for (const Room::MorphTarget &t : p.targets) {
                    for (size_t v = 0; v < count; ++v) {
                        for (int k = 0; k < 3; ++k) {
                            morph.push_back(t.positions.empty() ? 0.0f : t.positions[v * 3 + size_t(k)]);
                        }
                        morph.push_back(0.0f);
                        for (int k = 0; k < 3; ++k) {
                            morph.push_back(t.normals.empty() ? 0.0f : t.normals[v * 3 + size_t(k)]);
                        }
                        morph.push_back(0.0f);
                    }
                }
                it = placed.emplace(std::make_pair(meshIndex, int(pi)), at).first;
            }
            Draw d;
            d.node = int(n);
            d.material = p.material >= 0 ? p.material : defaultMaterial;
            d.firstIndex = it->second.firstIndex;
            d.indexCount = uint32_t(p.indices.size());
            d.vertexOffset = it->second.vertexOffset;
            d.vertexCount = int(count);
            d.morphBase = it->second.morphBase;
            d.targetCount = int(p.targets.size());
            d.blend = m_baseMaterials[size_t(d.material)].alphaMode == Room::AlphaMode::Blend;
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            for (size_t v = 0; v < count; ++v) {
                for (int k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], p.positions[v * 3 + size_t(k)]);
                    hi[k] = std::max(hi[k], p.positions[v * 3 + size_t(k)]);
                }
            }
            d.centre = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
            m_draws.push_back(d);
        }
    }
    if (m_draws.empty()) {
        return fail("the scene has nothing to draw");
    }
    // The mirror: the largest flat, level, smooth (roughness up to 0.3), lit surface: water, a polished floor.
    {
        Room::SceneState start;
        scene.evaluate(0.0, start);
        float largest = 1.0f; // square metres, at least
        for (size_t di = 0; di < m_draws.size(); ++di) {
            const Draw &d = m_draws[di];
            const Room::Material &m = m_baseMaterials[size_t(d.material)];
            if (m.unlit || m.roughness > 0.3f || m.alphaMode == Room::AlphaMode::Blend || m.metallicRoughnessTexture.texture >= 0) {
                continue;
            }
            const Room::Primitive *primitive = nullptr;
            const Room::Mesh &mesh = scene.meshes[size_t(scene.nodes[size_t(d.node)].mesh)];
            for (const Room::Primitive &p : mesh.primitives) {
                if (uint32_t(p.indices.size()) == d.indexCount && int(p.vertexCount()) == d.vertexCount) {
                    primitive = &p;
                }
            }
            if (!primitive) {
                continue;
            }
            const Mat4 &world = start.world[size_t(d.node)];
            float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
            double sumY = 0.0, upward = 0.0;
            for (size_t v = 0; v < primitive->vertexCount(); ++v) {
                const std::array<float, 3> w = world.transformPoint({primitive->positions[v * 3], primitive->positions[v * 3 + 1], primitive->positions[v * 3 + 2]});
                for (int k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], w[size_t(k)]);
                    hi[k] = std::max(hi[k], w[size_t(k)]);
                }
                sumY += w[1];
                // Its normal's upward part (the world matrix's rotation; scale does not tip it over).
                const float *n = &primitive->normals[v * 3];
                upward += world.m[1] * n[0] + world.m[5] * n[1] + world.m[9] * n[2] > 0.0f ? 1.0 : 0.0;
            }
            const float area = (hi[0] - lo[0]) * (hi[2] - lo[2]);
            const auto count = double(primitive->vertexCount());
            if (hi[1] - lo[1] < 0.3f && upward / count > 0.95 && area > largest) {
                largest = area;
                m_mirrorDraw = int(di);
                m_mirrorHeight = float(sumY / count);
            }
        }
        if (m_mirrorDraw >= 0) {
            qCInfo(lcXr).noquote() << QStringLiteral("room scene: %1 reflects the scene (a mirror at %2 m)")
                                          .arg(scene.nodes[size_t(m_draws[size_t(m_mirrorDraw)].node)].name)
                                          .arg(double(m_mirrorHeight), 0, 'f', 2);
        }
    }
    if (!createMirror(m_mirrorDraw >= 0 ? width : 1, m_mirrorDraw >= 0 ? height : 1)) {
        return fail("the mirror image");
    }
    morph.resize(std::max<size_t>(morph.size(), 4));
    if (!createBuffer(vertices.size() * sizeof(Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, m_vertices)
        || !upload(vertices.data(), vertices.size() * sizeof(Vertex), m_vertices)
        || !createBuffer(indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false, m_indices)
        || !upload(indices.data(), indices.size() * sizeof(uint32_t), m_indices)
        || !createBuffer(morph.size() * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, m_morph)
        || !upload(morph.data(), morph.size() * sizeof(float), m_morph)) {
        return fail("geometry buffers");
    }

    // The pictures: each with its mip levels, colour as sRGB, data as is; then white and a flat normal for slots a
    // material leaves empty.
    for (const Room::ImageLevels &image : room.images) {
        std::vector<const void *> levels;
        std::vector<VkDeviceSize> sizes;
        for (const QByteArray &l : image.levels) {
            levels.push_back(l.constData());
            sizes.push_back(VkDeviceSize(l.size()));
        }
        Texture t;
        if (!uploadImage(image.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, image.width, image.height, levels, sizes, t)) {
            return fail("a picture");
        }
        m_textures.push_back(t);
    }
    const uint32_t white = 0xffffffffu, flat = 0xffff8080u; // RGBA bytes: (255,255,255,255), (128,128,255,255)
    for (const uint32_t *pixel : {&white, &flat}) {
        Texture t;
        if (!uploadImage(pixel == &white ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, 1, 1, {pixel}, {4}, t)) {
            return fail("default pictures");
        }
        m_textures.push_back(t);
    }
    const int whiteTexture = int(room.images.size());
    const int flatTexture = whiteTexture + 1;
    // The sky for reflections at its own size (a smaller one made the mountains blocky in calm water), shared-exponent
    // where the GPU samples it, else 16-bit floats.
    {
        const Room::SkyLighting &sky = room.skyLighting;
        m_skyLevels = int(sky.levels.size());
        m_skyWidth = sky.width;
        m_irradiance = sky.irradiance;
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &props);
        const bool shared = (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        std::vector<std::vector<uint16_t>> halves;
        std::vector<const void *> levels;
        std::vector<VkDeviceSize> sizes;
        for (const std::vector<uint32_t> &l : sky.levels) {
            if (shared) {
                levels.push_back(l.data());
                sizes.push_back(l.size() * 4);
            } else {
                std::vector<uint16_t> h(l.size() * 4);
                for (size_t i = 0; i < l.size(); ++i) {
                    float rgb[3];
                    unpackRgb9e5(l[i], rgb);
                    h[i * 4] = toHalf(rgb[0]);
                    h[i * 4 + 1] = toHalf(rgb[1]);
                    h[i * 4 + 2] = toHalf(rgb[2]);
                    h[i * 4 + 3] = toHalf(1.0f);
                }
                halves.push_back(std::move(h));
                levels.push_back(halves.back().data());
                sizes.push_back(halves.back().size() * 2);
            }
        }
        if (levels.empty() || !uploadImage(shared ? VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT, sky.width, sky.height, levels, sizes, m_sky)) {
            return fail("the sky's picture");
        }
    }
    m_textureImage.clear();
    for (const Room::Texture &t : scene.textures) {
        m_textureImage.push_back(t.image);
    }

    // Lights: directional ones, on the nodes carrying them.
    m_lights = scene.lights;
    m_lightNodes.assign(scene.lights.size(), -1);
    for (size_t n = 0; n < scene.nodes.size(); ++n) {
        if (drawn[n] && scene.nodes[n].light >= 0 && scene.nodes[n].light < int(scene.lights.size())) {
            m_lightNodes[size_t(scene.nodes[n].light)] = int(n);
        }
    }

    // Per-frame data, rewritten every frame.
    if (!createBuffer(sizeof(FrameData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, m_frame)
        || !createBuffer(scene.nodes.size() * 2 * sizeof(Mat4) + 64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, m_nodes)
        || !createBuffer(m_baseMaterials.size() * sizeof(MaterialData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, m_materials)) {
        return fail("frame buffers");
    }

    // Descriptors: the frame's, and a set of pictures a material.
    const VkDescriptorSetLayoutBinding frameBindings[6] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 6;
    dslci.pBindings = frameBindings;
    VkDescriptorSetLayoutBinding materialBindings[5];
    for (uint32_t i = 0; i < 5; ++i) {
        materialBindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo mslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    mslci.bindingCount = 5;
    mslci.pBindings = materialBindings;
    if (vkCreateDescriptorSetLayout(device, &dslci, nullptr, &m_frameLayout) != VK_SUCCESS
        || vkCreateDescriptorSetLayout(device, &mslci, nullptr, &m_materialLayout) != VK_SUCCESS) {
        return fail("descriptor layouts");
    }
    const uint32_t materialCount = uint32_t(m_baseMaterials.size());
    const VkDescriptorPoolSize poolSizes[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
                                               {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
                                               {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 + materialCount * 5}};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1 + materialCount;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(device, &dpci, nullptr, &m_descriptorPool) != VK_SUCCESS) {
        return fail("descriptor pool");
    }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = m_descriptorPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &m_frameLayout;
    if (vkAllocateDescriptorSets(device, &dsai, &m_frameSet) != VK_SUCCESS) {
        return fail("descriptor sets");
    }
    {
        const VkDescriptorBufferInfo frameInfo{m_frame.buffer, 0, sizeof(FrameData)};
        const VkDescriptorBufferInfo nodeInfo{m_nodes.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo materialInfo{m_materials.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorBufferInfo morphInfo{m_morph.buffer, 0, VK_WHOLE_SIZE};
        const VkDescriptorImageInfo skyInfo{sampler(nullptr, true), m_sky.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        Room::Texture clamped;
        clamped.wrapS = clamped.wrapT = 33071;
        const VkDescriptorImageInfo reflectionInfo{sampler(&clamped, false), m_reflection.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet writes[6];
        for (uint32_t i = 0; i < 6; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = m_frameSet;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = frameBindings[i].descriptorType;
        }
        writes[0].pBufferInfo = &frameInfo;
        writes[1].pBufferInfo = &nodeInfo;
        writes[2].pBufferInfo = &materialInfo;
        writes[3].pBufferInfo = &morphInfo;
        writes[4].pImageInfo = &skyInfo;
        writes[5].pImageInfo = &reflectionInfo;
        vkUpdateDescriptorSets(device, 6, writes, 0, nullptr);
    }
    m_materialSets.resize(materialCount, VK_NULL_HANDLE);
    for (uint32_t mi = 0; mi < materialCount; ++mi) {
        dsai.pSetLayouts = &m_materialLayout;
        if (vkAllocateDescriptorSets(device, &dsai, &m_materialSets[mi]) != VK_SUCCESS) {
            return fail("material descriptor sets");
        }
        const Room::Material &m = m_baseMaterials[mi];
        const Room::TextureRef *textureSlots[5] = {&m.baseColorTexture, &m.metallicRoughnessTexture, &m.normalTexture, &m.occlusionTexture, &m.emissiveTexture};
        VkDescriptorImageInfo infos[5];
        VkWriteDescriptorSet writes[5];
        for (int s = 0; s < 5; ++s) {
            const int t = textureSlots[s]->texture;
            const Room::Texture *texture = t >= 0 ? &scene.textures[size_t(t)] : nullptr;
            const int image = texture ? texture->image : (s == 2 ? flatTexture : whiteTexture);
            infos[s] = {sampler(texture, false), m_textures[size_t(image)].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[s] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[s].dstSet = m_materialSets[mi];
            writes[s].dstBinding = uint32_t(s);
            writes[s].descriptorCount = 1;
            writes[s].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[s].pImageInfo = &infos[s];
        }
        vkUpdateDescriptorSets(device, 5, writes, 0, nullptr);
    }

    // The pipelines: opaque, cut-out (alpha to coverage), see-through (premultiplied, behind to front); each culling
    // back faces or double-sided.
    const VkDescriptorSetLayout setLayouts[2] = {m_frameLayout, m_materialLayout};
    const VkPushConstantRange range{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 2;
    plci.pSetLayouts = setLayouts;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &plci, nullptr, &m_layout) != VK_SUCCESS) {
        return fail("pipeline layout");
    }
    VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(kVertexShader);
    smci.pCode = kVertexShader;
    vkCreateShaderModule(device, &smci, nullptr, &vertex);
    smci.codeSize = sizeof(kFragmentShader);
    smci.pCode = kFragmentShader;
    vkCreateShaderModule(device, &smci, nullptr, &fragment);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vertex, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fragment, "main", nullptr};
    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription attributes[5] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
                                                             {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
                                                             {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv0)},
                                                             {3, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv1)},
                                                             {4, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, tangent)}};
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &binding;
    vertexInput.vertexAttributeDescriptionCount = 5;
    vertexInput.pVertexAttributeDescriptions = attributes;
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, {width, height}};
    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;
    const auto make = [&](int mode, bool doubleSided, VkRenderPass renderPass, VkSampleCountFlagBits samples) -> VkPipeline {
        {
            VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = doubleSided ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
            // glTF's front faces wind counter-clockwise; with the projection's y flipped for Vulkan's y-down framebuffer
            // they stay counter-clockwise by Vulkan's own measure (its area formula is for y down).
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
            multisample.rasterizationSamples = samples;
            multisample.alphaToCoverageEnable = mode == 1 && samples != VK_SAMPLE_COUNT_1_BIT ? VK_TRUE : VK_FALSE;
            VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
            depth.depthTestEnable = VK_TRUE;
            depth.depthWriteEnable = mode == 2 ? VK_FALSE : VK_TRUE;
            depth.depthCompareOp = VK_COMPARE_OP_GREATER; // reversed: nearer is larger
            VkPipelineColorBlendAttachmentState blendAttachment{};
            blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            if (mode == 2) {
                blendAttachment.blendEnable = VK_TRUE;
                blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
                blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
            }
            VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
            blend.attachmentCount = 1;
            blend.pAttachments = &blendAttachment;
            VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            gpci.stageCount = 2;
            gpci.pStages = stages;
            gpci.pVertexInputState = &vertexInput;
            gpci.pInputAssemblyState = &assembly;
            gpci.pViewportState = &viewportState;
            gpci.pRasterizationState = &raster;
            gpci.pMultisampleState = &multisample;
            gpci.pDepthStencilState = &depth;
            gpci.pColorBlendState = &blend;
            gpci.layout = m_layout;
            gpci.renderPass = renderPass;
            VkPipeline made = VK_NULL_HANDLE;
            if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpci, nullptr, &made) != VK_SUCCESS) {
                return VK_NULL_HANDLE;
            }
            return made;
        }
    };
    bool made = true;
    for (int mode = 0; mode < 3 && made; ++mode) {
        for (const bool doubleSided : {false, true}) {
            m_pipelines.push_back(make(mode, doubleSided, m_renderPass, kSamples));
            made = made && m_pipelines.back() != VK_NULL_HANDLE;
        }
        if (m_reflectionPass != VK_NULL_HANDLE) {
            // A mirror image turns triangles over: drawn double-sided.
            m_reflectionPipelines.push_back(make(mode, true, m_reflectionPass, VK_SAMPLE_COUNT_1_BIT));
            made = made && m_reflectionPipelines.back() != VK_NULL_HANDLE;
        }
    }
    vkDestroyShaderModule(device, vertex, nullptr);
    vkDestroyShaderModule(device, fragment, nullptr);
    if (!made) {
        return fail("pipelines");
    }
    m_nodeTargets.assign(scene.nodes.size(), {});
    m_nodeWeights.assign(scene.nodes.size(), {});
    m_mirrored.assign(scene.nodes.size(), false);
    qCInfo(lcXr).noquote() << QStringLiteral("room scene: %1 triangles in %2 draws, %3 pictures, the sky %4x%5 for its reflections (%6 levels), %7x%8 an eye, 4x multisampled")
                                  .arg(scene.triangleCount())
                                  .arg(m_draws.size())
                                  .arg(room.images.size())
                                  .arg(room.skyLighting.width)
                                  .arg(room.skyLighting.height)
                                  .arg(m_skyLevels)
                                  .arg(width)
                                  .arg(height);
    return true;
}

void SceneRenderer::update(const Room::SceneState &state, const Spatial::Pose &roomPose, float brightness, const std::array<EyeView, 2> &eyes)
{
    if (!ready()) {
        return;
    }
    const Mat4 room = fromPose(roomPose);
    // Nodes: world matrices in the frame's space, and their normals' matrices.
    auto *nodes = static_cast<Mat4 *>(m_nodes.mapped);
    for (size_t n = 0; n < state.world.size(); ++n) {
        const Mat4 world = room * state.world[n];
        bool mirrored = false;
        nodes[n * 2] = world;
        nodes[n * 2 + 1] = normalMatrix(world, &mirrored);
        m_mirrored[n] = mirrored;
        // Morph weights: the strongest few (8 at once).
        m_nodeTargets[n].clear();
        m_nodeWeights[n].clear();
        if (n < state.weights.size()) {
            std::vector<int> order;
            for (size_t t = 0; t < state.weights[n].size(); ++t) {
                if (std::fabs(state.weights[n][t]) > 1e-5f) {
                    order.push_back(int(t));
                }
            }
            std::sort(order.begin(), order.end(), [&](int a, int b) {
                return std::fabs(state.weights[n][size_t(a)]) > std::fabs(state.weights[n][size_t(b)]);
            });
            order.resize(std::min<size_t>(order.size(), kMaxActiveTargets));
            for (const int t : order) {
                m_nodeTargets[n].push_back(t);
                m_nodeWeights[n].push_back(state.weights[n][size_t(t)]);
            }
        }
    }
    // Materials: their values now (animated ones too), then the default.
    auto *materials = static_cast<MaterialData *>(m_materials.mapped);
    for (size_t m = 0; m < m_baseMaterials.size(); ++m) {
        toMaterial(m < state.materials.size() ? state.materials[m] : m_baseMaterials[m], materials[m]);
    }
    // The frame: the eyes, the sky's turn, its light, the lights.
    FrameData frame{};
    // The mirror's plane in the frame's space (level in the room's), and the reflection across it.
    const Spatial::Vec3 up = roomPose.orientation.rotate({0.0f, 1.0f, 0.0f});
    const Spatial::Vec3 onMirror = roomPose.transform({0.0f, m_mirrorHeight, 0.0f});
    const float planeDistance = up.x * onMirror.x + up.y * onMirror.y + up.z * onMirror.z;
    Mat4 reflect;
    const float n[3] = {up.x, up.y, up.z};
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) {
            reflect.m[size_t(c * 4 + r)] = (c == r ? 1.0f : 0.0f) - 2.0f * n[r] * n[c];
        }
        reflect.m[size_t(12 + c)] = 2.0f * planeDistance * n[c];
    }
    frame.mirror[0] = up.x;
    frame.mirror[1] = up.y;
    frame.mirror[2] = up.z;
    frame.mirror[3] = planeDistance;
    for (int e = 0; e < 2; ++e) {
        const EyeView &view = eyes[size_t(e)];
        const Mat4 clip = projection(view) * fromPose(view.pose.inverse());
        const Mat4 mirrored = clip * reflect;
        std::memcpy(frame.viewProjection[e], clip.m.data(), sizeof(frame.viewProjection[e]));
        std::memcpy(frame.viewProjection[e + 2], mirrored.m.data(), sizeof(frame.viewProjection[e + 2]));
        const Spatial::Vec3 p = view.pose.position;
        const float above = up.x * p.x + up.y * p.y + up.z * p.z - planeDistance;
        frame.eye[e][0] = p.x;
        frame.eye[e][1] = p.y;
        frame.eye[e][2] = p.z;
        frame.eye[e + 2][0] = p.x - 2.0f * above * up.x;
        frame.eye[e + 2][1] = p.y - 2.0f * above * up.y;
        frame.eye[e + 2][2] = p.z - 2.0f * above * up.z;
        // Where a reflection turned by an angle lands in the mirror image: the eye's axes, its picture's size a radian.
        const Spatial::Vec3 right = view.pose.orientation.rotate({1.0f, 0.0f, 0.0f});
        const Spatial::Vec3 eyeUp = view.pose.orientation.rotate({0.0f, 1.0f, 0.0f});
        frame.eyeRight[e][0] = right.x;
        frame.eyeRight[e][1] = right.y;
        frame.eyeRight[e][2] = right.z;
        frame.eyeRight[e][3] = 1.0f / (std::tan(view.angleRight) - std::tan(view.angleLeft));
        frame.eyeUp[e][0] = eyeUp.x;
        frame.eyeUp[e][1] = eyeUp.y;
        frame.eyeUp[e][2] = eyeUp.z;
        frame.eyeUp[e][3] = 1.0f / (std::tan(view.angleUp) - std::tan(view.angleDown));
    }
    frame.params2[0] = 1.0f / float(m_width);
    frame.params2[1] = 1.0f / float(m_height);
    frame.params2[2] = m_mirrorDraw >= 0 ? 1.0f : 0.0f;
    const Mat4 skyFromWorld = fromPose({roomPose.orientation.conjugate(), {}});
    std::memcpy(frame.skyFromWorld, skyFromWorld.m.data(), sizeof(frame.skyFromWorld));
    for (int k = 0; k < 9; ++k) {
        for (int c = 0; c < 3; ++c) {
            frame.irradiance[k][c] = m_irradiance[size_t(k * 3 + c)];
        }
    }
    int lit = 0;
    for (size_t l = 0; l < m_lights.size() && lit < 2; ++l) {
        const Room::Light &light = l < state.lights.size() ? state.lights[l] : m_lights[l];
        if (light.kind != Room::Light::Kind::Directional || m_lightNodes[l] < 0) {
            continue;
        }
        const Mat4 &world = nodes[size_t(m_lightNodes[l]) * 2];
        // A directional light shines along its node's -Z; its intensity in lux, as Blender writes a sun's W/m^2 x 683.
        frame.lightDirection[lit][0] = -world.m[8];
        frame.lightDirection[lit][1] = -world.m[9];
        frame.lightDirection[lit][2] = -world.m[10];
        frame.lightDirection[lit][3] = 1.0f;
        for (int c = 0; c < 3; ++c) {
            frame.lightColour[lit][c] = light.colour[size_t(c)] * light.intensity / 683.0f;
        }
        ++lit;
    }
    frame.params[0] = brightness;
    frame.params[1] = float(m_skyWidth);
    frame.params[2] = float(m_skyLevels);
    std::memcpy(m_frame.mapped, &frame, sizeof(frame));
    // Draw order an eye: solid first; see-through after, farthest first.
    for (int e = 0; e < 2; ++e) {
        std::vector<int> &order = m_order[e];
        order.clear();
        std::vector<std::pair<float, int>> blended;
        for (size_t d = 0; d < m_draws.size(); ++d) {
            if (!m_draws[d].blend) {
                order.push_back(int(d));
            } else {
                const std::array<float, 3> c = nodes[size_t(m_draws[d].node) * 2].transformPoint(m_draws[d].centre);
                const Spatial::Vec3 eye = eyes[size_t(e)].pose.position;
                const float dx = c[0] - eye.x, dy = c[1] - eye.y, dz = c[2] - eye.z;
                blended.emplace_back(dx * dx + dy * dy + dz * dz, int(d));
            }
        }
        std::sort(blended.begin(), blended.end(), [](const auto &a, const auto &b) {
            return a.first > b.first;
        });
        for (const auto &[distance, d] : blended) {
            order.push_back(d);
        }
    }
}

void SceneRenderer::record(VkCommandBuffer cmd, int eye, uint32_t imageIndex)
{
    if (!ready() || eye < 0 || eye > 1 || imageIndex >= m_framebuffers[size_t(eye)].size()) {
        return;
    }
    const auto pushFor = [&](const Draw &d, int eyeIndex, int pass) {
        Push push{};
        push.eye = eyeIndex;
        push.node = d.node;
        push.material = d.material;
        push.firstVertex = d.vertexOffset;
        push.morphBase = d.morphBase;
        push.vertexCount = d.vertexCount;
        push.pass = pass;
        if (d.targetCount > 0) {
            const std::vector<int> &targets = m_nodeTargets[size_t(d.node)];
            const std::vector<float> &weights = m_nodeWeights[size_t(d.node)];
            push.targetCount = int(std::min<size_t>(targets.size(), kMaxActiveTargets));
            for (int k = 0; k < push.targetCount; ++k) {
                push.targets[k] = std::min(targets[size_t(k)], d.targetCount - 1);
                push.weights[k] = weights[size_t(k)];
            }
        }
        vkCmdPushConstants(cmd, m_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push), &push);
    };
    const VkDeviceSize vertexOffset = 0;
    if (m_mirrorDraw >= 0) {
        // The mirror image: the scene above the water seen from under it, into this eye's layer.
        VkClearValue clears[2]{};
        clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}}; // nothing there: the water shows the sky
        clears[1].depthStencil = {0.0f, 0};
        VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rpbi.renderPass = m_reflectionPass;
        rpbi.framebuffer = m_reflectionFramebuffers[size_t(eye)];
        rpbi.renderArea = {{0, 0}, {m_reflectionWidth, m_reflectionHeight}};
        rpbi.clearValueCount = 2;
        rpbi.pClearValues = clears;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer, &vertexOffset);
        vkCmdBindIndexBuffer(cmd, m_indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_frameSet, 0, nullptr);
        VkPipeline boundPipeline = VK_NULL_HANDLE;
        int material = -1;
        for (const int di : m_order[eye]) {
            if (di == m_mirrorDraw) {
                continue;
            }
            const Draw &d = m_draws[size_t(di)];
            const Room::AlphaMode alphaMode = m_baseMaterials[size_t(d.material)].alphaMode;
            const VkPipeline p = m_reflectionPipelines[size_t(alphaMode == Room::AlphaMode::Mask ? 1 : alphaMode == Room::AlphaMode::Blend ? 2 : 0)];
            if (p != boundPipeline) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                boundPipeline = p;
            }
            if (d.material != material) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 1, 1, &m_materialSets[size_t(d.material)], 0, nullptr);
                material = d.material;
            }
            pushFor(d, eye + 2, 2);
            vkCmdDrawIndexed(cmd, d.indexCount, 1, d.firstIndex, d.vertexOffset, 0);
        }
        vkCmdEndRenderPass(cmd);
    }
    VkClearValue clears[3]{};
    clears[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}}; // see-through where there is no scene: the sky shows
    clears[1].depthStencil = {0.0f, 0}; // reversed: infinitely far
    VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rpbi.renderPass = m_renderPass;
    rpbi.framebuffer = m_framebuffers[size_t(eye)][imageIndex];
    rpbi.renderArea = {{0, 0}, {m_width, m_height}};
    rpbi.clearValueCount = 3;
    rpbi.pClearValues = clears;
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindVertexBuffers(cmd, 0, 1, &m_vertices.buffer, &vertexOffset);
    vkCmdBindIndexBuffer(cmd, m_indices.buffer, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_frameSet, 0, nullptr);
    VkPipeline bound = VK_NULL_HANDLE;
    int boundMaterial = -1;
    for (const int di : m_order[eye]) {
        const Draw &d = m_draws[size_t(di)];
        const Room::Material &material = m_baseMaterials[size_t(d.material)];
        const int mode = material.alphaMode == Room::AlphaMode::Mask ? 1 : material.alphaMode == Room::AlphaMode::Blend ? 2 : 0;
        const VkPipeline p = pipeline(mode, material.doubleSided || m_mirrored[size_t(d.node)]);
        if (p != bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            bound = p;
        }
        if (d.material != boundMaterial) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 1, 1, &m_materialSets[size_t(d.material)], 0, nullptr);
            boundMaterial = d.material;
        }
        pushFor(d, eye, di == m_mirrorDraw ? 1 : 0);
        vkCmdDrawIndexed(cmd, d.indexCount, 1, d.firstIndex, d.vertexOffset, 0);
    }
    vkCmdEndRenderPass(cmd);
}

void SceneRenderer::destroy()
{
    if (m_device == VK_NULL_HANDLE) {
        return;
    }
    vkDeviceWaitIdle(m_device);
    for (int eye = 0; eye < 2; ++eye) {
        for (VkFramebuffer f : m_framebuffers[size_t(eye)]) {
            vkDestroyFramebuffer(m_device, f, nullptr);
        }
        m_framebuffers[size_t(eye)].clear();
        for (VkImageView v : m_targetViews[size_t(eye)]) {
            vkDestroyImageView(m_device, v, nullptr);
        }
        m_targetViews[size_t(eye)].clear();
        for (Attachment *a : {&m_colour[size_t(eye)], &m_depth[size_t(eye)]}) {
            if (a->view) {
                vkDestroyImageView(m_device, a->view, nullptr);
            }
            if (a->image) {
                vkDestroyImage(m_device, a->image, nullptr);
            }
            if (a->memory) {
                vkFreeMemory(m_device, a->memory, nullptr);
            }
            *a = Attachment{};
        }
    }
    for (VkPipeline p : m_pipelines) {
        vkDestroyPipeline(m_device, p, nullptr);
    }
    m_pipelines.clear();
    for (VkPipeline p : m_reflectionPipelines) {
        if (p) {
            vkDestroyPipeline(m_device, p, nullptr);
        }
    }
    m_reflectionPipelines.clear();
    for (size_t eye = 0; eye < 2; ++eye) {
        if (m_reflectionFramebuffers[eye]) {
            vkDestroyFramebuffer(m_device, m_reflectionFramebuffers[eye], nullptr);
        }
        m_reflectionFramebuffers[eye] = VK_NULL_HANDLE;
        if (m_reflectionLayers[eye]) {
            vkDestroyImageView(m_device, m_reflectionLayers[eye], nullptr);
        }
        m_reflectionLayers[eye] = VK_NULL_HANDLE;
        Attachment &a = m_reflectionDepth[eye];
        if (a.view) {
            vkDestroyImageView(m_device, a.view, nullptr);
        }
        if (a.image) {
            vkDestroyImage(m_device, a.image, nullptr);
        }
        if (a.memory) {
            vkFreeMemory(m_device, a.memory, nullptr);
        }
        a = Attachment{};
    }
    if (m_reflectionPass) {
        vkDestroyRenderPass(m_device, m_reflectionPass, nullptr);
    }
    m_reflectionPass = VK_NULL_HANDLE;
    m_textures.push_back(m_reflection);
    m_reflection = Texture{};
    m_mirrorDraw = -1;
    if (m_layout) {
        vkDestroyPipelineLayout(m_device, m_layout, nullptr);
    }
    if (m_descriptorPool) {
        vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
    }
    for (VkDescriptorSetLayout l : {m_frameLayout, m_materialLayout}) {
        if (l) {
            vkDestroyDescriptorSetLayout(m_device, l, nullptr);
        }
    }
    if (m_renderPass) {
        vkDestroyRenderPass(m_device, m_renderPass, nullptr);
    }
    for (Buffer *b : {&m_vertices, &m_indices, &m_morph, &m_frame, &m_nodes, &m_materials}) {
        if (b->buffer) {
            vkDestroyBuffer(m_device, b->buffer, nullptr);
        }
        if (b->memory) {
            vkFreeMemory(m_device, b->memory, nullptr);
        }
        *b = Buffer{};
    }
    m_textures.push_back(m_sky);
    m_sky = Texture{};
    for (Texture &t : m_textures) {
        if (t.view) {
            vkDestroyImageView(m_device, t.view, nullptr);
        }
        if (t.image) {
            vkDestroyImage(m_device, t.image, nullptr);
        }
        if (t.memory) {
            vkFreeMemory(m_device, t.memory, nullptr);
        }
    }
    m_textures.clear();
    for (auto &[key, s] : m_samplers) {
        vkDestroySampler(m_device, s, nullptr);
    }
    m_samplers.clear();
    m_draws.clear();
    m_materialSets.clear();
    m_layout = VK_NULL_HANDLE;
    m_descriptorPool = VK_NULL_HANDLE;
    m_frameLayout = m_materialLayout = VK_NULL_HANDLE;
    m_renderPass = VK_NULL_HANDLE;
    m_frameSet = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
}

} // namespace RiftHome::Xr
