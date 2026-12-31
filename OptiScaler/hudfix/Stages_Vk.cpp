#include "pch.h"
#include "Stages_Vk.h"

#include <Util.h>
#include <imgui/ImGuiNotify.hpp>

#include <atomic>
#include <fstream>
#include <mutex>
#include <vector>

namespace Stages_Vk
{
struct Stage
{
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent {};
    uint32_t bytes = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::string where;
};

constexpr size_t kMost = 24;

static std::atomic<bool> _asked { false }, _on { false };
static std::mutex _mutex;
static std::vector<Stage> _stages;
static VkPhysicalDevice _physicalDevice = VK_NULL_HANDLE;
static VkDevice _device = VK_NULL_HANDLE;
static int _wait = -1; // presents until the graphics card is surely done with it

static uint32_t BytesOf(VkFormat format)
{
    switch (format)
    {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
        return 8;
    default:
        return 0;
    }
}

static void Free(VkDevice device, std::vector<Stage>& stages)
{
    for (auto& s : stages)
    {
        if (s.buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, s.buffer, nullptr);

        if (s.memory != VK_NULL_HANDLE)
            vkFreeMemory(device, s.memory, nullptr);
    }

    stages.clear();
}

static bool MakeBuffer(Stage& s)
{
    VkBufferCreateInfo info { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    info.size = (VkDeviceSize) s.extent.width * s.extent.height * s.bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    if (vkCreateBuffer(_device, &info, nullptr, &s.buffer) != VK_SUCCESS)
        return false;

    VkMemoryRequirements needs {};
    vkGetBufferMemoryRequirements(_device, s.buffer, &needs);
    VkPhysicalDeviceMemoryProperties has {};
    vkGetPhysicalDeviceMemoryProperties(_physicalDevice, &has);
    constexpr VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int best = -1;

    // Not the graphics card's own if there is another: this is a lot of it.
    for (uint32_t i = 0; i < has.memoryTypeCount; ++i)
        if ((needs.memoryTypeBits & (1u << i)) != 0 && (has.memoryTypes[i].propertyFlags & wanted) == wanted &&
            (best < 0 || (has.memoryTypes[best].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0))
            best = (int) i;

    if (best < 0)
        return false;

    VkMemoryAllocateInfo allocate { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocate.allocationSize = needs.size;
    allocate.memoryTypeIndex = (uint32_t) best;
    return vkAllocateMemory(_device, &allocate, nullptr, &s.memory) == VK_SUCCESS && vkBindBufferMemory(_device, s.buffer, s.memory, 0) == VK_SUCCESS;
}

void Ask() { _asked = true; }
bool On() { return _on; }

void FrameBegins(VkPhysicalDevice physicalDevice, VkDevice device)
{
    if (!_asked)
        return;

    std::scoped_lock lock(_mutex);

    if (_wait >= 0 || physicalDevice == VK_NULL_HANDLE || device == VK_NULL_HANDLE)
        return;

    _asked = false;
    _physicalDevice = physicalDevice, _device = device;
    _on = true;
}

void Picture(VkCommandBuffer cmdBuffer, VkImage image, VkFormat format, VkExtent2D extent, VkImageLayout layout, const char* where, bool swapchain)
{
    if (!_on || layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
        return;

    std::scoped_lock lock(_mutex);

    if (!_on || _stages.size() >= kMost)
        return;

    Stage s;
    s.image = image, s.format = format, s.extent = extent, s.bytes = BytesOf(format);
    s.where = std::format("{}{}, layout {}", where, swapchain ? ", the screen's" : "", (int) layout);

    if (s.bytes != 0 && !MakeBuffer(s))
    {
        std::vector<Stage> gone { s };
        Free(_device, gone);
        return;
    }

    if (s.bytes != 0)
    {
        VkImageMemoryBarrier barrier { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.oldLayout = layout, barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);

        VkBufferImageCopy copy {};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { extent.width, extent.height, 1 };
        vkCmdCopyImageToBuffer(cmdBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buffer, 1, &copy);

        std::swap(barrier.oldLayout, barrier.newLayout);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    _stages.push_back(std::move(s));
}

// "OPTSTAGE", then width, height, format and bytes of a pixel, then the pixels.
static void Write()
{
    const auto folder = Util::DllPath().remove_filename() / "dlssnr-recordings";
    std::error_code e;
    std::filesystem::path here;

    for (int n = 1; n < 1000; ++n)
        if (here = folder / std::format("stages-{:02}", n); !std::filesystem::exists(here, e))
            break;

    std::filesystem::create_directories(here, e);
    std::ofstream list(here / "stages.txt");
    int n = 0;

    for (const auto& s : _stages)
    {
        const auto line = std::format("{:02}  image {:x}  format {}  {}x{}  {}", ++n, (size_t) s.image, (int) s.format, s.extent.width, s.extent.height, s.where);
        list << line << "\n";
        LOG_INFO("Frame, stage {}", line);
        void* pixels = nullptr;

        if (s.buffer == VK_NULL_HANDLE || vkMapMemory(_device, s.memory, 0, VK_WHOLE_SIZE, 0, &pixels) != VK_SUCCESS)
            continue;

        std::ofstream file(here / std::format("{:02}.raw", n), std::ios::binary);
        const uint32_t head[] = { s.extent.width, s.extent.height, (uint32_t) s.format, s.bytes };
        file.write("OPTSTAGE", 8).write((const char*) head, sizeof(head)).write((const char*) pixels, (std::streamsize) s.extent.width * s.extent.height * s.bytes);
        vkUnmapMemory(_device, s.memory);
    }
}

void FrameEnds()
{
    if (!_on && _wait < 0)
        return;

    std::scoped_lock lock(_mutex);

    if (_on)
    {
        _on = false, _wait = 12;
        return;
    }

    if (_wait < 0 || --_wait > 0)
        return;

    _wait = -1;

    if (!_stages.empty())
        Write();

    Free(_device, _stages);
}

void DeviceGone(VkDevice device)
{
    std::scoped_lock lock(_mutex);

    if (device != _device)
        return;

    _on = false, _wait = -1;
    Free(_device, _stages);
    _device = VK_NULL_HANDLE;
}
} // namespace Stages_Vk
