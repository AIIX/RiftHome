// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "RoomTestData.hpp"
#include "xr/RoomPackage.hpp"
#include "xr/SceneRenderer.hpp"

#include <QFile>
#include <QLoggingCategory>
#include <QTemporaryDir>
#include <QtTest>

#include <cmath>
#include <cstring>

Q_LOGGING_CATEGORY(lcXr, "rifthome.xr")

using namespace RiftHome;
using namespace RoomTestData;

namespace
{

constexpr uint32_t kSize = 128;

/*!
 * A room: a still mirror (white, metallic, smooth, single-sided, seen from above) 1.2 m under the eyes, and a green
 * card standing on it 3 m ahead; a dark blue sky.
 */
QByteArray mirrorAndCard()
{
    Builder b;
    // The mirror, wound counter-clockwise seen from above (its front up), and the card (double-sided).
    const int floorPositions = b.floats({-5, -1.2f, -5, -5, -1.2f, 5, 5, -1.2f, 5, 5, -1.2f, -5}, "VEC3", true);
    const int floorNormals = b.floats({0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 1, 0}, "VEC3");
    const int floorIndices = b.indices({0, 1, 2, 0, 2, 3});
    const int cardPositions = b.floats({-0.5f, -1.2f, -3, 0.5f, -1.2f, -3, 0.5f, 1.0f, -3, -0.5f, 1.0f, -3}, "VEC3", true);
    const int cardIndices = b.indices({0, 1, 2, 0, 2, 3});
    const QJsonObject json = b.json(QJsonObject{
        {"extensionsUsed", QJsonArray{"KHR_materials_unlit"}},
        {"scene", 0},
        {"scenes", QJsonArray{QJsonObject{{"nodes", QJsonArray{0, 1}}}}},
        {"nodes", QJsonArray{QJsonObject{{"name", "mirror"}, {"mesh", 0}}, QJsonObject{{"name", "card"}, {"mesh", 1}}}},
        {"meshes", QJsonArray{QJsonObject{{"primitives", QJsonArray{QJsonObject{{"attributes", QJsonObject{{"POSITION", floorPositions}, {"NORMAL", floorNormals}}},
                                                                                {"indices", floorIndices},
                                                                                {"material", 0}}}}},
                              QJsonObject{{"primitives", QJsonArray{QJsonObject{{"attributes", QJsonObject{{"POSITION", cardPositions}}},
                                                                                {"indices", cardIndices},
                                                                                {"material", 1}}}}}}},
        {"materials", QJsonArray{QJsonObject{{"name", "mirror"},
                                             {"pbrMetallicRoughness", QJsonObject{{"baseColorFactor", QJsonArray{1, 1, 1, 1}}, {"metallicFactor", 1.0}, {"roughnessFactor", 0.05}}}},
                                 QJsonObject{{"name", "green"},
                                             {"doubleSided", true},
                                             {"pbrMetallicRoughness", QJsonObject{{"baseColorFactor", QJsonArray{0, 1, 0, 1}}}},
                                             {"extensions", QJsonObject{{"KHR_materials_unlit", QJsonObject{}}}}}}},
    });
    return glb(json, b.bin);
}

uint32_t memoryType(VkPhysicalDevice physical, uint32_t bits, VkMemoryPropertyFlags wanted)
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

} // namespace

class TestSceneRender : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    /*!
     * The scene as an eye sees it, on a real Vulkan device (lavapipe will do): a single-sided surface seen from its
     * front is drawn (the winding the projection gives is glTF's front); the green card reflects in the mirror under
     * it (the scene's own mirror image, not only the sky's); the sky shows where there is no scene.
     */
    void mirrorAndWinding()
    {
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.apiVersion = VK_API_VERSION_1_2;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &ai;
        VkInstance instance = VK_NULL_HANDLE;
        uint32_t count = 0;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS || vkEnumeratePhysicalDevices(instance, &count, nullptr) != VK_SUCCESS || count == 0) {
            QSKIP("no Vulkan device here");
        }
        count = 1;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(instance, &count, &physical);
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = 0;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        VkDevice device = VK_NULL_HANDLE;
        QCOMPARE(vkCreateDevice(physical, &dci, nullptr, &device), VK_SUCCESS);
        VkQueue queue = VK_NULL_HANDLE;
        vkGetDeviceQueue(device, 0, 0, &queue);
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VkCommandPool pool = VK_NULL_HANDLE;
        vkCreateCommandPool(device, &cpci, nullptr, &pool);

        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("mirror.riftroom"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(zip({{"room.json", R"({"format": "rifthome-room", "version": 1, "name": "Mirror", "eyeHeight": 1.2})"},
                        {"sky.hdr", hdr(64, 32, 0.02f)},
                        {"scene.glb", mirrorAndCard()}},
                       true));
        file.close();
        QString error;
        auto room = Room::prepare(path, &error);
        QVERIFY2(room, qPrintable(error));

        std::array<std::vector<VkImage>, 2> images;
        std::vector<VkDeviceMemory> memories;
        for (int eye = 0; eye < 2; ++eye) {
            VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            imci.imageType = VK_IMAGE_TYPE_2D;
            imci.format = VK_FORMAT_R8G8B8A8_SRGB;
            imci.extent = {kSize, kSize, 1};
            imci.mipLevels = 1;
            imci.arrayLayers = 1;
            imci.samples = VK_SAMPLE_COUNT_1_BIT;
            imci.tiling = VK_IMAGE_TILING_OPTIMAL;
            imci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            VkImage image = VK_NULL_HANDLE;
            vkCreateImage(device, &imci, nullptr, &image);
            VkMemoryRequirements req;
            vkGetImageMemoryRequirements(device, image, &req);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = memoryType(physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkDeviceMemory memory = VK_NULL_HANDLE;
            vkAllocateMemory(device, &mai, nullptr, &memory);
            vkBindImageMemory(device, image, memory, 0);
            images[size_t(eye)].push_back(image);
            memories.push_back(memory);
        }
        Xr::SceneRenderer renderer;
        QVERIFY(renderer.init(physical, device, queue, pool, VK_FORMAT_R8G8B8A8_SRGB, kSize, kSize, images, *room));
        Xr::EyeView view;
        view.angleLeft = view.angleDown = -float(M_PI) / 4.0f;
        view.angleRight = view.angleUp = float(M_PI) / 4.0f;
        Room::SceneState state;
        room->scene.evaluate(0.0, state);
        renderer.update(state, Spatial::Pose{}, 1.0f, {view, view});

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(device, &cbai, &cmd);
        VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &cbbi);
        renderer.record(cmd, 0, 0);
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(kSize) * kSize * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer readback = VK_NULL_HANDLE;
        vkCreateBuffer(device, &bci, nullptr, &readback);
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, readback, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = memoryType(physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkDeviceMemory readbackMemory = VK_NULL_HANDLE;
        vkAllocateMemory(device, &mai, nullptr, &readbackMemory);
        vkBindBufferMemory(device, readback, readbackMemory, 0);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = images[0][0];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {kSize, kSize, 1};
        vkCmdCopyImageToBuffer(cmd, images[0][0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        QCOMPARE(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), VK_SUCCESS);
        vkQueueWaitIdle(queue);
        void *mapped = nullptr;
        vkMapMemory(device, readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped);
        const auto *px = static_cast<const uint8_t *>(mapped);
        const auto at = [&](uint32_t x, uint32_t y) {
            return px + (size_t(y) * kSize + x) * 4;
        };
        const uint32_t middle = kSize / 2;
        // Above the horizon, beside the card: no scene, see-through (the sky layer shows there).
        QCOMPARE(int(at(10, 20)[3]), 0);
        // The card, straight ahead just above the horizon: green, opaque.
        QVERIFY(at(middle, middle - 10)[1] > 200 && at(middle, middle - 10)[0] < 30 && at(middle, middle - 10)[3] == 255);
        // The mirror at the bottom left (single-sided, seen from above): drawn, opaque, dark (it reflects the dark sky).
        QCOMPARE(int(at(8, kSize - 8)[3]), 255);
        QVERIFY(at(8, kSize - 8)[1] < 80);
        // Under the card's foot, in the mirror: the card's reflection, green.
        const uint8_t *reflected = at(middle, kSize * 3 / 4 + 10);
        QVERIFY2(reflected[1] > 100 && reflected[1] > reflected[0] + 60 && reflected[1] > reflected[2] + 60,
                 qPrintable(QStringLiteral("%1 %2 %3").arg(reflected[0]).arg(reflected[1]).arg(reflected[2])));
        renderer.destroy();
        vkUnmapMemory(device, readbackMemory);
        vkDestroyBuffer(device, readback, nullptr);
        vkFreeMemory(device, readbackMemory, nullptr);
        for (VkImage image : {images[0][0], images[1][0]}) {
            vkDestroyImage(device, image, nullptr);
        }
        for (VkDeviceMemory memory : memories) {
            vkFreeMemory(device, memory, nullptr);
        }
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

QTEST_GUILESS_MAIN(TestSceneRender)
#include "tst_scenerender.moc"
