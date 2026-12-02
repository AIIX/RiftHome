// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "spatial/Math.hpp"
#include "xr/ControllerRenderer.hpp" // EyeView
#include "xr/RoomPackage.hpp"

#include <vulkan/vulkan.h>

#include <array>
#include <map>
#include <tuple>
#include <vector>

namespace RiftHome::Xr
{

/*!
 * A room's 3D scene (a .riftroom's scene.glb) drawn into the two eyes' images of a projection layer of Rift Home's own,
 * under the windows, over the room's sky (its equirect layer, infinitely far): see-through where there is no scene.
 * Standard glTF as RoomScene reads it; 4x multisampled, depth-tested (reversed, no far plane: a planet can be far
 * away). Its pictures are uploaded once; every frame only the scene's state (where nodes are, morph weights, material
 * values) changes. XR thread.
 */
class SceneRenderer
{
public:
    //! For the eyes' swapchain @p images (@p format, @p width x @p height) and the prepared @p room (its pictures go
    //! to the GPU here, a blocking upload); false (logged): not drawn.
    bool init(VkPhysicalDevice physical, VkDevice device, VkQueue queue, VkCommandPool pool, VkFormat format, uint32_t width,
              uint32_t height, const std::array<std::vector<VkImage>, 2> &images, const Room::PreparedRoom &room);
    void destroy();
    bool ready() const
    {
        return !m_pipelines.empty();
    }
    /*!
     * This frame's scene (@p state), placed by @p roomPose (the room's origin and turn in the frame's space), lit at
     * @p brightness (the room's: Settings, dimmed in cinema), seen by the two @p eyes. Writes the frame's buffers: the
     * GPU must be done with the previous frame's.
     */
    void update(const Room::SceneState &state, const Spatial::Pose &roomPose, float brightness, const std::array<EyeView, 2> &eyes);
    //! Clears eye @p eye's image @p imageIndex and draws the scene.
    void record(VkCommandBuffer cmd, int eye, uint32_t imageIndex);

private:
    struct Attachment {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapped = nullptr; //!< host-visible ones
    };
    struct Texture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    //! One primitive of one node.
    struct Draw {
        int node = 0;
        int material = 0;
        uint32_t firstIndex = 0;
        uint32_t indexCount = 0;
        int32_t vertexOffset = 0;
        int vertexCount = 0;
        int morphBase = 0; //!< in vec4s
        int targetCount = 0;
        bool blend = false;
        std::array<float, 3> centre{}; //!< its bounds' middle, for sorting see-through ones
    };

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags wanted) const;
    bool createAttachment(VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, Attachment &out,
                          VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_4_BIT);
    //! The mirror image's targets (a 2-layer 16-bit float image, an eye a layer) at @p width x @p height.
    bool createMirror(uint32_t width, uint32_t height);
    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible, Buffer &out);
    bool upload(const void *data, VkDeviceSize size, Buffer &target);
    bool uploadImage(VkFormat format, int width, int height, const std::vector<const void *> &levels, const std::vector<VkDeviceSize> &sizes,
                     Texture &out);
    VkSampler sampler(const Room::Texture *texture, bool sky);
    VkPipeline pipeline(int alphaMode, bool doubleSided) const
    {
        return m_pipelines[size_t(alphaMode * 2 + (doubleSided ? 1 : 0))];
    }
    bool beginOnce(VkCommandBuffer &cmd);
    bool endOnce(VkCommandBuffer cmd);

    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_anisotropy = false;
    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::array<Attachment, 2> m_colour;
    std::array<Attachment, 2> m_depth;
    std::array<std::vector<VkImageView>, 2> m_targetViews;
    std::array<std::vector<VkFramebuffer>, 2> m_framebuffers;
    VkDescriptorSetLayout m_frameLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_materialLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_layout = VK_NULL_HANDLE;
    std::vector<VkPipeline> m_pipelines; //!< [alpha mode][double-sided]
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet m_frameSet = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> m_materialSets; //!< a material, and the default material last
    Buffer m_vertices, m_indices, m_morph;
    Buffer m_frame, m_nodes, m_materials; //!< host-visible, rewritten every frame
    std::vector<Texture> m_textures; //!< scene images, then white, flat normal
    Texture m_sky;
    std::map<std::tuple<int, int, bool, bool>, VkSampler> m_samplers;
    std::vector<Draw> m_draws;
    std::vector<int> m_order[2]; //!< this frame's draw order, an eye
    std::vector<Room::Material> m_baseMaterials; //!< the scene's, then the default
    std::vector<Room::Light> m_lights;
    std::vector<int> m_lightNodes; //!< the node carrying each light
    std::vector<int> m_textureImage; //!< a scene texture's image
    int m_skyLevels = 1;
    int m_skyWidth = 1;
    std::array<float, 27> m_irradiance{};
    std::vector<std::vector<int>> m_nodeTargets; //!< this frame's morph weights' order, a node
    std::vector<std::vector<float>> m_nodeWeights;
    std::vector<bool> m_mirrored; //!< a node: its world matrix turns the triangles over (drawn double-sided)
    /*!
     * The room's mirror: its flat, smooth, level surface (the water), reflecting the scene itself, not only the sky.
     * Each eye's mirror image (the scene seen from below it) is drawn first into a layer of m_reflection.
     */
    int m_mirrorDraw = -1;
    float m_mirrorHeight = 0.0f; //!< its height in the room's space
    VkRenderPass m_reflectionPass = VK_NULL_HANDLE;
    Texture m_reflection; //!< its array view, sampled by the water
    std::array<VkImageView, 2> m_reflectionLayers{}; //!< a layer's view, drawn into
    std::array<Attachment, 2> m_reflectionDepth;
    std::array<VkFramebuffer, 2> m_reflectionFramebuffers{};
    std::vector<VkPipeline> m_reflectionPipelines; //!< [alpha mode], double-sided (a mirror image's triangles turn over)
    uint32_t m_reflectionWidth = 1;
    uint32_t m_reflectionHeight = 1;
};

} // namespace RiftHome::Xr
