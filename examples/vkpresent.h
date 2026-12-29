/* SPDX-License-Identifier: GPL-2.0-only */
/* Optional WSI path of vkcheck. The Vulkan device and the X server must
 * both see the same rendering. Never draw the test pattern through Xlib. */
#include <X11/Xutil.h>
#include <unistd.h>

struct presentation {
    Display *display;
    Window window;
    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat format;
    VkImage image;
    uint32_t index;
};

static void require_screen(int ok, const char *why)
{
    if (!ok) {
        fprintf(stderr, "vkcheck: %s\n", why);
        exit(1);
    }
}

static void screen_open(struct presentation *w, VkInstance instance)
{
    Display *d = XOpenDisplay(NULL);
    require_screen(d != NULL, "cannot connect to the X server");
    w->display = d;
    XSetWindowAttributes attr = {.override_redirect = True, .background_pixel = 0};
    w->window = XCreateWindow(d, DefaultRootWindow(d), 12, 12, SIDE, SIDE, 0,
                              CopyFromParent, InputOutput, CopyFromParent,
                              CWOverrideRedirect | CWBackPixel, &attr);
    XMapRaised(d, w->window);
    XSync(d, False);
    VkXlibSurfaceCreateInfoKHR surface = {
        .sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR,
        .dpy = d, .window = w->window,
    };
    VK_TRY(vkCreateXlibSurfaceKHR(instance, &surface, NULL, &w->surface));
}

static void screen_acquire(struct presentation *w, VkPhysicalDevice gpu, VkDevice dev)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, w->surface, &caps));
    const VkImageUsageFlags use = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    require_screen((caps.supportedUsageFlags & use) == use &&
                   (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) &&
                   caps.minImageExtent.width <= SIDE && caps.minImageExtent.height <= SIDE &&
                   caps.maxImageExtent.width >= SIDE && caps.maxImageExtent.height >= SIDE &&
                   (caps.currentExtent.width == UINT32_MAX ||
                    (caps.currentExtent.width == SIDE && caps.currentExtent.height == SIDE)),
                   "incompatible X11 window size, usage or alpha mode");
    uint32_t count = 0;
    VK_TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, w->surface, &count, NULL));
    require_screen(count > 0 && count <= 256, "unsupported swapchain format count");
    VkSurfaceFormatKHR *formats = calloc(count, sizeof *formats);
    require_screen(formats != NULL, "surface format allocation failed");
    VK_TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, w->surface, &count, formats));
    for (uint32_t i = 0; i < count; ++i) {
        if (formats[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
        VkFormat f = formats[i].format;
        if (f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB ||
            f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB) {
            w->format = f;
            break;
        }
    }
    free(formats);
    require_screen(w->format != VK_FORMAT_UNDEFINED, "no 8-bit RGB swapchain format");
    VkSwapchainCreateInfoKHR sc = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = w->surface,
        .minImageCount = caps.minImageCount, .imageFormat = w->format,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = {SIDE, SIDE},
        .imageArrayLayers = 1, .imageUsage = use, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_FALSE,
    };
    VK_TRY(vkCreateSwapchainKHR(dev, &sc, NULL, &w->swapchain));
    VK_TRY(vkGetSwapchainImagesKHR(dev, w->swapchain, &count, NULL));
    require_screen(count > 0 && count <= 64, "invalid swapchain size");
    VkImage images[64];
    VK_TRY(vkGetSwapchainImagesKHR(dev, w->swapchain, &count, images));
    VkFence ready;
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_TRY(vkCreateFence(dev, &fence, NULL, &ready));
    VK_TRY(vkAcquireNextImageKHR(dev, w->swapchain, UINT64_C(30000000000),
                                  VK_NULL_HANDLE, ready, &w->index));
    VK_TRY(vkWaitForFences(dev, 1, &ready, VK_TRUE, UINT64_C(30000000000)));
    vkDestroyFence(dev, ready, NULL);
    require_screen(w->index < count, "invalid acquired image index");
    w->image = images[w->index];
}

static void screen_present(struct presentation *w, VkQueue queue)
{
    /* The rendering fence has completed, including the layout transition. */
    VkPresentInfoKHR present = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1,
        .pSwapchains = &w->swapchain, .pImageIndices = &w->index,
    };
    VK_TRY(vkQueuePresentKHR(queue, &present));
    VK_TRY(vkQueueWaitIdle(queue));
    /* Presentation may arrive asynchronously on the WSI's X connection.
       Read our own small window only. There is no root-window capture. */
    for (unsigned attempt = 0; attempt < 120; ++attempt) {
        XImage *frame = XGetImage(w->display, w->window, 0, 0, SIDE, SIDE, AllPlanes, ZPixmap);
        require_screen(frame != NULL, "cannot read back X11 swapchain window");
        unsigned long mask = frame->red_mask | frame->blue_mask | frame->green_mask;
        int ok = frame->red_mask && frame->blue_mask && frame->green_mask;
        for (int y = 0; y < SIDE && ok; ++y)
            for (int x = 0; x < SIDE && ok; ++x) {
                unsigned long want = in_region(x, y) ? frame->blue_mask : frame->red_mask;
                ok = (XGetPixel(frame, x, y) & mask) == want;
            }
        XDestroyImage(frame);
        if (ok) return;
        usleep(25000);
    }
    require_screen(0, "X server did not present the expected Vulkan pixels");
}

static void screen_close(struct presentation *w, VkInstance instance)
{
    vkDestroySurfaceKHR(instance, w->surface, NULL);
    XDestroyWindow(w->display, w->window);
    XCloseDisplay(w->display);
}
