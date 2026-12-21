// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QRect>

#include <vulkan/vulkan.h>

#include <array>
#include <vector>

namespace RiftHome::Video3dReplay
{

/*!
 * The 3D video warp (src/xr/shaders/video3d_warp.comp) on a Vulkan device of its own (RIFT_HOME_REPLAY_DEVICE: the
 * first whose name has it; else the first one; lavapipe where there is no GPU), recorded as XrCompositor records it: the guide, then for each eye the keys cleared, the scatter and
 * the resolve; and the resample after it (src/xr/shaders/resample.comp). For tests and for replaying recordings.
 */
class WarpRunner
{
public:
    WarpRunner();
    ~WarpRunner();
    WarpRunner(const WarpRunner &) = delete;
    WarpRunner &operator=(const WarpRunner &) = delete;

    //! A device was found and set up.
    bool ready() const
    {
        return m_device != VK_NULL_HANDLE;
    }
    //! The device's name (to say where a replay ran).
    QString deviceName() const;

    struct Input {
        int width = 0;
        int height = 0;
        bool half = true; //!< 16-bit float pixels (RGBA, the float variant); else 8-bit RGBA (unorm, the 8-bit variant)
        QByteArray pixels; //!< rows packed, as stored
        int shiftWidth = 0;
        int shiftHeight = 0;
        std::vector<float> shift; //!< shiftWidth x shiftHeight, a share of the whole picture's width
        int film[4] = {0, 0, 0, 0}; //!< left, top, right, bottom in the shift's pixels (inclusive)
        int view[4] = {0, 0, 0, 0}; //!< the picture as a part of a larger one: origin, the larger one's size (0: itself)
        QRect debugRect; //!< diagnostics there (empty: none)
    };
    struct Output {
        QByteArray left; //!< each eye: width x height, the input's format
        QByteArray right;
        std::vector<std::array<float, 4>> decisions[2]; //!< each eye: debugRect's scatter rows, then its resolve rows
    };
    //! False: no device, or a Vulkan call failed.
    bool run(const Input &input, Output &output);

    /*!
     * The warp's full-size eye made the window's copy's size (src/xr/shaders/resample.comp), as the eye pass makes it
     * when the window shows its picture at another size: an area filter smaller (mode 0), Lanczos-2 twice as big (1).
     * Into an image of the shown size and its edge column and row, as the eye's swapchain image.
     */
    struct ResampleInput {
        int width = 0; //!< the full-size eye
        int height = 0;
        bool half = true; //!< 16-bit float pixels (the float variant); else 8-bit RGBA (unorm)
        QByteArray pixels; //!< rows packed, as stored
        int shownWidth = 0;
        int shownHeight = 0;
        uint32_t encoding = 0; //!< 0 linear values, 1 sRGB, 2 PQ
        uint32_t mode = 0;
        uint32_t edges = 0; //!< the window's own edges whose outermost pixels stay clear (1 left, 2 top, 4 right, 8 bottom)
        float sharpen = 0.0f;
    };
    //! @p shown: shownWidth x shownHeight, the input's format. False: no device, or a Vulkan call failed.
    bool resample(const ResampleInput &input, QByteArray &shown);

private:
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapped = nullptr;
    };
    struct Image {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    void release(); //!< everything made, gone (not ready after)
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const;
    bool makeBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, Buffer &out);
    void freeBuffer(Buffer &b);
    bool makeImage(int w, int h, VkFormat format, Image &out);
    void freeImage(Image &i);

    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_setLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    VkShaderModule m_modules[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE}; //!< 8-bit, float
    VkPipeline m_pipelines[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorSetLayout m_resampleSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_resampleLayout = VK_NULL_HANDLE;
    VkShaderModule m_resampleModules[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE}; //!< 8-bit, float
    VkPipeline m_resamplePipelines[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
};

} // namespace RiftHome::Video3dReplay
