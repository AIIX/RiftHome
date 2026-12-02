// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// A room package (.riftroom) seen from its eyes' place, as Rift Home draws it, written to a PNG: the scene through
// SceneRenderer (on any Vulkan device, lavapipe included: no headset), over the room's sky as the runtime shows it.
// For checking a room against its author's renders at the desk.
//
// rift-home-room-view <room.riftroom> <out.png> [--yaw deg] [--pitch deg] [--offset x,y,z] [--time s] [--size WxH]
//                     [--fov degrees across]
#include "xr/RoomPackage.hpp"
#include "xr/SceneRenderer.hpp"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QImage>
#include <QLoggingCategory>

#include <cmath>
#include <cstring>

Q_LOGGING_CATEGORY(lcXr, "rifthome.xr")

using namespace RiftHome;

namespace
{

float srgbToLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linearToSrgb(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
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

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCommandLineParser parser;
    parser.addPositionalArgument(QStringLiteral("room"), QStringLiteral("The .riftroom"));
    parser.addPositionalArgument(QStringLiteral("out"), QStringLiteral("The PNG to write"));
    const QCommandLineOption yawOption(QStringLiteral("yaw"), QStringLiteral("Degrees to the left"), QStringLiteral("deg"), QStringLiteral("0"));
    const QCommandLineOption pitchOption(QStringLiteral("pitch"), QStringLiteral("Degrees up"), QStringLiteral("deg"), QStringLiteral("0"));
    const QCommandLineOption offsetOption(QStringLiteral("offset"), QStringLiteral("The eye moved, metres (x right, y up, z back)"), QStringLiteral("x,y,z"), QStringLiteral("0,0,0"));
    const QCommandLineOption timeOption(QStringLiteral("time"), QStringLiteral("Seconds since the room opened"), QStringLiteral("s"), QStringLiteral("0"));
    const QCommandLineOption sizeOption(QStringLiteral("size"), QStringLiteral("Pixels"), QStringLiteral("WxH"), QStringLiteral("1440x900"));
    const QCommandLineOption fovOption(QStringLiteral("fov"), QStringLiteral("Degrees across"), QStringLiteral("deg"), QStringLiteral("90"));
    parser.addOptions({yawOption, pitchOption, offsetOption, timeOption, sizeOption, fovOption});
    parser.addHelpOption();
    parser.process(app);
    if (parser.positionalArguments().size() != 2) {
        parser.showHelp(1);
    }
    const QStringList size = parser.value(sizeOption).split(QLatin1Char('x'));
    const uint32_t width = size.value(0).toUInt(), height = size.value(1).toUInt();
    const QStringList offset = parser.value(offsetOption).split(QLatin1Char(','));

    QElapsedTimer timer;
    timer.start();
    QString error;
    auto room = Room::prepare(parser.positionalArguments()[0], &error);
    if (!room) {
        qCritical().noquote() << "room:" << error;
        return 1;
    }
    qInfo().noquote() << "prepared in" << timer.elapsed() << "ms;" << room->scene.triangleCount() << "triangles; nearest solid" << room->nearest
                      << "m; notes:" << room->notes.join(QStringLiteral("; "));

    // Vulkan: the first device with a graphics queue (lavapipe when VK_ICD_FILENAMES says so).
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
        qCritical() << "no Vulkan";
        return 1;
    }
    uint32_t count = 1;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    vkEnumeratePhysicalDevices(instance, &count, &physical);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    qInfo().noquote() << "device:" << props.deviceName;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice device = VK_NULL_HANDLE;
    vkCreateDevice(physical, &dci, nullptr, &device);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(device, &cpci, nullptr, &pool);

    // The "swapchain": one image an eye (only the left is read), as the runtime's 8-bit sRGB ones.
    const VkFormat format = VK_FORMAT_R8G8B8A8_SRGB;
    std::array<std::vector<VkImage>, 2> images;
    std::vector<VkDeviceMemory> memories;
    for (int eye = 0; eye < 2; ++eye) {
        VkImageCreateInfo imci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imci.imageType = VK_IMAGE_TYPE_2D;
        imci.format = format;
        imci.extent = {width, height, 1};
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
    timer.restart();
    Xr::SceneRenderer renderer;
    if (!renderer.init(physical, device, queue, pool, format, width, height, images, *room)) {
        qCritical() << "the scene could not be set up";
        return 1;
    }
    qInfo().noquote() << "uploaded in" << timer.elapsed() << "ms";

    // The eye: at the room's origin (moved by --offset), turned by --yaw and --pitch, a symmetric field of view.
    const float yaw = parser.value(yawOption).toFloat() * float(M_PI) / 180.0f;
    const float pitch = parser.value(pitchOption).toFloat() * float(M_PI) / 180.0f;
    const float halfAcross = std::atan(std::tan(parser.value(fovOption).toFloat() * float(M_PI) / 360.0f));
    const float halfUp = std::atan(std::tan(halfAcross) * float(height) / float(width));
    Xr::EyeView view;
    view.pose = {Spatial::Quat::fromYaw(yaw) * Spatial::Quat::fromPitch(pitch),
                 {offset.value(0).toFloat(), offset.value(1).toFloat(), offset.value(2).toFloat()}};
    view.angleLeft = -halfAcross;
    view.angleRight = halfAcross;
    view.angleUp = halfUp;
    view.angleDown = -halfUp;
    Room::SceneState state;
    room->scene.evaluate(parser.value(timeOption).toDouble(), state);
    for (size_t n = 0; n < state.weights.size(); ++n) {
        for (size_t t = 0; t < state.weights[n].size(); ++t) {
            if (state.weights[n][t] != 0.0f) {
                fprintf(stderr, "node %zu (%s): target %zu weight %.3f\n", n, qPrintable(room->scene.nodes[n].name), t, double(state.weights[n][t]));
            }
        }
    }
    for (const Room::Material &m : state.materials) {
        if (m.normalTexture.texture >= 0) {
            fprintf(stderr, "%s: normal map offset %.4f %.4f\n", qPrintable(m.name), double(m.normalTexture.offset[0]), double(m.normalTexture.offset[1]));
        }
    }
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
    // Read back the left eye.
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = VkDeviceSize(width) * height * 4;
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
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(cmd, images[0][0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
    vkEndCommandBuffer(cmd);
    timer.restart();
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    qInfo().noquote() << "drawn in" << timer.elapsed() << "ms";
    void *mapped = nullptr;
    vkMapMemory(device, readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped);
    const auto *scene = static_cast<const uint8_t *>(mapped);

    // Over the sky, as the runtime draws its equirect layer (infinitely far, the same picture, linear light, shown
    // here as sRGB clipped at white like Blender's Standard view).
    const Graphics::HdrImage &sky = room->sky;
    QImage out(int(width), int(height), QImage::Format_RGB32);
    for (uint32_t y = 0; y < height; ++y) {
        auto *line = reinterpret_cast<QRgb *>(out.scanLine(int(y)));
        for (uint32_t x = 0; x < width; ++x) {
            const float sx = ((float(x) + 0.5f) / float(width) * 2.0f - 1.0f) * std::tan(halfAcross);
            const float sy = (1.0f - (float(y) + 0.5f) / float(height) * 2.0f) * std::tan(halfUp);
            const Spatial::Vec3 d = view.pose.orientation.rotate({sx, sy, -1.0f});
            const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            const float theta = std::atan2(d.x / l, -d.z / l);
            const float phi = std::acos(std::clamp(d.y / l, -1.0f, 1.0f));
            const int u = std::clamp(int((theta / (2.0f * float(M_PI)) + 0.5f) * float(sky.width)), 0, sky.width - 1);
            const int v = std::clamp(int(phi / float(M_PI) * float(sky.height)), 0, sky.height - 1);
            const float *s = &sky.rgb[(size_t(v) * size_t(sky.width) + size_t(u)) * 3];
            const uint8_t *p = scene + (size_t(y) * width + x) * 4;
            const float a = float(p[3]) / 255.0f;
            int rgb[3];
            for (int c = 0; c < 3; ++c) {
                const float linear = srgbToLinear(float(p[c]) / 255.0f) + (1.0f - a) * Graphics::highlightShoulder(s[c], Room::kSkyHighlightLimit);
                rgb[c] = int(std::lround(linearToSrgb(linear) * 255.0f));
            }
            line[x] = qRgb(rgb[0], rgb[1], rgb[2]);
        }
    }
    out.save(parser.positionalArguments()[1]);
    qInfo().noquote() << "written" << parser.positionalArguments()[1];
    renderer.destroy();
    return 0;
}
