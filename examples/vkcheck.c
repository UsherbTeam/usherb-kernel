/* SPDX-License-Identifier: GPL-2.0-only */
/* Exercise the distribution Vulkan loader and ICD offscreen or via X11.
 * A device name alone is not evidence that a command completed. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_USE_PLATFORM_XLIB_KHR
#include <vulkan/vulkan.h>

#define VK_TRY(call) do { VkResult result = (call); if (result != VK_SUCCESS) { \
    fprintf(stderr, "vkcheck line %d: %s returned %d\n", __LINE__, #call, (int)result); \
    exit(1); } } while (0)

enum { SIDE = 32, BYTES = SIDE * SIDE * 4 };

static int in_region(int x, int y)
{
    return x >= 3 && x < 14 && y >= 5 && y < 22;
}

#include "vkpresent.h"

static VkDeviceMemory allocate(VkPhysicalDevice gpu, VkDevice dev,
                               VkMemoryRequirements req, VkMemoryPropertyFlags wanted)
{
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i))) continue;
        if ((mem.memoryTypes[i].propertyFlags & wanted) != wanted) continue;
        VkMemoryAllocateInfo info = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i,
        };
        VkDeviceMemory out;
        VK_TRY(vkAllocateMemory(dev, &info, NULL, &out));
        return out;
    }
    fputs("vkcheck: no compatible memory type\n", stderr);
    exit(1);
}

static void draw(VkPhysicalDevice gpu, VkDevice dev, uint32_t family, struct presentation *w)
{
    if (w) screen_acquire(w, gpu, dev);
    const VkFormat format = w ? w->format : VK_FORMAT_R8G8B8A8_UNORM;
    const int bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {SIDE, SIDE, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    };
    VkMemoryRequirements req;
    VkDeviceMemory pixels = VK_NULL_HANDLE;
    VkImage image;
    if (w) image = w->image;
    else {
        VK_TRY(vkCreateImage(dev, &image_info, NULL, &image));
        vkGetImageMemoryRequirements(dev, image, &req);
        pixels = allocate(gpu, dev, req, 0);
        VK_TRY(vkBindImageMemory(dev, image, pixels, 0));
    }
    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = range,
    };
    VkImageView view;
    VK_TRY(vkCreateImageView(dev, &view_info, NULL, &view));

    VkBufferCreateInfo buf_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buf;
    VK_TRY(vkCreateBuffer(dev, &buf_info, NULL, &buf));
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkDeviceMemory staging = allocate(gpu, dev, req,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_TRY(vkBindBufferMemory(dev, buf, staging, 0));

    VkAttachmentDescription color = {
        .format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &color, .subpassCount = 1, .pSubpasses = &sub,
    };
    VkRenderPass pass;
    VK_TRY(vkCreateRenderPass(dev, &pass_info, NULL, &pass));
    VkFramebufferCreateInfo frame_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
        .attachmentCount = 1, .pAttachments = &view, .width = SIDE, .height = SIDE, .layers = 1,
    };
    VkFramebuffer frame;
    VK_TRY(vkCreateFramebuffer(dev, &frame_info, NULL, &frame));
    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
    };
    VkCommandPool pool;
    VK_TRY(vkCreateCommandPool(dev, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo cmd_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBuffer cmd;
    VK_TRY(vkAllocateCommandBuffers(dev, &cmd_info, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK_TRY(vkBeginCommandBuffer(cmd, &begin));
    VkClearValue red = {.color.float32 = {1, 0, 0, 1}};
    VkRenderPassBeginInfo render = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = pass, .framebuffer = frame, .renderArea.extent = {SIDE, SIDE},
        .clearValueCount = 1, .pClearValues = &red,
    };
    vkCmdBeginRenderPass(cmd, &render, VK_SUBPASS_CONTENTS_INLINE);
    VkClearAttachment blue = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
        .clearValue.color.float32 = {0, 0, 1, 1},
    };
    VkClearRect region = {.rect = {{3, 5}, {11, 17}}, .layerCount = 1};
    vkCmdClearAttachments(cmd, 1, &blue, 1, &region);
    vkCmdEndRenderPass(cmd);
    VkImageMemoryBarrier to_copy = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = range,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_copy);
    VkBufferImageCopy copy = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {SIDE, SIDE, 1},
    };
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
    VkMemoryBarrier readback = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &readback, 0, NULL, 0, NULL);
    if (w) {
        VkImageMemoryBarrier present = to_copy;
        present.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        present.dstAccessMask = 0;
        present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 0, NULL, 1, &present);
    }
    VK_TRY(vkEndCommandBuffer(cmd));
    VkQueue queue;
    vkGetDeviceQueue(dev, family, 0, &queue);
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd,
    };
    VkFence fence;
    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_TRY(vkCreateFence(dev, &fence_info, NULL, &fence));
    VK_TRY(vkQueueSubmit(queue, 1, &submit, fence));
    VK_TRY(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_C(30000000000)));

    void *mapped;
    VK_TRY(vkMapMemory(dev, staging, 0, BYTES, 0, &mapped));
    for (int y = 0; y < SIDE; ++y) {
        for (int x = 0; x < SIDE; ++x) {
            const unsigned char *p = (unsigned char *)mapped + 4*(y*SIDE + x);
            int inside = in_region(x, y);
            if (p[bgra ? 2 : 0] != (inside ? 0 : 255) || p[1] ||
                p[bgra ? 0 : 2] != (inside ? 255 : 0) || p[3] != 255) {
                fprintf(stderr, "vkcheck: readback mismatch at %d,%d\n", x, y);
                exit(1);
            }
        }
    }
    vkUnmapMemory(dev, staging);
    if (w) screen_present(w, queue);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyFramebuffer(dev, frame, NULL);
    vkDestroyRenderPass(dev, pass, NULL);
    vkDestroyImageView(dev, view, NULL);
    if (w) vkDestroySwapchainKHR(dev, w->swapchain, NULL);
    else {
        vkDestroyImage(dev, image, NULL);
        vkFreeMemory(dev, pixels, NULL);
    }
    vkDestroyBuffer(dev, buf, NULL);
    vkFreeMemory(dev, staging, NULL);
}

int main(int argc, char **argv)
{
    int present = argc == 2 && !strcmp(argv[1], "--x11");
    if (argc != 1 && !present) {
        fputs("usage: vkcheck [--x11]\n", stderr);
        return 2;
    }
    if (present) require_screen(XInitThreads(), "XInitThreads failed");
    setenv("VK_LOADER_DEBUG", "error,warn", 0);
    setenv("LP_NUM_THREADS", "1", 1);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    const unsigned bits = (unsigned)(sizeof(void *) * 8);
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_EXTENSION_NAME};
    const char *swapchain = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    struct presentation w = {0};
    VkInstanceCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .enabledExtensionCount = present ? 2 : 0, .ppEnabledExtensionNames = extensions,
    };
    VkInstance instance;
    VkResult created = vkCreateInstance(&info, NULL, &instance);
    if (created != VK_SUCCESS) {
        fprintf(stderr, "vkcheck: %u-bit vkCreateInstance returned %d\n", bits, (int)created);
        /* Diagnostic only, after the loader failed. Do not select or load a
         * fallback to make the actual test pass. The name is from Ubuntu. */
        void *driver = dlopen("libvulkan_lvp.so", RTLD_NOW | RTLD_LOCAL);
        if (!driver) fprintf(stderr, "vkcheck: driver dependency failure: %s\n", dlerror());
        else {
            fputs("vkcheck: driver loadable by name, check ICD discovery\n", stderr);
            dlclose(driver);
        }
        return 1;
    }
    if (present) screen_open(&w, instance);
    VkPhysicalDevice devices[16];
    uint32_t count = 16;
    VK_TRY(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devices[i], &props);
        printf("Vulkan %u-bit device: %s, type %u, API %u.%u\n", bits, props.deviceName,
               (unsigned)props.deviceType, VK_VERSION_MAJOR(props.apiVersion),
               VK_VERSION_MINOR(props.apiVersion));
        fflush(stdout);
        if (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU ||
            !strstr(props.deviceName, "llvmpipe")) continue;
        VkQueueFamilyProperties queues[32];
        uint32_t n = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, queues);
        for (uint32_t j = 0; j < n; ++j) {
            if (!(queues[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !queues[j].queueCount) continue;
            if (present) {
                VkBool32 supported = VK_FALSE;
                VK_TRY(vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, w.surface, &supported));
                if (!supported) continue;
            }
            float priority = 1;
            VkDeviceQueueCreateInfo q = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = j, .queueCount = 1, .pQueuePriorities = &priority,
            };
            VkDeviceCreateInfo create = {
                .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                .queueCreateInfoCount = 1, .pQueueCreateInfos = &q,
                .enabledExtensionCount = present ? 1 : 0, .ppEnabledExtensionNames = &swapchain,
            };
            VkDevice dev;
            VK_TRY(vkCreateDevice(devices[i], &create, NULL, &dev));
            draw(devices[i], dev, j, present ? &w : NULL);
            vkDestroyDevice(dev, NULL);
            if (present) {
                screen_close(&w, instance);
                printf("Vulkan %u-bit X11 swapchain and 1024 window pixels OK\n", bits);
            }
            vkDestroyInstance(instance, NULL);
            printf("Vulkan %u-bit CPU render pass and 1024 pixels OK\n", bits);
            return 0;
        }
    }
    if (present) screen_close(&w, instance);
    vkDestroyInstance(instance, NULL);
    fputs("vkcheck: no compatible Mesa CPU graphics queue\n", stderr);
    return 1;
}
