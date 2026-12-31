#pragma once

#include <vulkan/vulkan.h>
#include <string>

// One frame of a Vulkan game, looked at on its way: every picture as large as the screen that it draws into after the upscaler, copied as
// it is at that point and written to dlssnr-recordings\stages-NN. For where its interface comes in, which the frame generation has to
// know, and for what makes a thing that is seen on the screen and not in the upscaler's picture. Asked for along with a film.
namespace Stages_Vk
{
void Ask();
// A frame of it is on: nothing is to be left out.
bool On();

void FrameBegins(VkPhysicalDevice physicalDevice, VkDevice device); // after the upscaler
void Picture(VkCommandBuffer cmdBuffer, VkImage image, VkFormat format, VkExtent2D extent, VkImageLayout layout, const char* where, bool swapchain);
void FrameEnds(); // before it is presented
void DeviceGone(VkDevice device);
} // namespace Stages_Vk
