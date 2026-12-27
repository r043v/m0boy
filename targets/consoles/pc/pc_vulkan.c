/* The front end's Vulkan backend (targets/common/video/m0_vk.h), chosen at run time: M0BOY_VIDEO=vulkan or a
 * program's --video vulkan.  Built only with M0BOY_PC_VULKAN. */
/* Projects without the backend still copy this file with the rest of the front end: it must compile to nothing. */
#ifdef M0BOY_PC_VULKAN
#include "pc_frontend.h"
#include "m0_vk.h"
#include <SDL_vulkan.h>

static VkSurfaceKHR surface(void *context, VkInstance instance)
{
    PcFrontend *pc = context;
    VkSurfaceKHR made = VK_NULL_HANDLE;
    return SDL_Vulkan_CreateSurface(pc->window, instance, &made) ? made : VK_NULL_HANDLE;
}

static void drawable(void *context, uint32_t *width, uint32_t *height)
{
    int w = 0, h = 0;
    SDL_Vulkan_GetDrawableSize(((PcFrontend *)context)->window, &w, &h);
    *width = w > 0 ? (uint32_t)w : 0;
    *height = h > 0 ? (uint32_t)h : 0;
}

int pc_vulkan_open(PcFrontend *pc, const char *title, int width, int height)
{
    const char *wanted = pc->video ? pc->video : getenv("M0BOY_VIDEO");
    if (!wanted || strcmp(wanted, "vulkan")) return 0;
    const char *video = SDL_GetCurrentVideoDriver();
    M0VkConfig config = { .context = pc };
    const char **extensions = NULL;
    /* SDL's dummy driver has no surface: the backend then only computes */
    if (!(video && !SDL_strcmp(video, "dummy"))) {
        unsigned count = 0;
        pc->window = pc_window_open(title, width, height, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        if (!pc->window || !SDL_Vulkan_GetInstanceExtensions(pc->window, &count, NULL) ||
            !(extensions = calloc(count, sizeof *extensions)) ||
            !SDL_Vulkan_GetInstanceExtensions(pc->window, &count, extensions)) goto unavailable;
        config.extensions = extensions;
        config.extension_count = count;
        config.surface = surface;
        config.size = drawable;
        config.pace = M0_VK_PRESENT_UNPACED;    /* as SDL's renderer here: the program paces itself */
    } else if (!(pc->window = pc_window_open(title, width, height, 0))) goto unavailable;
    pc->vk = m0_vk_open(&config);
    if (!pc->vk) goto unavailable;
    free(extensions);
    fprintf(stderr, "video: Vulkan on %s\n", m0_vk_device_name(pc->vk));
    return 1;
unavailable:
    fprintf(stderr, "video: Vulkan unavailable (%s), SDL renderer\n", SDL_GetError());
    free(extensions);
    if (pc->window) SDL_DestroyWindow(pc->window);
    pc->window = NULL;
    return 0;
}

void pc_vulkan_show(PcFrontend *pc, unsigned width, unsigned height)
{
    pc_vulkan_frame(pc, width, height, NULL);
}

int pc_vulkan_frame(PcFrontend *pc, unsigned width, unsigned height, struct M0VCapture *capture)
{
    uint32_t window_w = 0, window_h = 0;
    int w = 0, h = 0;
    if (pc->headless || !width || !height) return 0;
    SDL_Vulkan_GetDrawableSize(pc->window, &w, &h);
    window_w = w > 0 ? (uint32_t)w : 0;
    window_h = h > 0 ? (uint32_t)h : 0;
    /* as SDL's path, whose texture is three times the picture under a filter */
    const unsigned factor = pc->filter ? 3u : 1u;
    const SDL_Rect place = pc_display_place(pc->display, (int)window_w, (int)window_h, (int)(width * factor),
                                            (int)(height * factor), (double)width / height);
    return m0_vk_present_capture(pc->vk, place.x, place.y, place.w, place.h, pc->filter, capture);
}

void pc_vulkan_close(PcFrontend *pc)
{
    m0_vk_close(pc->vk);
    pc->vk = NULL;
}
#else
typedef int pc_vulkan_not_built;
#endif
