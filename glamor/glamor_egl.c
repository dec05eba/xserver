/*
 * Copyright © 2010 Intel Corporation.
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use, copy,
 * modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including
 * the next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT.  IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Authors:
 *    Zhigang Gong <zhigang.gong@linux.intel.com>
 *
 */

#include "dix-config.h"

#define GLAMOR_FOR_XORG
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <linux/dma-buf.h>
#include <xf86.h>
#include <xf86Priv.h>
#include <xf86drm.h>
#define EGL_DISPLAY_NO_X_MESA

#include <gbm.h>
#include <drm_fourcc.h>

#include "glamor_egl.h"

#include "glamor.h"
#include "glamor_priv.h"
#include "glamor_egl_external.h"
#include "glamor_egl_copy_thread.h"
#include "glamor_egl_nvidia.h"
#include "glamor_glx_provider.h"
#include "dri3.h"

struct glamor_egl_screen_private {
    EGLDisplay display;
    EGLContext context;
    char *device_path;

    CreateScreenResourcesProcPtr CreateScreenResources;
    CloseScreenProcPtr CloseScreen;
#ifdef EGL_MESA_image_dma_buf_export
    int has_image_dma_buf_export;
#endif
    int fd;
    int nvidia_fd;
    struct gbm_device *gbm;
    int dmabuf_capable;
    int has_native_fence_sync;
    char *glvnd_vendor; /* GLVND vendor if forced from options or NULL otherwise */

    struct {
        struct glamor_egl_external_context *context;
        Bool tried;
    } external;

    struct {
        struct glamor_egl_copy_thread *thread;
        Bool tried;
    } copy;

    CloseScreenProcPtr saved_close_screen;
    DestroyPixmapProcPtr saved_destroy_pixmap;
    xf86FreeScreenProc *saved_free_screen;
};

int xf86GlamorEGLPrivateIndex = -1;


static struct glamor_egl_screen_private *
glamor_egl_get_screen_private(ScrnInfoPtr scrn)
{
    return (struct glamor_egl_screen_private *)
        scrn->privates[xf86GlamorEGLPrivateIndex].ptr;
}

static void
glamor_egl_make_current(struct glamor_context *glamor_ctx)
{
    /* There's only a single global dispatch table in Mesa.  EGL, GLX,
     * and AIGLX's direct dispatch table manipulation don't talk to
     * each other.  We need to set the context to NULL first to avoid
     * EGL's no-op context change fast path when switching back to
     * EGL.
     */
    eglMakeCurrent(glamor_ctx->display, EGL_NO_SURFACE,
                   EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (!eglMakeCurrent(glamor_ctx->display,
                        EGL_NO_SURFACE, EGL_NO_SURFACE,
                        glamor_ctx->ctx)) {
        FatalError("Failed to make EGL context current\n");
    }
}

static int
glamor_get_flink_name(int fd, int handle, int *name)
{
    struct drm_gem_flink flink;

    flink.handle = handle;
    if (ioctl(fd, DRM_IOCTL_GEM_FLINK, &flink) < 0) {

	/*
	 * Assume non-GEM kernels have names identical to the handle
	 */
	if (errno == ENODEV) {
	    *name = handle;
	    return TRUE;
	} else {
	    return FALSE;
	}
    }
    *name = flink.name;
    return TRUE;
}

static Bool
glamor_create_texture_from_image(ScreenPtr screen,
                                 EGLImageKHR image, GLuint * texture)
{
    struct glamor_screen_private *glamor_priv =
        glamor_get_screen_private(screen);

    glamor_make_current(glamor_priv);

    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    glBindTexture(GL_TEXTURE_2D, 0);

    return TRUE;
}

struct gbm_device *
glamor_egl_get_gbm_device(ScreenPtr screen)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(xf86ScreenToScrn(screen));
    return glamor_egl->gbm;
}

Bool
glamor_egl_create_textured_screen(ScreenPtr screen, int handle, int stride)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    PixmapPtr screen_pixmap;

    screen_pixmap = screen->GetScreenPixmap(screen);

    if (!glamor_egl_create_textured_pixmap(screen_pixmap, handle, stride)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to create textured screen.");
        return FALSE;
    }
    return TRUE;
}

static void
glamor_egl_destroy_image(struct glamor_egl_screen_private *glamor_egl,
                         struct glamor_pixmap_private *pixmap_priv)
{
    glamor_egl_external_forget_image(glamor_egl->external.context,
                                     pixmap_priv->image);
    if (glamor_egl->copy.thread)
        glamor_egl_copy_thread_forget_image(glamor_egl->copy.thread,
                                            pixmap_priv->image_info.id);
    eglDestroyImageKHR(glamor_egl->display, pixmap_priv->image);
}

/* Mesa gives images without alpha an RGB texture, which can't be bound as a
 * shader image, so only formats with alpha can be written by compute shaders.
 */
static GLenum
glamor_egl_linear_image_format(struct gbm_bo *bo, uint32_t format)
{
    if (gbm_bo_get_modifier(bo) != DRM_FORMAT_MOD_LINEAR)
        return 0;

    switch (format) {
    case DRM_FORMAT_ARGB8888:
        return GL_RGBA8;
    case DRM_FORMAT_ARGB2101010:
        return GL_RGB10_A2;
    default:
        return 0;
    }
}

static uint64_t glamor_egl_last_image_id;

static void
glamor_egl_forget_image_info(struct glamor_pixmap_private *pixmap_priv)
{
    glamor_egl_image_info *info = &pixmap_priv->image_info;

    if (info->has_dmabuf_fd)
        close(info->dmabuf_fd);
    *info = (glamor_egl_image_info) { 0 };
}

static void
glamor_egl_set_pixmap_image(PixmapPtr pixmap, EGLImageKHR image,
                            Bool used_modifiers, GLenum linear_image_format)
{
    struct glamor_pixmap_private *pixmap_priv =
        glamor_get_pixmap_private(pixmap);

    if (pixmap_priv->image) {
        ScreenPtr                               screen = pixmap->drawable.pScreen;
        ScrnInfoPtr                             scrn = xf86ScreenToScrn(screen);
        struct glamor_egl_screen_private        *glamor_egl = glamor_egl_get_screen_private(scrn);

        glamor_egl_destroy_image(glamor_egl, pixmap_priv);
    }
    glamor_egl_forget_image_info(pixmap_priv);
    pixmap_priv->image = image;
    pixmap_priv->image_info.id = image ? ++glamor_egl_last_image_id : 0;
    pixmap_priv->used_modifiers = used_modifiers;
    pixmap_priv->linear_image_format = linear_image_format;
}

Bool
glamor_egl_create_textured_pixmap(PixmapPtr pixmap, int handle, int stride)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
    int ret, fd;

    /* GBM doesn't have an import path from handles, so we make a
     * dma-buf fd from it and then go through that.
     */
    ret = drmPrimeHandleToFD(glamor_egl->fd, handle, O_CLOEXEC, &fd);
    if (ret) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to make prime FD for handle: %d\n", errno);
        return FALSE;
    }

    if (!glamor_back_pixmap_from_fd(pixmap, fd,
                                    pixmap->drawable.width,
                                    pixmap->drawable.height,
                                    stride,
                                    pixmap->drawable.depth,
                                    pixmap->drawable.bitsPerPixel)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to make import prime FD as pixmap: %d\n", errno);
        close(fd);
        return FALSE;
    }

    close(fd);
    return TRUE;
}

#ifdef HAVE_EGL_QUERY_DMABUF
static EGLint
glamor_egl_query_modifiers(struct glamor_egl_screen_private *glamor_egl,
                           uint32_t format, uint64_t **modifiers,
                           EGLBoolean **external_only)
{
    EGLint num;

    *modifiers = NULL;
    *external_only = NULL;

    if (!eglQueryDmaBufModifiersEXT(glamor_egl->display, format, 0, NULL,
                                    NULL, &num))
        return -1;

    if (num == 0)
        return 0;

    *modifiers = calloc(num, sizeof(uint64_t));
    *external_only = calloc(num, sizeof(EGLBoolean));
    if (*modifiers && *external_only &&
        eglQueryDmaBufModifiersEXT(glamor_egl->display, format, num,
                                   (EGLuint64KHR *) *modifiers, *external_only,
                                   &num))
        return num;

    free(*modifiers);
    free(*external_only);
    *modifiers = NULL;
    *external_only = NULL;
    return -1;
}
#endif

static Bool
glamor_egl_is_external_only(struct glamor_egl_screen_private *glamor_egl,
                            struct gbm_bo *bo, uint32_t format)
{
#if defined(GBM_BO_FD_FOR_PLANE) && defined(HAVE_EGL_QUERY_DMABUF)
    uint64_t modifier = gbm_bo_get_modifier(bo);
    uint64_t *modifiers;
    EGLBoolean *external_only;
    EGLint num, i;
    Bool ret = FALSE;

    if (!glamor_egl->dmabuf_capable)
        return FALSE;

    num = glamor_egl_query_modifiers(glamor_egl, format, &modifiers,
                                     &external_only);
    for (i = 0; i < num; i++) {
        if (modifiers[i] == modifier) {
            ret = external_only[i];
            break;
        }
    }
    free(modifiers);
    free(external_only);
    return ret;
#else
    return FALSE;
#endif
}

static EGLImageKHR
glamor_egl_create_image(struct glamor_egl_screen_private *glamor_egl,
                        struct gbm_bo *bo, uint32_t format)
{
#ifdef GBM_BO_FD_FOR_PLANE
    uint64_t modifier = gbm_bo_get_modifier(bo);
    const int num_planes = gbm_bo_get_plane_count(bo);
    int fds[GBM_MAX_PLANES];
    int plane;
    int attr_num = 0;
    EGLint img_attrs[64] = {0};
    EGLImageKHR image;
    enum PlaneAttrs {
        PLANE_FD,
        PLANE_OFFSET,
        PLANE_PITCH,
        PLANE_MODIFIER_LO,
        PLANE_MODIFIER_HI,
        NUM_PLANE_ATTRS
    };
    static const EGLint planeAttrs[][NUM_PLANE_ATTRS] = {
        {
            EGL_DMA_BUF_PLANE0_FD_EXT,
            EGL_DMA_BUF_PLANE0_OFFSET_EXT,
            EGL_DMA_BUF_PLANE0_PITCH_EXT,
            EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
            EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        },
        {
            EGL_DMA_BUF_PLANE1_FD_EXT,
            EGL_DMA_BUF_PLANE1_OFFSET_EXT,
            EGL_DMA_BUF_PLANE1_PITCH_EXT,
            EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
            EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
        },
        {
            EGL_DMA_BUF_PLANE2_FD_EXT,
            EGL_DMA_BUF_PLANE2_OFFSET_EXT,
            EGL_DMA_BUF_PLANE2_PITCH_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
            EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,
        },
        {
            EGL_DMA_BUF_PLANE3_FD_EXT,
            EGL_DMA_BUF_PLANE3_OFFSET_EXT,
            EGL_DMA_BUF_PLANE3_PITCH_EXT,
            EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
            EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT,
        },
    };

    if (glamor_egl->dmabuf_capable) {
#define ADD_ATTR(attrs, num, attr)                                      \
        do {                                                            \
            assert(((num) + 1) < (sizeof(attrs) / sizeof((attrs)[0]))); \
            (attrs)[(num)++] = (attr);                                  \
        } while (0)
        ADD_ATTR(img_attrs, attr_num, EGL_WIDTH);
        ADD_ATTR(img_attrs, attr_num, gbm_bo_get_width(bo));
        ADD_ATTR(img_attrs, attr_num, EGL_HEIGHT);
        ADD_ATTR(img_attrs, attr_num, gbm_bo_get_height(bo));
        ADD_ATTR(img_attrs, attr_num, EGL_LINUX_DRM_FOURCC_EXT);
        ADD_ATTR(img_attrs, attr_num, format);

        for (plane = 0; plane < num_planes; plane++) {
            fds[plane] = gbm_bo_get_fd_for_plane(bo, plane);
            ADD_ATTR(img_attrs, attr_num, planeAttrs[plane][PLANE_FD]);
            ADD_ATTR(img_attrs, attr_num, fds[plane]);
            ADD_ATTR(img_attrs, attr_num, planeAttrs[plane][PLANE_OFFSET]);
            ADD_ATTR(img_attrs, attr_num, gbm_bo_get_offset(bo, plane));
            ADD_ATTR(img_attrs, attr_num, planeAttrs[plane][PLANE_PITCH]);
            ADD_ATTR(img_attrs, attr_num, gbm_bo_get_stride_for_plane(bo, plane));
            ADD_ATTR(img_attrs, attr_num, planeAttrs[plane][PLANE_MODIFIER_LO]);
            ADD_ATTR(img_attrs, attr_num, (uint32_t)(modifier & 0xFFFFFFFFULL));
            ADD_ATTR(img_attrs, attr_num, planeAttrs[plane][PLANE_MODIFIER_HI]);
            ADD_ATTR(img_attrs, attr_num, (uint32_t)(modifier >> 32ULL));
        }
        ADD_ATTR(img_attrs, attr_num, EGL_NONE);
#undef ADD_ATTR

        image = eglCreateImageKHR(glamor_egl->display,
                                  EGL_NO_CONTEXT,
                                  EGL_LINUX_DMA_BUF_EXT,
                                  NULL,
                                  img_attrs);

        for (plane = 0; plane < num_planes; plane++)
            close(fds[plane]);

        return image;
    }
#endif
    return eglCreateImageKHR(glamor_egl->display,
                             EGL_NO_CONTEXT,
                             EGL_NATIVE_PIXMAP_KHR, bo, NULL);
}

static Bool
glamor_egl_screens_own_dmabuf(ScrnInfoPtr *screens, int num_screens,
                              int dmabuf_fd)
{
    int i;

    for (i = 0; i < num_screens; i++) {
        struct glamor_egl_screen_private *glamor_egl =
            glamor_egl_get_screen_private(screens[i]);

        if (glamor_egl && glamor_egl->nvidia_fd >= 0 &&
            glamor_egl_nvidia_owns_dmabuf(glamor_egl->nvidia_fd, dmabuf_fd))
            return TRUE;
    }
    return FALSE;
}

static Bool
glamor_egl_bo_from_nvidia(struct gbm_bo *bo)
{
    int fd = gbm_bo_get_fd(bo);
    Bool nvidia;

    if (fd < 0)
        return FALSE;

    nvidia = glamor_egl_screens_own_dmabuf(xf86Screens, xf86NumScreens, fd) ||
        glamor_egl_screens_own_dmabuf(xf86GPUScreens, xf86NumGPUScreens, fd);
    close(fd);
    return nvidia;
}

/* NVIDIA's Vulkan driver shares 30-bit swapchains as A2B10G10R10 buffers,
 * regardless of the channel order of the window.
 */
static uint32_t
glamor_egl_bo_format(struct gbm_bo *bo)
{
    uint32_t format = gbm_bo_get_format(bo);
    uint32_t nvidia_format;

    switch (format) {
    case DRM_FORMAT_ARGB2101010:
        nvidia_format = DRM_FORMAT_ABGR2101010;
        break;
    case DRM_FORMAT_XRGB2101010:
        nvidia_format = DRM_FORMAT_XBGR2101010;
        break;
    default:
        return format;
    }

#ifdef GBM_BO_WITH_MODIFIERS
    if (gbm_bo_get_modifier(bo) != DRM_FORMAT_MOD_LINEAR &&
        gbm_bo_get_modifier(bo) != DRM_FORMAT_MOD_INVALID &&
        !fourcc_mod_is_vendor(gbm_bo_get_modifier(bo), NVIDIA))
        return format;
#endif

    return glamor_egl_bo_from_nvidia(bo) ? nvidia_format : format;
}

static struct glamor_egl_external_context *
glamor_egl_get_external_context(ScrnInfoPtr scrn, ScreenPtr screen)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);

    if (!glamor_egl->external.tried) {
        glamor_egl->external.tried = TRUE;
        glamor_egl->external.context =
            glamor_egl_external_context_create(screen, glamor_egl->display);
        if (!glamor_egl->external.context)
            xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                       "glamor: Failed to create an OpenGL ES context for external-only buffers\n");
    }
    return glamor_egl->external.context;
}

static EGLImageKHR
glamor_egl_create_external_shadow(ScreenPtr screen, struct gbm_bo *bo)
{
#ifdef GBM_BO_WITH_MODIFIERS
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(xf86ScreenToScrn(screen));
    uint32_t format = gbm_bo_get_format(bo);
    uint32_t num_modifiers = 0;
    uint64_t *modifiers = NULL;
    struct gbm_bo *shadow = NULL;
    EGLImageKHR image;

    glamor_get_modifiers(screen, format, &num_modifiers, &modifiers);
    if (num_modifiers > 0) {
#ifdef GBM_BO_WITH_MODIFIERS2
        shadow = gbm_bo_create_with_modifiers2(glamor_egl->gbm,
                                               gbm_bo_get_width(bo),
                                               gbm_bo_get_height(bo),
                                               format, modifiers, num_modifiers,
                                               GBM_BO_USE_RENDERING);
#else
        shadow = gbm_bo_create_with_modifiers(glamor_egl->gbm,
                                              gbm_bo_get_width(bo),
                                              gbm_bo_get_height(bo),
                                              format, modifiers, num_modifiers);
#endif
    }
    free(modifiers);
    if (!shadow)
        return EGL_NO_IMAGE_KHR;

    image = glamor_egl_create_image(glamor_egl, shadow, format);
    gbm_bo_destroy(shadow);
    return image;
#else
    return EGL_NO_IMAGE_KHR;
#endif
}

static Bool
glamor_egl_set_pixmap_external(PixmapPtr pixmap, struct gbm_bo *bo,
                               uint32_t format)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
    struct glamor_egl_external_context *context;
    EGLImageKHR src, shadow;
    GLuint texture;
    Bool ret = FALSE;

    context = glamor_egl_get_external_context(scrn, screen);
    if (!context)
        return FALSE;

    shadow = glamor_egl_create_external_shadow(screen, bo);
    if (shadow == EGL_NO_IMAGE_KHR)
        return FALSE;

    glamor_create_texture_from_image(screen, shadow, &texture);
    if (glamor_set_pixmap_texture(pixmap, texture)) {
        src = glamor_egl_create_image(glamor_egl, bo, format);
        if (src != EGL_NO_IMAGE_KHR) {
            ret = glamor_egl_external_attach(context, pixmap, src, shadow,
                                             gbm_bo_get_fd(bo));
            eglDestroyImageKHR(glamor_egl->display, src);
        }
    } else {
        glDeleteTextures(1, &texture);
    }

    eglDestroyImageKHR(glamor_egl->display, shadow);

    return ret;
}

Bool
glamor_egl_create_textured_pixmap_from_gbm_bo(PixmapPtr pixmap,
                                              struct gbm_bo *bo,
                                              Bool used_modifiers)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_screen_private *glamor_priv =
        glamor_get_screen_private(screen);
    struct glamor_egl_screen_private *glamor_egl;
    uint32_t format = glamor_egl_bo_format(bo);
    EGLImageKHR image;
    GLuint texture;
    Bool textured;

    glamor_egl = glamor_egl_get_screen_private(scrn);

    glamor_make_current(glamor_priv);

    image = glamor_egl_create_image(glamor_egl, bo, format);
    if (image == EGL_NO_IMAGE_KHR) {
        glamor_set_pixmap_type(pixmap, GLAMOR_DRM_ONLY);
        return FALSE;
    }

    glamor_set_pixmap_type(pixmap, GLAMOR_TEXTURE_DRM);
    if (glamor_egl_is_external_only(glamor_egl, bo, format)) {
        textured = glamor_egl_set_pixmap_external(pixmap, bo, format);
    } else {
        glamor_create_texture_from_image(screen, image, &texture);
        textured = glamor_set_pixmap_texture(pixmap, texture);
        if (!textured)
            glDeleteTextures(1, &texture);
    }

    if (!textured) {
        eglDestroyImageKHR(glamor_egl->display, image);
        glamor_set_pixmap_type(pixmap, GLAMOR_DRM_ONLY);
        return FALSE;
    }

    glamor_egl_set_pixmap_image(pixmap, image, used_modifiers,
                                glamor_egl_linear_image_format(bo, format));
    return TRUE;
}

static void
glamor_get_name_from_bo(int gbm_fd, struct gbm_bo *bo, int *name)
{
    union gbm_bo_handle handle;

    handle = gbm_bo_get_handle(bo);
    if (!glamor_get_flink_name(gbm_fd, handle.u32, name))
        *name = -1;
}

static Bool
glamor_make_pixmap_exportable(PixmapPtr pixmap, Bool modifiers_ok)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
    struct glamor_pixmap_private *pixmap_priv =
        glamor_get_pixmap_private(pixmap);
    unsigned width = pixmap->drawable.width;
    unsigned height = pixmap->drawable.height;
    uint32_t format;
    struct gbm_bo *bo = NULL;
    Bool used_modifiers = FALSE;
    PixmapPtr exported;
    GCPtr scratch_gc;

    if (pixmap_priv->image &&
        (modifiers_ok || !pixmap_priv->used_modifiers))
        return TRUE;

    switch (pixmap->drawable.depth) {
    case 30:
        format = GBM_FORMAT_ARGB2101010;
        break;
    case 32:
    case 24:
        format = GBM_FORMAT_ARGB8888;
        break;
    case 16:
        format = GBM_FORMAT_RGB565;
        break;
    case 15:
        format = GBM_FORMAT_ARGB1555;
        break;
    case 8:
        format = GBM_FORMAT_R8;
        break;
    default:
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to make %d depth, %dbpp pixmap exportable\n",
                   pixmap->drawable.depth, pixmap->drawable.bitsPerPixel);
        return FALSE;
    }

#ifdef GBM_BO_WITH_MODIFIERS
    if (modifiers_ok && glamor_egl->dmabuf_capable) {
        uint32_t num_modifiers;
        uint64_t *modifiers = NULL;

        glamor_get_modifiers(screen, format, &num_modifiers, &modifiers);

        bo = gbm_bo_create_with_modifiers(glamor_egl->gbm, width, height,
                                          format, modifiers, num_modifiers);
        if (bo)
            used_modifiers = TRUE;
        free(modifiers);
    }
#endif

    if (!bo)
    {
        bo = gbm_bo_create(glamor_egl->gbm, width, height, format,
#ifdef HAVE_GBM_LINEAR
                (pixmap->usage_hint == CREATE_PIXMAP_USAGE_SHARED ?
                 GBM_BO_USE_LINEAR : 0) |
#endif
                GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT);
    }

    if (!bo) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to make %dx%dx%dbpp GBM bo\n",
                   width, height, pixmap->drawable.bitsPerPixel);
        return FALSE;
    }

    exported = screen->CreatePixmap(screen, 0, 0, pixmap->drawable.depth, 0);
    screen->ModifyPixmapHeader(exported, width, height, 0, 0,
                               gbm_bo_get_stride(bo), NULL);
    if (!glamor_egl_create_textured_pixmap_from_gbm_bo(exported, bo,
                                                       used_modifiers)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Failed to make %dx%dx%dbpp pixmap from GBM bo\n",
                   width, height, pixmap->drawable.bitsPerPixel);
        screen->DestroyPixmap(exported);
        gbm_bo_destroy(bo);
        return FALSE;
    }
    gbm_bo_destroy(bo);

    scratch_gc = GetScratchGC(pixmap->drawable.depth, screen);
    ValidateGC(&pixmap->drawable, scratch_gc);
    (void) scratch_gc->ops->CopyArea(&pixmap->drawable, &exported->drawable,
                              scratch_gc,
                              0, 0, width, height, 0, 0);
    FreeScratchGC(scratch_gc);

    /* Now, swap the tex/gbm/EGLImage/etc. of the exported pixmap into
     * the original pixmap struct.
     */
    glamor_egl_exchange_buffers(pixmap, exported);

    /* Swap the devKind into the original pixmap, reflecting the bo's stride */
    screen->ModifyPixmapHeader(pixmap, 0, 0, 0, 0, exported->devKind, NULL);

    screen->DestroyPixmap(exported);

    return TRUE;
}

static struct gbm_bo *
glamor_gbm_bo_from_pixmap_internal(ScreenPtr screen, PixmapPtr pixmap)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(xf86ScreenToScrn(screen));
    struct glamor_pixmap_private *pixmap_priv =
        glamor_get_pixmap_private(pixmap);
    struct gbm_bo* ret = NULL;
#ifdef EGL_MESA_image_dma_buf_export
    int fourcc = 0;
    int num_planes = 0;
    struct gbm_import_fd_modifier_data fd_modifier_data;
    EGLuint64KHR modifiers[GBM_MAX_PLANES] = {0};
#endif

    if (!pixmap_priv->image)
        return NULL;

    ret = gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_EGL_IMAGE,
                        pixmap_priv->image, 0);

#ifdef EGL_MESA_image_dma_buf_export
    if (ret || !glamor_egl->has_image_dma_buf_export) {
        return ret;
    }

#ifndef GBM_MAX_PLANES
#define GBM_MAX_PLANES 4
#endif

    if (!eglExportDMABUFImageQueryMESA(glamor_egl->display, pixmap_priv->image, &fourcc, &num_planes, modifiers) || (num_planes > GBM_MAX_PLANES)) {
        return NULL;
    }

    fd_modifier_data = (struct gbm_import_fd_modifier_data) {
        .width = pixmap->drawable.width,
        .height = pixmap->drawable.height,
        .format = fourcc, /* GBM and DRM formats are the same */
        .num_fds = num_planes,
        .modifier = modifiers[0],
        .fds = {-1, -1, -1, -1},
        .strides = {0},
        .offsets = {0},
    };

    if (eglExportDMABUFImageMESA(glamor_egl->display, pixmap_priv->image,
                                 fd_modifier_data.fds,
                                 fd_modifier_data.strides,
                                 fd_modifier_data.offsets)) {
        ret = gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_FD_MODIFIER,
                            &fd_modifier_data, 0);
    }
    for (int i = 0; i < num_planes; i++) {
        if (fd_modifier_data.fds[i] >= 0) {
            close(fd_modifier_data.fds[i]);
        }
    }
#endif
    return ret;
}

struct gbm_bo *
glamor_gbm_bo_from_pixmap(ScreenPtr screen, PixmapPtr pixmap)
{
    if (!glamor_make_pixmap_exportable(pixmap, TRUE))
        return NULL;

    return glamor_gbm_bo_from_pixmap_internal(screen, pixmap);
}

int
glamor_egl_fds_from_pixmap(ScreenPtr screen, PixmapPtr pixmap, int *fds,
                           uint32_t *strides, uint32_t *offsets,
                           uint64_t *modifier)
{
#ifdef HAVE_GBM
    struct gbm_bo *bo;
    int num_fds;
#ifdef GBM_BO_WITH_MODIFIERS
#ifndef GBM_BO_FD_FOR_PLANE
    int32_t first_handle;
#endif
    int i;
#endif

    if (!glamor_make_pixmap_exportable(pixmap, TRUE))
        return 0;

    bo = glamor_gbm_bo_from_pixmap_internal(screen, pixmap);
    if (!bo)
        return 0;

#ifdef GBM_BO_WITH_MODIFIERS
    num_fds = gbm_bo_get_plane_count(bo);
    for (i = 0; i < num_fds; i++) {
#ifdef GBM_BO_FD_FOR_PLANE
        fds[i] = gbm_bo_get_fd_for_plane(bo, i);
#else
        union gbm_bo_handle plane_handle = gbm_bo_get_handle_for_plane(bo, i);

        if (i == 0)
            first_handle = plane_handle.s32;

        /* If all planes point to the same object as the first plane, i.e. they
         * all have the same handle, we can fall back to the non-planar
         * gbm_bo_get_fd without losing information. If they point to different
         * objects we are out of luck and need to give up.
         */
	if (first_handle == plane_handle.s32)
            fds[i] = gbm_bo_get_fd(bo);
        else
            fds[i] = -1;
#endif
        if (fds[i] == -1) {
            while (--i >= 0)
                close(fds[i]);
            return 0;
        }
        strides[i] = gbm_bo_get_stride_for_plane(bo, i);
        offsets[i] = gbm_bo_get_offset(bo, i);
    }
    *modifier = gbm_bo_get_modifier(bo);
#else
    num_fds = 1;
    fds[0] = gbm_bo_get_fd(bo);
    if (fds[0] == -1)
        return 0;
    strides[0] = gbm_bo_get_stride(bo);
    offsets[0] = 0;
    *modifier = DRM_FORMAT_MOD_INVALID;
#endif

    gbm_bo_destroy(bo);
    return num_fds;
#else
    return 0;
#endif
}

int
glamor_egl_fd_from_pixmap(ScreenPtr screen, PixmapPtr pixmap,
                          CARD16 *stride, CARD32 *size)
{
#ifdef HAVE_GBM
    struct gbm_bo *bo;
    int fd;

    if (!glamor_make_pixmap_exportable(pixmap, FALSE))
        return -1;

    bo = glamor_gbm_bo_from_pixmap_internal(screen, pixmap);
    if (!bo)
        return -1;

    fd = gbm_bo_get_fd(bo);
    *stride = gbm_bo_get_stride(bo);
    *size = *stride * gbm_bo_get_height(bo);
    gbm_bo_destroy(bo);

    return fd;
#else
    return -1;
#endif
}

int
glamor_egl_fd_name_from_pixmap(ScreenPtr screen,
                               PixmapPtr pixmap,
                               CARD16 *stride, CARD32 *size)
{
    struct glamor_egl_screen_private *glamor_egl;
    struct gbm_bo *bo;
    int fd = -1;

    glamor_egl = glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    if (!glamor_make_pixmap_exportable(pixmap, FALSE))
        goto failure;

    bo = glamor_gbm_bo_from_pixmap_internal(screen, pixmap);
    if (!bo)
        goto failure;

    pixmap->devKind = gbm_bo_get_stride(bo);

    glamor_get_name_from_bo(glamor_egl->fd, bo, &fd);
    *stride = pixmap->devKind;
    *size = pixmap->devKind * gbm_bo_get_height(bo);

    gbm_bo_destroy(bo);
 failure:
    return fd;
}

static bool
gbm_format_for_depth(CARD8 depth, uint32_t *format)
{
    switch (depth) {
    case 15:
        *format = GBM_FORMAT_ARGB1555;
        return true;
    case 16:
        *format = GBM_FORMAT_RGB565;
        return true;
    case 24:
        *format = GBM_FORMAT_XRGB8888;
        return true;
    case 30:
        *format = GBM_FORMAT_ARGB2101010;
        return true;
    case 32:
        *format = GBM_FORMAT_ARGB8888;
        return true;
    default:
        ErrorF("unexpected depth: %d\n", depth);
        return false;
    }
}

static struct gbm_bo *
glamor_egl_import_linear_fd(struct glamor_egl_screen_private *glamor_egl,
                            const struct gbm_import_fd_data *data)
{
#ifdef GBM_BO_WITH_MODIFIERS
    struct gbm_import_fd_modifier_data modifier_data = {
        .width = data->width,
        .height = data->height,
        .format = data->format,
        .num_fds = 1,
        .fds = { data->fd },
        .strides = { data->stride },
        .modifier = DRM_FORMAT_MOD_LINEAR,
    };

    return gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_FD_MODIFIER,
                         &modifier_data, 0);
#else
    return gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_FD, (void *) data, 0);
#endif
}

Bool
glamor_back_pixmap_from_fd(PixmapPtr pixmap,
                           int fd,
                           CARD16 width,
                           CARD16 height,
                           CARD16 stride, CARD8 depth, CARD8 bpp)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl;
    struct gbm_bo *bo;
    struct gbm_import_fd_data import_data = { 0 };
    Bool linear;
    Bool ret;

    glamor_egl = glamor_egl_get_screen_private(scrn);
    linear = pixmap->usage_hint == CREATE_PIXMAP_USAGE_SHARED &&
        glamor_egl->dmabuf_capable;

    if (!gbm_format_for_depth(depth, &import_data.format) ||
        width == 0 || height == 0)
        return FALSE;

    import_data.fd = fd;
    import_data.width = width;
    import_data.height = height;
    import_data.stride = stride;
    if (linear)
        bo = glamor_egl_import_linear_fd(glamor_egl, &import_data);
    else
        bo = gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_FD, &import_data, 0);
    if (!bo)
        return FALSE;

    screen->ModifyPixmapHeader(pixmap, width, height, 0, 0, stride, NULL);

    ret = glamor_egl_create_textured_pixmap_from_gbm_bo(pixmap, bo, linear);
    gbm_bo_destroy(bo);
    return ret;
}

PixmapPtr
glamor_pixmap_from_fds(ScreenPtr screen,
                       CARD8 num_fds, const int *fds,
                       CARD16 width, CARD16 height,
                       const CARD32 *strides, const CARD32 *offsets,
                       CARD8 depth, CARD8 bpp,
                       uint64_t modifier)
{
    PixmapPtr pixmap;
    struct glamor_egl_screen_private *glamor_egl;
    Bool ret = FALSE;
    int i;

    glamor_egl = glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    pixmap = screen->CreatePixmap(screen, 0, 0, depth, 0);

#ifdef GBM_BO_WITH_MODIFIERS
    if (glamor_egl->dmabuf_capable && modifier != DRM_FORMAT_MOD_INVALID) {
        struct gbm_import_fd_modifier_data import_data = { 0 };
        struct gbm_bo *bo;

        if (!gbm_format_for_depth(depth, &import_data.format) ||
            width == 0 || height == 0)
            goto error;

        import_data.width = width;
        import_data.height = height;
        import_data.num_fds = num_fds;
        import_data.modifier = modifier;
        for (i = 0; i < num_fds; i++) {
            import_data.fds[i] = fds[i];
            import_data.strides[i] = strides[i];
            import_data.offsets[i] = offsets[i];
        }
        bo = gbm_bo_import(glamor_egl->gbm, GBM_BO_IMPORT_FD_MODIFIER, &import_data, 0);
        if (bo) {
            screen->ModifyPixmapHeader(pixmap, width, height, 0, 0, strides[0], NULL);
            ret = glamor_egl_create_textured_pixmap_from_gbm_bo(pixmap, bo, TRUE);
            gbm_bo_destroy(bo);
        }
    } else
#endif
    {
        if (num_fds == 1) {
            ret = glamor_back_pixmap_from_fd(pixmap, fds[0], width, height,
                                             strides[0], depth, bpp);
        }
    }

error:
    if (ret == FALSE) {
        screen->DestroyPixmap(pixmap);
        return NULL;
    }
    return pixmap;
}

PixmapPtr
glamor_pixmap_from_fd(ScreenPtr screen,
                      int fd,
                      CARD16 width,
                      CARD16 height,
                      CARD16 stride, CARD8 depth, CARD8 bpp)
{
    PixmapPtr pixmap;
    Bool ret;

    pixmap = screen->CreatePixmap(screen, 0, 0, depth, 0);

    ret = glamor_back_pixmap_from_fd(pixmap, fd, width, height,
                                     stride, depth, bpp);

    if (ret == FALSE) {
        screen->DestroyPixmap(pixmap);
        return NULL;
    }
    return pixmap;
}

Bool
glamor_get_formats(ScreenPtr screen,
                   CARD32 *num_formats, CARD32 **formats)
{
#ifdef HAVE_EGL_QUERY_DMABUF
    struct glamor_egl_screen_private *glamor_egl;
    EGLint num;

    /* Explicitly zero the count as the caller may ignore the return value */
    *num_formats = 0;

    glamor_egl = glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    if (!glamor_egl->dmabuf_capable)
        return TRUE;

    if (!eglQueryDmaBufFormatsEXT(glamor_egl->display, 0, NULL, &num))
        return FALSE;

    if (num == 0)
        return TRUE;

    *formats = calloc(num, sizeof(CARD32));
    if (*formats == NULL)
        return FALSE;

    if (!eglQueryDmaBufFormatsEXT(glamor_egl->display, num,
                                  (EGLint *) *formats, &num)) {
        free(*formats);
        return FALSE;
    }

    *num_formats = num;
    return TRUE;
#else
    *num_formats = 0;
    return TRUE;
#endif
}

Bool
glamor_get_modifiers(ScreenPtr screen, uint32_t format,
                     uint32_t *num_modifiers, uint64_t **modifiers)
{
#ifdef HAVE_EGL_QUERY_DMABUF
    struct glamor_egl_screen_private *glamor_egl;
    uint64_t *importable;
    EGLBoolean *external_only;
    EGLint num, i;
    uint32_t kept = 0;

    /* Explicitly zero the count as the caller may ignore the return value */
    *num_modifiers = 0;

    glamor_egl = glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    if (!glamor_egl->dmabuf_capable)
        return FALSE;

    num = glamor_egl_query_modifiers(glamor_egl, format, &importable,
                                     &external_only);
    if (num < 0)
        return FALSE;

    for (i = 0; i < num; i++) {
        if (!external_only[i])
            importable[kept++] = importable[i];
    }
    free(external_only);

    if (kept == 0) {
        free(importable);
        return TRUE;
    }

    *modifiers = importable;
    *num_modifiers = kept;
    return TRUE;
#else
    *num_modifiers = 0;
    return TRUE;
#endif
}

const char *
glamor_egl_get_driver_name(ScreenPtr screen)
{
#ifdef HAVE_EGL_QUERY_DRIVER
    struct glamor_egl_screen_private *glamor_egl;

    glamor_egl = glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    if (epoxy_has_egl_extension(glamor_egl->display, "EGL_MESA_query_driver"))
        return eglGetDisplayDriverName(glamor_egl->display);
#endif

    return NULL;
}


int
glamor_egl_create_fence_fd(ScreenPtr screen)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(xf86ScreenToScrn(screen));
    glamor_screen_private *glamor_priv = glamor_get_screen_private(screen);
    EGLSyncKHR sync;
    int fd;

    if (!glamor_egl->has_native_fence_sync)
        return -1;

    glamor_make_current(glamor_priv);
    sync = eglCreateSyncKHR(glamor_egl->display, EGL_SYNC_NATIVE_FENCE_ANDROID,
                            NULL);
    if (sync == EGL_NO_SYNC_KHR)
        return -1;

    glamor_flush(glamor_priv);
    fd = eglDupNativeFenceFDANDROID(glamor_egl->display, sync);
    eglDestroySyncKHR(glamor_egl->display, sync);
    return fd;
}

uint64_t
glamor_egl_pixmap_image_id(PixmapPtr pixmap)
{
    return glamor_get_pixmap_private(pixmap)->image_info.id;
}

static struct glamor_egl_copy_thread *
glamor_egl_get_copy_thread(ScrnInfoPtr scrn)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);

    if (!glamor_egl->copy.tried) {
        glamor_egl->copy.tried = TRUE;
        glamor_egl->copy.thread =
            glamor_egl_copy_thread_create(glamor_egl->display);
        if (!glamor_egl->copy.thread)
            xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                       "glamor: Failed to start the copy thread\n");
    }
    return glamor_egl->copy.thread;
}

static void
glamor_egl_destroy_copy_thread(struct glamor_egl_screen_private *glamor_egl)
{
    struct glamor_egl_copy_thread *thread = glamor_egl->copy.thread;

    glamor_egl->copy.thread = NULL;
    glamor_egl->copy.tried = FALSE;
    if (thread)
        glamor_egl_copy_thread_destroy(thread);
}

static int
glamor_egl_copy_thread_sync_fence(ScreenPtr screen)
{
    glamor_screen_private *glamor_priv = glamor_get_screen_private(screen);
    int fence_fd;

    if (!glamor_priv->flush.copy_thread_unsynced)
        return -1;

    fence_fd = glamor_egl_create_fence_fd(screen);
    if (fence_fd < 0)
        glamor_finish(screen);
    glamor_priv->flush.copy_thread_unsynced = FALSE;
    return fence_fd;
}

Bool
glamor_egl_copy_async(PixmapPtr dst, const glamor_egl_copy_op *ops, int nops,
                      Bool fence, glamor_egl_copy_done_proc done, void *data)
{
    ScreenPtr screen = dst->drawable.pScreen;
    struct glamor_egl_copy_thread *thread =
        glamor_egl_get_copy_thread(xf86ScreenToScrn(screen));
    struct glamor_egl_copy_job *job;

    if (!thread)
        return FALSE;

    job = glamor_egl_copy_job_create(thread, dst, ops, nops, fence, done, data);
    if (!job)
        return FALSE;

    glamor_egl_copy_thread_queue(thread, job,
                                 glamor_egl_copy_thread_sync_fence(screen));
    return TRUE;
}

void
glamor_egl_copy_async_cancel(ScreenPtr screen, void *data)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(xf86ScreenToScrn(screen));

    if (glamor_egl->copy.thread)
        glamor_egl_copy_thread_cancel(glamor_egl->copy.thread, data);
}

/* Importing the EGLImage into GBM can block for many ms in nvidia's driver
 * while the GPU is busy, so what's needed from the import is looked up once
 * per image.
 */
Bool
glamor_egl_pixmap_format(PixmapPtr pixmap, uint32_t *format, uint64_t *modifier)
{
    glamor_egl_image_info *info = &glamor_get_pixmap_private(pixmap)->image_info;

    if (!info->has_format) {
        struct gbm_bo *bo =
            glamor_gbm_bo_from_pixmap_internal(pixmap->drawable.pScreen, pixmap);

        if (!bo)
            return FALSE;

        info->format = gbm_bo_get_format(bo);
#ifdef GBM_BO_WITH_MODIFIERS
        info->modifier = gbm_bo_get_modifier(bo);
#else
        info->modifier = DRM_FORMAT_MOD_INVALID;
#endif
        gbm_bo_destroy(bo);
        info->has_format = TRUE;
    }

    *format = info->format;
    *modifier = info->modifier;
    return TRUE;
}

#ifdef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
static int
glamor_egl_pixmap_dmabuf_fd(PixmapPtr pixmap)
{
    glamor_egl_image_info *info = &glamor_get_pixmap_private(pixmap)->image_info;
    struct gbm_bo *bo;
    int fd;

    if (info->has_dmabuf_fd)
        return info->dmabuf_fd;

    bo = glamor_gbm_bo_from_pixmap_internal(pixmap->drawable.pScreen, pixmap);
    if (!bo)
        return -1;

    fd = gbm_bo_get_fd(bo);
    gbm_bo_destroy(bo);
    if (fd < 0)
        return -1;

    info->dmabuf_fd = fd;
    info->has_dmabuf_fd = TRUE;
    return fd;
}
#endif

int
glamor_egl_pixmap_rendering_fd(PixmapPtr pixmap)
{
#ifdef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
    struct dma_buf_export_sync_file args = {
        .flags = DMA_BUF_SYNC_READ,
        .fd = -1,
    };
    struct pollfd pfd = { .events = POLLIN };
    int dmabuf_fd = glamor_egl_pixmap_dmabuf_fd(pixmap);

    if (dmabuf_fd < 0)
        return -1;

    if (drmIoctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &args) != 0)
        args.fd = -1;

    pfd.fd = args.fd;
    if (args.fd >= 0 && poll(&pfd, 1, 0) != 0) {
        close(args.fd);
        return -1;
    }
    return args.fd;
#else
    return -1;
#endif
}

static Bool
glamor_egl_destroy_pixmap(PixmapPtr pixmap)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
    Bool ret;

    if (pixmap->refcnt == 1) {
        struct glamor_pixmap_private *pixmap_priv =
            glamor_get_pixmap_private(pixmap);

        if (pixmap_priv->image)
            glamor_egl_destroy_image(glamor_egl, pixmap_priv);
        glamor_egl_forget_image_info(pixmap_priv);
    }

    screen->DestroyPixmap = glamor_egl->saved_destroy_pixmap;
    ret = screen->DestroyPixmap(pixmap);
    glamor_egl->saved_destroy_pixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = glamor_egl_destroy_pixmap;

    return ret;
}

void
glamor_egl_exchange_buffers(PixmapPtr front, PixmapPtr back)
{
    EGLImageKHR temp_img;
    Bool temp_mod;
    glamor_egl_image_info temp_info;
    GLenum temp_linear_image_format;
    struct glamor_pixmap_private *front_priv =
        glamor_get_pixmap_private(front);
    struct glamor_pixmap_private *back_priv =
        glamor_get_pixmap_private(back);

    glamor_pixmap_exchange_fbos(front, back);

    temp_img = back_priv->image;
    temp_mod = back_priv->used_modifiers;
    back_priv->image = front_priv->image;
    back_priv->used_modifiers = front_priv->used_modifiers;
    front_priv->image = temp_img;
    front_priv->used_modifiers = temp_mod;

    temp_linear_image_format = back_priv->linear_image_format;
    back_priv->linear_image_format = front_priv->linear_image_format;
    front_priv->linear_image_format = temp_linear_image_format;

    temp_info = back_priv->image_info;
    back_priv->image_info = front_priv->image_info;
    front_priv->image_info = temp_info;

    glamor_set_pixmap_type(front, GLAMOR_TEXTURE_DRM);
    glamor_set_pixmap_type(back, GLAMOR_TEXTURE_DRM);
}

static Bool
glamor_egl_close_screen(ScreenPtr screen)
{
    ScrnInfoPtr scrn;
    struct glamor_egl_screen_private *glamor_egl;
    struct glamor_pixmap_private *pixmap_priv;
    PixmapPtr screen_pixmap;

    scrn = xf86ScreenToScrn(screen);
    glamor_egl = glamor_egl_get_screen_private(scrn);
    screen_pixmap = screen->GetScreenPixmap(screen);
    pixmap_priv = glamor_get_pixmap_private(screen_pixmap);

    glamor_egl_destroy_copy_thread(glamor_egl);
    glamor_egl_destroy_image(glamor_egl, pixmap_priv);
    pixmap_priv->image = NULL;
    glamor_egl_forget_image_info(pixmap_priv);

    screen->CloseScreen = glamor_egl->saved_close_screen;

    return screen->CloseScreen(screen);
}

#ifdef DRI3
static int
glamor_dri3_open_client(ClientPtr client,
                        ScreenPtr screen,
                        RRProviderPtr provider,
                        int *fdp)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
    int fd;
    drm_magic_t magic;

    fd = open(glamor_egl->device_path, O_RDWR|O_CLOEXEC);
    if (fd < 0)
        return BadAlloc;

    /* Before FD passing in the X protocol with DRI3 (and increased
     * security of rendering with per-process address spaces on the
     * GPU), the kernel had to come up with a way to have the server
     * decide which clients got to access the GPU, which was done by
     * each client getting a unique (magic) number from the kernel,
     * passing it to the server, and the server then telling the
     * kernel which clients were authenticated for using the device.
     *
     * Now that we have FD passing, the server can just set up the
     * authentication on its own and hand the prepared FD off to the
     * client.
     */
    if (drmGetMagic(fd, &magic) < 0) {
        if (errno == EACCES) {
            /* Assume that we're on a render node, and the fd is
             * already as authenticated as it should be.
             */
            *fdp = fd;
            return Success;
        } else {
            close(fd);
            return BadMatch;
        }
    }

    if (drmAuthMagic(glamor_egl->fd, magic) < 0) {
        close(fd);
        return BadMatch;
    }

    *fdp = fd;
    return Success;
}

static Bool
glamor_egl_get_drawable_modifiers(DrawablePtr draw, uint32_t format,
                                  uint32_t *num_modifiers, uint64_t **modifiers)
{
    uint64_t *importable = NULL;
    uint32_t num_importable = 0, i, j, kept = 0;

    if (!glamor_get_drawable_modifiers(draw, format, num_modifiers, modifiers))
        return FALSE;

    if (!*num_modifiers ||
        !glamor_get_modifiers(draw->pScreen, format, &num_importable,
                              &importable))
        return TRUE;

    for (i = 0; i < *num_modifiers; i++) {
        for (j = 0; j < num_importable; j++) {
            if ((*modifiers)[i] == importable[j]) {
                (*modifiers)[kept++] = (*modifiers)[i];
                break;
            }
        }
    }
    free(importable);

    *num_modifiers = kept;
    return TRUE;
}

static const dri3_screen_info_rec glamor_dri3_info = {
    .version = 2,
    .open_client = glamor_dri3_open_client,
    .pixmap_from_fds = glamor_pixmap_from_fds,
    .fd_from_pixmap = glamor_egl_fd_from_pixmap,
    .fds_from_pixmap = glamor_egl_fds_from_pixmap,
    .get_formats = glamor_get_formats,
    .get_modifiers = glamor_get_modifiers,
    .get_drawable_modifiers = glamor_egl_get_drawable_modifiers,
};
#endif /* DRI3 */

void
glamor_egl_screen_init(ScreenPtr screen, struct glamor_context *glamor_ctx)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);
#ifdef DRI3
    glamor_screen_private *glamor_priv = glamor_get_screen_private(screen);
#endif
#ifdef GLXEXT
    static Bool vendor_initialized = FALSE;
#endif
    const char *gbm_backend_name;

    glamor_egl->saved_close_screen = screen->CloseScreen;
    screen->CloseScreen = glamor_egl_close_screen;

    glamor_egl->saved_destroy_pixmap = screen->DestroyPixmap;
    screen->DestroyPixmap = glamor_egl_destroy_pixmap;

    glamor_ctx->ctx = glamor_egl->context;
    glamor_ctx->display = glamor_egl->display;

    glamor_ctx->make_current = glamor_egl_make_current;

    /* Use dynamic logic only if vendor is not forced via xorg.conf */
    if (!glamor_egl->glvnd_vendor) {
        gbm_backend_name = gbm_device_get_backend_name(glamor_egl->gbm);
        /* Mesa uses "drm" as backend name, in that case, just do nothing */
        if (gbm_backend_name && strcmp(gbm_backend_name, "drm") != 0)
            glamor_set_glvnd_vendor(screen, gbm_backend_name);
    } else {
        glamor_set_glvnd_vendor(screen, glamor_egl->glvnd_vendor);
    }
#ifdef DRI3
    /* Tell the core that we have the interfaces for import/export
     * of pixmaps.
     */
    glamor_enable_dri3(screen);

    /* If the driver wants to do its own auth dance (e.g. Xwayland
     * on pre-3.15 kernels that don't have render nodes and thus
     * has the wayland compositor as a master), then it needs us
     * to stay out of the way and let it init DRI3 on its own.
     */
    if (!(glamor_priv->flags & GLAMOR_NO_DRI3)) {
        /* To do DRI3 device FD generation, we need to open a new fd
         * to the same device we were handed in originally.
         */
        glamor_egl->device_path = drmGetRenderDeviceNameFromFd(glamor_egl->fd);
        if (!glamor_egl->device_path)
            glamor_egl->device_path = drmGetDeviceNameFromFd2(glamor_egl->fd);

        if (!dri3_screen_init(screen, &glamor_dri3_info)) {
            xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                       "Failed to initialize DRI3.\n");
        }
    }
#endif
#ifdef GLXEXT
    if (!vendor_initialized && !screen->isGPU) {
        GlxPushProvider(&glamor_provider);
        xorgGlxCreateVendor();
        vendor_initialized = TRUE;
    }
#endif
}

static void glamor_egl_cleanup(struct glamor_egl_screen_private *glamor_egl)
{
    if (glamor_egl->display != EGL_NO_DISPLAY) {
        eglMakeCurrent(glamor_egl->display,
                       EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        /*
         * Force the next glamor_make_current call to update the context
         * (on hot unplug another GPU may still be using glamor)
         */
        lastGLContext = NULL;
        glamor_egl_external_context_destroy(glamor_egl->external.context);
        eglTerminate(glamor_egl->display);
    }
    if (glamor_egl->gbm)
        gbm_device_destroy(glamor_egl->gbm);
    if (glamor_egl->nvidia_fd >= 0)
        close(glamor_egl->nvidia_fd);
    free(glamor_egl->device_path);
    free(glamor_egl->glvnd_vendor);
    free(glamor_egl);
}

static void
glamor_egl_free_screen(ScrnInfoPtr scrn)
{
    struct glamor_egl_screen_private *glamor_egl;

    glamor_egl = glamor_egl_get_screen_private(scrn);
    if (glamor_egl != NULL) {
        scrn->FreeScreen = glamor_egl->saved_free_screen;
        glamor_egl_cleanup(glamor_egl);
        scrn->FreeScreen(scrn);
    }
}

EGLContext
glamor_egl_create_context(EGLDisplay egl_display, const EGLint *attribs)
{
    EGLint prioritized[16];
    EGLContext context = EGL_NO_CONTEXT;
    int n;

    if (epoxy_has_egl_extension(egl_display, "EGL_IMG_context_priority")) {
        for (n = 0; attribs[n] != EGL_NONE && n < ARRAY_SIZE(prioritized) - 3; n++)
            prioritized[n] = attribs[n];
        prioritized[n++] = EGL_CONTEXT_PRIORITY_LEVEL_IMG;
        prioritized[n++] = EGL_CONTEXT_PRIORITY_HIGH_IMG;
        prioritized[n] = EGL_NONE;
        context = eglCreateContext(egl_display, EGL_NO_CONFIG_KHR,
                                   EGL_NO_CONTEXT, prioritized);
    }
    if (context == EGL_NO_CONTEXT)
        context = eglCreateContext(egl_display, EGL_NO_CONFIG_KHR,
                                   EGL_NO_CONTEXT, attribs);
    return context;
}

static void
glamor_egl_log_priority(ScrnInfoPtr scrn,
                        struct glamor_egl_screen_private *glamor_egl)
{
    EGLint priority = EGL_CONTEXT_PRIORITY_MEDIUM_IMG;

    if (!epoxy_has_egl_extension(glamor_egl->display,
                                 "EGL_IMG_context_priority"))
        return;

    eglQueryContext(glamor_egl->display, glamor_egl->context,
                    EGL_CONTEXT_PRIORITY_LEVEL_IMG, &priority);
    xf86DrvMsg(scrn->scrnIndex, X_INFO, "glamor: GPU context priority: %s\n",
               priority == EGL_CONTEXT_PRIORITY_HIGH_IMG ? "high" :
               priority == EGL_CONTEXT_PRIORITY_LOW_IMG ? "low" : "medium");
}

static Bool
glamor_egl_try_big_gl_api(ScrnInfoPtr scrn)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);

    if (eglBindAPI(EGL_OPENGL_API)) {
        static const EGLint config_attribs_core[] = {
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR,
            EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_CONTEXT_MAJOR_VERSION_KHR,
            GLAMOR_GL_CORE_VER_MAJOR,
            EGL_CONTEXT_MINOR_VERSION_KHR,
            GLAMOR_GL_CORE_VER_MINOR,
            EGL_NONE
        };
        static const EGLint config_attribs[] = {
            EGL_NONE
        };

        glamor_egl->context = glamor_egl_create_context(glamor_egl->display,
                                                        config_attribs_core);

        if (glamor_egl->context == EGL_NO_CONTEXT)
            glamor_egl->context =
                glamor_egl_create_context(glamor_egl->display, config_attribs);
    }

    if (glamor_egl->context != EGL_NO_CONTEXT) {
        glamor_egl_log_priority(scrn, glamor_egl);
        if (!eglMakeCurrent(glamor_egl->display,
                            EGL_NO_SURFACE, EGL_NO_SURFACE, glamor_egl->context)) {
            xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                       "Failed to make GL context current\n");
            return FALSE;
        }

        if (epoxy_gl_version() < 21) {
            xf86DrvMsg(scrn->scrnIndex, X_INFO,
                       "glamor: Ignoring GL < 2.1, falling back to GLES.\n");
            eglDestroyContext(glamor_egl->display, glamor_egl->context);
            glamor_egl->context = EGL_NO_CONTEXT;
        }
        xf86DrvMsg(scrn->scrnIndex, X_INFO,
            "glamor: Using OpenGL %d.%d context.\n",
            epoxy_gl_version() / 10,
            epoxy_gl_version() % 10);
    }
    return TRUE;
}

static Bool
glamor_egl_try_gles_api(ScrnInfoPtr scrn)
{
    struct glamor_egl_screen_private *glamor_egl =
        glamor_egl_get_screen_private(scrn);

    static const EGLint config_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2,
        EGL_NONE
    };
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                    "glamor: Failed to bind GLES API.\n");
        return FALSE;
    }

    glamor_egl->context = glamor_egl_create_context(glamor_egl->display,
                                                    config_attribs);

    if (glamor_egl->context != EGL_NO_CONTEXT) {
        glamor_egl_log_priority(scrn, glamor_egl);
        if (!eglMakeCurrent(glamor_egl->display,
                            EGL_NO_SURFACE, EGL_NO_SURFACE, glamor_egl->context)) {
            xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                       "Failed to make GLES context current\n");
            return FALSE;
        }
        xf86DrvMsg(scrn->scrnIndex, X_INFO,
                "glamor: Using OpenGL ES %d.%d context.\n",
                epoxy_gl_version() / 10,
                epoxy_gl_version() % 10);
    }
    return TRUE;
}

enum {
    GLAMOREGLOPT_RENDERING_API,
    GLAMOREGLOPT_VENDOR_LIBRARY
};

static const OptionInfoRec GlamorEGLOptions[] = {
    { GLAMOREGLOPT_RENDERING_API, "RenderingAPI", OPTV_STRING, {0}, FALSE },
    { GLAMOREGLOPT_VENDOR_LIBRARY, "GlxVendorLibrary", OPTV_STRING, {0}, FALSE },
    { -1, NULL, OPTV_NONE, {0}, FALSE },
};

Bool
glamor_egl_init(ScrnInfoPtr scrn, int fd)
{
    struct glamor_egl_screen_private *glamor_egl;
    const GLubyte *renderer;
    OptionInfoPtr options;
    const char *api = NULL;
    Bool es_allowed = TRUE;
    Bool force_es = FALSE;
    const char *glvnd_vendor = NULL;

    glamor_egl = calloc(1, sizeof(*glamor_egl));
    if (glamor_egl == NULL)
        return FALSE;
    if (xf86GlamorEGLPrivateIndex == -1)
        xf86GlamorEGLPrivateIndex = xf86AllocateScrnInfoPrivateIndex();

    options = XNFalloc(sizeof(GlamorEGLOptions));
    memcpy(options, GlamorEGLOptions, sizeof(GlamorEGLOptions));
    xf86ProcessOptions(scrn->scrnIndex, scrn->options, options);
    glvnd_vendor = xf86GetOptValString(options, GLAMOREGLOPT_VENDOR_LIBRARY);
    if (glvnd_vendor)
        glamor_egl->glvnd_vendor = XNFstrdup(glvnd_vendor);

    api = xf86GetOptValString(options, GLAMOREGLOPT_RENDERING_API);
    if (api && !strncasecmp(api, "es", 2))
        force_es = TRUE;
    else if (api && !strncasecmp(api, "gl", 2))
        es_allowed = FALSE;
    free(options);

    scrn->privates[xf86GlamorEGLPrivateIndex].ptr = glamor_egl;
    glamor_egl->fd = fd;
    glamor_egl->nvidia_fd = glamor_egl_nvidia_open(fd);
    glamor_egl->gbm = gbm_create_device(glamor_egl->fd);
    if (glamor_egl->gbm == NULL) {
        ErrorF("couldn't get display device\n");
        goto error;
    }

    glamor_egl->display = glamor_egl_get_display(EGL_PLATFORM_GBM_MESA,
                                                 glamor_egl->gbm);
    if (!glamor_egl->display) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "eglGetDisplay() failed\n");
        goto error;
    }

    if (!eglInitialize(glamor_egl->display, NULL, NULL)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "eglInitialize() failed\n");
        glamor_egl->display = EGL_NO_DISPLAY;
        goto error;
    }

#ifdef EGL_MESA_image_dma_buf_export
    glamor_egl->has_image_dma_buf_export = epoxy_has_egl_extension(glamor_egl->display, "EGL_MESA_image_dma_buf_export");
#endif
    glamor_egl->has_native_fence_sync =
        epoxy_has_egl_extension(glamor_egl->display,
                                "EGL_ANDROID_native_fence_sync");

#define GLAMOR_CHECK_EGL_EXTENSION(EXT)  \
	if (!epoxy_has_egl_extension(glamor_egl->display, "EGL_" #EXT)) {  \
		ErrorF("EGL_" #EXT " required.\n");  \
		goto error;  \
	}

#define GLAMOR_CHECK_EGL_EXTENSIONS(EXT1, EXT2)	 \
	if (!epoxy_has_egl_extension(glamor_egl->display, "EGL_" #EXT1) &&  \
	    !epoxy_has_egl_extension(glamor_egl->display, "EGL_" #EXT2)) {  \
		ErrorF("EGL_" #EXT1 " or EGL_" #EXT2 " required.\n");  \
		goto error;  \
	}

    GLAMOR_CHECK_EGL_EXTENSION(KHR_surfaceless_context);
    GLAMOR_CHECK_EGL_EXTENSION(KHR_no_config_context);

    if (!force_es) {
        if(!glamor_egl_try_big_gl_api(scrn))
            goto error;
    }

    if (glamor_egl->context == EGL_NO_CONTEXT && es_allowed) {
        if(!glamor_egl_try_gles_api(scrn))
            goto error;
    }

    if (glamor_egl->context == EGL_NO_CONTEXT) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                    "glamor: Failed to create GL or GLES2 contexts\n");
        goto error;
    }

    renderer = glGetString(GL_RENDERER);
    if (!renderer) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "glGetString() returned NULL, your GL is broken\n");
        goto error;
    }
    if (strstr((const char *)renderer, "softpipe")) {
        xf86DrvMsg(scrn->scrnIndex, X_INFO,
                   "Refusing to try glamor on softpipe\n");
        goto error;
    }
    if (!strncmp("llvmpipe", (const char *)renderer, strlen("llvmpipe"))) {
        if (scrn->confScreen->num_gpu_devices)
            xf86DrvMsg(scrn->scrnIndex, X_INFO,
                       "Allowing glamor on llvmpipe for PRIME\n");
        else {
            xf86DrvMsg(scrn->scrnIndex, X_INFO,
                       "Refusing to try glamor on llvmpipe\n");
            goto error;
        }
    }

    /*
     * Force the next glamor_make_current call to set the right context
     * (in case of multiple GPUs using glamor)
     */
    lastGLContext = NULL;

    if (!epoxy_has_gl_extension("GL_OES_EGL_image")) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "glamor acceleration requires GL_OES_EGL_image\n");
        goto error;
    }

    xf86DrvMsg(scrn->scrnIndex, X_INFO, "glamor X acceleration enabled on %s\n",
               renderer);

#ifdef GBM_BO_WITH_MODIFIERS
    if (epoxy_has_egl_extension(glamor_egl->display,
                                "EGL_EXT_image_dma_buf_import") &&
        epoxy_has_egl_extension(glamor_egl->display,
                                "EGL_EXT_image_dma_buf_import_modifiers")) {
        const GLubyte *vendor = glGetString(GL_VENDOR);

        if (xf86Info.debug != NULL)
            glamor_egl->dmabuf_capable = !!strstr(xf86Info.debug,
                                                  "dmabuf_capable");
        else if (strstr((const char *)renderer, "Intel"))
            glamor_egl->dmabuf_capable = TRUE;
        else if (strstr((const char *)renderer, "zink"))
            glamor_egl->dmabuf_capable = TRUE;
        else if (strstr((const char *)renderer, "radeonsi"))
            glamor_egl->dmabuf_capable = TRUE;
        /* GL_RENDERER doesn't contain "NVIDIA" on older NVIDIA drivers */
        else if ((vendor && strstr((const char *)vendor, "NVIDIA")) ||
                 strstr((const char *)renderer, "NVIDIA"))
            glamor_egl->dmabuf_capable = TRUE;
        else
            glamor_egl->dmabuf_capable = FALSE;
    }
#endif

    glamor_egl->saved_free_screen = scrn->FreeScreen;
    scrn->FreeScreen = glamor_egl_free_screen;
    return TRUE;

error:
    glamor_egl_cleanup(glamor_egl);
    return FALSE;
}

/** Stub to retain compatibility with pre-server-1.16 ABI. */
Bool
glamor_egl_init_textured_pixmap(ScreenPtr screen)
{
    return TRUE;
}
