/*
 * Copyright © 2007 Red Hat, Inc.
 * Copyright © 2019 NVIDIA CORPORATION
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Authors:
 *    Dave Airlie <airlied@redhat.com>
 *    Aaron Plattner <aplattner@nvidia.com>
 *
 */

#ifdef HAVE_DIX_CONFIG_H
#include "dix-config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "dumb_bo.h"
#include "inputstr.h"
#include "xf86str.h"
#include "X11/Xatom.h"
#include "mi.h"
#include "micmap.h"
#include "xf86cmap.h"
#include "xf86DDC.h"
#include <drm_fourcc.h>
#include <drm_mode.h>

#include <xf86drm.h>
#include "xf86Crtc.h"
#include "drmmode_display.h"
#include "present.h"

#include <cursorstr.h>

#include <X11/extensions/dpmsconst.h>

#include "driver.h"

static Bool drmmode_xf86crtc_resize(ScrnInfoPtr scrn, int width, int height);
static void drmmode_crtc_update_color(xf86CrtcPtr crtc);
static PixmapPtr drmmode_create_pixmap_header(ScreenPtr pScreen, int width, int height,
                                              int depth, int bitsPerPixel, int devKind,
                                              void *pPixData);

Bool
drmmode_driver_is(int fd, const char *name)
{
    drmVersionPtr version = drmGetVersion(fd);
    Bool match = version && strcmp(version->name, name) == 0;

    drmFreeVersion(version);
    return match;
}

static const struct drm_color_ctm ctm_identity = { {
    1ULL << 32, 0, 0,
    0, 1ULL << 32, 0,
    0, 0, 1ULL << 32
} };

static Bool ctm_is_identity(const struct drm_color_ctm *ctm)
{
    const size_t matrix_len = sizeof(ctm->matrix) / sizeof(ctm->matrix[0]);
    const uint64_t one = 1ULL << 32;
    const uint64_t neg_zero = 1ULL << 63;
    int i;

    for (i = 0; i < matrix_len; i++) {
        const Bool diagonal = i / 3 == i % 3;
        const uint64_t val = ctm->matrix[i];

        if ((diagonal && val != one) ||
            (!diagonal && val != 0 && val != neg_zero)) {
            return FALSE;
        }
    }

    return TRUE;
}

static inline uint32_t *
formats_ptr(struct drm_format_modifier_blob *blob)
{
    return (uint32_t *)(((char *)blob) + blob->formats_offset);
}

static inline struct drm_format_modifier *
modifiers_ptr(struct drm_format_modifier_blob *blob)
{
    return (struct drm_format_modifier *)(((char *)blob) + blob->modifiers_offset);
}

static uint32_t
get_opaque_format(uint32_t format)
{
    switch (format) {
    case DRM_FORMAT_ARGB1555:
        return DRM_FORMAT_XRGB1555;
    case DRM_FORMAT_ARGB8888:
        return DRM_FORMAT_XRGB8888;
    case DRM_FORMAT_ARGB2101010:
        return DRM_FORMAT_XRGB2101010;
    case DRM_FORMAT_ABGR2101010:
        return DRM_FORMAT_XBGR2101010;
    default:
        return format;
    }
}

static Bool
drmmode_crtc_supports_format(xf86CrtcPtr crtc, uint32_t format)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    int i;

    for (i = 0; i < drmmode_crtc->num_formats; i++) {
        if (drmmode_crtc->formats[i].format == format)
            return TRUE;
    }
    return FALSE;
}

static Bool
drmmode_supports_format(ScrnInfoPtr scrn, uint32_t format)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int c;

    for (c = 0; c < config->num_crtc; c++) {
        if (drmmode_crtc_supports_format(config->crtc[c], format))
            return TRUE;
    }
    return FALSE;
}

static uint32_t
drmmode_depth30_format(ScrnInfoPtr scrn)
{
    if (!drmmode_supports_format(scrn, DRM_FORMAT_XRGB2101010) &&
        drmmode_supports_format(scrn, DRM_FORMAT_XBGR2101010))
        return DRM_FORMAT_ABGR2101010;
    return DRM_FORMAT_ARGB2101010;
}

Bool
drmmode_is_format_supported(ScrnInfoPtr scrn, uint32_t format, uint64_t modifier)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    int c, i, j;

    /* BO are imported as opaque surface, so let's pretend there is no alpha */
    format = get_opaque_format(format);

    for (c = 0; c < xf86_config->num_crtc; c++) {
        xf86CrtcPtr crtc = xf86_config->crtc[c];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
        Bool found = FALSE;

        if (!crtc->enabled)
            continue;

        if (drmmode_crtc->num_formats == 0)
            continue;

        for (i = 0; i < drmmode_crtc->num_formats; i++) {
            drmmode_format_ptr iter = &drmmode_crtc->formats[i];

            if (iter->format != format)
                continue;

            if (modifier == DRM_FORMAT_MOD_INVALID ||
                iter->num_modifiers == 0) {
                found = TRUE;
                break;
            }

            for (j = 0; j < iter->num_modifiers; j++) {
                if (iter->modifiers[j] == modifier) {
                    found = TRUE;
                    break;
                }
            }

            break;
        }

        if (!found)
            return FALSE;
    }

    return TRUE;
}

#ifdef GBM_BO_WITH_MODIFIERS
static uint32_t
get_modifiers_set(ScrnInfoPtr scrn, uint32_t format, uint64_t **modifiers,
                  Bool enabled_crtc_only, Bool exclude_multiplane)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_ptr drmmode = &ms->drmmode;
    int c, i, j, k, count_modifiers = 0;
    uint64_t *tmp, *ret = NULL;

    /* BOs are imported as opaque surfaces, so pretend the same thing here */
    format = get_opaque_format(format);

    *modifiers = NULL;
    for (c = 0; c < xf86_config->num_crtc; c++) {
        xf86CrtcPtr crtc = xf86_config->crtc[c];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

        if (enabled_crtc_only && !crtc->enabled)
            continue;

        for (i = 0; i < drmmode_crtc->num_formats; i++) {
            drmmode_format_ptr iter = &drmmode_crtc->formats[i];

            if (iter->format != format)
                continue;

            for (j = 0; j < iter->num_modifiers; j++) {
                Bool found = FALSE;

		/* Don't choose multi-plane formats for our screen pixmap.
		 * These will get used with frontbuffer rendering, which will
		 * lead to worse-than-tearing with multi-plane formats, as the
		 * primary and auxiliary planes go out of sync. */
		if (exclude_multiplane &&
                    gbm_device_get_format_modifier_plane_count(drmmode->gbm,
                                                               format,
                                                               iter->modifiers[j]) > 1) {
                    continue;
                }

                for (k = 0; k < count_modifiers; k++) {
                    if (iter->modifiers[j] == ret[k])
                        found = TRUE;
                }
                if (!found) {
                    count_modifiers++;
                    tmp = realloc(ret, count_modifiers * sizeof(uint64_t));
                    if (!tmp) {
                        free(ret);
                        return 0;
                    }
                    ret = tmp;
                    ret[count_modifiers - 1] = iter->modifiers[j];
                }
            }
        }
    }

    *modifiers = ret;
    return count_modifiers;
}

static Bool
get_drawable_modifiers(DrawablePtr draw, uint32_t format,
                       uint32_t *num_modifiers, uint64_t **modifiers)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(draw->pScreen);
    modesettingPtr ms = modesettingPTR(scrn);

    if (!(present_can_window_flip((WindowPtr) draw) ||
          ms_overlay_presented_wants_scanout((WindowPtr) draw)) ||
        !ms->drmmode.pageflip || ms->drmmode.dri2_flipping || !scrn->vtSema) {
        *num_modifiers = 0;
        *modifiers = NULL;
        return TRUE;
    }

    /* NVIDIA's planes only scan out 10-bit as BGR, which is also the channel
     * order NVIDIA's clients write 30-bit windows in.
     */
    if (format == DRM_FORMAT_XRGB2101010)
        format = drmmode_depth30_format(scrn);

    *num_modifiers = get_modifiers_set(scrn, format, modifiers, TRUE, FALSE);
    return TRUE;
}
#endif

static Bool
drmmode_zaphod_string_matches(ScrnInfoPtr scrn, const char *s, char *output_name)
{
    char **token = xstrtokenize(s, ", \t\n\r");
    Bool ret = FALSE;

    if (!token)
        return FALSE;

    for (int i = 0; token[i]; i++) {
        if (strcmp(token[i], output_name) == 0)
            ret = TRUE;

        free(token[i]);
    }

    free(token);

    return ret;
}

static Bool
drmmode_prop_get_raw_value(drmmode_prop_info_ptr info,
                           drmModeObjectPropertiesPtr props,
                           uint64_t *value)
{
    unsigned int i;

    if (info->prop_id == 0)
        return FALSE;

    for (i = 0; i < props->count_props; i++) {
        if (props->props[i] == info->prop_id) {
            *value = props->prop_values[i];
            return TRUE;
        }
    }

    return FALSE;
}

static uint64_t
drmmode_prop_get_value(drmmode_prop_info_ptr info,
                       drmModeObjectPropertiesPtr props,
                       uint64_t def)
{
    uint64_t value;
    unsigned int j;

    if (!drmmode_prop_get_raw_value(info, props, &value))
        return def;

    /* Simple (non-enum) types can return the value directly */
    if (info->num_enum_values == 0)
        return value;

    /* Map from raw value to enum value */
    for (j = 0; j < info->num_enum_values; j++) {
        if (info->enum_values[j].valid && info->enum_values[j].value == value)
            return j;
    }

    return def;
}

static uint32_t
drmmode_prop_info_update(drmmode_ptr drmmode,
                         drmmode_prop_info_ptr info,
                         unsigned int num_infos,
                         drmModeObjectProperties *props)
{
    drmModePropertyRes *prop;
    uint32_t valid_mask = 0;
    unsigned i, j;

    assert(num_infos <= 32 && "update return type");

    for (i = 0; i < props->count_props; i++) {
        Bool props_incomplete = FALSE;
        unsigned int k;

        for (j = 0; j < num_infos; j++) {
            if (info[j].prop_id == props->props[i])
                break;
            if (!info[j].prop_id)
                props_incomplete = TRUE;
        }

        /* We've already discovered this property. */
        if (j != num_infos)
            continue;

        /* We haven't found this property ID, but as we've already
         * found all known properties, we don't need to look any
         * further. */
        if (!props_incomplete)
            break;

        prop = drmModeGetProperty(drmmode->fd, props->props[i]);
        if (!prop)
            continue;

        for (j = 0; j < num_infos; j++) {
            if (!strcmp(prop->name, info[j].name))
                break;
        }

        /* We don't know/care about this property. */
        if (j == num_infos) {
            drmModeFreeProperty(prop);
            continue;
        }

        info[j].prop_id = props->props[i];
        info[j].value = props->prop_values[i];
        valid_mask |= 1U << j;

        if (info[j].num_enum_values == 0) {
            drmModeFreeProperty(prop);
            continue;
        }

        if (!(prop->flags & DRM_MODE_PROP_ENUM)) {
            xf86DrvMsg(drmmode->scrn->scrnIndex, X_WARNING,
                       "expected property %s to be an enum,"
                       " but it is not; ignoring\n", prop->name);
            drmModeFreeProperty(prop);
            continue;
        }

        for (k = 0; k < info[j].num_enum_values; k++) {
            int l;

            if (info[j].enum_values[k].valid)
                continue;

            for (l = 0; l < prop->count_enums; l++) {
                if (!strcmp(prop->enums[l].name,
                            info[j].enum_values[k].name))
                    break;
            }

            if (l == prop->count_enums)
                continue;

            info[j].enum_values[k].valid = TRUE;
            info[j].enum_values[k].value = prop->enums[l].value;
        }

        drmModeFreeProperty(prop);
    }

    return valid_mask;
}

static Bool
drmmode_prop_info_copy(drmmode_prop_info_ptr dst,
		       const drmmode_prop_info_rec *src,
		       unsigned int num_props,
		       Bool copy_prop_id)
{
    unsigned int i;

    memcpy(dst, src, num_props * sizeof(*dst));

    for (i = 0; i < num_props; i++) {
        unsigned int j;

        if (copy_prop_id)
            dst[i].prop_id = src[i].prop_id;
        else
            dst[i].prop_id = 0;

        if (src[i].num_enum_values == 0)
            continue;

        dst[i].enum_values =
            malloc(src[i].num_enum_values *
                    sizeof(*dst[i].enum_values));
        if (!dst[i].enum_values)
            goto err;

        memcpy(dst[i].enum_values, src[i].enum_values,
                src[i].num_enum_values * sizeof(*dst[i].enum_values));

        if (copy_prop_id)
            continue;

        for (j = 0; j < dst[i].num_enum_values; j++)
            dst[i].enum_values[j].valid = FALSE;
    }

    return TRUE;

err:
    while (i--)
        free(dst[i].enum_values);
    return FALSE;
}

static void
drmmode_prop_info_free(drmmode_prop_info_ptr info, int num_props)
{
    int i;

    for (i = 0; i < num_props; i++)
        free(info[i].enum_values);
}

static void
drmmode_ConvertToKMode(ScrnInfoPtr scrn,
                       drmModeModeInfo * kmode, DisplayModePtr mode);


int
drmmode_plane_add_prop(drmModeAtomicReq *req,
                       drmmode_crtc_private_ptr drmmode_crtc,
                       uint32_t plane_id, enum drmmode_plane_property prop,
                       uint64_t val)
{
    drmmode_prop_info_ptr info = &drmmode_crtc->props_plane[prop];
    int ret;

    if (!info)
        return -1;

    ret = drmModeAtomicAddProperty(req, plane_id, info->prop_id, val);
    return (ret <= 0) ? -1 : 0;
}

static int
plane_add_prop(drmModeAtomicReq *req, drmmode_crtc_private_ptr drmmode_crtc,
               enum drmmode_plane_property prop, uint64_t val)
{
    return drmmode_plane_add_prop(req, drmmode_crtc, drmmode_crtc->plane_id, prop,
                                  val);
}

static int
overlay_plane_add_position(drmModeAtomicReq *req,
                           drmmode_crtc_private_ptr drmmode_crtc,
                           uint32_t plane_id,
                           const drmmode_overlay_position_rec *position)
{
    const BoxRec *box = &position->box;
    int ret = 0;

    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_SRC_X, (uint64_t) position->src_x << 16);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_SRC_Y, (uint64_t) position->src_y << 16);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_SRC_W, (box->x2 - box->x1) << 16);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_SRC_H, (box->y2 - box->y1) << 16);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_CRTC_X, box->x1);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_CRTC_Y, box->y1);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_CRTC_W, box->x2 - box->x1);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_CRTC_H, box->y2 - box->y1);
    return ret;
}

int
drmmode_overlay_add_moved_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                                uint32_t fb_id,
                                const drmmode_overlay_position_rec *position)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint32_t plane_id = drmmode_crtc->overlay_plane.plane_id;

    return drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_FB_ID, fb_id) |
        overlay_plane_add_position(req, drmmode_crtc, plane_id, position);
}

static Bool
drmmode_hdr_mode_expects_pq(enum drmmode_hdr_mode mode);

static int
overlay_plane_add_color_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                              const drmmode_hdr_state_rec *state, Bool reprogram)
{
    drmmode_overlay_plane_rec *overlay =
        &((drmmode_crtc_private_ptr) crtc->driver_private)->overlay_plane;

    if (!overlay->color.pipeline_prop)
        return 0;

    return drmmode_plane_color_add_props(req, crtc, overlay->plane_id, &overlay->color,
                                         drmmode_hdr_mode_expects_pq(state->mode) ?
                                         DRMMODE_PLANE_COLOR_SDR_TO_PQ :
                                         DRMMODE_PLANE_COLOR_BYPASS,
                                         state, reprogram);
}

static int
overlay_plane_add_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                        const drmmode_hdr_state_rec *state)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_overlay_plane_rec *overlay = &drmmode_crtc->overlay_plane;
    drmmode_prop_info_ptr blend =
        &drmmode_crtc->props_plane[DRMMODE_PLANE_PIXEL_BLEND_MODE];
    uint32_t plane_id = overlay->plane_id;
    uint32_t fb_id = overlay->next_fb_id;
    int ret = 0;

    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_FB_ID, fb_id);
    ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                  DRMMODE_PLANE_CRTC_ID,
                                  fb_id ? drmmode_crtc->mode_crtc->crtc_id : 0);
    if (!fb_id)
        return ret;

    if (!overlay->fb_id)
        ret |= drmmode_plane_color_refresh_degamma(req, crtc, plane_id,
                                                   &overlay->color);
    if (overlay->next_fence_fd >= 0)
        ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                      DRMMODE_PLANE_IN_FENCE_FD,
                                      overlay->next_fence_fd);
    ret |= overlay_plane_add_color_props(req, crtc, state, !overlay->fb_id);
    if (blend->prop_id &&
        blend->enum_values[DRMMODE_PLANE_BLEND_PREMULTIPLIED].valid)
        ret |= drmmode_plane_add_prop(req, drmmode_crtc, plane_id,
                                      DRMMODE_PLANE_PIXEL_BLEND_MODE,
                                      blend->enum_values[DRMMODE_PLANE_BLEND_PREMULTIPLIED].value);
    return ret | overlay_plane_add_position(req, drmmode_crtc, plane_id,
                                           &overlay->next_position);
}

Bool
drmmode_overlay_test(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_rec *hdr = &drmmode_crtc->hdr;
    drmModeAtomicReq *req;
    int ret;

    if (!ms->atomic_modeset || !(req = drmModeAtomicAlloc()))
        return FALSE;

    ret = overlay_plane_add_props(req, crtc, hdr->has_pending ? &hdr->pending : &hdr->current);
    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL);
    drmModeAtomicFree(req);
    return ret == 0;
}

static int
plane_add_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                uint32_t fb_id, int x, int y)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    int ret = 0;

    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_FB_ID,
                          fb_id);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_ID,
                          fb_id ? drmmode_crtc->mode_crtc->crtc_id : 0);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_SRC_X, x << 16);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_SRC_Y, y << 16);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_SRC_W,
                          crtc->mode.HDisplay << 16);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_SRC_H,
                          crtc->mode.VDisplay << 16);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_X, 0);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_Y, 0);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_W,
                          crtc->mode.HDisplay);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_H,
                          crtc->mode.VDisplay);

    return ret;
}

static int
crtc_add_prop(drmModeAtomicReq *req, drmmode_crtc_private_ptr drmmode_crtc,
              enum drmmode_crtc_property prop, uint64_t val)
{
    drmmode_prop_info_ptr info = &drmmode_crtc->props[prop];
    int ret;

    if (!info)
        return -1;

    ret = drmModeAtomicAddProperty(req, drmmode_crtc->mode_crtc->crtc_id,
                                   info->prop_id, val);
    return (ret <= 0) ? -1 : 0;
}

static int
connector_add_prop(drmModeAtomicReq *req, drmmode_output_private_ptr drmmode_output,
                   enum drmmode_connector_property prop, uint64_t val)
{
    drmmode_prop_info_ptr info = &drmmode_output->props_connector[prop];
    int ret;

    if (!info)
        return -1;

    ret = drmModeAtomicAddProperty(req, drmmode_output->output_id,
                                   info->prop_id, val);
    return (ret <= 0) ? -1 : 0;
}

static int
drmmode_CompareKModes(const drmModeModeInfo * kmode, const drmModeModeInfo * other)
{
    return memcmp(kmode, other, sizeof(*kmode));
}

static int
drm_mode_ensure_blob(xf86CrtcPtr crtc, const drmModeModeInfo* mode_info)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_mode_ptr mode;
    int ret;

    if (drmmode_crtc->current_mode &&
        drmmode_CompareKModes(&drmmode_crtc->current_mode->mode_info, mode_info) == 0)
        return 0;

    mode = calloc(1, sizeof(drmmode_mode_rec));
    if (!mode)
        return -1;

    mode->mode_info = *mode_info;
    ret = drmModeCreatePropertyBlob(ms->fd,
                                    &mode->mode_info,
                                    sizeof(mode->mode_info),
                                    &mode->blob_id);
    drmmode_crtc->current_mode = mode;
    xorg_list_add(&mode->entry, &drmmode_crtc->mode_list);

    return ret;
}

static Bool
drmmode_output_is_panel(drmmode_output_private_ptr drmmode_output)
{
    uint32_t type;

    if (!drmmode_output->mode_output)
        return FALSE;

    type = drmmode_output->mode_output->connector_type;
    return type == DRM_MODE_CONNECTOR_eDP || type == DRM_MODE_CONNECTOR_LVDS ||
        type == DRM_MODE_CONNECTOR_DSI;
}

static void
drmmode_output_powered_off(drmmode_output_private_ptr drmmode_output)
{
    if (drmmode_output_is_panel(drmmode_output))
        drmmode_output->panel_off_at = GetTimeInMicros();
}

static void
drmmode_crtc_outputs_powered_off(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    int i;

    for (i = 0; i < config->num_output; i++) {
        drmmode_output_private_ptr drmmode_output = config->output[i]->driver_private;

        if (config->output[i]->crtc == crtc || drmmode_output->current_crtc == crtc)
            drmmode_output_powered_off(drmmode_output);
    }
}

static void
drmmode_crtc_wait_for_panel_power_off(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint64_t min_off = drmmode_crtc->drmmode->panel_min_off_usec;
    int i;

    for (i = 0; min_off && i < config->num_output; i++) {
        drmmode_output_private_ptr drmmode_output = config->output[i]->driver_private;
        uint64_t on_at, now;

        if (config->output[i]->crtc != crtc || !drmmode_output->panel_off_at)
            continue;

        on_at = drmmode_output->panel_off_at + min_off;
        while ((now = GetTimeInMicros()) < on_at)
            usleep(on_at - now);
    }
}

static int
drmmode_crtc_commit_primary_off(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    int ret;

    if (!req)
        return -ENOMEM;

    ret = plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_FB_ID, 0);
    ret |= plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_CRTC_ID, 0);
    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, 0, NULL);
    drmModeAtomicFree(req);
    return ret;
}

static Bool
drmmode_kmode_timing_equal(const drmModeModeInfo *a, const drmModeModeInfo *b)
{
    return a->clock == b->clock && a->flags == b->flags &&
        a->hdisplay == b->hdisplay && a->hsync_start == b->hsync_start &&
        a->hsync_end == b->hsync_end && a->htotal == b->htotal && a->hskew == b->hskew &&
        a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start &&
        a->vsync_end == b->vsync_end && a->vtotal == b->vtotal && a->vscan == b->vscan;
}

/* A blocking commit that turns off a CRTC or changes its mode waits up to 3
 * seconds in nvidia-drm for flip events from the planes that showed a frame
 * buffer, which don't come, so the primary plane is turned off in a commit of
 * its own first.
 */
static Bool
drmmode_crtc_release_primary(xf86CrtcPtr crtc, const drmModeModeInfo *new_mode)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmModeCrtcPtr kcrtc;
    Bool shows_fb, keeps_mode;

    if (!ms->drmmode.release_primary_for_modeset || !ms->atomic_modeset)
        return FALSE;

    kcrtc = drmModeGetCrtc(ms->fd, drmmode_crtc->mode_crtc->crtc_id);
    if (!kcrtc)
        return FALSE;

    shows_fb = kcrtc->mode_valid && kcrtc->buffer_id;
    keeps_mode = new_mode && drmmode_kmode_timing_equal(&kcrtc->mode, new_mode);
    drmModeFreeCrtc(kcrtc);
    return shows_fb && !keeps_mode && drmmode_crtc_commit_primary_off(crtc) == 0;
}

void
drmmode_release_primaries(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int i;

    for (i = 0; i < config->num_crtc; i++)
        drmmode_crtc_release_primary(config->crtc[i], NULL);
}

static int
crtc_add_dpms_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                    int new_dpms, Bool *active)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    Bool crtc_active = FALSE;
    int i;
    int ret = 0;

    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc != crtc) {
            if (drmmode_output->current_crtc == crtc) {
                ret |= connector_add_prop(req, drmmode_output,
                                          DRMMODE_CONNECTOR_CRTC_ID, 0);
                drmmode_output_powered_off(drmmode_output);
            }
            continue;
        }

        if (drmmode_output->output_id == -1)
            continue;

        if (new_dpms == DPMSModeOn)
            crtc_active = TRUE;
        else
            drmmode_output_powered_off(drmmode_output);

        ret |= connector_add_prop(req, drmmode_output,
                                  DRMMODE_CONNECTOR_CRTC_ID,
                                  crtc_active ?
                                      drmmode_crtc->mode_crtc->crtc_id : 0);
    }

    if (crtc_active) {
        drmModeModeInfo kmode;

        drmmode_ConvertToKMode(crtc->scrn, &kmode, &crtc->mode);
        ret |= drm_mode_ensure_blob(crtc, &kmode);

        ret |= crtc_add_prop(req, drmmode_crtc,
                             DRMMODE_CRTC_ACTIVE, 1);
        ret |= crtc_add_prop(req, drmmode_crtc,
                             DRMMODE_CRTC_MODE_ID,
                             drmmode_crtc->current_mode->blob_id);
    } else {
        ret |= crtc_add_prop(req, drmmode_crtc,
                             DRMMODE_CRTC_ACTIVE, 0);
        ret |= crtc_add_prop(req, drmmode_crtc,
                             DRMMODE_CRTC_MODE_ID, 0);
    }

    if (active)
        *active = crtc_active;

    return ret;
}

static void
drm_mode_destroy(xf86CrtcPtr crtc, drmmode_mode_ptr mode)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    if (mode->blob_id)
        drmModeDestroyPropertyBlob(ms->fd, mode->blob_id);
    xorg_list_del(&mode->entry);
    free(mode);
}

static int
drmmode_crtc_can_test_mode(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);

    return ms->atomic_modeset;
}

drmmode_shadow_fb_ptr
drmmode_prime_front_buffer(drmmode_prime_scanout_rec *prime_scanout)
{
    return &prime_scanout->buf[prime_scanout->front_idx];
}

Bool
drmmode_crtc_get_fb_id(xf86CrtcPtr crtc, uint32_t *fb_id, int *x, int *y)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_tearfree_ptr trf = &drmmode_crtc->tearfree;
    drmmode_prime_scanout_rec *prime_scanout = &drmmode_crtc->prime_scanout;
    int ret;

    *fb_id = 0;

    if (trf->scanout.fb_id) {
        *fb_id = trf->scanout.fb_id;
        *x = *y = 0;
    }
    else if (prime_scanout->buf[0].px) {
        *fb_id = drmmode_prime_front_buffer(prime_scanout)->fb_id;
        *x = *y = 0;
    }
    else if (drmmode_crtc->prime_pixmap) {
        if (!drmmode->reverse_prime_offload_mode) {
            msPixmapPrivPtr ppriv =
                msGetPixmapPriv(drmmode, drmmode_crtc->prime_pixmap);
            *fb_id = ppriv->fb_id;
            *x = 0;
        } else {
            *fb_id = drmmode->fb_id;
            *x = drmmode_crtc->prime_pixmap_x;
        }
        *y = 0;
    }
    else if (trf->buf[trf->front_idx].px) {
        *fb_id = trf->buf[trf->front_idx].fb_id;
        *x = *y = 0;
    }
    else if (drmmode_crtc->rotate_fb_id) {
        *fb_id = drmmode_crtc->rotate_fb_id;
        *x = *y = 0;
    }
    else {
        *fb_id = drmmode->fb_id;
        *x = crtc->x;
        *y = crtc->y;
    }

    if (*fb_id == 0 && drmmode->tearfree_enable)
        return FALSE;

    if (*fb_id == 0) {
        ret = drmmode_bo_import(drmmode, &drmmode->front_bo,
                                &drmmode->fb_id);
        if (ret < 0) {
            ErrorF("failed to add fb %d\n", ret);
            return FALSE;
        }
        *fb_id = drmmode->fb_id;
    }

    return TRUE;
}

void
drmmode_set_dpms(ScrnInfoPtr scrn, int dpms, int flags)
{
    modesettingPtr ms = modesettingPTR(scrn);
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    uint32_t mode_flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    int ret = 0;
    int i;

    assert(ms->atomic_modeset);

    if (!req)
        return;

    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc != NULL)
            continue;

        ret = connector_add_prop(req, drmmode_output,
                                 DRMMODE_CONNECTOR_CRTC_ID, 0);
    }

    for (i = 0; i < xf86_config->num_crtc; i++) {
        xf86CrtcPtr crtc = xf86_config->crtc[i];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
        Bool active = FALSE;

        if (dpms == DPMSModeOn)
            drmmode_crtc_wait_for_panel_power_off(crtc);
        else if (drmmode_crtc_release_primary(crtc, NULL))
            drmmode_crtc->need_modeset = TRUE;
        ret |= crtc_add_dpms_props(req, crtc, dpms, &active);

        if (dpms == DPMSModeOn && active && drmmode_crtc->need_modeset) {
            uint32_t fb_id;
            int x, y;

            if (!drmmode_crtc_get_fb_id(crtc, &fb_id, &x, &y))
                continue;
            ret |= plane_add_props(req, crtc, fb_id, x, y);
            drmmode_crtc->need_modeset = FALSE;
        }
    }

    if (ret == 0)
        drmModeAtomicCommit(ms->fd, req, mode_flags, NULL);
    drmModeAtomicFree(req);

    ms->pending_modeset = TRUE;
    xf86DPMSSet(scrn, dpms, flags);
    ms->pending_modeset = FALSE;
}

static int
drmmode_output_disable(xf86OutputPtr output)
{
    modesettingPtr ms = modesettingPTR(output->scrn);
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    xf86CrtcPtr crtc = drmmode_output->current_crtc;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    uint32_t flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    int ret = 0;

    assert(ms->atomic_modeset);

    if (!req)
        return 1;

    ret |= connector_add_prop(req, drmmode_output,
                              DRMMODE_CONNECTOR_CRTC_ID, 0);
    if (crtc) {
        drmmode_crtc_release_primary(crtc, NULL);
        ret |= crtc_add_dpms_props(req, crtc, DPMSModeOff, NULL);
    }

    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, flags, NULL);

    if (ret == 0)
        drmmode_output->current_crtc = NULL;

    drmModeAtomicFree(req);
    return ret;
}

static int
drmmode_crtc_disable(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    uint32_t flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
    int ret = 0;

    assert(ms->atomic_modeset);

    if (!req)
        return 1;

    drmmode_crtc_release_primary(crtc, NULL);
    ret |= crtc_add_prop(req, drmmode_crtc,
                         DRMMODE_CRTC_ACTIVE, 0);
    ret |= crtc_add_prop(req, drmmode_crtc,
                         DRMMODE_CRTC_MODE_ID, 0);
    drmmode_crtc_outputs_powered_off(crtc);

    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, flags, NULL);

    drmModeAtomicFree(req);
    return ret;
}

static Bool
drmmode_crtc_gamma_is_applied(drmmode_crtc_private_ptr drmmode_crtc,
                              const uint16_t *red, const uint16_t *green,
                              const uint16_t *blue, int size)
{
    const drmmode_gamma_ramp_rec *applied = &drmmode_crtc->applied_gamma;
    size_t bytes = size * sizeof(uint16_t);

    return applied->ramp && applied->size == size &&
        memcmp(applied->ramp, red, bytes) == 0 &&
        memcmp(applied->ramp + size, green, bytes) == 0 &&
        memcmp(applied->ramp + 2 * size, blue, bytes) == 0;
}

static void
drmmode_crtc_forget_applied_gamma(drmmode_crtc_private_ptr drmmode_crtc)
{
    free(drmmode_crtc->applied_gamma.ramp);
    drmmode_crtc->applied_gamma.ramp = NULL;
    drmmode_crtc->applied_gamma.size = 0;
}

static void
drmmode_crtc_set_applied_gamma(drmmode_crtc_private_ptr drmmode_crtc,
                               const uint16_t *red, const uint16_t *green,
                               const uint16_t *blue, int size)
{
    drmmode_gamma_ramp_rec *applied = &drmmode_crtc->applied_gamma;
    size_t bytes = size * sizeof(uint16_t);

    if (applied->size != size) {
        drmmode_crtc_forget_applied_gamma(drmmode_crtc);
        applied->ramp = malloc(3 * bytes);
        if (!applied->ramp)
            return;
        applied->size = size;
    }

    memcpy(applied->ramp, red, bytes);
    memcpy(applied->ramp + size, green, bytes);
    memcpy(applied->ramp + 2 * size, blue, bytes);
}

static void
drmmode_crtc_color_committed(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (drmmode_crtc->use_gamma_lut)
        drmmode_crtc_set_applied_gamma(drmmode_crtc, crtc->gamma_red,
                                       crtc->gamma_green, crtc->gamma_blue,
                                       crtc->gamma_size);
}

void
drmmode_forget_applied_gamma(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int i;

    for (i = 0; i < config->num_crtc; i++)
        drmmode_crtc_forget_applied_gamma(config->crtc[i]->driver_private);
}

static Bool
drmmode_crtc_color_needs_full_commit(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return drmmode_crtc->use_gamma_lut &&
        (drmmode_crtc->hdr.current.mode != DRMMODE_HDR_OFF ||
         drmmode_crtc->plane_color.degamma_tf.prop);
}

static void
drmmode_set_ctm(xf86CrtcPtr crtc, const struct drm_color_ctm *ctm)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_prop_info_ptr ctm_info =
        &drmmode_crtc->props[DRMMODE_CRTC_CTM];
    int ret;
    uint32_t blob_id = 0;

    if (ctm_info->prop_id == 0)
        return;

    if (drmmode_crtc_color_needs_full_commit(crtc)) {
        drmmode_crtc_update_color(crtc);
        return;
    }

    if (ctm && drmmode_crtc->use_gamma_lut && !ctm_is_identity(ctm)) {
        ret = drmModeCreatePropertyBlob(drmmode->fd, ctm, sizeof(*ctm), &blob_id);
        if (ret != 0) {
            xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR,
                       "Failed to create CTM property blob: %d\n", ret);
            blob_id = 0;
        }
    }

    ret = drmModeObjectSetProperty(drmmode->fd,
                                   drmmode_crtc->mode_crtc->crtc_id,
                                   DRM_MODE_OBJECT_CRTC, ctm_info->prop_id,
                                   blob_id);
    if (ret != 0)
        xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR,
                   "Failed to set CTM property: %d\n", ret);

    drmModeDestroyPropertyBlob(drmmode->fd, blob_id);
}

/* For the DRM master GETFB2 also creates new GEM handles for the frame buffer's
 * buffers, which keep the buffers alive until the handles are closed.
 */
static void
drmmode_close_fb2_handles(int fd, drmModeFB2Ptr fb)
{
    int i, j;

    for (i = 0; i < ARRAY_SIZE(fb->handles); i++) {
        for (j = 0; j < i && fb->handles[j] != fb->handles[i]; j++)
            ;
        if (fb->handles[i] && j == i)
            drmCloseBufferHandle(fd, fb->handles[i]);
    }
}

static drmmode_fb_layout_rec
drmmode_fb_get_layout(int fd, uint32_t fb_id)
{
    drmModeFB2Ptr fb = fb_id ? drmModeGetFB2(fd, fb_id) : NULL;
    drmmode_fb_layout_rec layout = { .modifier = DRM_FORMAT_MOD_INVALID };

    if (fb) {
        layout.format = fb->pixel_format;
        if (fb->flags & DRM_MODE_FB_MODIFIERS)
            layout.modifier = fb->modifier;
        layout.pitch = fb->pitches[0];
        drmmode_close_fb2_handles(fd, fb);
        drmModeFreeFB2(fb);
    }
    return layout;
}

static Bool
drmmode_fb_layout_equal(const drmmode_fb_layout_rec *a,
                        const drmmode_fb_layout_rec *b)
{
    return a->format == b->format && a->modifier == b->modifier &&
        a->pitch == b->pitch;
}

static int
drmmode_crtc_set_mode(xf86CrtcPtr crtc, Bool test_only)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmModeModeInfo kmode;
    int output_count = 0;
    uint32_t *output_ids = NULL;
    uint32_t fb_id;
    int x, y;
    int i, ret = 0;
    const struct drm_color_ctm *ctm = NULL;

    if (!drmmode_crtc_get_fb_id(crtc, &fb_id, &x, &y))
        return 1;

#ifdef HAVE_GBM
    /* Make sure any pending drawing will be visible in a new scanout buffer */
    if (drmmode->glamor)
        glamor_finish(crtc->scrn->pScreen);
#endif

    if (ms->atomic_modeset) {
        drmModeAtomicReq *req;
        Bool active;
        uint32_t flags = DRM_MODE_ATOMIC_ALLOW_MODESET;

        if (!test_only) {
            drmmode_ConvertToKMode(crtc->scrn, &kmode, &crtc->mode);
            drmmode_crtc_release_primary(crtc, &kmode);
            drmmode_crtc_wait_for_panel_power_off(crtc);
        }

        req = drmModeAtomicAlloc();
        if (!req)
            return 1;

        ret |= crtc_add_dpms_props(req, crtc, DPMSModeOn, &active);
        ret |= plane_add_props(req, crtc, active ? fb_id : 0, x, y);
        if (drmmode_crtc->overlay_plane.fb_id) {
            ms_overlay_clear_next(crtc);
            ret |= overlay_plane_add_props(req, crtc, NULL);
        }

        /* Orphaned CRTCs need to be disabled right now in atomic mode */
        for (i = 0; i < xf86_config->num_crtc; i++) {
            xf86CrtcPtr other_crtc = xf86_config->crtc[i];
            drmmode_crtc_private_ptr other_drmmode_crtc = other_crtc->driver_private;
            int lost_outputs = 0;
            int remaining_outputs = 0;
            int j;

            if (other_crtc == crtc)
                continue;

            for (j = 0; j < xf86_config->num_output; j++) {
                xf86OutputPtr output = xf86_config->output[j];
                drmmode_output_private_ptr drmmode_output = output->driver_private;

                if (drmmode_output->current_crtc == other_crtc) {
                    if (output->crtc == crtc)
                        lost_outputs++;
                    else
                        remaining_outputs++;
                }
            }

            if (lost_outputs > 0 && remaining_outputs == 0) {
                ret |= crtc_add_prop(req, other_drmmode_crtc,
                                     DRMMODE_CRTC_ACTIVE, 0);
                ret |= crtc_add_prop(req, other_drmmode_crtc,
                                     DRMMODE_CRTC_MODE_ID, 0);
            }
        }

        if (test_only)
            flags |= DRM_MODE_ATOMIC_TEST_ONLY;

        if (ret == 0)
            ret = drmModeAtomicCommit(ms->fd, req, flags, NULL);

        if (ret == 0 && !test_only) {
            drmmode_crtc->scanout_layout =
                drmmode_fb_get_layout(ms->fd, active ? fb_id : 0);
            drmmode_crtc->src_x = x;
            drmmode_crtc->src_y = y;
            drmmode_crtc->overlay_plane.fb_id = 0;
            for (i = 0; i < xf86_config->num_output; i++) {
                xf86OutputPtr output = xf86_config->output[i];
                drmmode_output_private_ptr drmmode_output = output->driver_private;

                if (output->crtc == crtc)
                    drmmode_output->current_crtc = crtc;
                else if (drmmode_output->current_crtc == crtc)
                    drmmode_output->current_crtc = NULL;
            }
        }

        drmModeAtomicFree(req);
        return ret;
    }

    output_ids = calloc(xf86_config->num_output, sizeof(uint32_t));
    if (!output_ids)
        return -1;

    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];
        drmmode_output_private_ptr drmmode_output;

        if (output->crtc != crtc)
            continue;

        drmmode_output = output->driver_private;
        if (drmmode_output->output_id == -1)
            continue;
        output_ids[output_count] = drmmode_output->output_id;
        output_count++;

        ctm = &drmmode_output->ctm;
    }

    drmmode_ConvertToKMode(crtc->scrn, &kmode, &crtc->mode);
    ret = drmModeSetCrtc(drmmode->fd, drmmode_crtc->mode_crtc->crtc_id,
                         fb_id, x, y, output_ids, output_count, &kmode);
    if (!ret && !ms->atomic_modeset) {
        drmmode_crtc->src_x = x;
        drmmode_crtc->src_y = y;
        drmmode_crtc->scanout_layout = drmmode_fb_get_layout(drmmode->fd, fb_id);
    }

    drmmode_set_ctm(crtc, ctm);

    free(output_ids);
    return ret;
}

typedef struct {
    uint32_t degamma_lut;
    uint32_t ctm;
    uint32_t gamma_lut;
} drmmode_color_blobs;

typedef struct {
    drmmode_color_blobs color;
    uint32_t metadata;
} drmmode_hdr_blobs;

static int
drmmode_crtc_add_hdr_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                           const drmmode_hdr_state_rec *state,
                           Bool update_connectors, drmmode_hdr_blobs *blobs);
static void
drmmode_destroy_hdr_blobs(drmmode_ptr drmmode, const drmmode_hdr_blobs *blobs);
static Bool
drmmode_hdr_connectors_change(const drmmode_hdr_state_rec *from,
                              const drmmode_hdr_state_rec *to);
static Bool
drmmode_crtc_commit_hdr_state(xf86CrtcPtr crtc,
                              const drmmode_hdr_state_rec *state);
static void
drmmode_crtc_set_current_hdr(xf86CrtcPtr crtc,
                             const drmmode_hdr_state_rec *state);
static void
drmmode_crtc_reset_color(xf86CrtcPtr crtc);

static Bool
drmmode_hdr_mode_expects_pq(enum drmmode_hdr_mode mode)
{
    return mode == DRMMODE_HDR_PASSTHROUGH || mode == DRMMODE_HDR_TONEMAP;
}

/* amdgpu blends the cursor through the colour pipeline of the plane below it,
 * so the cursor stays SDR while that plane converts SDR to PQ.
 */
Bool
drmmode_hdr_cursor_expects_pq(const drmmode_hdr_state_rec *state)
{
    return drmmode_hdr_mode_expects_pq(state->mode) && !state->plane_sdr_to_pq;
}

static drmmode_plane_color_mode
drmmode_primary_plane_color_mode(xf86CrtcPtr crtc, const drmmode_hdr_state_rec *state)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (state->plane_sdr_to_pq)
        return DRMMODE_PLANE_COLOR_SDR_TO_PQ;
    if (drmmode_plane_color_maps_pq(&drmmode_crtc->plane_color, &state->pq_map))
        return DRMMODE_PLANE_COLOR_PQ_MAP;
    return DRMMODE_PLANE_COLOR_BYPASS;
}

static Bool
drmmode_crtc_test_flip(xf86CrtcPtr crtc, uint32_t fb_id, int x, int y)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    int ret;

    if (!req)
        return FALSE;

    ret = plane_add_props(req, crtc, fb_id, x, y);
    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL);
    drmModeAtomicFree(req);
    return ret == 0;
}

static void
drmmode_crtc_flip_committed(xf86CrtcPtr crtc, drmmode_fb_layout_rec layout,
                            uint32_t flags, void *data)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    drmmode_crtc->scanout_layout = layout;
    drmmode_crtc->async_flip_seq = flags & DRM_MODE_PAGE_FLIP_ASYNC ?
        (uint32_t) (uintptr_t) data : 0;
    if (flags & DRM_MODE_PAGE_FLIP_EVENT)
        drmmode_crtc->flip_event_seq = (uint32_t) (uintptr_t) data;
}

int
drmmode_crtc_flip(xf86CrtcPtr crtc, uint32_t fb_id, int x, int y,
                  uint32_t flags, int in_fence_fd, void *data)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_fb_layout_rec layout = drmmode_fb_get_layout(ms->fd, fb_id);
    drmmode_overlay_plane_rec *overlay = &drmmode_crtc->overlay_plane;
    Bool layout_changed = !drmmode_fb_layout_equal(&layout, &drmmode_crtc->scanout_layout);
    Bool format_changed = layout.format != drmmode_crtc->scanout_layout.format;
    Bool src_changed = drmmode_crtc->src_x != x || drmmode_crtc->src_y != y;
    Bool with_overlay, with_cursor = ms_cursor_needs_commit(crtc);
    Bool with_vrr = drmmode_crtc->vrr.pending;
    int ret;

    ms_overlay_prepare_commit(crtc);
    with_overlay = overlay->plane_id &&
        (overlay->fb_id != overlay->next_fb_id ||
         (overlay->next_fb_id &&
          !ms_overlay_position_equal(&overlay->position, &overlay->next_position)));

    /* The kernel rejects async flips that change anything other than the frame buffer, including its format,
     * modifier or pitch */
    if (layout_changed || (ms->atomic_modeset && src_changed) ||
        drmmode_crtc->hdr.has_pending || with_overlay || with_cursor || with_vrr)
        flags &= ~DRM_MODE_PAGE_FLIP_ASYNC;

    if (ms->atomic_modeset) {
        drmModeAtomicReq *req = drmModeAtomicAlloc();
        drmmode_hdr_rec *hdr = &drmmode_crtc->hdr;
        drmmode_hdr_blobs hdr_blobs = { 0 };
        Bool with_hdr = hdr->has_pending;
        Bool overlay_toggled = with_overlay &&
            !overlay->fb_id != !overlay->next_fb_id;
        Bool cursor_moved;

        if (!req)
            return 1;

        cursor_moved = with_cursor && ms_cursor_take_moved(crtc);

        ret = plane_add_props(req, crtc, fb_id, x, y);
        if (ret == 0 && in_fence_fd >= 0)
            ret = plane_add_prop(req, drmmode_crtc, DRMMODE_PLANE_IN_FENCE_FD,
                                 in_fence_fd);
        if (ret == 0 && with_hdr)
            ret = drmmode_crtc_add_hdr_props(req, crtc, &hdr->pending,
                                             drmmode_hdr_connectors_change(&hdr->current,
                                                                           &hdr->pending),
                                             &hdr_blobs);
        if (ret == 0 && with_overlay)
            ret = overlay_plane_add_props(req, crtc,
                                          with_hdr ? &hdr->pending :
                                          &hdr->current);
        /* amdgpu can lose the colour pipeline of the primary plane when the
         * overlay plane is turned on or off or the frame buffer layout changes,
         * for example between composited and directly shown windows, so it's
         * committed again then.
         */
        if (ret == 0 && (overlay_toggled || layout_changed) && !with_hdr &&
            drmmode_plane_color_supported(crtc))
            ret = drmmode_plane_color_add_props(req, crtc,
                                                drmmode_crtc->plane_id,
                                                &drmmode_crtc->plane_color,
                                                drmmode_primary_plane_color_mode(crtc,
                                                                                 &hdr->current),
                                                &hdr->current, TRUE);
        if (ret == 0 && with_cursor)
            ret = ms_cursor_add_props(req, crtc);
        if (ret == 0 && with_vrr &&
            drmModeAtomicAddProperty(req, drmmode_crtc->mode_crtc->crtc_id,
                                     drmmode_crtc->drmmode->vrr_prop_id,
                                     drmmode_crtc->vrr.pending_enabled) <= 0)
            ret = -ENOMEM;
        flags |= DRM_MODE_ATOMIC_NONBLOCK;
        if (ret == 0)
            ret = drmModeAtomicCommit(ms->fd, req, flags, data);
        drmModeAtomicFree(req);
        drmmode_destroy_hdr_blobs(drmmode_crtc->drmmode, &hdr_blobs);

        if (ret && cursor_moved)
            ms_cursor_set_moved(crtc);

        if (ret == 0) {
            drmmode_crtc_flip_committed(crtc, layout, flags, data);
            drmmode_crtc->src_x = x;
            drmmode_crtc->src_y = y;
            overlay->fb_id = overlay->next_fb_id;
            if (with_overlay) {
                overlay->position = overlay->next_position;
                ms_overlay_shown(crtc);
            }
            if (with_cursor)
                ms_cursor_committed(crtc, (uint32_t) (uintptr_t) data, FALSE);
            if (with_hdr) {
                hdr->has_pending = FALSE;
                drmmode_crtc_set_current_hdr(crtc, &hdr->pending);
                drmmode_crtc_color_committed(crtc);
            }
            if (with_vrr) {
                drmmode_crtc->vrr.enabled = drmmode_crtc->vrr.pending_enabled;
                drmmode_crtc->vrr.pending = FALSE;
            }
        }
        else if (with_vrr && ret != -EBUSY) {
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                       "Failed to %s VRR with a flip on CRTC %d: %s\n",
                       drmmode_crtc->vrr.pending_enabled ? "enable" : "disable",
                       drmmode_crtc->mode_crtc->crtc_id, strerror(-ret));
            drmmode_crtc->vrr.pending = FALSE;
            drmmode_crtc_set_vrr(crtc, drmmode_crtc->vrr.pending_enabled);
            return drmmode_crtc_flip(crtc, fb_id, x, y, flags, in_fence_fd,
                                     data);
        }
        else if (with_cursor && ret != -EBUSY && !ms_cursor_test(crtc)) {
            ms_cursor_rejected(crtc, ret);
            return drmmode_crtc_flip(crtc, fb_id, x, y, flags, in_fence_fd,
                                     data);
        }
        else if (with_hdr && ret != -EBUSY &&
                 drmmode_crtc_test_flip(crtc, fb_id, x, y)) {
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                       "Failed to change HDR mode with a flip on CRTC %d: %s\n",
                       drmmode_crtc->mode_crtc->crtc_id, strerror(-ret));
            drmmode_crtc_commit_hdr_state(crtc, &hdr->pending);
            return drmmode_crtc_flip(crtc, fb_id, x, y, flags, in_fence_fd,
                                     data);
        }
        if (ret && ret != -EBUSY && overlay->next_fb_id && !overlay->fb_id)
            ms_overlay_commit_rejected(crtc, ret);
        ms_overlay_clear_next(crtc);
        return ret;
    }

    /* Legacy page flips can't change the frame buffer format or the source
     * coordinates, which change when switching between the primary frame
     * buffer and a per-CRTC frame buffer.
     */
    if (format_changed || src_changed) {
        ret = drmModeSetPlane(ms->fd, drmmode_crtc->plane_id,
                              drmmode_crtc->mode_crtc->crtc_id, fb_id, 0,
                              0, 0, crtc->mode.HDisplay, crtc->mode.VDisplay,
                              x << 16, y << 16, crtc->mode.HDisplay << 16,
                              crtc->mode.VDisplay << 16);
        if (ret) {
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                       "error changing fb for flip: %d\n", ret);
            return ret;
        }

        drmmode_crtc->src_x = x;
        drmmode_crtc->src_y = y;
        drmmode_crtc->scanout_layout = layout;
    }

    ret = drmModePageFlip(ms->fd, drmmode_crtc->mode_crtc->crtc_id,
                          fb_id, flags, data);
    if (ret == 0)
        drmmode_crtc_flip_committed(crtc, layout, flags, data);
    return ret;
}

int
drmmode_bo_destroy(drmmode_ptr drmmode, drmmode_bo *bo)
{
    int ret;

#ifdef HAVE_GBM
    if (bo->gbm) {
        gbm_bo_destroy(bo->gbm);
        bo->gbm = NULL;
    }
#endif

    if (bo->dumb) {
        ret = dumb_bo_destroy(drmmode->fd, bo->dumb);
        if (ret == 0)
            bo->dumb = NULL;
    }

    return 0;
}

uint32_t
drmmode_bo_get_pitch(drmmode_bo *bo)
{
#ifdef HAVE_GBM
    if (bo->gbm)
        return gbm_bo_get_stride(bo->gbm);
#endif

    return bo->dumb->pitch;
}

static Bool
drmmode_bo_has_bo(drmmode_bo *bo)
{
#ifdef HAVE_GBM
    if (bo->gbm)
        return TRUE;
#endif

    return bo->dumb != NULL;
}

uint32_t
drmmode_bo_get_handle(drmmode_bo *bo)
{
#ifdef HAVE_GBM
    if (bo->gbm)
        return gbm_bo_get_handle(bo->gbm).u32;
#endif

    return bo->dumb->handle;
}

static void *
drmmode_bo_map(drmmode_ptr drmmode, drmmode_bo *bo)
{
    int ret;

#ifdef HAVE_GBM
    if (bo->gbm)
        return NULL;
#endif

    if (bo->dumb->ptr)
        return bo->dumb->ptr;

    ret = dumb_bo_map(drmmode->fd, bo->dumb);
    if (ret)
        return NULL;

    return bo->dumb->ptr;
}

static int
drmmode_bo_add_fb(drmmode_ptr drmmode, drmmode_bo *bo, Bool opaque,
                  uint32_t *fb_id)
{
#ifdef GBM_BO_WITH_MODIFIERS
    modesettingPtr ms = modesettingPTR(drmmode->scrn);
    if (bo->gbm && ms->kms_has_modifiers &&
        gbm_bo_get_modifier(bo->gbm) != DRM_FORMAT_MOD_INVALID) {
        int num_fds;

        num_fds = gbm_bo_get_plane_count(bo->gbm);
        if (num_fds > 0) {
            int i;
            uint32_t format;
            uint32_t handles[4];
            uint32_t strides[4];
            uint32_t offsets[4];
            uint64_t modifiers[4];

            memset(handles, 0, sizeof(handles));
            memset(strides, 0, sizeof(strides));
            memset(offsets, 0, sizeof(offsets));
            memset(modifiers, 0, sizeof(modifiers));

            format = gbm_bo_get_format(bo->gbm);
            if (opaque)
                format = get_opaque_format(format);
            for (i = 0; i < num_fds; i++) {
                handles[i] = gbm_bo_get_handle_for_plane(bo->gbm, i).u32;
                strides[i] = gbm_bo_get_stride_for_plane(bo->gbm, i);
                offsets[i] = gbm_bo_get_offset(bo->gbm, i);
                modifiers[i] = gbm_bo_get_modifier(bo->gbm);
            }

            return drmModeAddFB2WithModifiers(drmmode->fd, bo->width, bo->height,
                                              format, handles, strides,
                                              offsets, modifiers, fb_id,
                                              DRM_MODE_FB_MODIFIERS);
        }
    }
#endif
#ifdef HAVE_GBM
    if (bo->gbm) {
        uint32_t handles[4] = { drmmode_bo_get_handle(bo) };
        uint32_t strides[4] = { drmmode_bo_get_pitch(bo) };
        uint32_t offsets[4] = { 0 };
        uint32_t format = gbm_bo_get_format(bo->gbm);

        return drmModeAddFB2(drmmode->fd, bo->width, bo->height,
                             opaque ? get_opaque_format(format) : format,
                             handles, strides, offsets, fb_id, 0);
    }
#endif
    return drmModeAddFB(drmmode->fd, bo->width, bo->height,
                        drmmode->scrn->depth, drmmode->kbpp,
                        drmmode_bo_get_pitch(bo),
                        drmmode_bo_get_handle(bo), fb_id);
}

int
drmmode_bo_import(drmmode_ptr drmmode, drmmode_bo *bo,
                  uint32_t *fb_id)
{
    return drmmode_bo_add_fb(drmmode, bo, TRUE, fb_id);
}

int
drmmode_bo_import_alpha(drmmode_ptr drmmode, drmmode_bo *bo,
                        uint32_t *fb_id)
{
    return drmmode_bo_add_fb(drmmode, bo, FALSE, fb_id);
}

static Bool
drmmode_create_bo(drmmode_ptr drmmode, drmmode_bo *bo,
                  unsigned width, unsigned height, unsigned bpp, int depth,
                  uint32_t gbm_bo_use_flag)
{
    bo->width = width;
    bo->height = height;

#ifdef HAVE_GBM
    if (drmmode->glamor) {
#ifdef GBM_BO_WITH_MODIFIERS
        uint32_t num_modifiers;
        uint64_t *modifiers = NULL;
#endif
        uint32_t format;

        switch (depth) {
        case 15:
            format = GBM_FORMAT_ARGB1555;
            break;
        case 16:
            format = GBM_FORMAT_RGB565;
            break;
        case 30:
            format = drmmode_depth30_format(drmmode->scrn);
            break;
        default:
            format = GBM_FORMAT_ARGB8888;
            break;
        }

#ifdef GBM_BO_WITH_MODIFIERS
        num_modifiers = get_modifiers_set(drmmode->scrn, format, &modifiers,
                                          FALSE, TRUE);
        if (num_modifiers > 0 &&
            !(num_modifiers == 1 && modifiers[0] == DRM_FORMAT_MOD_INVALID)) {
#ifdef GBM_BO_WITH_MODIFIERS2
            bo->gbm = gbm_bo_create_with_modifiers2(drmmode->gbm, width, height,
                                                    format, modifiers,
                                                    num_modifiers,
                                                    GBM_BO_USE_RENDERING |
                                                    GBM_BO_USE_SCANOUT |
                                                    gbm_bo_use_flag);
#else
            bo->gbm = gbm_bo_create_with_modifiers(drmmode->gbm, width, height,
                                                   format, modifiers,
                                                   num_modifiers);
#endif
            free(modifiers);
            if (bo->gbm) {
                bo->used_modifiers = TRUE;
                return TRUE;
            }
        }
#endif

        bo->gbm = gbm_bo_create(drmmode->gbm, width, height, format,
                                GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT | gbm_bo_use_flag);
        bo->used_modifiers = FALSE;
        return bo->gbm != NULL;
    }
#endif

    bo->dumb = dumb_bo_create(drmmode->fd, width, height, bpp);
    return bo->dumb != NULL;
}

static Bool
drmmode_create_front_bo(drmmode_ptr drmmode, unsigned width, unsigned height)
{
    ScrnInfoPtr scrn = drmmode->scrn;

#ifdef HAVE_GBM_BO_USE_FRONT_RENDERING
    /* Front rendering is only a hint and NVIDIA's GBM rejects it */
    if (drmmode_create_bo(drmmode, &drmmode->front_bo, width, height,
                          drmmode->kbpp, scrn->depth,
                          GBM_BO_USE_FRONT_RENDERING))
        return TRUE;
#endif

    if (drmmode_create_bo(drmmode, &drmmode->front_bo, width, height,
                          drmmode->kbpp, scrn->depth, 0))
        return TRUE;

    xf86DrvMsg(scrn->scrnIndex, X_ERROR,
               "Failed to allocate a %ux%u front buffer\n", width, height);
    return FALSE;
}

Bool
drmmode_SetSlaveBO(PixmapPtr ppix,
                   drmmode_ptr drmmode, int fd_handle, int pitch, int size)
{
    msPixmapPrivPtr ppriv = msGetPixmapPriv(drmmode, ppix);

    if (fd_handle == -1) {
        dumb_bo_destroy(drmmode->fd, ppriv->backing_bo);
        ppriv->backing_bo = NULL;
        return TRUE;
    }

    ppriv->backing_bo =
        dumb_get_bo_from_fd(drmmode->fd, fd_handle, pitch, size);
    if (!ppriv->backing_bo)
        return FALSE;

    close(fd_handle);
    return TRUE;
}

Bool
drmmode_crtc_can_fence_flip(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return ms->atomic_modeset && ms->glamor.egl_create_fence_fd &&
        drmmode_crtc->props_plane[DRMMODE_PLANE_IN_FENCE_FD].prop_id;
}

static Bool
drmmode_SharedPixmapPresent(PixmapPtr ppix, xf86CrtcPtr crtc,
                            drmmode_ptr drmmode)
{
    ScreenPtr primary = crtc->randr_crtc->pScreen->current_primary;

    if (primary->PresentSharedPixmap(ppix)) {
        /* Success, queue flip to back target */
        if (drmmode_SharedPixmapFlip(ppix, crtc, drmmode))
            return TRUE;

        xf86DrvMsg(drmmode->scrn->scrnIndex, X_WARNING,
                   "drmmode_SharedPixmapFlip() failed, trying again next vblank\n");

        return drmmode_SharedPixmapPresentOnVBlank(ppix, crtc, drmmode);
    }

#ifdef HAVE_GBM
    if (drmmode->reverse_prime_offload_mode)
        ms_tearfree_dri_abort_all(crtc);
#endif

    /* Failed to present, try again on next vblank after damage */
    if (primary->RequestSharedPixmapNotifyDamage) {
        msPixmapPrivPtr ppriv = msGetPixmapPriv(drmmode, ppix);

        /* Set flag first in case we are immediately notified */
        ppriv->wait_for_damage = TRUE;

        if (primary->RequestSharedPixmapNotifyDamage(ppix))
            return TRUE;
        else
            ppriv->wait_for_damage = FALSE;
    }

    /* Damage notification not available, just try again on vblank */
    return drmmode_SharedPixmapPresentOnVBlank(ppix, crtc, drmmode);
}

struct vblank_event_args {
    PixmapPtr frontTarget;
    PixmapPtr backTarget;
    xf86CrtcPtr crtc;
    drmmode_ptr drmmode;
    uint32_t seq;
    Bool flip;
};
static void
drmmode_SharedPixmapVBlankEventHandler(uint64_t frame, uint64_t usec,
                                       void *data)
{
    struct vblank_event_args *args = data;

    drmmode_crtc_private_ptr drmmode_crtc = args->crtc->driver_private;

    if (args->flip) {
#ifdef HAVE_GBM
        if (args->drmmode->reverse_prime_offload_mode) {
            ms_prime_flip_done(args->crtc, args->seq, frame, usec);
            free(args);
            return;
        }
#endif
        /* frontTarget is being displayed, update crtc to reflect */
        drmmode_crtc->prime_pixmap = args->frontTarget;
        drmmode_crtc->prime_pixmap_back = args->backTarget;

        /* Safe to present on backTarget, no longer displayed */
        drmmode_SharedPixmapPresent(args->backTarget, args->crtc, args->drmmode);
    } else {
        /* backTarget is still being displayed, present on frontTarget */
        drmmode_SharedPixmapPresent(args->frontTarget, args->crtc, args->drmmode);
    }

    free(args);
}

static void
drmmode_SharedPixmapVBlankEventAbort(void *data)
{
    struct vblank_event_args *args = data;
    msPixmapPrivPtr ppriv = msGetPixmapPriv(args->drmmode, args->frontTarget);

    if (ppriv->flip_seq == args->seq)
        ppriv->flip_seq = 0;
#ifdef HAVE_GBM
    if (args->flip && args->drmmode->reverse_prime_offload_mode)
        ms_prime_flip_aborted(args->crtc, args->seq);
#endif

    free(args);
}

Bool
drmmode_SharedPixmapPresentNow(PixmapPtr ppix, xf86CrtcPtr crtc,
                               drmmode_ptr drmmode)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (ppix != drmmode_crtc->prime_pixmap &&
        ppix != drmmode_crtc->prime_pixmap_back)
        return FALSE;

    return drmmode_SharedPixmapPresent(ppix, crtc, drmmode);
}

Bool
drmmode_SharedPixmapPresentOnVBlank(PixmapPtr ppix, xf86CrtcPtr crtc,
                                    drmmode_ptr drmmode)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    msPixmapPrivPtr ppriv = msGetPixmapPriv(drmmode, ppix);
    struct vblank_event_args *event_args;

    if (ppix == drmmode_crtc->prime_pixmap)
        return FALSE; /* Already flipped to this pixmap */
    if (ppix != drmmode_crtc->prime_pixmap_back)
        return FALSE; /* Pixmap is not a scanout pixmap for CRTC */

    event_args = calloc(1, sizeof(*event_args));
    if (!event_args)
        return FALSE;

    event_args->frontTarget = ppix;
    event_args->backTarget = drmmode_crtc->prime_pixmap;
    event_args->crtc = crtc;
    event_args->drmmode = drmmode;
    event_args->flip = FALSE;

    ppriv->flip_seq =
        ms_drm_queue_alloc(crtc, event_args,
                           drmmode_SharedPixmapVBlankEventHandler,
                           drmmode_SharedPixmapVBlankEventAbort);
    event_args->seq = ppriv->flip_seq;

    return ms_queue_vblank(crtc, MS_QUEUE_RELATIVE, 1, NULL, ppriv->flip_seq);
}

Bool
drmmode_SharedPixmapFlip(PixmapPtr frontTarget, xf86CrtcPtr crtc,
                         drmmode_ptr drmmode)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    msPixmapPrivPtr ppriv_front = msGetPixmapPriv(drmmode, frontTarget);
    Bool flipped;

    struct vblank_event_args *event_args;

    event_args = calloc(1, sizeof(*event_args));
    if (!event_args)
        return FALSE;

    event_args->frontTarget = frontTarget;
    event_args->backTarget = drmmode_crtc->prime_pixmap;
    event_args->crtc = crtc;
    event_args->drmmode = drmmode;
    event_args->flip = TRUE;

    ppriv_front->flip_seq =
        ms_drm_queue_alloc(crtc, event_args,
                           drmmode_SharedPixmapVBlankEventHandler,
                           drmmode_SharedPixmapVBlankEventAbort);
    event_args->seq = ppriv_front->flip_seq;

#ifdef HAVE_GBM
    if (drmmode->reverse_prime_offload_mode)
        flipped = ms_prime_flip(frontTarget, crtc, ppriv_front->flip_seq);
    else
#endif
        flipped = drmModePageFlip(drmmode->fd,
                                  drmmode_crtc->mode_crtc->crtc_id,
                                  ppriv_front->fb_id, DRM_MODE_PAGE_FLIP_EVENT,
                                  (void *)(intptr_t) ppriv_front->flip_seq) >= 0;
    if (!flipped) {
        ms_drm_abort_seq(crtc->scrn, ppriv_front->flip_seq);
        return FALSE;
    }

    return TRUE;
}

static Bool
drmmode_InitSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (!drmmode_crtc->enable_flipping)
        return FALSE;

    if (drmmode_crtc->flipping_active)
        return TRUE;

    drmmode_crtc->flipping_active =
        drmmode_SharedPixmapPresent(drmmode_crtc->prime_pixmap_back,
                                    crtc, drmmode);

    return drmmode_crtc->flipping_active;
}

static void
drmmode_FiniSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode)
{
    uint32_t seq;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (!drmmode_crtc->flipping_active)
        return;

    drmmode_crtc->flipping_active = FALSE;

    /* Abort page flip event handler on prime_pixmap */
    seq = msGetPixmapPriv(drmmode, drmmode_crtc->prime_pixmap)->flip_seq;
    if (seq)
        ms_drm_abort_seq(crtc->scrn, seq);

    /* Abort page flip event handler on prime_pixmap_back */
    seq = msGetPixmapPriv(drmmode,
                          drmmode_crtc->prime_pixmap_back)->flip_seq;
    if (seq)
        ms_drm_abort_seq(crtc->scrn, seq);
}

static Bool drmmode_set_target_scanout_pixmap(xf86CrtcPtr crtc, PixmapPtr ppix,
                                              PixmapPtr *target);

Bool
drmmode_EnableSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode,
                                   PixmapPtr front, PixmapPtr back)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (drmmode->reverse_prime_offload_mode) {
#ifdef HAVE_GBM
        if (!ms_prime_create_scanout(crtc, front))
#endif
            return FALSE;

        drmmode_crtc->prime_pixmap = front;
        drmmode_crtc->prime_pixmap_back = back;
        drmmode_crtc->enable_flipping = TRUE;
        return TRUE;
    }

    drmmode_crtc->enable_flipping = TRUE;

    /* Set front scanout pixmap */
    drmmode_crtc->enable_flipping &=
        drmmode_set_target_scanout_pixmap(crtc, front,
                                          &drmmode_crtc->prime_pixmap);
    if (!drmmode_crtc->enable_flipping)
        return FALSE;

    /* Set back scanout pixmap */
    drmmode_crtc->enable_flipping &=
        drmmode_set_target_scanout_pixmap(crtc, back,
                                          &drmmode_crtc->prime_pixmap_back);
    if (!drmmode_crtc->enable_flipping) {
        drmmode_set_target_scanout_pixmap(crtc, NULL,
                                          &drmmode_crtc->prime_pixmap);
        return FALSE;
    }

    return TRUE;
}

void
drmmode_DisableSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    drmmode_crtc->enable_flipping = FALSE;

    drmmode_FiniSharedPixmapFlipping(crtc, drmmode);

    if (drmmode->reverse_prime_offload_mode) {
        drmmode_crtc->prime_pixmap = NULL;
        drmmode_crtc->prime_pixmap_back = NULL;
#ifdef HAVE_GBM
        ms_prime_destroy_scanout(crtc);
#endif
        return;
    }

    drmmode_set_target_scanout_pixmap(crtc, NULL, &drmmode_crtc->prime_pixmap);

    drmmode_set_target_scanout_pixmap(crtc, NULL,
                                      &drmmode_crtc->prime_pixmap_back);
}

static void
drmmode_ConvertFromKMode(ScrnInfoPtr scrn,
                         drmModeModeInfo * kmode, DisplayModePtr mode)
{
    memset(mode, 0, sizeof(DisplayModeRec));
    mode->status = MODE_OK;

    mode->Clock = kmode->clock;

    mode->HDisplay = kmode->hdisplay;
    mode->HSyncStart = kmode->hsync_start;
    mode->HSyncEnd = kmode->hsync_end;
    mode->HTotal = kmode->htotal;
    mode->HSkew = kmode->hskew;

    mode->VDisplay = kmode->vdisplay;
    mode->VSyncStart = kmode->vsync_start;
    mode->VSyncEnd = kmode->vsync_end;
    mode->VTotal = kmode->vtotal;
    mode->VScan = kmode->vscan;

    mode->Flags = kmode->flags; //& FLAG_BITS;
    mode->name = strdup(kmode->name);

    if (kmode->type & DRM_MODE_TYPE_DRIVER)
        mode->type = M_T_DRIVER;
    if (kmode->type & DRM_MODE_TYPE_PREFERRED)
        mode->type |= M_T_PREFERRED;
    xf86SetModeCrtc(mode, scrn->adjustFlags);
}

static void
drmmode_ConvertToKMode(ScrnInfoPtr scrn,
                       drmModeModeInfo * kmode, DisplayModePtr mode)
{
    memset(kmode, 0, sizeof(*kmode));

    kmode->clock = mode->Clock;
    kmode->hdisplay = mode->HDisplay;
    kmode->hsync_start = mode->HSyncStart;
    kmode->hsync_end = mode->HSyncEnd;
    kmode->htotal = mode->HTotal;
    kmode->hskew = mode->HSkew;

    kmode->vdisplay = mode->VDisplay;
    kmode->vsync_start = mode->VSyncStart;
    kmode->vsync_end = mode->VSyncEnd;
    kmode->vtotal = mode->VTotal;
    kmode->vscan = mode->VScan;

    kmode->flags = mode->Flags; //& FLAG_BITS;
    if (mode->name)
        strncpy(kmode->name, mode->name, DRM_DISPLAY_MODE_LEN);
    kmode->name[DRM_DISPLAY_MODE_LEN - 1] = 0;

}

static void
drmmode_crtc_dpms(xf86CrtcPtr crtc, int mode)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    /* XXX Check if DPMS mode is already the right one */

    if (mode == DPMSModeOn && drmmode_crtc->dpms_mode != DPMSModeOn)
        present_crtc_turned_on();
    drmmode_crtc->dpms_mode = mode;

    if (ms->atomic_modeset) {
        if (mode != DPMSModeOn && !ms->pending_modeset)
            drmmode_crtc_disable(crtc);
    } else if (crtc->enabled == FALSE) {
        drmModeSetCrtc(drmmode->fd, drmmode_crtc->mode_crtc->crtc_id,
                       0, 0, 0, NULL, 0, NULL);
    }
}

#ifdef HAVE_GBM
static PixmapPtr
create_pixmap_for_fbcon(drmmode_ptr drmmode, ScrnInfoPtr pScrn, int fbcon_id)
{
    PixmapPtr pixmap = drmmode->fbcon_pixmap;
    drmModeFBPtr fbcon;
    ScreenPtr pScreen = xf86ScrnToScreen(pScrn);
    modesettingPtr ms = modesettingPTR(pScrn);
    Bool ret;

    if (pixmap)
        return pixmap;

    fbcon = drmModeGetFB(drmmode->fd, fbcon_id);
    if (fbcon == NULL)
        return NULL;

    if (fbcon->depth != pScrn->depth ||
        fbcon->width != pScrn->virtualX ||
        fbcon->height != pScrn->virtualY)
        goto out_free_fb;

    pixmap = drmmode_create_pixmap_header(pScreen, fbcon->width,
                                          fbcon->height, fbcon->depth,
                                          fbcon->bpp, fbcon->pitch, NULL);
    if (!pixmap)
        goto out_free_fb;

    ret = ms->glamor.egl_create_textured_pixmap(pixmap, fbcon->handle,
                                                fbcon->pitch);
    if (!ret) {
      FreePixmap(pixmap);
      pixmap = NULL;
    }

    drmmode->fbcon_pixmap = pixmap;
out_free_fb:
    if (fbcon->handle)
        drmCloseBufferHandle(drmmode->fd, fbcon->handle);
    drmModeFreeFB(fbcon);
    return pixmap;
}
#endif

void
drmmode_copy_fb(ScrnInfoPtr pScrn, drmmode_ptr drmmode)
{
#ifdef HAVE_GBM
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    ScreenPtr pScreen = xf86ScrnToScreen(pScrn);
    PixmapPtr src, dst;
    int fbcon_id = 0;
    GCPtr gc;
    int i;

    for (i = 0; i < xf86_config->num_crtc; i++) {
        drmmode_crtc_private_ptr drmmode_crtc = xf86_config->crtc[i]->driver_private;
        if (drmmode_crtc->mode_crtc->buffer_id)
            fbcon_id = drmmode_crtc->mode_crtc->buffer_id;
    }

    if (!fbcon_id)
        return;

    if (fbcon_id == drmmode->fb_id) {
        /* in some rare case there might be no fbcon and we might already
         * be the one with the current fb to avoid a false deadlck in
         * kernel ttm code just do nothing as anyway there is nothing
         * to do
         */
        return;
    }

    src = create_pixmap_for_fbcon(drmmode, pScrn, fbcon_id);
    if (!src)
        return;

    dst = pScreen->GetScreenPixmap(pScreen);

    gc = GetScratchGC(pScrn->depth, pScreen);
    ValidateGC(&dst->drawable, gc);

    (void) (*gc->ops->CopyArea)(&src->drawable, &dst->drawable, gc, 0, 0,
                         pScrn->virtualX, pScrn->virtualY, 0, 0);

    FreeScratchGC(gc);

    pScreen->canDoBGNoneRoot = TRUE;

    if (drmmode->fbcon_pixmap)
        pScrn->pScreen->DestroyPixmap(drmmode->fbcon_pixmap);
    drmmode->fbcon_pixmap = NULL;
#endif
}

void
drmmode_compose_damage(xf86CrtcPtr crtc, PixmapPtr dst, RegionPtr dmg,
                       Bool empty)
{
#ifdef HAVE_GBM
    ScreenPtr pScreen = xf86ScrnToScreen(crtc->scrn);

    ms_compositor_paint(crtc, dst, dmg);

    /* Reset the damages if requested */
    if (empty)
        RegionEmpty(dmg);

    /* Wait until the GC operations finish */
    modesettingPTR(crtc->scrn)->glamor.finish(pScreen);
#endif
}

/* Returns a fence that signals when the composition is done, or -1 if it is
 * done already.
 */
int
drmmode_compose_damage_fenced(xf86CrtcPtr crtc, PixmapPtr dst, RegionPtr dmg)
{
#ifdef HAVE_GBM
    ScreenPtr pScreen = xf86ScrnToScreen(crtc->scrn);
    int fence_fd;

    if (!drmmode_crtc_can_fence_flip(crtc)) {
        drmmode_compose_damage(crtc, dst, dmg, TRUE);
        return -1;
    }

    ms_compositor_paint(crtc, dst, dmg);
    RegionEmpty(dmg);

    fence_fd = modesettingPTR(crtc->scrn)->glamor.egl_create_fence_fd(pScreen);
    if (fence_fd < 0)
        modesettingPTR(crtc->scrn)->glamor.finish(pScreen);
    return fence_fd;
#else
    drmmode_compose_damage(crtc, dst, dmg, TRUE);
    return -1;
#endif
}

#define DRMMODE_FLIP_WAIT_MS 100

/* nvidia-drm never completes a flip whose frame buffer is removed while it's
 * in flight, which leaves the CRTC waiting for it forever.
 */
static void
drmmode_crtc_wait_for_flip(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    ScreenPtr screen = crtc->scrn->pScreen;
    CARD32 end = GetTimeInMillis() + DRMMODE_FLIP_WAIT_MS;

    while (screen && drmmode_crtc->flip_event_seq) {
        int left = (int) (end - GetTimeInMillis());

        if (left <= 0 || ms_flush_drm_events_timeout(screen, left) < 0)
            return;
    }
}

static void
drmmode_destroy_tearfree_shadow(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_tearfree_ptr trf = &drmmode_crtc->tearfree;
    int i;

    drmmode_crtc_wait_for_flip(crtc);
    for (i = 0; i < ARRAY_SIZE(trf->frames.frame); i++) {
        if (trf->frames.frame[i].seq)
            ms_drm_abort_seq(crtc->scrn, trf->frames.frame[i].seq);
    }
    if (trf->flip_seq)
        ms_drm_abort_seq(crtc->scrn, trf->flip_seq);

    for (i = 0; i < ARRAY_SIZE(trf->buf); i++) {
        if (trf->buf[i].px) {
            drmmode_shadow_fb_destroy(crtc, trf->buf[i].px, (void *)(long)1,
                                      &trf->buf[i].bo, &trf->buf[i].fb_id);
            trf->buf[i].px = NULL;
            RegionUninit(&trf->buf[i].dmg);
        }
    }

    if (trf->composition.intermediate) {
        dixDestroyPixmap(trf->composition.intermediate, 0);
        trf->composition.intermediate = NULL;
    }
    ms_timer_destroy(&trf->deadline.fd);
    trf->deadline.at = 0;
    ms_overlay_destroy(crtc);
    trf->composition.pq = FALSE;
    trf->composition.sdr_white_level = drmmode_crtc_sdr_white_level(crtc);

    ms_flip_fb_cache_release(crtc, trf->scanout.fb_id);
    trf->scanout.fb_id = 0;
    ms_flip_fb_cache_drop_unused(crtc);
    trf->scanout.window = NULL;
    trf->scanout.pixmap = NULL;
    trf->scanout.output_mode_dirty = TRUE;
}

static int
drmmode_crtc_tearfree_depth(xf86CrtcPtr crtc)
{
    ScrnInfoPtr scrn = crtc->scrn;
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    int i;

    if (!drmmode_crtc->drmmode->glamor || scrn->depth != 24 ||
        !drmmode_crtc_supports_format(crtc,
                                      get_opaque_format(drmmode_depth30_format(scrn))))
        return scrn->depth;

    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc == crtc && drmmode_output->hdr.pq_supported)
            return 30;
    }
    return scrn->depth;
}

static Bool
drmmode_create_tearfree_buffers(xf86CrtcPtr crtc, int depth)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_tearfree_ptr trf = &drmmode_crtc->tearfree;
    uint32_t w = crtc->mode.HDisplay, h = crtc->mode.VDisplay;
    int i;

    for (i = 0; i < ARRAY_SIZE(trf->buf); i++) {
        trf->buf[i].px = drmmode_shadow_fb_create(crtc, NULL, w, h, depth,
                                                  &trf->buf[i].bo,
                                                  &trf->buf[i].fb_id);
        if (!trf->buf[i].px) {
            drmmode_destroy_tearfree_shadow(crtc);
            return FALSE;
        }
        RegionInit(&trf->buf[i].dmg, &crtc->bounds, 0);
    }
    return TRUE;
}

static Bool
drmmode_create_tearfree_shadow(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_tearfree_ptr trf = &drmmode_crtc->tearfree;
    int depth;

    if (!drmmode->tearfree_enable)
        return TRUE;

    /* Destroy the old mode's buffers and make new ones */
    drmmode_destroy_tearfree_shadow(crtc);
    depth = drmmode_crtc_tearfree_depth(crtc);
    if (!drmmode_create_tearfree_buffers(crtc, depth) &&
        (depth == crtc->scrn->depth ||
         !drmmode_create_tearfree_buffers(crtc, crtc->scrn->depth))) {
        xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR,
                   "shadow creation failed for TearFree\n");
        return FALSE;
    }

    /* Initialize the front buffer with the current scanout */
    drmmode_compose_damage(crtc, trf->buf[trf->front_idx].px,
                           &trf->buf[trf->front_idx].dmg, TRUE);
    return TRUE;
}

static void drmmmode_prepare_modeset(ScrnInfoPtr scrn)
{
    ScreenPtr pScreen = scrn->pScreen;
    modesettingPtr ms = modesettingPTR(scrn);

    if (!ms->drmmode.present_flipping || ms->drmmode.pending_modeset)
        return;

    /*
     * Force present to unflip everything before we might
     * try lighting up new displays. This makes sure fancy
     * modifiers can't cause the modeset to fail.
     */
    ms->drmmode.pending_modeset = TRUE;
    present_check_flips(pScreen->root);
    ms->drmmode.pending_modeset = FALSE;

    ms_drain_drm_events(pScreen);
}

static Bool
drmmode_set_mode_major(xf86CrtcPtr crtc, DisplayModePtr mode,
                       Rotation rotation, int x, int y)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    int saved_x, saved_y;
    Rotation saved_rotation;
    DisplayModeRec saved_mode;
    Bool ret = TRUE;
    Bool can_test;
    int i;

    if (mode)
        drmmmode_prepare_modeset(crtc->scrn);

    saved_mode = crtc->mode;
    saved_x = crtc->x;
    saved_y = crtc->y;
    saved_rotation = crtc->rotation;

    if (mode) {
        crtc->mode = *mode;
        crtc->x = x;
        crtc->y = y;
        crtc->rotation = rotation;

        if (!xf86CrtcRotate(crtc)) {
            goto done;
        }

        crtc->funcs->gamma_set(crtc, crtc->gamma_red, crtc->gamma_green,
                               crtc->gamma_blue, crtc->gamma_size);

        ret = drmmode_create_tearfree_shadow(crtc);
        if (!ret)
            goto done;

        can_test = drmmode_crtc_can_test_mode(crtc);
        if (drmmode_crtc_set_mode(crtc, can_test)) {
            xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR,
                       "failed to set mode: %s\n", strerror(errno));
            ret = FALSE;
            goto done;
        } else
            ret = TRUE;

        if (crtc->scrn->pScreen)
            xf86CrtcSetScreenSubpixelOrder(crtc->scrn->pScreen);

        ms->pending_modeset = TRUE;
        drmmode_crtc->need_modeset = FALSE;
        crtc->funcs->dpms(crtc, DPMSModeOn);

        if (drmmode_crtc->prime_pixmap_back)
            drmmode_InitSharedPixmapFlipping(crtc, drmmode);

        /* go through all the outputs and force DPMS them back on? */
        for (i = 0; i < xf86_config->num_output; i++) {
            xf86OutputPtr output = xf86_config->output[i];
            drmmode_output_private_ptr drmmode_output;

            if (output->crtc != crtc)
                continue;

            drmmode_output = output->driver_private;
            if (drmmode_output->output_id == -1)
                continue;
            output->funcs->dpms(output, DPMSModeOn);
        }

        /* if we only tested the mode previously, really set it now */
        if (can_test)
            drmmode_crtc_set_mode(crtc, FALSE);
        ms->pending_modeset = FALSE;
        ms->output_mode_dirty = TRUE;
        drmmode_crtc->hdr.failed = FALSE;

        if (crtc->scrn->pScreen && crtc->scrn->vtSema)
            xf86CursorResetCursor(crtc->scrn->pScreen);
    }

 done:
    if (!ret) {
        crtc->x = saved_x;
        crtc->y = saved_y;
        crtc->rotation = saved_rotation;
        crtc->mode = saved_mode;
        drmmode_create_tearfree_shadow(crtc);
    } else
        crtc->active = TRUE;

    return ret;
}

static uint32_t
drmmode_create_blob(drmmode_ptr drmmode, const void *data, size_t size)
{
    uint32_t blob_id;

    if (drmModeCreatePropertyBlob(drmmode->fd, data, size, &blob_id) != 0)
        return 0;

    return blob_id;
}

static uint32_t
drmmode_create_gamma_lut_blob(drmmode_ptr drmmode, const uint16_t *red,
                              const uint16_t *green, const uint16_t *blue,
                              int size)
{
    struct drm_color_lut *lut = calloc(size, sizeof(struct drm_color_lut));
    uint32_t blob_id;

    if (!lut)
        return 0;

    for (int i = 0; i < size; i++) {
        lut[i].red = red[i];
        lut[i].green = green[i];
        lut[i].blue = blue[i];
    }

    blob_id = drmmode_create_blob(drmmode, lut,
                                  sizeof(struct drm_color_lut) * size);
    free(lut);
    return blob_id;
}

static Bool
drmmode_set_gamma_lut(drmmode_crtc_private_ptr drmmode_crtc,
                      uint16_t * red, uint16_t * green, uint16_t * blue,
                      int size)
{
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_prop_info_ptr gamma_lut_info =
        &drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT];
    const uint32_t crtc_id = drmmode_crtc->mode_crtc->crtc_id;
    uint32_t blob_id;
    int ret;

    assert(gamma_lut_info->prop_id != 0);

    blob_id = drmmode_create_gamma_lut_blob(drmmode, red, green, blue, size);
    if (!blob_id)
        return FALSE;

    ret = drmModeObjectSetProperty(drmmode->fd, crtc_id, DRM_MODE_OBJECT_CRTC,
                                   gamma_lut_info->prop_id, blob_id);

    drmModeDestroyPropertyBlob(drmmode->fd, blob_id);
    return ret == 0;
}

static void
drmmode_crtc_gamma_set(xf86CrtcPtr crtc, uint16_t * red, uint16_t * green,
                       uint16_t * blue, int size)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    if (drmmode_crtc_gamma_is_applied(drmmode_crtc, red, green, blue, size))
        return;

    if (drmmode_crtc_color_needs_full_commit(crtc)) {
        drmmode_crtc_update_color(crtc);
    } else if (drmmode_crtc->use_gamma_lut) {
        if (drmmode_set_gamma_lut(drmmode_crtc, red, green, blue, size))
            drmmode_crtc_set_applied_gamma(drmmode_crtc, red, green, blue,
                                           size);
    } else if (drmModeCrtcSetGamma(drmmode->fd,
                                   drmmode_crtc->mode_crtc->crtc_id,
                                   size, red, green, blue) == 0) {
        drmmode_crtc_set_applied_gamma(drmmode_crtc, red, green, blue, size);
    }
}

static Bool
drmmode_set_target_scanout_pixmap_gpu(xf86CrtcPtr crtc, PixmapPtr ppix,
                                      PixmapPtr *target)
{
    ScreenPtr screen = xf86ScrnToScreen(crtc->scrn);
    PixmapPtr screenpix = screen->GetScreenPixmap(screen);
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    int c, total_width = 0, max_height = 0, this_x = 0;

    if (*target) {
        PixmapStopDirtyTracking(&(*target)->drawable, screenpix);
        if (drmmode->fb_id) {
            drmModeRmFB(drmmode->fd, drmmode->fb_id);
            drmmode->fb_id = 0;
        }
        drmmode_crtc->prime_pixmap_x = 0;
        *target = NULL;
    }

    if (!ppix)
        return TRUE;

    /* iterate over all the attached crtcs to work out the bounding box */
    for (c = 0; c < xf86_config->num_crtc; c++) {
        xf86CrtcPtr iter = xf86_config->crtc[c];
        if (!iter->enabled && iter != crtc)
            continue;
        if (iter == crtc) {
            this_x = total_width;
            total_width += ppix->drawable.width;
            if (max_height < ppix->drawable.height)
                max_height = ppix->drawable.height;
        } else {
            total_width += iter->mode.HDisplay;
            if (max_height < iter->mode.VDisplay)
                max_height = iter->mode.VDisplay;
        }
    }

    if (total_width != screenpix->drawable.width ||
        max_height != screenpix->drawable.height) {

        if (!drmmode_xf86crtc_resize(crtc->scrn, total_width, max_height))
            return FALSE;

        screenpix = screen->GetScreenPixmap(screen);
        screen->width = screenpix->drawable.width = total_width;
        screen->height = screenpix->drawable.height = max_height;
    }
    drmmode_crtc->prime_pixmap_x = this_x;
    PixmapStartDirtyTracking(&ppix->drawable, screenpix, 0, 0, this_x, 0,
                             RR_Rotate_0);
    *target = ppix;
    return TRUE;
}

static Bool
drmmode_set_target_scanout_pixmap_cpu(xf86CrtcPtr crtc, PixmapPtr ppix,
                                      PixmapPtr *target)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    msPixmapPrivPtr ppriv;
    void *ptr;

    if (*target) {
        ppriv = msGetPixmapPriv(drmmode, *target);
        drmModeRmFB(drmmode->fd, ppriv->fb_id);
        ppriv->fb_id = 0;
        if (ppriv->secondary_damage) {
            DamageUnregister(ppriv->secondary_damage);
            ppriv->secondary_damage = NULL;
        }
        *target = NULL;
    }

    if (!ppix)
        return TRUE;

    ppriv = msGetPixmapPriv(drmmode, ppix);
    if (!ppriv->secondary_damage) {
        ppriv->secondary_damage = DamageCreate(NULL, NULL,
                                           DamageReportNone,
                                           TRUE,
                                           crtc->randr_crtc->pScreen,
                                           NULL);
    }
    ptr = drmmode_map_secondary_bo(drmmode, ppriv);
    ppix->devPrivate.ptr = ptr;
    DamageRegister(&ppix->drawable, ppriv->secondary_damage);

    if (ppriv->fb_id == 0) {
        drmModeAddFB(drmmode->fd, ppix->drawable.width,
                     ppix->drawable.height,
                     ppix->drawable.depth,
                     ppix->drawable.bitsPerPixel,
                     ppix->devKind, ppriv->backing_bo->handle, &ppriv->fb_id);
    }
    *target = ppix;
    return TRUE;
}

static Bool
drmmode_set_target_scanout_pixmap(xf86CrtcPtr crtc, PixmapPtr ppix,
                                  PixmapPtr *target)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    if (drmmode->reverse_prime_offload_mode)
        return drmmode_set_target_scanout_pixmap_gpu(crtc, ppix, target);
    else
        return drmmode_set_target_scanout_pixmap_cpu(crtc, ppix, target);
}

static Bool
drmmode_set_scanout_pixmap(xf86CrtcPtr crtc, PixmapPtr ppix)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    /* Use DisableSharedPixmapFlipping before switching to single buf */
    if (drmmode_crtc->enable_flipping)
        return FALSE;

    return drmmode_set_target_scanout_pixmap(crtc, ppix,
                                             &drmmode_crtc->prime_pixmap);
}

void
drmmode_clear_pixmap(PixmapPtr pixmap)
{
    ScreenPtr screen = pixmap->drawable.pScreen;
    GCPtr gc;
#ifdef HAVE_GBM
    modesettingPtr ms = modesettingPTR(xf86ScreenToScrn(screen));

    if (ms->drmmode.glamor) {
        ms->glamor.clear_pixmap(pixmap);
        return;
    }
#endif

    gc = GetScratchGC(pixmap->drawable.depth, screen);
    if (gc) {
        miClearDrawable(&pixmap->drawable, gc);
        FreeScratchGC(gc);
    }
}

static void *
drmmode_shadow_fb_allocate(xf86CrtcPtr crtc, int width, int height, int depth,
                           drmmode_bo *bo, uint32_t *fb_id)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    int ret;

    if (!drmmode_create_bo(drmmode, bo, width, height, drmmode->kbpp, depth,
                           0)) {
        xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR,
               "Couldn't allocate shadow memory for rotated CRTC\n");
        return NULL;
    }

    ret = drmmode_bo_import(drmmode, bo, fb_id);

    if (ret) {
        ErrorF("failed to add rotate fb\n");
        drmmode_bo_destroy(drmmode, bo);
        return NULL;
    }

#ifdef HAVE_GBM
    if (drmmode->gbm)
        return bo->gbm;
#endif
    return bo->dumb;
}

static void *
drmmode_shadow_allocate(xf86CrtcPtr crtc, int width, int height)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return drmmode_shadow_fb_allocate(crtc, width, height, crtc->scrn->depth,
                                      &drmmode_crtc->rotate_bo,
                                      &drmmode_crtc->rotate_fb_id);
}

static PixmapPtr
drmmode_create_pixmap_header(ScreenPtr pScreen, int width, int height,
                             int depth, int bitsPerPixel, int devKind,
                             void *pPixData)
{
    PixmapPtr pixmap;

    /* width and height of 0 means don't allocate any pixmap data */
    pixmap = (*pScreen->CreatePixmap)(pScreen, 0, 0, depth, 0);

    if (pixmap) {
        if ((*pScreen->ModifyPixmapHeader)(pixmap, width, height, depth,
                                           bitsPerPixel, devKind, pPixData))
            return pixmap;
        (*pScreen->DestroyPixmap)(pixmap);
    }
    return NullPixmap;
}

static Bool
drmmode_set_pixmap_bo(drmmode_ptr drmmode, PixmapPtr pixmap, drmmode_bo *bo);

PixmapPtr
drmmode_shadow_fb_create(xf86CrtcPtr crtc, void *data, int width, int height,
                         int depth, drmmode_bo *bo, uint32_t *fb_id)
{
    ScrnInfoPtr scrn = crtc->scrn;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    void *allocated = NULL;
    uint32_t pitch;
    PixmapPtr pixmap;
    void *pPixData = NULL;

    if (!data) {
        data = allocated = drmmode_shadow_fb_allocate(crtc, width, height,
                                                      depth, bo, fb_id);
        if (!data) {
            xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                       "Couldn't allocate shadow pixmap for CRTC\n");
            return NULL;
        }
    }

    if (!drmmode_bo_has_bo(bo)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Couldn't allocate shadow pixmap for CRTC\n");
        return NULL;
    }

    pPixData = drmmode_bo_map(drmmode, bo);
    pitch = drmmode_bo_get_pitch(bo);

    pixmap = drmmode_create_pixmap_header(scrn->pScreen,
                                          width, height,
                                          depth,
                                          drmmode->kbpp,
                                          pitch,
                                          pPixData);

    if (pixmap && !drmmode_set_pixmap_bo(drmmode, pixmap, bo)) {
        pixmap->drawable.pScreen->DestroyPixmap(pixmap);
        pixmap = NULL;
    }

    if (pixmap == NULL) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                   "Couldn't allocate shadow pixmap for CRTC\n");
        drmmode_shadow_fb_destroy(crtc, NULL, allocated, bo, fb_id);
        return NULL;
    }

    return pixmap;
}

static PixmapPtr
drmmode_shadow_create(xf86CrtcPtr crtc, void *data, int width, int height)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return drmmode_shadow_fb_create(crtc, data, width, height,
                                    crtc->scrn->depth,
                                    &drmmode_crtc->rotate_bo,
                                    &drmmode_crtc->rotate_fb_id);
}

/* RMFB disables a plane still showing the frame buffer with a commit of its
 * own, while CLOSEFB leaves it on screen until the next commit replaces it.
 */
void
drmmode_close_fb(int fd, uint32_t fb_id)
{
    if (drmModeCloseFB(fd, fb_id))
        drmModeRmFB(fd, fb_id);
}

void
drmmode_shadow_fb_destroy(xf86CrtcPtr crtc, PixmapPtr pixmap,
                          void *data, drmmode_bo *bo, uint32_t *fb_id)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    if (pixmap) {
        pixmap->drawable.pScreen->DestroyPixmap(pixmap);
    }

    if (data) {
        drmmode_close_fb(drmmode->fd, *fb_id);
        *fb_id = 0;

        drmmode_bo_destroy(drmmode, bo);
        memset(bo, 0, sizeof(*bo));
    }
}

static void
drmmode_shadow_destroy(xf86CrtcPtr crtc, PixmapPtr pixmap, void *data)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    drmmode_shadow_fb_destroy(crtc, pixmap, data, &drmmode_crtc->rotate_bo,
                              &drmmode_crtc->rotate_fb_id);
}

static void
drmmode_crtc_destroy(xf86CrtcPtr crtc)
{
    drmmode_mode_ptr iterator, next;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    modesettingPtr ms = modesettingPTR(crtc->scrn);

    ms_vblank_crtc_fini(crtc);
    drmmode_crtc_forget_applied_gamma(drmmode_crtc);

    if (!ms->atomic_modeset)
        return;

    drmmode_plane_color_fini(crtc, &drmmode_crtc->plane_color);
    drmmode_plane_color_fini(crtc, &drmmode_crtc->overlay_plane.color);
    drmmode_prop_info_free(drmmode_crtc->props_plane, DRMMODE_PLANE__COUNT);
    xorg_list_for_each_entry_safe(iterator, next, &drmmode_crtc->mode_list, entry) {
        drm_mode_destroy(crtc, iterator);
    }
}

static const xf86CrtcFuncsRec drmmode_crtc_funcs = {
    .dpms = drmmode_crtc_dpms,
    .set_mode_major = drmmode_set_mode_major,
    .set_cursor_colors = ms_cursor_set_colors,
    .set_cursor_position = ms_cursor_set_position,
    .show_cursor_check = ms_cursor_show,
    .hide_cursor = ms_cursor_hide,
    .load_cursor_argb_check = ms_cursor_load_argb,

    .gamma_set = drmmode_crtc_gamma_set,
    .destroy = drmmode_crtc_destroy,
    .set_scanout_pixmap = drmmode_set_scanout_pixmap,
    .shadow_allocate = drmmode_shadow_allocate,
    .shadow_create = drmmode_shadow_create,
    .shadow_destroy = drmmode_shadow_destroy,
};

static uint32_t
drmmode_crtc_vblank_pipe(int crtc_id)
{
    if (crtc_id > 1)
        return crtc_id << DRM_VBLANK_HIGH_CRTC_SHIFT;
    else if (crtc_id > 0)
        return DRM_VBLANK_SECONDARY;
    else
        return 0;
}

static Bool
is_plane_assigned(ScrnInfoPtr scrn, int plane_id)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    int c;

    for (c = 0; c < xf86_config->num_crtc; c++) {
        xf86CrtcPtr iter = xf86_config->crtc[c];
        drmmode_crtc_private_ptr drmmode_crtc = iter->driver_private;
        if (drmmode_crtc->plane_id == plane_id ||
            drmmode_crtc->overlay_plane.plane_id == plane_id ||
            drmmode_crtc->cursor.plane.id == plane_id)
            return TRUE;
    }

    return FALSE;
}

/**
 * Populates the formats array, and the modifiers of each format for a drm_plane.
 */
static Bool
populate_format_modifiers(xf86CrtcPtr crtc, const drmModePlane *kplane,
                          uint32_t blob_id)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    unsigned i, j;
    drmModePropertyBlobRes *blob;
    struct drm_format_modifier_blob *fmt_mod_blob;
    uint32_t *blob_formats;
    struct drm_format_modifier *blob_modifiers;

    if (!blob_id)
        return FALSE;

    blob = drmModeGetPropertyBlob(drmmode->fd, blob_id);
    if (!blob)
        return FALSE;

    fmt_mod_blob = blob->data;
    blob_formats = formats_ptr(fmt_mod_blob);
    blob_modifiers = modifiers_ptr(fmt_mod_blob);

    assert(drmmode_crtc->num_formats == fmt_mod_blob->count_formats);

    for (i = 0; i < fmt_mod_blob->count_formats; i++) {
        uint32_t num_modifiers = 0;
        uint64_t *modifiers = NULL;
        uint64_t *tmp;
        for (j = 0; j < fmt_mod_blob->count_modifiers; j++) {
            struct drm_format_modifier *mod = &blob_modifiers[j];

            if ((i < mod->offset) || (i > mod->offset + 63))
                continue;
            if (!(mod->formats & (1 << (i - mod->offset))))
                continue;

            num_modifiers++;
            tmp = realloc(modifiers, num_modifiers * sizeof(modifiers[0]));
            if (!tmp) {
                free(modifiers);
                drmModeFreePropertyBlob(blob);
                return FALSE;
            }
            modifiers = tmp;
            modifiers[num_modifiers - 1] = mod->modifier;
        }

        drmmode_crtc->formats[i].format = blob_formats[i];
        drmmode_crtc->formats[i].modifiers = modifiers;
        drmmode_crtc->formats[i].num_modifiers = num_modifiers;
    }

    drmModeFreePropertyBlob(blob);

    return TRUE;
}

static void
drmmode_crtc_create_planes(xf86CrtcPtr crtc, int num)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmModePlaneRes *kplane_res;
    drmModePlane *kplane, *best_kplane = NULL;
    drmModeObjectProperties *props;
    uint32_t i, type, blob_id;
    int current_crtc, best_plane = 0;

    static drmmode_prop_enum_info_rec plane_type_enums[] = {
        [DRMMODE_PLANE_TYPE_PRIMARY] = {
            .name = "Primary",
        },
        [DRMMODE_PLANE_TYPE_OVERLAY] = {
            .name = "Overlay",
        },
        [DRMMODE_PLANE_TYPE_CURSOR] = {
            .name = "Cursor",
        },
    };
    static drmmode_prop_enum_info_rec plane_blend_enums[] = {
        [DRMMODE_PLANE_BLEND_PREMULTIPLIED] = {
            .name = "Pre-multiplied",
        },
    };
    static const drmmode_prop_info_rec plane_props[] = {
        [DRMMODE_PLANE_TYPE] = {
            .name = "type",
            .enum_values = plane_type_enums,
            .num_enum_values = DRMMODE_PLANE_TYPE__COUNT,
        },
        [DRMMODE_PLANE_FB_ID] = { .name = "FB_ID", },
        [DRMMODE_PLANE_CRTC_ID] = { .name = "CRTC_ID", },
        [DRMMODE_PLANE_IN_FORMATS] = { .name = "IN_FORMATS", },
        [DRMMODE_PLANE_SRC_X] = { .name = "SRC_X", },
        [DRMMODE_PLANE_SRC_Y] = { .name = "SRC_Y", },
        [DRMMODE_PLANE_SRC_W] = { .name = "SRC_W", },
        [DRMMODE_PLANE_SRC_H] = { .name = "SRC_H", },
        [DRMMODE_PLANE_CRTC_X] = { .name = "CRTC_X", },
        [DRMMODE_PLANE_CRTC_Y] = { .name = "CRTC_Y", },
        [DRMMODE_PLANE_CRTC_W] = { .name = "CRTC_W", },
        [DRMMODE_PLANE_CRTC_H] = { .name = "CRTC_H", },
        [DRMMODE_PLANE_IN_FENCE_FD] = { .name = "IN_FENCE_FD", },
        [DRMMODE_PLANE_PIXEL_BLEND_MODE] = {
            .name = "pixel blend mode",
            .enum_values = plane_blend_enums,
            .num_enum_values = DRMMODE_PLANE_BLEND__COUNT,
        },
    };
    drmmode_prop_info_rec tmp_props[DRMMODE_PLANE__COUNT];

    if (!drmmode_prop_info_copy(tmp_props, plane_props, DRMMODE_PLANE__COUNT, 0)) {
        xf86DrvMsg(drmmode->scrn->scrnIndex, X_ERROR,
                   "failed to copy plane property info\n");
        drmmode_prop_info_free(tmp_props, DRMMODE_PLANE__COUNT);
        return;
    }

    kplane_res = drmModeGetPlaneResources(drmmode->fd);
    if (!kplane_res) {
        xf86DrvMsg(drmmode->scrn->scrnIndex, X_ERROR,
                   "failed to get plane resources: %s\n", strerror(errno));
        drmmode_prop_info_free(tmp_props, DRMMODE_PLANE__COUNT);
        return;
    }

    for (i = 0; i < kplane_res->count_planes; i++) {
        int plane_id;

        kplane = drmModeGetPlane(drmmode->fd, kplane_res->planes[i]);
        if (!kplane)
            continue;

        if (!(kplane->possible_crtcs & (1 << num)) ||
            is_plane_assigned(drmmode->scrn, kplane->plane_id)) {
            drmModeFreePlane(kplane);
            continue;
        }

        plane_id = kplane->plane_id;

        props = drmModeObjectGetProperties(drmmode->fd, plane_id,
                                           DRM_MODE_OBJECT_PLANE);
        if (!props) {
            xf86DrvMsg(drmmode->scrn->scrnIndex, X_ERROR,
                    "couldn't get plane properties\n");
            drmModeFreePlane(kplane);
            continue;
        }

        drmmode_prop_info_update(drmmode, tmp_props, DRMMODE_PLANE__COUNT, props);

        /* Only primary planes are important for atomic page-flipping */
        type = drmmode_prop_get_value(&tmp_props[DRMMODE_PLANE_TYPE],
                                      props, DRMMODE_PLANE_TYPE__COUNT);
        if (type != DRMMODE_PLANE_TYPE_PRIMARY) {
            drmModeFreePlane(kplane);
            drmModeFreeObjectProperties(props);
            continue;
        }

        /* Check if plane is already on this CRTC */
        current_crtc = drmmode_prop_get_value(&tmp_props[DRMMODE_PLANE_CRTC_ID],
                                              props, 0);
        if (current_crtc == drmmode_crtc->mode_crtc->crtc_id) {
            if (best_plane) {
                drmModeFreePlane(best_kplane);
                drmmode_prop_info_free(drmmode_crtc->props_plane, DRMMODE_PLANE__COUNT);
            }
            best_plane = plane_id;
            best_kplane = kplane;
            blob_id = drmmode_prop_get_value(&tmp_props[DRMMODE_PLANE_IN_FORMATS],
                                             props, 0);
            drmmode_prop_info_copy(drmmode_crtc->props_plane, tmp_props,
                                   DRMMODE_PLANE__COUNT, 1);
            drmModeFreeObjectProperties(props);
            break;
        }

        if (!best_plane) {
            best_plane = plane_id;
            best_kplane = kplane;
            blob_id = drmmode_prop_get_value(&tmp_props[DRMMODE_PLANE_IN_FORMATS],
                                             props, 0);
            drmmode_prop_info_copy(drmmode_crtc->props_plane, tmp_props,
                                   DRMMODE_PLANE__COUNT, 1);
        } else {
            drmModeFreePlane(kplane);
        }

        drmModeFreeObjectProperties(props);
    }

    drmmode_crtc->plane_id = best_plane;
    if (best_kplane) {
        drmmode_crtc->num_formats = best_kplane->count_formats;
        drmmode_crtc->formats = calloc(best_kplane->count_formats,
                                       sizeof(drmmode_format_rec));
        if (!populate_format_modifiers(crtc, best_kplane, blob_id)) {
            for (i = 0; i < best_kplane->count_formats; i++)
                drmmode_crtc->formats[i].format = best_kplane->formats[i];
        }
        drmModeFreePlane(best_kplane);
    }

    drmmode_prop_info_free(tmp_props, DRMMODE_PLANE__COUNT);
    drmModeFreePlaneResources(kplane_res);
}

static Bool
drmmode_plane_has_format(const drmModePlane *kplane, uint32_t format)
{
    uint32_t i;

    for (i = 0; i < kplane->count_formats; i++) {
        if (kplane->formats[i] == format)
            return TRUE;
    }
    return FALSE;
}

static uint32_t
drmmode_crtc_find_plane(xf86CrtcPtr crtc, int num, enum drmmode_plane_type type,
                        drmModeObjectProperties **plane_props)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmModePlaneRes *kplane_res;
    uint32_t plane_id = 0;
    uint32_t i;

    if (!drmmode_crtc->plane_id)
        return 0;

    kplane_res = drmModeGetPlaneResources(drmmode->fd);
    for (i = 0; kplane_res && i < kplane_res->count_planes && !plane_id; i++) {
        drmModePlane *kplane = drmModeGetPlane(drmmode->fd,
                                               kplane_res->planes[i]);
        drmModeObjectProperties *props = NULL;

        if (kplane && (kplane->possible_crtcs & (1 << num)) &&
            !is_plane_assigned(drmmode->scrn, kplane->plane_id) &&
            drmmode_plane_has_format(kplane, DRM_FORMAT_ARGB8888))
            props = drmModeObjectGetProperties(drmmode->fd, kplane->plane_id,
                                               DRM_MODE_OBJECT_PLANE);
        if (props &&
            drmmode_prop_get_value(&drmmode_crtc->props_plane[DRMMODE_PLANE_TYPE],
                                   props, DRMMODE_PLANE_TYPE__COUNT) == type) {
            plane_id = kplane->plane_id;
            if (plane_props) {
                *plane_props = props;
                props = NULL;
            }
        }
        drmModeFreeObjectProperties(props);
        drmModeFreePlane(kplane);
    }
    drmModeFreePlaneResources(kplane_res);
    return plane_id;
}

static void
drmmode_crtc_find_overlay_plane(xf86CrtcPtr crtc, int num)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_overlay_plane_rec *overlay = &drmmode_crtc->overlay_plane;
    drmModeObjectProperties *props = NULL;

    overlay->next_fence_fd = -1;
    overlay->moving.buffer = -1;
    overlay->moving.fence_fd = -1;
    RegionNull(&overlay->cover.region);

    /* With more than one monitor active, amdgpu (DCN 3.2) overcommits its
     * display buffer when an overlay plane is turned on or off ("CRB Config
     * Warning", REG_WAIT timeouts in dcn32_program_compbuf_size) and the
     * monitors show a broken frame or stop updating.
     */
    if (drmmode_driver_is(drmmode->fd, "amdgpu"))
        return;

    overlay->plane_id = drmmode_crtc_find_plane(crtc, num,
                                                DRMMODE_PLANE_TYPE_OVERLAY,
                                                &props);
    if (!overlay->plane_id)
        return;

    drmmode_prop_info_update(drmmode, drmmode_crtc->props_plane,
                             DRMMODE_PLANE__COUNT, props);
    drmModeFreeObjectProperties(props);
    drmmode_plane_color_init(crtc, overlay->plane_id, &overlay->color);
    xf86DrvMsg(drmmode->scrn->scrnIndex, X_INFO,
               "Using overlay plane %u for CRTC %u\n", overlay->plane_id,
               drmmode_crtc->mode_crtc->crtc_id);
}

static void
drmmode_crtc_find_cursor_plane(xf86CrtcPtr crtc, int num)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_cursor_plane_rec *plane = &drmmode_crtc->cursor.plane;

    /* Legacy cursor calls can turn into commits that wait for the vblank, or
     * for GPU work on the buffer on screen, while holding the modeset locks.
     * nvidia-drm always waits for the vblank, amdgpu does both when it can't
     * move the cursor asynchronously.
     */
    plane->id = drmmode_crtc_find_plane(crtc, num, DRMMODE_PLANE_TYPE_CURSOR,
                                        NULL);
    if (plane->id)
        xf86DrvMsg(drmmode_crtc->drmmode->scrn->scrnIndex, X_INFO,
                   "Using cursor plane %u for CRTC %u\n", plane->id,
                   drmmode_crtc->mode_crtc->crtc_id);
}

static uint32_t
drmmode_crtc_get_prop_id(uint32_t drm_fd,
                         drmModeObjectPropertiesPtr props,
                         char const* name)
{
    uint32_t i, prop_id = 0;

    for (i = 0; !prop_id && i < props->count_props; ++i) {
        drmModePropertyPtr drm_prop =
                     drmModeGetProperty(drm_fd, props->props[i]);

        if (!drm_prop)
            continue;

        if (strcmp(drm_prop->name, name) == 0)
            prop_id = drm_prop->prop_id;

        drmModeFreeProperty(drm_prop);
    }

    return prop_id;
}

/* The previous DRM master may have left VRR enabled */
static void
drmmode_crtc_reset_vrr(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmModeObjectPropertiesPtr drm_props;
    uint32_t i;

    if (!drmmode->vrr_prop_id)
        return;

    drm_props = drmModeObjectGetProperties(drmmode->fd,
                                           drmmode_crtc->mode_crtc->crtc_id,
                                           DRM_MODE_OBJECT_CRTC);
    if (!drm_props)
        return;

    for (i = 0; i < drm_props->count_props; i++) {
        if (drm_props->props[i] == drmmode->vrr_prop_id)
            drmmode_crtc->vrr.enabled = drm_props->prop_values[i] != 0;
    }
    drmModeFreeObjectProperties(drm_props);

    if (drmmode_crtc->vrr.enabled)
        xf86DrvMsg(crtc->scrn->scrnIndex, X_INFO,
                   "Disabling VRR left enabled on CRTC %u\n",
                   drmmode_crtc->mode_crtc->crtc_id);
    drmmode_crtc_set_vrr(crtc, FALSE);
}

void
drmmode_reset_vrr(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int i;

    for (i = 0; i < config->num_crtc; i++)
        drmmode_crtc_reset_vrr(config->crtc[i]);
}

static void
drmmode_crtc_vrr_init(int drm_fd, xf86CrtcPtr crtc)
{
    drmModeObjectPropertiesPtr drm_props;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    if (!drmmode->vrr_prop_id) {
        drm_props = drmModeObjectGetProperties(drm_fd,
                                               drmmode_crtc->mode_crtc->crtc_id,
                                               DRM_MODE_OBJECT_CRTC);
        if (!drm_props)
            return;

        drmmode->vrr_prop_id = drmmode_crtc_get_prop_id(drm_fd,
                                                        drm_props,
                                                        "VRR_ENABLED");
        drmModeFreeObjectProperties(drm_props);
    }

    drmmode_crtc_reset_vrr(crtc);
}

static unsigned int
drmmode_crtc_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode, drmModeResPtr mode_res, int num)
{
    xf86CrtcPtr crtc;
    drmmode_crtc_private_ptr drmmode_crtc;
    modesettingEntPtr ms_ent = ms_ent_priv(pScrn);
    drmModeObjectPropertiesPtr props;
    int i;
    static const drmmode_prop_info_rec crtc_props[] = {
        [DRMMODE_CRTC_ACTIVE] = { .name = "ACTIVE" },
        [DRMMODE_CRTC_MODE_ID] = { .name = "MODE_ID" },
        [DRMMODE_CRTC_DEGAMMA_LUT] = { .name = "DEGAMMA_LUT" },
        [DRMMODE_CRTC_DEGAMMA_LUT_SIZE] = { .name = "DEGAMMA_LUT_SIZE" },
        [DRMMODE_CRTC_GAMMA_LUT] = { .name = "GAMMA_LUT" },
        [DRMMODE_CRTC_GAMMA_LUT_SIZE] = { .name = "GAMMA_LUT_SIZE" },
        [DRMMODE_CRTC_CTM] = { .name = "CTM" },
    };

    crtc = xf86CrtcCreate(pScrn, &drmmode_crtc_funcs);
    if (crtc == NULL)
        return 0;
    if (drmmode->tearfree_enable)
        crtc->driverIsPerformingTransform = XF86DriverTransformOutput;
    drmmode_crtc = XNFcallocarray(1, sizeof(drmmode_crtc_private_rec));
    crtc->driver_private = drmmode_crtc;
    drmmode_crtc->mode_crtc =
        drmModeGetCrtc(drmmode->fd, mode_res->crtcs[num]);
    drmmode_crtc->drmmode = drmmode;
    drmmode_crtc->vblank_pipe = drmmode_crtc_vblank_pipe(num);
    xorg_list_init(&drmmode_crtc->mode_list);
    xorg_list_init(&drmmode_crtc->tearfree.dri_flip_list);
    xorg_list_init(&drmmode_crtc->tearfree.plane_flip_list);
    drmmode_crtc->tearfree.deadline.fd = -1;
    for (i = 0; i < ARRAY_SIZE(drmmode_crtc->tearfree.frames.frame); i++)
        drmmode_crtc->tearfree.frames.frame[i].fence_fd = -1;
    drmmode_crtc->prime_scanout.commit.deadline.fd = -1;
    drmmode_crtc->prime_scanout.commit.flight.buf_idx = -1;
    drmmode_crtc->next_msc = UINT64_MAX;
    drmmode_crtc->cursor.plane.scanout_wait.fence_fd = -1;

    props = drmModeObjectGetProperties(drmmode->fd, mode_res->crtcs[num],
                                       DRM_MODE_OBJECT_CRTC);
    if (!props || !drmmode_prop_info_copy(drmmode_crtc->props, crtc_props,
                                          DRMMODE_CRTC__COUNT, 0)) {
        xf86CrtcDestroy(crtc);
        return 0;
    }

    drmmode_prop_info_update(drmmode, drmmode_crtc->props,
                             DRMMODE_CRTC__COUNT, props);
    drmModeFreeObjectProperties(props);
    drmmode_crtc_create_planes(crtc, num);
    if (modesettingPTR(pScrn)->atomic_modeset) {
        drmmode_crtc_find_overlay_plane(crtc, num);
        drmmode_crtc_find_cursor_plane(crtc, num);
    }
    if (drmmode_crtc->plane_id)
        drmmode_plane_color_init(crtc, drmmode_crtc->plane_id,
                                 &drmmode_crtc->plane_color);

    /* Hide any cursors which may be active from previous users */
    drmModeSetCursor(drmmode->fd, drmmode_crtc->mode_crtc->crtc_id, 0, 0, 0);

    drmmode_crtc_vrr_init(drmmode->fd, crtc);

    /* Mark num'th crtc as in use on this device. */
    ms_ent->assigned_crtcs |= (1 << num);
    xf86DrvMsgVerb(pScrn->scrnIndex, X_INFO, MS_LOGLEVEL_DEBUG,
                   "Allocated crtc nr. %d to this screen.\n", num);

    if (drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].prop_id &&
        drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value) {
        /*
         * GAMMA_LUT property supported, and so far tested to be safe to use by
         * default for lut sizes up to 4096 slots. Intel Tigerlake+ has some
         * issues, and a large GAMMA_LUT with 262145 slots, so keep GAMMA_LUT
         * off for large lut sizes by default for now.
         */
        drmmode_crtc->use_gamma_lut = drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value <= 4096;

        /* Allow config override. */
        drmmode_crtc->use_gamma_lut = xf86ReturnOptValBool(drmmode->Options,
                                                           OPTION_USE_GAMMA_LUT,
                                                           drmmode_crtc->use_gamma_lut);
    } else {
        drmmode_crtc->use_gamma_lut = FALSE;
    }

    if (drmmode_crtc->use_gamma_lut &&
        drmmode_crtc->props[DRMMODE_CRTC_CTM].prop_id) {
        drmmode->use_ctm = TRUE;
    }

    return 1;
}

/*
 * Update all of the property values for an output
 */
static void
drmmode_output_update_properties(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    int i, j, k;
    int err;
    drmModeConnectorPtr koutput;

    /* Use the most recently fetched values from the kernel */
    koutput = drmmode_output->mode_output;

    if (!koutput)
        return;

    for (i = 0; i < drmmode_output->num_props; i++) {
        drmmode_prop_ptr p = &drmmode_output->props[i];

        for (j = 0; koutput && j < koutput->count_props; j++) {
            if (koutput->props[j] == p->mode_prop->prop_id) {

                /* Check to see if the property value has changed */
                if (koutput->prop_values[j] != p->value) {

                    p->value = koutput->prop_values[j];

                    if (p->mode_prop->flags & DRM_MODE_PROP_RANGE) {
                        INT32 value = p->value;

                        err = RRChangeOutputProperty(output->randr_output, p->atoms[0],
                                                     XA_INTEGER, 32, PropModeReplace, 1,
                                                     &value, FALSE, TRUE);

                        if (err != 0) {
                            xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                                       "RRChangeOutputProperty error, %d\n", err);
                        }
                    }
                    else if (p->mode_prop->flags & DRM_MODE_PROP_ENUM) {
                        for (k = 0; k < p->mode_prop->count_enums; k++)
                            if (p->mode_prop->enums[k].value == p->value)
                                break;
                        if (k < p->mode_prop->count_enums) {
                            err = RRChangeOutputProperty(output->randr_output, p->atoms[0],
                                                         XA_ATOM, 32, PropModeReplace, 1,
                                                         &p->atoms[k + 1], FALSE, TRUE);
                            if (err != 0) {
                                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                                           "RRChangeOutputProperty error, %d\n", err);
                            }
                        }
                    }
                }
                break;
            }
        }
    }

    /* Update the CTM property */
    if (drmmode_output->ctm_atom) {
        err = RRChangeOutputProperty(output->randr_output,
                                     drmmode_output->ctm_atom,
                                     XA_INTEGER, 32, PropModeReplace, 18,
                                     &drmmode_output->ctm,
                                     FALSE, TRUE);
        if (err != 0) {
            xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                       "RRChangeOutputProperty error, %d\n", err);
        }
    }

}

static xf86OutputStatus
drmmode_output_probe(xf86OutputPtr output, Bool force)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    xf86OutputStatus status;

    if (drmmode_output->output_id == -1)
        return XF86OutputStatusDisconnected;

    drmModeFreeConnector(drmmode_output->mode_output);

    if (force)
        drmmode_output->mode_output =
            drmModeGetConnector(drmmode->fd, drmmode_output->output_id);
    else
        drmmode_output->mode_output =
            drmModeGetConnectorCurrent(drmmode->fd, drmmode_output->output_id);

    if (!drmmode_output->mode_output) {
        drmmode_output->output_id = -1;
        return XF86OutputStatusDisconnected;
    }

    drmmode_output_update_properties(output);

    switch (drmmode_output->mode_output->connection) {
    case DRM_MODE_CONNECTED:
        status = XF86OutputStatusConnected;
        break;
    case DRM_MODE_DISCONNECTED:
        status = XF86OutputStatusDisconnected;
        break;
    default:
    case DRM_MODE_UNKNOWNCONNECTION:
        status = XF86OutputStatusUnknown;
        break;
    }
    return status;
}

static Bool
drmmode_has_hotplug_events(drmmode_ptr drmmode)
{
#ifdef CONFIG_UDEV_KMS
    return drmmode->uevent_monitor != NULL;
#else
    return FALSE;
#endif
}

/* Probing a connector can block for hundreds of milliseconds (i915 Type-C
 * ports), and some clients request the screen resources every few seconds, so
 * connectors are only probed on hotplug events when the kernel sends them.
 */
static xf86OutputStatus
drmmode_output_detect(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;

    return drmmode_output_probe(output,
                                !drmmode_has_hotplug_events(drmmode_output->drmmode));
}

static Bool
drmmode_output_mode_valid(xf86OutputPtr output, DisplayModePtr pModes)
{
    return MODE_OK;
}

static int
koutput_get_prop_idx(int fd, drmModeConnectorPtr koutput,
        int type, const char *name)
{
    int idx = -1;

    for (int i = 0; i < koutput->count_props; i++) {
        drmModePropertyPtr prop = drmModeGetProperty(fd, koutput->props[i]);

        if (!prop)
            continue;

        if (drm_property_type_is(prop, type) && !strcmp(prop->name, name))
            idx = i;

        drmModeFreeProperty(prop);

        if (idx > -1)
            break;
    }

    return idx;
}

static int
koutput_get_prop_id(int fd, drmModeConnectorPtr koutput,
        int type, const char *name)
{
    int idx = koutput_get_prop_idx(fd, koutput, type, name);

    return (idx > -1) ? koutput->props[idx] : -1;
}

static drmModePropertyBlobPtr
koutput_get_prop_blob(int fd, drmModeConnectorPtr koutput, const char *name)
{
    drmModePropertyBlobPtr blob = NULL;
    int idx = koutput_get_prop_idx(fd, koutput, DRM_MODE_PROP_BLOB, name);

    if (idx > -1)
        blob = drmModeGetPropertyBlob(fd, koutput->prop_values[idx]);

    return blob;
}

static void
drmmode_output_attach_tile(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmModeConnectorPtr koutput = drmmode_output->mode_output;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    struct xf86CrtcTileInfo tile_info, *set = NULL;

    if (!koutput) {
        xf86OutputSetTile(output, NULL);
        return;
    }

    drmModeFreePropertyBlob(drmmode_output->tile_blob);

    /* look for a TILE property */
    drmmode_output->tile_blob =
        koutput_get_prop_blob(drmmode->fd, koutput, "TILE");

    if (drmmode_output->tile_blob) {
        if (xf86OutputParseKMSTile(drmmode_output->tile_blob->data, drmmode_output->tile_blob->length, &tile_info) == TRUE)
            set = &tile_info;
    }
    xf86OutputSetTile(output, set);
}

static Bool
has_panel_fitter(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmModeConnectorPtr koutput = drmmode_output->mode_output;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    int idx;

    /* Presume that if the output supports scaling, then we have a
     * panel fitter capable of adjust any mode to suit.
     */
    idx = koutput_get_prop_idx(drmmode->fd, koutput,
            DRM_MODE_PROP_ENUM, "scaling mode");

    return (idx > -1);
}

static DisplayModePtr
drmmode_output_add_gtf_modes(xf86OutputPtr output, DisplayModePtr Modes)
{
    xf86MonPtr mon = output->MonInfo;
    DisplayModePtr i, j, m, preferred = NULL;
    int max_x = 0, max_y = 0;
    float max_vrefresh = 0.0;

    if (mon && gtf_supported(mon))
        return Modes;

    if (!has_panel_fitter(output))
        return Modes;

    for (m = Modes; m; m = m->next) {
        if (m->type & M_T_PREFERRED)
            preferred = m;
        max_x = max(max_x, m->HDisplay);
        max_y = max(max_y, m->VDisplay);
        max_vrefresh = max(max_vrefresh, xf86ModeVRefresh(m));
    }

    max_vrefresh = max(max_vrefresh, 60.0);
    max_vrefresh *= (1 + SYNC_TOLERANCE);

    m = xf86GetDefaultModes();
    xf86ValidateModesSize(output->scrn, m, max_x, max_y, 0);

    for (i = m; i; i = i->next) {
        if (xf86ModeVRefresh(i) > max_vrefresh)
            i->status = MODE_VSYNC;
        if (preferred &&
            i->HDisplay >= preferred->HDisplay &&
            i->VDisplay >= preferred->VDisplay &&
            xf86ModeVRefresh(i) >= xf86ModeVRefresh(preferred))
            i->status = MODE_VSYNC;
        if (preferred && xf86ModeVRefresh(i) > 0.0) {
            i->Clock = i->Clock * xf86ModeVRefresh(preferred) / xf86ModeVRefresh(i);
            i->VRefresh = xf86ModeVRefresh(preferred);
        }
        for (j = m; j != i; j = j->next) {
            if (!strcmp(i->name, j->name) &&
                xf86ModeVRefresh(i) * (1 + SYNC_TOLERANCE) >= xf86ModeVRefresh(j) &&
                xf86ModeVRefresh(i) * (1 - SYNC_TOLERANCE) <= xf86ModeVRefresh(j)) {
                i->status = MODE_DUPLICATE;
            }
        }
    }

    xf86PruneInvalidModes(output->scrn, &m, FALSE);

    return xf86ModesAdd(Modes, m);
}

static Bool
drmmode_output_can_enable_hdr(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;

    return drmmode_output->hdr.pq_supported &&
        (!output->scrn->is_gpu ||
         drmmode_output->drmmode->reverse_prime_offload_mode);
}

Bool
drmmode_prime_output_supports_hdr(RROutputPtr randr_output)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(randr_output->pScreen);
    xf86OutputPtr output;

    /* Drivers with their own RandR implementation like NVIDIA's don't store an
     * xf86OutputPtr in devPrivate */
    if (!ms_scrn_is_modesetting(scrn) || !scrn->is_gpu)
        return FALSE;

    output = randr_output->devPrivate;
    return output && drmmode_output_can_enable_hdr(output);
}

static void
drmmode_output_update_hdr_property(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    INT32 values[2] = { 0, drmmode_output_can_enable_hdr(output) };
    INT32 enabled = drmmode_output->hdr.enabled && values[1];

    if (!drmmode_output->hdr.atom)
        return;

    RRConfigureOutputProperty(output->randr_output, drmmode_output->hdr.atom,
                              FALSE, TRUE, FALSE, 2, values);
    RRChangeOutputProperty(output->randr_output, drmmode_output->hdr.atom,
                           XA_INTEGER, 32, PropModeReplace, 1, &enabled, TRUE,
                           FALSE);
}

static void
drmmode_output_update_metadata_property(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;

    if (drmmode_output->hdr.metadata_atom)
        RRChangeOutputProperty(output->randr_output,
                               drmmode_output->hdr.metadata_atom,
                               XA_CARDINAL, 8, PropModeReplace,
                               sizeof(drmmode_output->hdr.display_metadata),
                               &drmmode_output->hdr.display_metadata, TRUE, FALSE);
}

static void
drmmode_output_update_hdr_capable(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmModePropertyBlobPtr edid = drmmode_output->edid_blob;
    struct hdr_output_metadata metadata;
    INT32 capable = ms_hdr_parse_edid(edid ? edid->data : NULL,
                                      edid ? edid->length : 0, &metadata);

    if (capable == drmmode_output->hdr.pq_supported &&
        memcmp(&metadata, &drmmode_output->hdr.display_metadata,
               sizeof(metadata)) == 0)
        return;

    drmmode_output->hdr.display_metadata = metadata;
    modesettingPTR(output->scrn)->output_mode_dirty = TRUE;
    drmmode_output_update_metadata_property(output);
    if (capable == drmmode_output->hdr.pq_supported)
        return;

    drmmode_output->hdr.pq_supported = capable;

    if (drmmode_output->hdr.capable_atom)
        RRChangeOutputProperty(output->randr_output,
                               drmmode_output->hdr.capable_atom, XA_INTEGER, 32,
                               PropModeReplace, 1, &capable, TRUE, FALSE);
    drmmode_output_update_hdr_property(output);
}

static DisplayModePtr
drmmode_output_get_modes(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmModeConnectorPtr koutput = drmmode_output->mode_output;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    int i;
    DisplayModePtr Modes = NULL, Mode;
    xf86MonPtr mon = NULL;

    if (!koutput)
        return NULL;

    drmModeFreePropertyBlob(drmmode_output->edid_blob);

    /* look for an EDID property */
    drmmode_output->edid_blob =
        koutput_get_prop_blob(drmmode->fd, koutput, "EDID");

    if (drmmode_output->edid_blob) {
        mon = xf86InterpretEDID(output->scrn->scrnIndex,
                                drmmode_output->edid_blob->data);
        if (mon && drmmode_output->edid_blob->length > 128)
            mon->flags |= MONITOR_EDID_COMPLETE_RAWDATA;
    }
    xf86OutputSetEDID(output, mon);
    drmmode_output_update_hdr_capable(output);

    drmmode_output_attach_tile(output);

    /* modes should already be available */
    for (i = 0; i < koutput->count_modes; i++) {
        Mode = XNFalloc(sizeof(DisplayModeRec));

        drmmode_ConvertFromKMode(output->scrn, &koutput->modes[i], Mode);
        Modes = xf86ModesAdd(Modes, Mode);

    }

    return drmmode_output_add_gtf_modes(output, Modes);
}

static void
drmmode_output_destroy(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    int i;

    drmModeFreePropertyBlob(drmmode_output->edid_blob);
    drmModeFreePropertyBlob(drmmode_output->tile_blob);

    for (i = 0; i < drmmode_output->num_props; i++) {
        drmModeFreeProperty(drmmode_output->props[i].mode_prop);
        free(drmmode_output->props[i].atoms);
    }
    free(drmmode_output->props);
    drmmode_prop_info_free(drmmode_output->props_connector,
                           DRMMODE_CONNECTOR__COUNT);
    if (drmmode_output->mode_output) {
        for (i = 0; i < drmmode_output->mode_output->count_encoders; i++) {
            drmModeFreeEncoder(drmmode_output->mode_encoders[i]);
        }
        drmModeFreeConnector(drmmode_output->mode_output);
    }
    free(drmmode_output->mode_encoders);
    free(drmmode_output);
    output->driver_private = NULL;
}

static void
drmmode_output_dpms(xf86OutputPtr output, int mode)
{
    modesettingPtr ms = modesettingPTR(output->scrn);
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    xf86CrtcPtr crtc = output->crtc;
    drmModeConnectorPtr koutput = drmmode_output->mode_output;

    if (!koutput)
        return;

    /* XXX Check if DPMS mode is already the right one */

    drmmode_output->dpms = mode;

    if (ms->atomic_modeset) {
        if (mode != DPMSModeOn && !ms->pending_modeset)
            drmmode_output_disable(output);
    } else {
        drmModeConnectorSetProperty(drmmode->fd, koutput->connector_id,
                                    drmmode_output->dpms_enum_id, mode);
    }

    if (crtc) {
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

        if (mode == DPMSModeOn) {
            if (drmmode_crtc->need_modeset)
                drmmode_set_mode_major(crtc, &crtc->mode, crtc->rotation,
                                       crtc->x, crtc->y);

            if (drmmode_crtc->enable_flipping)
                drmmode_InitSharedPixmapFlipping(crtc, drmmode_crtc->drmmode);
        } else {
            if (drmmode_crtc->enable_flipping)
                drmmode_FiniSharedPixmapFlipping(crtc, drmmode_crtc->drmmode);
        }
    }

    return;
}

static Bool
drmmode_property_ignore(drmModePropertyPtr prop)
{
    if (!prop)
        return TRUE;
    /* ignore blob prop */
    if (prop->flags & DRM_MODE_PROP_BLOB)
        return TRUE;
    /* ignore standard property */
    if (!strcmp(prop->name, "EDID") || !strcmp(prop->name, "DPMS") ||
        !strcmp(prop->name, "CRTC_ID"))
        return TRUE;

    return FALSE;
}

static Atom
drmmode_output_create_range_property(xf86OutputPtr output, const char *name,
                                     INT32 min, INT32 max, INT32 value,
                                     Bool immutable)
{
    Atom atom = MakeAtom(name, strlen(name), TRUE);
    INT32 prop_range[2] = { min, max };
    int err;

    if (atom == BAD_RESOURCE)
        return None;

    err = RRConfigureOutputProperty(output->randr_output, atom, FALSE, TRUE,
                                    immutable, 2, prop_range);
    if (err == 0)
        err = RRChangeOutputProperty(output->randr_output, atom, XA_INTEGER, 32,
                                     PropModeReplace, 1, &value, FALSE, FALSE);
    if (err != 0) {
        xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                   "Failed to create output property %s: %d\n", name, err);
        return None;
    }

    return atom;
}

static Atom
drmmode_output_create_metadata_property(xf86OutputPtr output, const char *name)
{
    Atom atom = MakeAtom(name, strlen(name), TRUE);
    int err;

    if (atom == BAD_RESOURCE)
        return None;

    err = RRConfigureOutputProperty(output->randr_output, atom, FALSE, FALSE,
                                    TRUE, 0, NULL);
    if (err != 0) {
        xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                   "Failed to create output property %s: %d\n", name, err);
        return None;
    }

    return atom;
}

static void
drmmode_output_create_resources(xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmModeConnectorPtr mode_output = drmmode_output->mode_output;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    drmModePropertyPtr drmmode_prop;
    int i, j, err;

    drmmode_output->props =
        calloc(mode_output->count_props, sizeof(drmmode_prop_rec));
    if (!drmmode_output->props)
        return;

    drmmode_output->num_props = 0;
    for (i = 0, j = 0; i < mode_output->count_props; i++) {
        drmmode_prop = drmModeGetProperty(drmmode->fd, mode_output->props[i]);
        if (drmmode_property_ignore(drmmode_prop)) {
            drmModeFreeProperty(drmmode_prop);
            continue;
        }
        drmmode_output->props[j].mode_prop = drmmode_prop;
        drmmode_output->props[j].value = mode_output->prop_values[i];
        drmmode_output->num_props++;
        j++;
    }

    /* Create CONNECTOR_ID property */
    {
        Atom    name = MakeAtom("CONNECTOR_ID", 12, TRUE);
        INT32   value = mode_output->connector_id;

        if (name != BAD_RESOURCE) {
            err = RRConfigureOutputProperty(output->randr_output, name,
                                            FALSE, FALSE, TRUE,
                                            1, &value);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRConfigureOutputProperty error, %d\n", err);
            }
            err = RRChangeOutputProperty(output->randr_output, name,
                                         XA_INTEGER, 32, PropModeReplace, 1,
                                         &value, FALSE, FALSE);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRChangeOutputProperty error, %d\n", err);
            }
        }
    }

    if (drmmode->use_ctm) {
        Atom name = MakeAtom("CTM", 3, TRUE);

        if (name != BAD_RESOURCE) {
            drmmode_output->ctm_atom = name;

            err = RRConfigureOutputProperty(output->randr_output, name,
                                            FALSE, FALSE, TRUE, 0, NULL);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRConfigureOutputProperty error, %d\n", err);
            }

            err = RRChangeOutputProperty(output->randr_output, name,
                                         XA_INTEGER, 32, PropModeReplace, 18,
                                         &ctm_identity, FALSE, FALSE);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRChangeOutputProperty error, %d\n", err);
            }

            drmmode_output->ctm = ctm_identity;
        }
    }

    if (drmmode_output->props_connector[DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA].prop_id) {
        drmmode_output->hdr.enabled = drmmode->hdr_default;
        drmmode_output->hdr.sdr_white_level = drmmode->sdr_white_level_default;
        drmmode_output->hdr.atom =
            drmmode_output_create_range_property(output, "HDR", 0, 1,
                                                 drmmode_output->hdr.enabled,
                                                 FALSE);
        drmmode_output->hdr.capable_atom =
            drmmode_output_create_range_property(output, "HDR capable", 0, 1,
                                                 drmmode_output->hdr.pq_supported,
                                                 TRUE);
        drmmode_output->hdr.sdr_white_level_atom =
            drmmode_output_create_range_property(output, "SDR white level",
                                                 1, 10000,
                                                 drmmode_output->hdr.sdr_white_level,
                                                 FALSE);
        drmmode_output->hdr.metadata_atom =
            drmmode_output_create_metadata_property(output, "HDR output metadata");
        drmmode_output_update_metadata_property(output);
        drmmode_output_update_hdr_property(output);
    }

    for (i = 0; i < drmmode_output->num_props; i++) {
        drmmode_prop_ptr p = &drmmode_output->props[i];

        drmmode_prop = p->mode_prop;

        if (drmmode_prop->flags & DRM_MODE_PROP_RANGE) {
            INT32 prop_range[2];
            INT32 value = p->value;

            p->num_atoms = 1;
            p->atoms = calloc(p->num_atoms, sizeof(Atom));
            if (!p->atoms)
                continue;
            p->atoms[0] =
                MakeAtom(drmmode_prop->name, strlen(drmmode_prop->name), TRUE);
            prop_range[0] = drmmode_prop->values[0];
            prop_range[1] = drmmode_prop->values[1];
            err = RRConfigureOutputProperty(output->randr_output, p->atoms[0],
                                            FALSE, TRUE,
                                            drmmode_prop->
                                            flags & DRM_MODE_PROP_IMMUTABLE ?
                                            TRUE : FALSE, 2, prop_range);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRConfigureOutputProperty error, %d\n", err);
            }
            err = RRChangeOutputProperty(output->randr_output, p->atoms[0],
                                         XA_INTEGER, 32, PropModeReplace, 1,
                                         &value, FALSE, TRUE);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRChangeOutputProperty error, %d\n", err);
            }
        }
        else if (drmmode_prop->flags & DRM_MODE_PROP_ENUM) {
            p->num_atoms = drmmode_prop->count_enums + 1;
            p->atoms = calloc(p->num_atoms, sizeof(Atom));
            if (!p->atoms)
                continue;
            p->atoms[0] =
                MakeAtom(drmmode_prop->name, strlen(drmmode_prop->name), TRUE);
            for (j = 1; j <= drmmode_prop->count_enums; j++) {
                struct drm_mode_property_enum *e = &drmmode_prop->enums[j - 1];

                p->atoms[j] = MakeAtom(e->name, strlen(e->name), TRUE);
            }
            err = RRConfigureOutputProperty(output->randr_output, p->atoms[0],
                                            FALSE, FALSE,
                                            drmmode_prop->
                                            flags & DRM_MODE_PROP_IMMUTABLE ?
                                            TRUE : FALSE, p->num_atoms - 1,
                                            (INT32 *) &p->atoms[1]);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRConfigureOutputProperty error, %d\n", err);
            }
            for (j = 0; j < drmmode_prop->count_enums; j++)
                if (drmmode_prop->enums[j].value == p->value)
                    break;
            /* there's always a matching value */
            err = RRChangeOutputProperty(output->randr_output, p->atoms[0],
                                         XA_ATOM, 32, PropModeReplace, 1,
                                         &p->atoms[j + 1], FALSE, TRUE);
            if (err != 0) {
                xf86DrvMsg(output->scrn->scrnIndex, X_ERROR,
                           "RRChangeOutputProperty error, %d\n", err);
            }
        }
    }
}

static Bool
drmmode_property_value_get_int(RRPropertyValuePtr value, INT32 min, INT32 max,
                               INT32 *out)
{
    if (value->type != XA_INTEGER || value->format != 32 || value->size != 1)
        return FALSE;

    *out = *(INT32 *) value->data;
    return *out >= min && *out <= max;
}

static void
drmmode_output_hdr_changed(xf86OutputPtr output)
{
    modesettingPTR(output->scrn)->output_mode_dirty = TRUE;

    if (output->crtc) {
        drmmode_crtc_private_ptr drmmode_crtc = output->crtc->driver_private;

        drmmode_crtc->hdr.failed = FALSE;
    }
}

static Bool
drmmode_output_set_property(xf86OutputPtr output, Atom property,
                            RRPropertyValuePtr value)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    drmmode_ptr drmmode = drmmode_output->drmmode;
    int i;

    for (i = 0; i < drmmode_output->num_props; i++) {
        drmmode_prop_ptr p = &drmmode_output->props[i];

        if (p->atoms[0] != property)
            continue;

        if (p->mode_prop->flags & DRM_MODE_PROP_RANGE) {
            uint32_t val;

            if (value->type != XA_INTEGER || value->format != 32 ||
                value->size != 1)
                return FALSE;
            val = *(uint32_t *) value->data;

            drmModeConnectorSetProperty(drmmode->fd, drmmode_output->output_id,
                                        p->mode_prop->prop_id, (uint64_t) val);
            return TRUE;
        }
        else if (p->mode_prop->flags & DRM_MODE_PROP_ENUM) {
            Atom atom;
            const char *name;
            int j;

            if (value->type != XA_ATOM || value->format != 32 ||
                value->size != 1)
                return FALSE;
            memcpy(&atom, value->data, 4);
            if (!(name = NameForAtom(atom)))
                return FALSE;

            /* search for matching name string, then set its value down */
            for (j = 0; j < p->mode_prop->count_enums; j++) {
                if (!strcmp(p->mode_prop->enums[j].name, name)) {
                    drmModeConnectorSetProperty(drmmode->fd,
                                                drmmode_output->output_id,
                                                p->mode_prop->prop_id,
                                                p->mode_prop->enums[j].value);
                    return TRUE;
                }
            }
        }
    }

    if (property == drmmode_output->ctm_atom) {
        const size_t matrix_size = sizeof(drmmode_output->ctm);

        if (value->type != XA_INTEGER || value->format != 32 ||
            value->size * 4 != matrix_size)
            return FALSE;

        memcpy(&drmmode_output->ctm, value->data, matrix_size);

        // Update the CRTC if there is one bound to this output.
        if (output->crtc) {
            drmmode_set_ctm(output->crtc, &drmmode_output->ctm);
        }
    }

    if (property == drmmode_output->hdr.atom) {
        INT32 enabled;

        if (!drmmode_property_value_get_int(value, 0,
                                            drmmode_output_can_enable_hdr(output),
                                            &enabled))
            return FALSE;

        drmmode_output->hdr.enabled = enabled;
        drmmode_output_hdr_changed(output);
    }

    if (property == drmmode_output->hdr.sdr_white_level_atom) {
        INT32 white_level;

        if (!drmmode_property_value_get_int(value, 1, 10000, &white_level))
            return FALSE;

        drmmode_output->hdr.sdr_white_level = white_level;
        drmmode_output_hdr_changed(output);
    }

    return TRUE;
}

static Bool
drmmode_output_get_property(xf86OutputPtr output, Atom property)
{
    return TRUE;
}

static const xf86OutputFuncsRec drmmode_output_funcs = {
    .dpms = drmmode_output_dpms,
    .create_resources = drmmode_output_create_resources,
    .set_property = drmmode_output_set_property,
    .get_property = drmmode_output_get_property,
    .detect = drmmode_output_detect,
    .mode_valid = drmmode_output_mode_valid,

    .get_modes = drmmode_output_get_modes,
    .destroy = drmmode_output_destroy
};

static int subpixel_conv_table[7] = {
    0,
    SubPixelUnknown,
    SubPixelHorizontalRGB,
    SubPixelHorizontalBGR,
    SubPixelVerticalRGB,
    SubPixelVerticalBGR,
    SubPixelNone
};

static const char *const output_names[] = {
    "None",
    "VGA",
    "DVI-I",
    "DVI-D",
    "DVI-A",
    "Composite",
    "SVIDEO",
    "LVDS",
    "Component",
    "DIN",
    "DP",
    "HDMI",
    "HDMI-B",
    "TV",
    "eDP",
    "Virtual",
    "DSI",
    "DPI",
};

static xf86OutputPtr find_output(ScrnInfoPtr pScrn, int id)
{
    xf86CrtcConfigPtr   xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    int i;
    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];
        drmmode_output_private_ptr drmmode_output;

        drmmode_output = output->driver_private;
        if (drmmode_output->output_id == id)
            return output;
    }
    return NULL;
}

static int parse_path_blob(drmModePropertyBlobPtr path_blob, int *conn_base_id, char **path)
{
    char *conn;
    char conn_id[5];
    int id, len;
    char *blob_data;

    if (!path_blob)
        return -1;

    blob_data = path_blob->data;
    /* we only handle MST paths for now */
    if (strncmp(blob_data, "mst:", 4))
        return -1;

    conn = strchr(blob_data + 4, '-');
    if (!conn)
        return -1;
    len = conn - (blob_data + 4);
    if (len + 1> 5)
        return -1;
    memcpy(conn_id, blob_data + 4, len);
    conn_id[len] = '\0';
    id = strtoul(conn_id, NULL, 10);

    *conn_base_id = id;

    *path = conn + 1;
    return 0;
}

static void
drmmode_create_name(ScrnInfoPtr pScrn, drmModeConnectorPtr koutput, char *name,
		    drmModePropertyBlobPtr path_blob)
{
    int ret;
    char *extra_path;
    int conn_id;
    xf86OutputPtr output;

    ret = parse_path_blob(path_blob, &conn_id, &extra_path);
    if (ret == -1)
        goto fallback;

    output = find_output(pScrn, conn_id);
    if (!output)
        goto fallback;

    snprintf(name, 32, "%s-%s", output->name, extra_path);
    return;

 fallback:
    if (koutput->connector_type >= ARRAY_SIZE(output_names))
        snprintf(name, 32, "Unknown%d-%d", koutput->connector_type, koutput->connector_type_id);
    else if (pScrn->is_gpu)
        snprintf(name, 32, "%s-%d-%d", output_names[koutput->connector_type], pScrn->scrnIndex - GPU_SCREEN_OFFSET + 1, koutput->connector_type_id);
    else
        snprintf(name, 32, "%s-%d", output_names[koutput->connector_type], koutput->connector_type_id);
}

static Bool
drmmode_connector_check_vrr_capable(uint32_t drm_fd, int connector_id)
{
    uint32_t i;
    Bool found = FALSE;
    uint64_t prop_value = 0;
    drmModeObjectPropertiesPtr props;
    const char* prop_name = "VRR_CAPABLE";

    props = drmModeObjectGetProperties(drm_fd, connector_id,
                                    DRM_MODE_OBJECT_CONNECTOR);
    if (!props)
        return FALSE;

    for (i = 0; !found && i < props->count_props; ++i) {
        drmModePropertyPtr drm_prop = drmModeGetProperty(drm_fd, props->props[i]);

        if (!drm_prop)
            continue;

        if (strcasecmp(drm_prop->name, prop_name) == 0) {
            prop_value = props->prop_values[i];
            found = TRUE;
        }

        drmModeFreeProperty(drm_prop);
    }

    drmModeFreeObjectProperties(props);

    if(found)
        return prop_value ? TRUE : FALSE;

    return FALSE;
}

static void
drmmode_output_clear_sdr_hdr_signal(drmmode_output_private_ptr drmmode_output)
{
    drmmode_prop_enum_info_ptr colorspace_default =
        &drmmode_output->props_connector[DRMMODE_CONNECTOR_COLORSPACE].enum_values[DRMMODE_COLORSPACE_DEFAULT];

    drmmode_output->sdr_props[DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA] = 0;
    if (colorspace_default->valid)
        drmmode_output->sdr_props[DRMMODE_CONNECTOR_COLORSPACE] =
            colorspace_default->value;
}

static unsigned int
drmmode_output_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode, drmModeResPtr mode_res, int num, Bool dynamic, int crtcshift)
{
    xf86OutputPtr output;
    xf86CrtcConfigPtr   xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    modesettingPtr ms = modesettingPTR(pScrn);
    drmModeConnectorPtr koutput;
    drmModeEncoderPtr *kencoders = NULL;
    drmmode_output_private_ptr drmmode_output;
    char name[32];
    int i;
    Bool nonDesktop = FALSE;
    drmModePropertyBlobPtr path_blob = NULL;
    const char *s;
    drmModeObjectPropertiesPtr props;
    static drmmode_prop_enum_info_rec colorspace_enums[] = {
        [DRMMODE_COLORSPACE_DEFAULT] = { .name = "Default", },
        [DRMMODE_COLORSPACE_BT2020_RGB] = { .name = "BT2020_RGB", },
    };
    static drmmode_prop_enum_info_rec content_type_enums[] = {
        [DRMMODE_CONTENT_TYPE_GRAPHICS] = { .name = "Graphics", },
    };
    static const drmmode_prop_info_rec connector_props[] = {
        [DRMMODE_CONNECTOR_CRTC_ID] = { .name = "CRTC_ID", },
        [DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA] = { .name = "HDR_OUTPUT_METADATA", },
        [DRMMODE_CONNECTOR_COLORSPACE] = {
            .name = "Colorspace",
            .enum_values = colorspace_enums,
            .num_enum_values = DRMMODE_COLORSPACE__COUNT,
        },
        [DRMMODE_CONNECTOR_MAX_BPC] = { .name = "max bpc", },
        [DRMMODE_CONNECTOR_CONTENT_TYPE] = {
            .name = "content type",
            .enum_values = content_type_enums,
            .num_enum_values = DRMMODE_CONTENT_TYPE__COUNT,
        },
    };

    koutput =
        drmModeGetConnector(drmmode->fd, mode_res->connectors[num]);
    if (!koutput)
        return 0;

    path_blob = koutput_get_prop_blob(drmmode->fd, koutput, "PATH");
    i = koutput_get_prop_idx(drmmode->fd, koutput, DRM_MODE_PROP_RANGE, RR_PROPERTY_NON_DESKTOP);
    if (i >= 0)
        nonDesktop = koutput->prop_values[i] != 0;

    drmmode_create_name(pScrn, koutput, name, path_blob);

    if (path_blob)
        drmModeFreePropertyBlob(path_blob);

    if (path_blob && dynamic) {
        /* see if we have an output with this name already
           and hook stuff up */
        for (i = 0; i < xf86_config->num_output; i++) {
            output = xf86_config->output[i];

            if (strncmp(output->name, name, 32))
                continue;

            drmmode_output = output->driver_private;
            drmmode_output->output_id = mode_res->connectors[num];
            drmmode_output->mode_output = koutput;
            output->non_desktop = nonDesktop;
            return 1;
        }
    }

    kencoders = calloc(koutput->count_encoders, sizeof(drmModeEncoderPtr));
    if (!kencoders) {
        goto out_free_encoders;
    }

    for (i = 0; i < koutput->count_encoders; i++) {
        kencoders[i] = drmModeGetEncoder(drmmode->fd, koutput->encoders[i]);
        if (!kencoders[i]) {
            goto out_free_encoders;
        }
    }

    if (xf86IsEntityShared(pScrn->entityList[0])) {
        if ((s = xf86GetOptValString(drmmode->Options, OPTION_ZAPHOD_HEADS))) {
            if (!drmmode_zaphod_string_matches(pScrn, s, name))
                goto out_free_encoders;
        } else {
            if (!drmmode->is_secondary && (num != 0))
                goto out_free_encoders;
            else if (drmmode->is_secondary && (num != 1))
                goto out_free_encoders;
        }
    }

    output = xf86OutputCreate(pScrn, &drmmode_output_funcs, name);
    if (!output) {
        goto out_free_encoders;
    }

    drmmode_output = calloc(1, sizeof(drmmode_output_private_rec));
    if (!drmmode_output) {
        xf86OutputDestroy(output);
        goto out_free_encoders;
    }

    drmmode_output->output_id = mode_res->connectors[num];
    drmmode_output->mode_output = koutput;
    drmmode_output->mode_encoders = kencoders;
    drmmode_output->drmmode = drmmode;
    output->mm_width = koutput->mmWidth;
    output->mm_height = koutput->mmHeight;

    output->subpixel_order = subpixel_conv_table[koutput->subpixel];
    output->interlaceAllowed = TRUE;
    output->doubleScanAllowed = TRUE;
    output->driver_private = drmmode_output;
    output->non_desktop = nonDesktop;

    output->possible_crtcs = 0;
    for (i = 0; i < koutput->count_encoders; i++) {
        output->possible_crtcs |= (kencoders[i]->possible_crtcs >> crtcshift) & 0x7f;
    }
    /* work out the possible clones later */
    output->possible_clones = 0;

    if (!drmmode_prop_info_copy(drmmode_output->props_connector,
                                connector_props, DRMMODE_CONNECTOR__COUNT, 0)) {
        goto out_free_encoders;
    }
    props = drmModeObjectGetProperties(drmmode->fd, drmmode_output->output_id,
                                       DRM_MODE_OBJECT_CONNECTOR);
    if (props) {
        drmmode_prop_info_update(drmmode, drmmode_output->props_connector,
                                 DRMMODE_CONNECTOR__COUNT, props);
        drmModeFreeObjectProperties(props);
    }
    for (i = 0; i < DRMMODE_CONNECTOR__COUNT; i++)
        drmmode_output->sdr_props[i] = drmmode_output->props_connector[i].value;
    drmmode_output_clear_sdr_hdr_signal(drmmode_output);

    if (!ms->atomic_modeset) {
        drmmode_output->dpms_enum_id =
            koutput_get_prop_id(drmmode->fd, koutput, DRM_MODE_PROP_ENUM,
                                "DPMS");
    }

    if (dynamic) {
        output->randr_output = RROutputCreate(xf86ScrnToScreen(pScrn), output->name, strlen(output->name), output);
        if (output->randr_output) {
            drmmode_output_create_resources(output);
            RRPostPendingProperties(output->randr_output);
        }
    }

    drmmode_output->vrr_capable =
        drmmode_connector_check_vrr_capable(drmmode->fd,
                                            drmmode_output->output_id);
    ms->is_connector_vrr_capable |= drmmode_output->vrr_capable;
    return 1;

 out_free_encoders:
    if (kencoders) {
        for (i = 0; i < koutput->count_encoders; i++)
            drmModeFreeEncoder(kencoders[i]);
        free(kencoders);
    }
    drmModeFreeConnector(koutput);

    return 0;
}

static uint32_t
find_clones(ScrnInfoPtr scrn, xf86OutputPtr output)
{
    drmmode_output_private_ptr drmmode_output =
        output->driver_private, clone_drmout;
    int i;
    xf86OutputPtr clone_output;
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    int index_mask = 0;

    if (drmmode_output->enc_clone_mask == 0)
        return index_mask;

    for (i = 0; i < xf86_config->num_output; i++) {
        clone_output = xf86_config->output[i];
        clone_drmout = clone_output->driver_private;
        if (output == clone_output)
            continue;

        if (clone_drmout->enc_mask == 0)
            continue;
        if (drmmode_output->enc_clone_mask == clone_drmout->enc_mask)
            index_mask |= (1 << i);
    }
    return index_mask;
}

static void
drmmode_clones_init(ScrnInfoPtr scrn, drmmode_ptr drmmode, drmModeResPtr mode_res)
{
    int i, j;
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);

    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];
        drmmode_output_private_ptr drmmode_output;

        drmmode_output = output->driver_private;
        drmmode_output->enc_clone_mask = 0xff;
        /* and all the possible encoder clones for this output together */
        for (j = 0; j < drmmode_output->mode_output->count_encoders; j++) {
            int k;

            for (k = 0; k < mode_res->count_encoders; k++) {
                if (mode_res->encoders[k] ==
                    drmmode_output->mode_encoders[j]->encoder_id)
                    drmmode_output->enc_mask |= (1 << k);
            }

            drmmode_output->enc_clone_mask &=
                drmmode_output->mode_encoders[j]->possible_clones;
        }
    }

    for (i = 0; i < xf86_config->num_output; i++) {
        xf86OutputPtr output = xf86_config->output[i];

        output->possible_clones = find_clones(scrn, output);
    }
}

static Bool
drmmode_set_pixmap_bo(drmmode_ptr drmmode, PixmapPtr pixmap, drmmode_bo *bo)
{
#ifdef HAVE_GBM
    ScrnInfoPtr scrn = drmmode->scrn;
    modesettingPtr ms = modesettingPTR(scrn);

    if (!drmmode->glamor)
        return TRUE;

    if (!ms->glamor.egl_create_textured_pixmap_from_gbm_bo(pixmap, bo->gbm,
                                                           bo->used_modifiers)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "Failed to create pixmap\n");
        return FALSE;
    }
#endif

    return TRUE;
}

Bool
drmmode_glamor_handle_new_screen_pixmap(drmmode_ptr drmmode)
{
    ScreenPtr screen = xf86ScrnToScreen(drmmode->scrn);
    PixmapPtr screen_pixmap = screen->GetScreenPixmap(screen);

    if (!drmmode_set_pixmap_bo(drmmode, screen_pixmap, &drmmode->front_bo))
        return FALSE;

    return TRUE;
}

static Bool
drmmode_xf86crtc_resize(ScrnInfoPtr scrn, int width, int height)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(scrn);
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_ptr drmmode = &ms->drmmode;
    drmmode_bo old_front;
    ScreenPtr screen = xf86ScrnToScreen(scrn);
    uint32_t old_fb_id;
    int i, pitch, old_width, old_height, old_pitch;
    int cpp = (scrn->bitsPerPixel + 7) / 8;
    int kcpp = (drmmode->kbpp + 7) / 8;
    PixmapPtr ppix = screen->GetScreenPixmap(screen);
    void *new_pixels = NULL;

    if (scrn->virtualX == width && scrn->virtualY == height)
        return TRUE;

    if (drmmode->compositing) {
        scrn->virtualX = width;
        scrn->virtualY = height;
        scrn->displayWidth = width;
        return TRUE;
    }

    xf86DrvMsg(scrn->scrnIndex, X_INFO,
               "Allocate new frame buffer %dx%d stride\n", width, height);

    old_width = scrn->virtualX;
    old_height = scrn->virtualY;
    old_pitch = drmmode_bo_get_pitch(&drmmode->front_bo);
    old_front = drmmode->front_bo;
    old_fb_id = drmmode->fb_id;
    drmmode->fb_id = 0;

    if (!drmmode_create_front_bo(drmmode, width, height))
        goto fail;

    pitch = drmmode_bo_get_pitch(&drmmode->front_bo);

    scrn->virtualX = width;
    scrn->virtualY = height;
    scrn->displayWidth = pitch / kcpp;

    if (!drmmode->gbm) {
        new_pixels = drmmode_map_front_bo(drmmode);
        if (!new_pixels)
            goto fail;
    }

    if (drmmode->shadow_enable) {
        uint32_t size = scrn->displayWidth * scrn->virtualY * cpp;
        new_pixels = calloc(1, size);
        if (new_pixels == NULL)
            goto fail;
        free(drmmode->shadow_fb);
        drmmode->shadow_fb = new_pixels;
    }

    if (drmmode->shadow_enable2) {
        uint32_t size = scrn->displayWidth * scrn->virtualY * cpp;
        void *fb2 = calloc(1, size);
        free(drmmode->shadow_fb2);
        drmmode->shadow_fb2 = fb2;
    }

    screen->ModifyPixmapHeader(ppix, width, height, -1, -1,
                               scrn->displayWidth * cpp, new_pixels);

    if (!drmmode_glamor_handle_new_screen_pixmap(drmmode))
        goto fail;

    drmmode_clear_pixmap(ppix);

    for (i = 0; i < xf86_config->num_crtc; i++) {
        xf86CrtcPtr crtc = xf86_config->crtc[i];

        if (!crtc->enabled || drmmode->tearfree_enable)
            continue;

        drmmode_set_mode_major(crtc, &crtc->mode,
                               crtc->rotation, crtc->x, crtc->y);
    }

    if (old_fb_id)
        drmModeRmFB(drmmode->fd, old_fb_id);

    drmmode_bo_destroy(drmmode, &old_front);

    return TRUE;

 fail:
    drmmode_bo_destroy(drmmode, &drmmode->front_bo);
    drmmode->front_bo = old_front;
    scrn->virtualX = old_width;
    scrn->virtualY = old_height;
    scrn->displayWidth = old_pitch / kcpp;
    drmmode->fb_id = old_fb_id;

    return FALSE;
}

static void
drmmode_validate_leases(ScrnInfoPtr scrn)
{
    ScreenPtr screen = scrn->pScreen;
    rrScrPrivPtr scr_priv;
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_ptr drmmode = &ms->drmmode;
    drmModeLesseeListPtr lessees;
    RRLeasePtr lease, next;
    int l;

    /* Bail out if RandR wasn't initialized. */
    if (!dixPrivateKeyRegistered(rrPrivKey))
        return;

    scr_priv = rrGetScrPriv(screen);

    /* We can't talk to the kernel about leases when VT switched */
    if (!scrn->vtSema)
        return;

    lessees = drmModeListLessees(drmmode->fd);
    if (!lessees)
        return;

    xorg_list_for_each_entry_safe(lease, next, &scr_priv->leases, list) {
        drmmode_lease_private_ptr lease_private = lease->devPrivate;

        for (l = 0; l < lessees->count; l++) {
            if (lessees->lessees[l] == lease_private->lessee_id)
                break;
        }

        /* check to see if the lease has gone away */
        if (l == lessees->count) {
            free(lease_private);
            lease->devPrivate = NULL;
            xf86CrtcLeaseTerminated(lease);
        }
    }

    free(lessees);
}

static int
drmmode_create_lease(RRLeasePtr lease, int *fd)
{
    ScreenPtr screen = lease->screen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_ptr drmmode = &ms->drmmode;
    int ncrtc = lease->numCrtcs;
    int noutput = lease->numOutputs;
    int nobjects;
    int c, o;
    int i;
    int lease_fd;
    uint32_t *objects;
    drmmode_lease_private_ptr   lease_private;
    Bool universalplanes = FALSE;

    nobjects = ncrtc + noutput;

    /* Atomic modesetting, or tearfree with pageflipping, enables universal planes */
    if (ms->atomic_modeset || (ms->drmmode.pageflip && ms->drmmode.tearfree_enable)) {
        universalplanes = TRUE;
        nobjects += ncrtc; /* account for planes as well */
    }

    if (nobjects == 0)
        return BadValue;

    lease_private = calloc(1, sizeof (drmmode_lease_private_rec));
    if (!lease_private)
        return BadAlloc;

    objects = xallocarray(nobjects, sizeof (uint32_t));

    if (!objects) {
        free(lease_private);
        return BadAlloc;
    }

    i = 0;

    /* Add CRTC and plane ids */
    for (c = 0; c < ncrtc; c++) {
        xf86CrtcPtr crtc = lease->crtcs[c]->devPrivate;
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

        objects[i++] = drmmode_crtc->mode_crtc->crtc_id;
        if (universalplanes)
            objects[i++] = drmmode_crtc->plane_id;
        drmmode_crtc_forget_applied_gamma(drmmode_crtc);
    }

    /* Add connector ids */

    for (o = 0; o < noutput; o++) {
        xf86OutputPtr   output = lease->outputs[o]->devPrivate;
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        objects[i++] = drmmode_output->mode_output->connector_id;
    }

    /* call kernel to create lease */
    assert (i == nobjects);

    lease_fd = drmModeCreateLease(drmmode->fd, objects, nobjects, 0, &lease_private->lessee_id);

    free(objects);

    if (lease_fd < 0) {
        free(lease_private);
        return BadMatch;
    }

    lease->devPrivate = lease_private;

    xf86CrtcLeaseStarted(lease);

    *fd = lease_fd;
    return Success;
}

static void
drmmode_terminate_lease(RRLeasePtr lease)
{
    ScreenPtr screen = lease->screen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_ptr drmmode = &ms->drmmode;
    drmmode_lease_private_ptr lease_private = lease->devPrivate;

    if (drmModeRevokeLease(drmmode->fd, lease_private->lessee_id) == 0) {
        free(lease_private);
        lease->devPrivate = NULL;
        xf86CrtcLeaseTerminated(lease);
    }
}

static const xf86CrtcConfigFuncsRec drmmode_xf86crtc_config_funcs = {
    .resize = drmmode_xf86crtc_resize,
    .create_lease = drmmode_create_lease,
    .terminate_lease = drmmode_terminate_lease
};

Bool
drmmode_pre_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode, int cpp)
{
    modesettingEntPtr ms_ent = ms_ent_priv(pScrn);
    int i;
    int ret;
    uint64_t value = 0;
    unsigned int crtcs_needed = 0;
    drmModeResPtr mode_res;
    int crtcshift;

    /* check for dumb capability */
    ret = drmGetCap(drmmode->fd, DRM_CAP_DUMB_BUFFER, &value);
    if (ret > 0 || value != 1) {
        xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                   "KMS doesn't support dumb interface\n");
        return FALSE;
    }

    xf86CrtcConfigInit(pScrn, &drmmode_xf86crtc_config_funcs);

    drmmode->scrn = pScrn;
    drmmode->cpp = cpp;
    /* nvidia-drm doesn't apply clearing the CRTC colour properties when that
     * comes with a page flip, so identity tables are used instead.
     */
    drmmode->identity_color_tables = drmmode_driver_is(drmmode->fd,
                                                       "nvidia-drm");
    /* nvidia-drm ignores SRC_X and SRC_Y on overlay planes */
    drmmode->overlay_src_offsets = !drmmode_driver_is(drmmode->fd, "nvidia-drm");
    /* amdgpu reprograms all planes of a CRTC when one changes size, which is too
     * slow to do on every move, so overlay planes keep the size of their window
     * and the kernel clips the part that is off the CRTC.
     */
    drmmode->overlay_offscreen = drmmode_driver_is(drmmode->fd, "amdgpu");
    /* nvidia-drm can power a laptop panel up again sooner after powering it
     * down than the panel allows, which leaves it black until it's powered
     * down and up again. A modeset to the same mode doesn't do that, so a
     * panel that's already on when X starts is turned off first.
     */
    drmmode->turn_off_inherited_panels = drmmode_driver_is(drmmode->fd, "nvidia-drm");
    drmmode->panel_min_off_usec = drmmode->turn_off_inherited_panels ? 1000000 : 0;
    drmmode->release_primary_for_modeset = drmmode_driver_is(drmmode->fd, "nvidia-drm");
#ifdef DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE
    /* amdgpu flickers whenever the CRTC colour tables change, so SDR content
     * on HDR monitors is converted by the plane instead.
     */
    drmmode->plane_color_pipeline =
        modesettingPTR(pScrn)->atomic_modeset &&
        drmmode_driver_is(drmmode->fd, "amdgpu") &&
        drmSetClientCap(drmmode->fd, DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 1) == 0;
#endif
    mode_res = drmModeGetResources(drmmode->fd);
    if (!mode_res)
        return FALSE;

    crtcshift = ffs(ms_ent->assigned_crtcs ^ 0xffffffff) - 1;
    for (i = 0; i < mode_res->count_connectors; i++)
        crtcs_needed += drmmode_output_init(pScrn, drmmode, mode_res, i, FALSE,
                                            crtcshift);

    xf86DrvMsgVerb(pScrn->scrnIndex, X_INFO, MS_LOGLEVEL_DEBUG,
                   "Up to %d crtcs needed for screen.\n", crtcs_needed);

    xf86CrtcSetSizeRange(pScrn, 320, 200, mode_res->max_width,
                         mode_res->max_height);
    for (i = 0; i < mode_res->count_crtcs; i++)
        if (!xf86IsEntityShared(pScrn->entityList[0]) ||
            (crtcs_needed && !(ms_ent->assigned_crtcs & (1 << i))))
            crtcs_needed -= drmmode_crtc_init(pScrn, drmmode, mode_res, i);

    /* All ZaphodHeads outputs provided with matching crtcs? */
    if (xf86IsEntityShared(pScrn->entityList[0]) && (crtcs_needed > 0))
        xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                   "%d ZaphodHeads crtcs unavailable. Some outputs will stay off.\n",
                   crtcs_needed);

    /* workout clones */
    drmmode_clones_init(pScrn, drmmode, mode_res);

    drmModeFreeResources(mode_res);
    xf86ProviderSetup(pScrn, NULL, "modesetting");

    xf86InitialConfiguration(pScrn, TRUE);

    return TRUE;
}

Bool
drmmode_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode)
{
#ifdef HAVE_GBM
    ScreenPtr pScreen = xf86ScrnToScreen(pScrn);
    modesettingPtr ms = modesettingPTR(pScrn);

    if (drmmode->glamor) {
        if (!ms->glamor.init(pScreen, GLAMOR_USE_EGL_SCREEN)) {
            return FALSE;
        }
#ifdef GBM_BO_WITH_MODIFIERS
        ms->glamor.set_drawable_modifiers_func(pScreen, get_drawable_modifiers);
#endif
    }
#endif

    return TRUE;
}

void
drmmode_adjust_frame(ScrnInfoPtr pScrn, drmmode_ptr drmmode, int x, int y)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(pScrn);
    xf86OutputPtr output = config->output[config->compat_output];
    xf86CrtcPtr crtc = output->crtc;

    if (crtc && crtc->enabled) {
        drmmode_set_mode_major(crtc, &crtc->mode, crtc->rotation, x, y);
    }
}

static uint64_t
drmmode_kernel_prop_value(int fd, uint32_t object_id, uint32_t object_type, uint32_t prop_id)
{
    drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, object_id, object_type);
    uint64_t value = 0;
    uint32_t i;

    for (i = 0; props && i < props->count_props; i++) {
        if (props->props[i] == prop_id)
            value = props->prop_values[i];
    }
    drmModeFreeObjectProperties(props);
    return value;
}

static Bool
drmmode_output_kernel_on_crtc(drmmode_output_private_ptr drmmode_output, xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint32_t prop_id = drmmode_output->props_connector[DRMMODE_CONNECTOR_CRTC_ID].prop_id;

    return drmmode_output->output_id != -1 &&
        drmmode_kernel_prop_value(drmmode_crtc->drmmode->fd, drmmode_output->output_id,
                                  DRM_MODE_OBJECT_CONNECTOR, prop_id) == drmmode_crtc->mode_crtc->crtc_id;
}

static Bool
drmmode_crtc_kernel_shows_panel(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint32_t active_prop_id = drmmode_crtc->props[DRMMODE_CRTC_ACTIVE].prop_id;
    int i;

    if (!drmmode_kernel_prop_value(drmmode_crtc->drmmode->fd, drmmode_crtc->mode_crtc->crtc_id,
                                   DRM_MODE_OBJECT_CRTC, active_prop_id))
        return FALSE;

    for (i = 0; i < config->num_output; i++) {
        drmmode_output_private_ptr drmmode_output = config->output[i]->driver_private;

        if (drmmode_output_is_panel(drmmode_output) && drmmode_output_kernel_on_crtc(drmmode_output, crtc))
            return TRUE;
    }
    return FALSE;
}

static int
drmmode_crtc_add_kernel_connectors_off(drmModeAtomicReq *req, xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    int ret = 0, i;

    for (i = 0; i < config->num_output; i++) {
        drmmode_output_private_ptr drmmode_output = config->output[i]->driver_private;

        if (drmmode_output_kernel_on_crtc(drmmode_output, crtc)) {
            ret |= connector_add_prop(req, drmmode_output, DRMMODE_CONNECTOR_CRTC_ID, 0);
            drmmode_output_powered_off(drmmode_output);
        }
    }
    return ret;
}

static int
drmmode_crtc_commit_off_with_connectors(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    int ret;

    if (!req)
        return -ENOMEM;

    ret = drmmode_crtc_add_kernel_connectors_off(req, crtc);
    ret |= crtc_add_prop(req, drmmode_crtc, DRMMODE_CRTC_ACTIVE, 0);
    ret |= crtc_add_prop(req, drmmode_crtc, DRMMODE_CRTC_MODE_ID, 0);
    if (ret == 0)
        ret = drmModeAtomicCommit(ms->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    drmModeAtomicFree(req);
    return ret;
}

static void
drmmode_crtc_turn_off_inherited_panel(xf86CrtcPtr crtc)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);

    if (!ms->drmmode.turn_off_inherited_panels || !ms->atomic_modeset ||
        !drmmode_crtc_kernel_shows_panel(crtc))
        return;

    drmmode_crtc_release_primary(crtc, NULL);
    drmmode_crtc_commit_off_with_connectors(crtc);
}

Bool
drmmode_set_desired_modes(ScrnInfoPtr pScrn, drmmode_ptr drmmode, Bool set_hw,
                          Bool ign_err)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(pScrn);
    Bool success = TRUE;
    int c;

    drmmmode_prepare_modeset(pScrn);

    for (c = 0; set_hw && c < config->num_crtc; c++) {
        if (config->crtc[c]->enabled)
            drmmode_crtc_turn_off_inherited_panel(config->crtc[c]);
    }

    for (c = 0; c < config->num_crtc; c++) {
        xf86CrtcPtr crtc = config->crtc[c];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
        xf86OutputPtr output = NULL;
        int o;

        /* Skip disabled CRTCs */
        if (!crtc->enabled) {
            if (set_hw) {
                drmModeSetCrtc(drmmode->fd, drmmode_crtc->mode_crtc->crtc_id,
                               0, 0, 0, NULL, 0, NULL);
            }
            continue;
        }

        if (config->output[config->compat_output]->crtc == crtc)
            output = config->output[config->compat_output];
        else {
            for (o = 0; o < config->num_output; o++)
                if (config->output[o]->crtc == crtc) {
                    output = config->output[o];
                    break;
                }
        }
        /* paranoia */
        if (!output)
            continue;

        /* Mark that we'll need to re-set the mode for sure */
        memset(&crtc->mode, 0, sizeof(crtc->mode));
        if (!crtc->desiredMode.CrtcHDisplay) {
            DisplayModePtr mode =
                xf86OutputFindClosestMode(output, pScrn->currentMode);

            if (!mode)
                return FALSE;
            crtc->desiredMode = *mode;
            crtc->desiredRotation = RR_Rotate_0;
            crtc->desiredX = 0;
            crtc->desiredY = 0;
        }

        if (set_hw) {
            if (!crtc->funcs->
                set_mode_major(crtc, &crtc->desiredMode, crtc->desiredRotation,
                               crtc->desiredX, crtc->desiredY)) {
                if (!ign_err)
                    return FALSE;
                else {
                    success = FALSE;
                    crtc->enabled = FALSE;
                    xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
                               "Failed to set the desired mode on connector %s\n",
                               output->name);
                }
            }
        } else {
            crtc->mode = crtc->desiredMode;
            crtc->rotation = crtc->desiredRotation;
            crtc->x = crtc->desiredX;
            crtc->y = crtc->desiredY;
            if (!xf86CrtcRotate(crtc))
                return FALSE;
        }
    }

    for (c = 0; set_hw && c < config->num_crtc; c++) {
        if (config->crtc[c]->enabled)
            drmmode_crtc_reset_color(config->crtc[c]);
    }

    /* Validate leases on VT re-entry */
    drmmode_validate_leases(pScrn);

    return success;
}

static void
drmmode_load_palette(ScrnInfoPtr pScrn, int numColors,
                     int *indices, LOCO * colors, VisualPtr pVisual)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    uint16_t lut_r[256], lut_g[256], lut_b[256];
    int index, j, i;
    int c;

    for (c = 0; c < xf86_config->num_crtc; c++) {
        xf86CrtcPtr crtc = xf86_config->crtc[c];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

        for (i = 0; i < 256; i++) {
            lut_r[i] = drmmode_crtc->lut_r[i] << 6;
            lut_g[i] = drmmode_crtc->lut_g[i] << 6;
            lut_b[i] = drmmode_crtc->lut_b[i] << 6;
        }

        switch (pScrn->depth) {
        case 15:
            for (i = 0; i < numColors; i++) {
                index = indices[i];
                for (j = 0; j < 8; j++) {
                    lut_r[index * 8 + j] = colors[index].red << 6;
                    lut_g[index * 8 + j] = colors[index].green << 6;
                    lut_b[index * 8 + j] = colors[index].blue << 6;
                }
            }
            break;
        case 16:
            for (i = 0; i < numColors; i++) {
                index = indices[i];

                if (i <= 31) {
                    for (j = 0; j < 8; j++) {
                        lut_r[index * 8 + j] = colors[index].red << 6;
                        lut_b[index * 8 + j] = colors[index].blue << 6;
                    }
                }

                for (j = 0; j < 4; j++) {
                    lut_g[index * 4 + j] = colors[index].green << 6;
                }
            }
            break;
        default:
            for (i = 0; i < numColors; i++) {
                index = indices[i];
                lut_r[index] = colors[index].red << 6;
                lut_g[index] = colors[index].green << 6;
                lut_b[index] = colors[index].blue << 6;
            }
            break;
        }

        /* Make the change through RandR */
        if (crtc->randr_crtc)
            RRCrtcGammaSet(crtc->randr_crtc, lut_r, lut_g, lut_b);
        else
            crtc->funcs->gamma_set(crtc, lut_r, lut_g, lut_b, 256);
    }
}

static Bool
drmmode_crtc_upgrade_lut(xf86CrtcPtr crtc, int num)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint64_t size;

    if (!drmmode_crtc->use_gamma_lut)
        return TRUE;

    assert(drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].prop_id);

    size = drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value;

    if (size != crtc->gamma_size) {
        ScrnInfoPtr pScrn = crtc->scrn;
        uint16_t *gamma = malloc(3 * size * sizeof(uint16_t));

        if (gamma) {
            free(crtc->gamma_red);

            crtc->gamma_size = size;
            crtc->gamma_red = gamma;
            crtc->gamma_green = gamma + size;
            crtc->gamma_blue = gamma + size * 2;

            xf86DrvMsgVerb(pScrn->scrnIndex, X_INFO, MS_LOGLEVEL_DEBUG,
                           "Gamma ramp set to %lld entries on CRTC %d\n",
                           (long long)size, num);
        } else {
            xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
                       "Failed to allocate memory for %lld gamma ramp entries "
                       "on CRTC %d.\n",
                       (long long)size, num);
            return FALSE;
        }
    }

    return TRUE;
}

Bool
drmmode_setup_colormap(ScreenPtr pScreen, ScrnInfoPtr pScrn)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    int i;

    xf86DrvMsg(pScrn->scrnIndex, X_INFO,
              "Initializing kms color map for depth %d, %d bpc.\n",
              pScrn->depth, pScrn->rgbBits);
    if (!miCreateDefColormap(pScreen))
        return FALSE;

    /* If the GAMMA_LUT property is available, replace the server's default
     * gamma ramps with ones of the appropriate size. */
    for (i = 0; i < xf86_config->num_crtc; i++)
        if (!drmmode_crtc_upgrade_lut(xf86_config->crtc[i], i))
            return FALSE;

    /* Adapt color map size and depth to color depth of screen. */
    if (!xf86HandleColormaps(pScreen, 1 << pScrn->rgbBits, pScrn->rgbBits,
                             drmmode_load_palette, NULL,
                             CMAP_PALETTED_TRUECOLOR |
                             CMAP_RELOAD_ON_MODE_SWITCH))
        return FALSE;
    return TRUE;
}

#define DRM_MODE_LINK_STATUS_GOOD       0
#define DRM_MODE_LINK_STATUS_BAD        1

void
drmmode_update_kms_state(drmmode_ptr drmmode, Bool probe_all,
                         uint32_t probe_connector)
{
    ScrnInfoPtr scrn = drmmode->scrn;
    drmModeResPtr mode_res;
    xf86CrtcConfigPtr  config = XF86_CRTC_CONFIG_PTR(scrn);
    int i, j;
    Bool found = FALSE;
    Bool changed = FALSE;

    /* Try to re-set the mode on all the connectors with a BAD link-state:
     * This may happen if a link degrades and a new modeset is necessary, using
     * different link-training parameters. If the kernel found that the current
     * mode is not achievable anymore, it should have pruned the mode before
     * sending the hotplug event. Try to re-set the currently-set mode to keep
     * the display alive, this will fail if the mode has been pruned.
     * In any case, we will send randr events for the Desktop Environment to
     * deal with it, if it wants to.
     */
    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        drmmode_output_probe(output, probe_all ||
                             drmmode_output->output_id == probe_connector);

        /* Get an updated view of the properties for the current connector and
         * look for the link-status property
         */
        for (j = 0; j < drmmode_output->num_props; j++) {
            drmmode_prop_ptr p = &drmmode_output->props[j];

            if (!strcmp(p->mode_prop->name, "link-status")) {
                if (p->value == DRM_MODE_LINK_STATUS_BAD) {
                    xf86CrtcPtr crtc = output->crtc;
                    if (!crtc)
                        continue;

                    /* the connector got a link failure, re-set the current mode */
                    drmmode_set_mode_major(crtc, &crtc->mode, crtc->rotation,
                                           crtc->x, crtc->y);

                    drmModeConnectorPtr mode_output = drmmode_output->mode_output;
                    if (mode_output) {
                        xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                                   "hotplug event: connector %u's link-state is BAD, "
                                   "tried resetting the current mode. You may be left "
                                   "with a black screen if this fails...\n",
                                   mode_output->connector_id);
                    } else {
                        xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                                   "hotplug event: NULL connector's link-state is BAD, "
                                   "tried resetting the current mode. You may be left "
                                   "with a black screen if this fails...\n");
                    }
                }
                break;
            }
        }
    }

    mode_res = drmModeGetResources(drmmode->fd);
    if (!mode_res)
        goto out;

    if (mode_res->count_crtcs != config->num_crtc) {
        /* this triggers with Zaphod mode where we don't currently support connector hotplug or MST. */
        goto out_free_res;
    }

    /* figure out if we have gotten rid of any connectors
       traverse old output list looking for outputs */
    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output;

        drmmode_output = output->driver_private;
        found = FALSE;
        for (j = 0; j < mode_res->count_connectors; j++) {
            if (mode_res->connectors[j] == drmmode_output->output_id) {
                found = TRUE;
                break;
            }
        }
        if (found)
            continue;

        drmModeFreeConnector(drmmode_output->mode_output);
        drmmode_output->mode_output = NULL;
        drmmode_output->output_id = -1;

        changed = TRUE;
    }

    /* find new output ids we don't have outputs for */
    for (i = 0; i < mode_res->count_connectors; i++) {
        found = FALSE;

        for (j = 0; j < config->num_output; j++) {
            xf86OutputPtr output = config->output[j];
            drmmode_output_private_ptr drmmode_output;

            drmmode_output = output->driver_private;
            if (mode_res->connectors[i] == drmmode_output->output_id) {
                found = TRUE;
                break;
            }
        }
        if (found)
            continue;

        changed = TRUE;
        drmmode_output_init(scrn, drmmode, mode_res, i, TRUE, 0);
    }

    if (changed) {
        RRSetChanged(xf86ScrnToScreen(scrn));
        RRTellChanged(xf86ScrnToScreen(scrn));
    }

out_free_res:

    /* Check to see if a lessee has disappeared */
    drmmode_validate_leases(scrn);

    drmModeFreeResources(mode_res);
out:
    RRGetInfo(xf86ScrnToScreen(scrn), TRUE);
}

#undef DRM_MODE_LINK_STATUS_BAD
#undef DRM_MODE_LINK_STATUS_GOOD

#ifdef CONFIG_UDEV_KMS

static Bool
drmmode_uevent_property_set(struct udev_device *dev, const char *name)
{
    const char *value = udev_device_get_property_value(dev, name);

    return value && !strcmp(value, "1");
}

/* Probing a connector can block for hundreds of milliseconds, so only hotplug
 * events of this device cause a probe, and only of the connector the kernel
 * names when it names one.
 */
static void
drmmode_handle_uevents(int fd, void *closure)
{
    drmmode_ptr drmmode = closure;
    struct udev_device *dev;
    Bool found = FALSE, probe_all = FALSE;
    uint32_t probe_connector = 0;
    struct stat st;

    if (fstat(drmmode->fd, &st))
        st.st_rdev = 0;

    while ((dev = udev_monitor_receive_device(drmmode->uevent_monitor))) {
        if (udev_device_get_devnum(dev) == st.st_rdev) {
            if (drmmode_uevent_property_set(dev, "HOTPLUG")) {
                const char *connector =
                    udev_device_get_property_value(dev, "CONNECTOR");
                uint32_t id = connector ? strtoul(connector, NULL, 10) : 0;

                if (!id || (probe_connector && probe_connector != id))
                    probe_all = TRUE;
                probe_connector = id;
                found = TRUE;
            } else if (drmmode_uevent_property_set(dev, "LEASE")) {
                found = TRUE;
            }
        }
        udev_device_unref(dev);
    }
    if (!found)
        return;

    drmmode_update_kms_state(drmmode, probe_all, probe_connector);
}

#endif

void
drmmode_uevent_init(ScrnInfoPtr scrn, drmmode_ptr drmmode)
{
#ifdef CONFIG_UDEV_KMS
    struct udev *u;
    struct udev_monitor *mon;

    u = udev_new();
    if (!u)
        return;
    mon = udev_monitor_new_from_netlink(u, "udev");
    if (!mon) {
        udev_unref(u);
        return;
    }

    if (udev_monitor_filter_add_match_subsystem_devtype(mon,
                                                        "drm",
                                                        "drm_minor") < 0 ||
        udev_monitor_enable_receiving(mon) < 0) {
        udev_monitor_unref(mon);
        udev_unref(u);
        return;
    }

    drmmode->uevent_handler =
        xf86AddGeneralHandler(udev_monitor_get_fd(mon),
                              drmmode_handle_uevents, drmmode);

    drmmode->uevent_monitor = mon;
#endif
}

void
drmmode_uevent_fini(ScrnInfoPtr scrn, drmmode_ptr drmmode)
{
#ifdef CONFIG_UDEV_KMS
    if (drmmode->uevent_handler) {
        struct udev *u = udev_monitor_get_udev(drmmode->uevent_monitor);

        xf86RemoveGeneralHandler(drmmode->uevent_handler);

        udev_monitor_unref(drmmode->uevent_monitor);
        udev_unref(u);
    }
#endif
}

/* create front and cursor BOs */
Bool
drmmode_create_initial_bos(ScrnInfoPtr pScrn, drmmode_ptr drmmode)
{
    modesettingPtr ms = modesettingPTR(pScrn);
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    int cpp = (ms->drmmode.kbpp + 7) / 8;
    int i;

    if (!drmmode->compositing) {
        if (!drmmode_create_front_bo(drmmode, pScrn->virtualX,
                                     pScrn->virtualY))
            return FALSE;
        pScrn->displayWidth = drmmode_bo_get_pitch(&drmmode->front_bo) / cpp;
    }

    for (i = 0; i < xf86_config->num_crtc; i++) {
        if (!ms_cursor_create_buffers(xf86_config->crtc[i]))
            return FALSE;
    }

    ms_cursor_probe_sizes(xf86_config->crtc[0]);

    xf86DrvMsgVerb(pScrn->scrnIndex, X_INFO, MS_LOGLEVEL_DEBUG,
                   "Supported cursor sizes %dx%d -> %dx%d\n",
                   ms->min_cursor_width, ms->min_cursor_height,
                   ms->max_cursor_width, ms->max_cursor_height);

    return TRUE;
}

void *
drmmode_map_front_bo(drmmode_ptr drmmode)
{
    return drmmode_bo_map(drmmode, &drmmode->front_bo);
}

void *
drmmode_map_secondary_bo(drmmode_ptr drmmode, msPixmapPrivPtr ppriv)
{
    int ret;

    if (ppriv->backing_bo->ptr)
        return ppriv->backing_bo->ptr;

    ret = dumb_bo_map(drmmode->fd, ppriv->backing_bo);
    if (ret)
        return NULL;

    return ppriv->backing_bo->ptr;
}

void
drmmode_free_bos(ScrnInfoPtr pScrn, drmmode_ptr drmmode)
{
    xf86CrtcConfigPtr xf86_config = XF86_CRTC_CONFIG_PTR(pScrn);
    int i;

    if (drmmode->fb_id) {
        drmModeRmFB(drmmode->fd, drmmode->fb_id);
        drmmode->fb_id = 0;
    }

    drmmode_bo_destroy(drmmode, &drmmode->front_bo);

    for (i = 0; i < xf86_config->num_crtc; i++) {
        xf86CrtcPtr crtc = xf86_config->crtc[i];

        ms_cursor_destroy_buffers(crtc);
        drmmode_destroy_tearfree_shadow(crtc);
    }
}

/* ugly workaround to see if we can create 32bpp */
void
drmmode_get_default_bpp(ScrnInfoPtr pScrn, drmmode_ptr drmmode, int *depth,
                        int *bpp)
{
    drmModeResPtr mode_res;
    uint64_t value;
    struct dumb_bo *bo;
    uint32_t fb_id;
    int ret;

    /* 16 is fine */
    ret = drmGetCap(drmmode->fd, DRM_CAP_DUMB_PREFERRED_DEPTH, &value);
    if (!ret && (value == 16 || value == 8)) {
        *depth = value;
        *bpp = value;
        return;
    }

    *depth = 24;
    mode_res = drmModeGetResources(drmmode->fd);
    if (!mode_res)
        return;

    if (mode_res->min_width == 0)
        mode_res->min_width = 1;
    if (mode_res->min_height == 0)
        mode_res->min_height = 1;
    /*create a bo */
    bo = dumb_bo_create(drmmode->fd, mode_res->min_width, mode_res->min_height,
                        32);
    if (!bo) {
        *bpp = 24;
        goto out;
    }

    ret = drmModeAddFB(drmmode->fd, mode_res->min_width, mode_res->min_height,
                       24, 32, bo->pitch, bo->handle, &fb_id);

    if (ret) {
        *bpp = 24;
        dumb_bo_destroy(drmmode->fd, bo);
        goto out;
    }

    drmModeRmFB(drmmode->fd, fb_id);
    *bpp = 32;

    dumb_bo_destroy(drmmode->fd, bo);
 out:
    drmModeFreeResources(mode_res);
    return;
}

void
drmmode_crtc_set_vrr(xf86CrtcPtr crtc, Bool enabled)
{
    ScrnInfoPtr pScrn = crtc->scrn;
    modesettingPtr ms = modesettingPTR(pScrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;

    if (drmmode->vrr_prop_id && drmmode_crtc->vrr.enabled != enabled &&
        drmModeObjectSetProperty(ms->fd,
                                 drmmode_crtc->mode_crtc->crtc_id,
                                 DRM_MODE_OBJECT_CRTC,
                                 drmmode->vrr_prop_id,
                                 enabled) == 0)
        drmmode_crtc->vrr.enabled = enabled;
}

/* A separate commit for VRR blocks or fails while flips are in flight, so a
 * constantly flipping crtc changes it together with a flip.
 */
void
drmmode_crtc_set_vrr_with_next_flip(xf86CrtcPtr crtc, Bool enabled)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (!modesettingPTR(crtc->scrn)->atomic_modeset) {
        drmmode_crtc_set_vrr(crtc, enabled);
        return;
    }

    drmmode_crtc->vrr.pending = drmmode_crtc->drmmode->vrr_prop_id &&
        enabled != drmmode_crtc->vrr.enabled;
    drmmode_crtc->vrr.pending_enabled = enabled;
}

static const enum drmmode_connector_property hdr_connector_props[] = {
    DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA,
    DRMMODE_CONNECTOR_COLORSPACE,
    DRMMODE_CONNECTOR_MAX_BPC,
    DRMMODE_CONNECTOR_CONTENT_TYPE,
};


static int
drmmode_set_prop(int fd, drmModeAtomicReq *req, uint32_t object_id,
                 uint32_t object_type, uint32_t prop_id, uint64_t value)
{
    if (!prop_id)
        return 0;

    if (req)
        return drmModeAtomicAddProperty(req, object_id, prop_id, value) <= 0 ? -1 : 0;

    return drmModeObjectSetProperty(fd, object_id, object_type, prop_id, value);
}

static int
drmmode_output_set_hdr_props(drmModeAtomicReq *req, xf86OutputPtr output,
                             const uint64_t *values)
{
    drmmode_output_private_ptr drmmode_output = output->driver_private;
    int i, ret = 0;

    for (i = 0; i < ARRAY_SIZE(hdr_connector_props); i++) {
        enum drmmode_connector_property prop = hdr_connector_props[i];

        ret |= drmmode_set_prop(drmmode_output->drmmode->fd, req,
                                drmmode_output->output_id,
                                DRM_MODE_OBJECT_CONNECTOR,
                                drmmode_output->props_connector[prop].prop_id,
                                values[prop]);
    }

    return ret;
}

static int
drmmode_crtc_set_color_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                             const drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    int fd = drmmode_crtc->drmmode->fd;
    uint32_t crtc_id = drmmode_crtc->mode_crtc->crtc_id;
    int ret = 0;

    ret |= drmmode_set_prop(fd, req, crtc_id, DRM_MODE_OBJECT_CRTC,
                            drmmode_crtc->props[DRMMODE_CRTC_DEGAMMA_LUT].prop_id,
                            blobs->degamma_lut);
    ret |= drmmode_set_prop(fd, req, crtc_id, DRM_MODE_OBJECT_CRTC,
                            drmmode_crtc->props[DRMMODE_CRTC_CTM].prop_id,
                            blobs->ctm);
    ret |= drmmode_set_prop(fd, req, crtc_id, DRM_MODE_OBJECT_CRTC,
                            drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT].prop_id,
                            blobs->gamma_lut);
    return ret;
}

static void
drmmode_output_save_sdr_props(drmmode_output_private_ptr drmmode_output)
{
    drmmode_ptr drmmode = drmmode_output->drmmode;
    drmModeObjectPropertiesPtr props;
    int i;

    props = drmModeObjectGetProperties(drmmode->fd, drmmode_output->output_id,
                                       DRM_MODE_OBJECT_CONNECTOR);
    if (props) {
        for (i = 0; i < ARRAY_SIZE(hdr_connector_props); i++) {
            enum drmmode_connector_property prop = hdr_connector_props[i];

            drmmode_prop_get_raw_value(&drmmode_output->props_connector[prop],
                                       props, &drmmode_output->sdr_props[prop]);
        }
        drmModeFreeObjectProperties(props);
    }
    drmmode_output_clear_sdr_hdr_signal(drmmode_output);
}

static void
drmmode_output_get_hdr_props(drmmode_output_private_ptr drmmode_output,
                             uint32_t metadata_blob_id, uint64_t *values)
{
    drmmode_prop_info_ptr colorspace =
        &drmmode_output->props_connector[DRMMODE_CONNECTOR_COLORSPACE];
    drmmode_prop_info_ptr content_type =
        &drmmode_output->props_connector[DRMMODE_CONNECTOR_CONTENT_TYPE];
    drmmode_prop_enum_info_ptr bt2020_rgb =
        &colorspace->enum_values[DRMMODE_COLORSPACE_BT2020_RGB];
    drmmode_prop_enum_info_ptr graphics =
        &content_type->enum_values[DRMMODE_CONTENT_TYPE_GRAPHICS];

    memcpy(values, drmmode_output->sdr_props, sizeof(drmmode_output->sdr_props));

    values[DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA] = metadata_blob_id;
    values[DRMMODE_CONNECTOR_MAX_BPC] =
        max(values[DRMMODE_CONNECTOR_MAX_BPC], 10);
    if (bt2020_rgb->valid)
        values[DRMMODE_CONNECTOR_COLORSPACE] = bt2020_rgb->value;
    if (graphics->valid)
        values[DRMMODE_CONNECTOR_CONTENT_TYPE] = graphics->value;
}

static Bool
drmmode_hdr_mode_signals_hdr(enum drmmode_hdr_mode mode)
{
    return mode == DRMMODE_HDR_DESKTOP || mode == DRMMODE_HDR_PASSTHROUGH;
}

const struct drm_color_ctm *
drmmode_crtc_user_ctm(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    int i;

    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc == crtc && drmmode_output->ctm_atom)
            return &drmmode_output->ctm;
    }

    return &ctm_identity;
}

static Bool
drmmode_crtc_create_sdr_color_blobs(xf86CrtcPtr crtc,
                                    drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    const struct drm_color_ctm *ctm = drmmode_crtc_user_ctm(crtc);

    blobs->gamma_lut = drmmode_create_gamma_lut_blob(drmmode, crtc->gamma_red,
                                                     crtc->gamma_green,
                                                     crtc->gamma_blue,
                                                     crtc->gamma_size);
    if (!ctm_is_identity(ctm))
        blobs->ctm = drmmode_create_blob(drmmode, ctm, sizeof(*ctm));

    return blobs->gamma_lut && (blobs->ctm || ctm_is_identity(ctm));
}

static Bool
drmmode_crtc_create_lut_color_blobs(xf86CrtcPtr crtc, enum drmmode_hdr_mode mode,
                                    const struct hdr_output_metadata *metadata,
                                    int sdr_white_level,
                                    drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    const struct drm_color_ctm *user_ctm = drmmode_crtc_user_ctm(crtc);
    ms_hdr_color_rec color = {
        .degamma_size = drmmode_crtc->props[DRMMODE_CRTC_DEGAMMA_LUT_SIZE].value,
        .gamma_size = drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value,
    };

    color.degamma = calloc(color.degamma_size, sizeof(*color.degamma));
    color.gamma = calloc(color.gamma_size, sizeof(*color.gamma));
    if (color.degamma && color.gamma) {
        if (mode == DRMMODE_HDR_DESKTOP)
            ms_hdr_desktop_color(crtc, user_ctm, sdr_white_level, &color);
        else
            ms_hdr_tonemap_color(crtc, user_ctm, metadata, sdr_white_level,
                                 &color);

        blobs->degamma_lut =
            drmmode_create_blob(drmmode, color.degamma,
                                sizeof(*color.degamma) * color.degamma_size);
        blobs->gamma_lut =
            drmmode_create_blob(drmmode, color.gamma,
                                sizeof(*color.gamma) * color.gamma_size);
        blobs->ctm = drmmode_create_blob(drmmode, &color.ctm,
                                         sizeof(color.ctm));
    }
    free(color.degamma);
    free(color.gamma);

    return blobs->degamma_lut && blobs->gamma_lut && blobs->ctm;
}

static uint32_t
drmmode_create_identity_lut_blob(drmmode_ptr drmmode, int size)
{
    struct drm_color_lut *lut;
    uint32_t blob_id;
    int i;

    if (size < 2)
        return 0;

    lut = calloc(size, sizeof(*lut));
    if (!lut)
        return 0;

    for (i = 0; i < size; i++)
        lut[i].red = lut[i].green = lut[i].blue = i * 0xffff / (size - 1);

    blob_id = drmmode_create_blob(drmmode, lut, size * sizeof(*lut));
    free(lut);
    return blob_id;
}

static Bool
drmmode_crtc_fill_identity_color_blobs(xf86CrtcPtr crtc,
                                       drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    drmmode_prop_info_ptr props = drmmode_crtc->props;

    if (!blobs->degamma_lut && props[DRMMODE_CRTC_DEGAMMA_LUT].prop_id)
        blobs->degamma_lut =
            drmmode_create_identity_lut_blob(drmmode,
                                             props[DRMMODE_CRTC_DEGAMMA_LUT_SIZE].value);
    if (!blobs->ctm && props[DRMMODE_CRTC_CTM].prop_id)
        blobs->ctm = drmmode_create_blob(drmmode, &ctm_identity,
                                         sizeof(ctm_identity));
    if (!blobs->gamma_lut && props[DRMMODE_CRTC_GAMMA_LUT].prop_id)
        blobs->gamma_lut =
            drmmode_create_identity_lut_blob(drmmode,
                                             props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value);

    return (blobs->degamma_lut || !props[DRMMODE_CRTC_DEGAMMA_LUT].prop_id) &&
        (blobs->ctm || !props[DRMMODE_CRTC_CTM].prop_id) &&
        (blobs->gamma_lut || !props[DRMMODE_CRTC_GAMMA_LUT].prop_id);
}

/* Without a plane colour pipeline that can do it, PQ content is tone mapped
 * after blending. The gamut can't be mapped there.
 */
static Bool
drmmode_crtc_create_pq_map_color_blobs(xf86CrtcPtr crtc,
                                       const drmmode_hdr_state_rec *state,
                                       drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    int size = drmmode_crtc->props[DRMMODE_CRTC_GAMMA_LUT_SIZE].value;
    struct drm_color_lut *gamma;

    if (!state->pq_map.tone_map || size < 2 ||
        drmmode_primary_plane_color_mode(crtc, state) == DRMMODE_PLANE_COLOR_PQ_MAP)
        return TRUE;

    gamma = calloc(size, sizeof(*gamma));
    if (!gamma)
        return FALSE;

    ms_hdr_pq_map_gamma(&state->pq_map, gamma, size);
    blobs->gamma_lut = drmmode_create_blob(drmmode_crtc->drmmode, gamma,
                                           sizeof(*gamma) * size);
    free(gamma);
    return blobs->gamma_lut != 0;
}

static Bool
drmmode_crtc_create_color_blobs(xf86CrtcPtr crtc,
                                const drmmode_hdr_state_rec *state,
                                drmmode_color_blobs *blobs)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    Bool ret = FALSE;

    *blobs = (drmmode_color_blobs) { 0 };

    switch (state->mode) {
    case DRMMODE_HDR_OFF:
        ret = drmmode_crtc_create_sdr_color_blobs(crtc, blobs);
        break;
    case DRMMODE_HDR_DESKTOP:
    case DRMMODE_HDR_TONEMAP:
        ret = drmmode_crtc_create_lut_color_blobs(crtc, state->mode,
                                                  &state->metadata,
                                                  state->sdr_white_level, blobs);
        break;
    case DRMMODE_HDR_PASSTHROUGH:
        ret = drmmode_crtc_create_pq_map_color_blobs(crtc, state, blobs);
        break;
    }

    if (ret && drmmode_crtc->drmmode->identity_color_tables)
        ret = drmmode_crtc_fill_identity_color_blobs(crtc, blobs);
    return ret;
}

static void
drmmode_destroy_color_blobs(drmmode_ptr drmmode,
                            const drmmode_color_blobs *blobs)
{
    if (blobs->degamma_lut)
        drmModeDestroyPropertyBlob(drmmode->fd, blobs->degamma_lut);
    if (blobs->ctm)
        drmModeDestroyPropertyBlob(drmmode->fd, blobs->ctm);
    if (blobs->gamma_lut)
        drmModeDestroyPropertyBlob(drmmode->fd, blobs->gamma_lut);
}

static int
drmmode_crtc_refresh_plane_degamma(drmModeAtomicReq *req, xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_overlay_plane_rec *overlay = &drmmode_crtc->overlay_plane;
    int ret;

    ret = drmmode_plane_color_refresh_degamma(req, crtc, drmmode_crtc->plane_id,
                                              &drmmode_crtc->plane_color);
    if (overlay->fb_id)
        ret |= drmmode_plane_color_refresh_degamma(req, crtc, overlay->plane_id,
                                                   &overlay->color);
    return ret;
}

static int
drmmode_crtc_add_hdr_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                           const drmmode_hdr_state_rec *state,
                           Bool update_connectors, drmmode_hdr_blobs *blobs)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_ptr drmmode = drmmode_crtc->drmmode;
    const struct hdr_output_metadata *metadata = &state->metadata;
    int i, ret = 0;

    if (drmmode_crtc->use_gamma_lut) {
        if (drmmode_crtc_create_color_blobs(crtc, state, &blobs->color))
            ret |= drmmode_crtc_set_color_props(req, crtc, &blobs->color);
        else
            ret = -1;
        if (req)
            ret |= drmmode_crtc_refresh_plane_degamma(req, crtc);
    }

    if (req && drmmode_plane_color_supported(crtc))
        ret |= drmmode_plane_color_add_props(req, crtc, drmmode_crtc->plane_id,
                                             &drmmode_crtc->plane_color,
                                             drmmode_primary_plane_color_mode(crtc, state),
                                             state, TRUE);
    if (req && drmmode_crtc->overlay_plane.fb_id)
        ret |= overlay_plane_add_color_props(req, crtc, state, TRUE);

    if (update_connectors && drmmode_hdr_mode_signals_hdr(state->mode) &&
        drmModeCreatePropertyBlob(drmmode->fd, metadata, sizeof(*metadata),
                                  &blobs->metadata) != 0)
        ret = -1;

    for (i = 0; update_connectors && ret == 0 && i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;
        uint64_t hdr_props[DRMMODE_CONNECTOR__COUNT];
        const uint64_t *values = drmmode_output->sdr_props;

        if (output->crtc != crtc || drmmode_output->output_id == -1 ||
            !drmmode_output->props_connector[DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA].prop_id)
            continue;

        if (drmmode_hdr_mode_signals_hdr(state->mode)) {
            if (!drmmode_hdr_mode_signals_hdr(drmmode_crtc->hdr.current.mode))
                drmmode_output_save_sdr_props(drmmode_output);
            drmmode_output_get_hdr_props(drmmode_output, blobs->metadata,
                                         hdr_props);
            values = hdr_props;
        }

        ret |= drmmode_output_set_hdr_props(req, output, values);
    }

    return ret;
}

static void
drmmode_destroy_hdr_blobs(drmmode_ptr drmmode, const drmmode_hdr_blobs *blobs)
{
    int err = errno;

    if (blobs->metadata)
        drmModeDestroyPropertyBlob(drmmode->fd, blobs->metadata);
    drmmode_destroy_color_blobs(drmmode, &blobs->color);
    errno = err;
}

static Bool
drmmode_crtc_commit_hdr(xf86CrtcPtr crtc, const drmmode_hdr_state_rec *state,
                        Bool update_connectors)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_blobs blobs = { 0 };
    drmModeAtomicReq *req = NULL;
    int ret;

    if (ms->atomic_modeset) {
        req = drmModeAtomicAlloc();
        if (!req)
            return FALSE;
    }

    ret = drmmode_crtc_add_hdr_props(req, crtc, state, update_connectors,
                                     &blobs);

    if (req) {
        if (ret == 0)
            ret = drmModeAtomicCommit(ms->fd, req,
                                      update_connectors ?
                                      DRM_MODE_ATOMIC_ALLOW_MODESET : 0,
                                      NULL);
        drmModeAtomicFree(req);
    }

    drmmode_destroy_hdr_blobs(drmmode_crtc->drmmode, &blobs);
    if (ret == 0)
        drmmode_crtc_color_committed(crtc);
    return ret == 0;
}

/* The previous DRM master may have left HDR signalling, a colorspace or colour
 * pipelines enabled, and they're otherwise only committed when they change.
 */
static void
drmmode_crtc_reset_color(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (!drmmode_crtc_commit_hdr(crtc, &drmmode_crtc->hdr.current, TRUE))
        xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                   "Failed to reset color management on CRTC %d: %s\n",
                   drmmode_crtc->mode_crtc->crtc_id, strerror(errno));
}

static void
drmmode_crtc_update_color(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    if (!drmmode_crtc_commit_hdr(crtc, &drmmode_crtc->hdr.current, FALSE))
        xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                   "Failed to update color management on CRTC %d: %s\n",
                   drmmode_crtc->mode_crtc->crtc_id, strerror(errno));
}

static Bool
drmmode_crtc_supports_color_conversion(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return !drmmode_crtc->hdr.failed && drmmode_crtc->use_gamma_lut &&
        drmmode_crtc->props[DRMMODE_CRTC_CTM].prop_id &&
        drmmode_crtc->props[DRMMODE_CRTC_DEGAMMA_LUT].prop_id &&
        drmmode_crtc->props[DRMMODE_CRTC_DEGAMMA_LUT_SIZE].value >= 2;
}

Bool
drmmode_crtc_can_convert_sdr_to_pq(xf86CrtcPtr crtc)
{
    return drmmode_plane_color_supported(crtc) ||
        drmmode_crtc_supports_color_conversion(crtc);
}

Bool
drmmode_crtc_hdr_enabled(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    Bool has_output = FALSE;
    int i;

    if (!drmmode_crtc_supports_color_conversion(crtc))
        return FALSE;

    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc != crtc || drmmode_output->output_id == -1)
            continue;

        if (!drmmode_output->hdr.enabled || !drmmode_output->hdr.pq_supported)
            return FALSE;

        has_output = TRUE;
    }

    return has_output;
}

Bool
drmmode_crtc_can_show_pq(xf86CrtcPtr crtc)
{
    return drmmode_crtc_supports_color_conversion(crtc);
}

static drmmode_output_private_ptr
drmmode_crtc_first_output(xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    int i;

    for (i = 0; i < config->num_output; i++) {
        xf86OutputPtr output = config->output[i];
        drmmode_output_private_ptr drmmode_output = output->driver_private;

        if (output->crtc == crtc && drmmode_output->output_id != -1)
            return drmmode_output;
    }
    return NULL;
}

int
drmmode_crtc_sdr_white_level(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_output_private_ptr drmmode_output = drmmode_crtc_first_output(crtc);

    if (drmmode_output && drmmode_output->hdr.sdr_white_level > 0)
        return drmmode_output->hdr.sdr_white_level;
    return drmmode_crtc->drmmode->sdr_white_level_default;
}

static void
drmmode_crtc_display_metadata(xf86CrtcPtr crtc,
                              struct hdr_output_metadata *metadata)
{
    drmmode_output_private_ptr drmmode_output = drmmode_crtc_first_output(crtc);

    if (drmmode_output)
        *metadata = drmmode_output->hdr.display_metadata;
}

int
drmmode_crtc_display_peak(xf86CrtcPtr crtc)
{
    drmmode_output_private_ptr drmmode_output = drmmode_crtc_first_output(crtc);

    return drmmode_output ? drmmode_output->hdr.display_metadata.hdmi_metadata_type1.max_cll : 0;
}

static Bool
drmmode_hdr_state_equal(const drmmode_hdr_state_rec *a,
                        const drmmode_hdr_state_rec *b)
{
    return a->mode == b->mode && a->plane_sdr_to_pq == b->plane_sdr_to_pq &&
        a->sdr_white_level == b->sdr_white_level &&
        memcmp(&a->metadata, &b->metadata, sizeof(a->metadata)) == 0 &&
        memcmp(&a->pq_map, &b->pq_map, sizeof(a->pq_map)) == 0;
}

static Bool
drmmode_hdr_connectors_change(const drmmode_hdr_state_rec *from,
                              const drmmode_hdr_state_rec *to)
{
    Bool signals_hdr = drmmode_hdr_mode_signals_hdr(to->mode);

    return signals_hdr != drmmode_hdr_mode_signals_hdr(from->mode) ||
        (signals_hdr &&
         memcmp(&from->metadata, &to->metadata, sizeof(to->metadata)) != 0);
}

static void
drmmode_crtc_set_current_hdr(xf86CrtcPtr crtc,
                             const drmmode_hdr_state_rec *state)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_state_rec *current = &drmmode_crtc->hdr.current;
    Bool pq = drmmode_hdr_cursor_expects_pq(state);
    Bool cursor_changed = pq != drmmode_hdr_cursor_expects_pq(current) ||
        (pq && state->sdr_white_level != current->sdr_white_level);

    *current = *state;
    ms_cursor_reset_scanout_wait(crtc);
    if (cursor_changed && crtc->scrn->vtSema)
        xf86CursorResetCursor(crtc->scrn->pScreen->is_output_secondary ?
                              crtc->scrn->pScreen->current_primary :
                              crtc->scrn->pScreen);
}

static Bool
drmmode_crtc_commit_hdr_state(xf86CrtcPtr crtc,
                              const drmmode_hdr_state_rec *state)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_rec *hdr = &drmmode_crtc->hdr;

    hdr->has_pending = FALSE;
    if (!drmmode_crtc_commit_hdr(crtc, state,
                                 drmmode_hdr_connectors_change(&hdr->current,
                                                               state))) {
        if (!hdr->failed)
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                       "Failed to change HDR mode on CRTC %d: %s\n",
                       drmmode_crtc->mode_crtc->crtc_id, strerror(errno));
        hdr->failed = TRUE;
        drmmode_crtc->tearfree.scanout.output_mode_dirty = TRUE;
        return FALSE;
    }

    drmmode_crtc_set_current_hdr(crtc, state);
    return TRUE;
}

static Bool
drmmode_crtc_set_hdr_state(xf86CrtcPtr crtc, const drmmode_hdr_state_rec *state,
                           Bool with_next_flip)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_rec *hdr = &drmmode_crtc->hdr;

    if (drmmode_hdr_state_equal(state, &hdr->current)) {
        hdr->has_pending = FALSE;
        return TRUE;
    }

    if (with_next_flip && ms->atomic_modeset &&
        drmmode_hdr_mode_signals_hdr(state->mode) ==
        drmmode_hdr_mode_signals_hdr(hdr->current.mode)) {
        hdr->pending = *state;
        hdr->has_pending = TRUE;
        return TRUE;
    }

    return drmmode_crtc_commit_hdr_state(crtc, state);
}

Bool
drmmode_crtc_has_pending_hdr(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return drmmode_crtc->hdr.has_pending;
}

/* Composed HDR windows are tone mapped by the compositor, each by its own
 * metadata, so only their gamut is mapped here.
 */
Bool
drmmode_crtc_set_scanout_content(xf86CrtcPtr crtc, Bool pq,
                                 const struct hdr_output_metadata *metadata,
                                 Bool composed, Bool with_next_flip)
{
    drmmode_hdr_state_rec state = {
        .mode = DRMMODE_HDR_OFF,
        .sdr_white_level = drmmode_crtc_sdr_white_level(crtc),
    };

    if (drmmode_crtc_hdr_enabled(crtc)) {
        state.plane_sdr_to_pq = !pq && drmmode_plane_color_supported(crtc);
        state.mode = pq || state.plane_sdr_to_pq ?
            DRMMODE_HDR_PASSTHROUGH : DRMMODE_HDR_DESKTOP;
    } else if (pq && drmmode_crtc_supports_color_conversion(crtc))
        state.mode = DRMMODE_HDR_TONEMAP;

    if (drmmode_hdr_mode_signals_hdr(state.mode))
        drmmode_crtc_display_metadata(crtc, &state.metadata);
    else if (metadata && state.mode == DRMMODE_HDR_TONEMAP)
        state.metadata = *metadata;

    if (pq && metadata && state.mode == DRMMODE_HDR_PASSTHROUGH)
        ms_hdr_pq_map_init(&state.pq_map, metadata, &state.metadata, !composed);

    return drmmode_crtc_set_hdr_state(crtc, &state, with_next_flip) &&
        (!pq || state.mode != DRMMODE_HDR_OFF);
}

Bool
drmmode_crtc_overlay_content(xf86CrtcPtr crtc, Bool *pq)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_rec *hdr = &drmmode_crtc->hdr;
    const drmmode_hdr_state_rec *state =
        hdr->has_pending ? &hdr->pending : &hdr->current;

    if (drmmode_crtc->overlay_plane.color.pipeline_prop) {
        *pq = FALSE;
        return TRUE;
    }

    *pq = drmmode_hdr_mode_expects_pq(state->mode);
    return !state->plane_sdr_to_pq;
}

void
drmmode_crtc_disable_hdr(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_hdr_state_rec state = {
        .mode = DRMMODE_HDR_OFF,
        .sdr_white_level = drmmode_crtc->hdr.current.sdr_white_level,
    };

    drmmode_crtc_set_hdr_state(crtc, &state, FALSE);
}

/*
 * We hook the screen's cursor-sprite (swcursor) functions to see if a swcursor
 * is active. When a swcursor is active we disable page-flipping.
 */

static msSpritePrivPtr
msGetSpritePriv(DeviceIntPtr pDev, modesettingPtr ms, ScreenPtr pScreen)
{
    if (!IsFloating(pDev))
        pDev = GetMaster(pDev, MASTER_POINTER);
    return dixLookupScreenPrivate(&(pDev)->devPrivates,
                                  &(ms)->drmmode.spritePrivateKeyRec,
                                  pScreen);
}

static void drmmode_sprite_do_set_cursor(msSpritePrivPtr sprite_priv,
                                         ScrnInfoPtr scrn, int x, int y)
{
    modesettingPtr ms = modesettingPTR(scrn);
    CursorPtr cursor = sprite_priv->cursor;
    Bool sprite_visible = sprite_priv->sprite_visible;

    if (cursor) {
        x -= cursor->bits->xhot;
        y -= cursor->bits->yhot;

        sprite_priv->sprite_visible =
            x < scrn->virtualX && y < scrn->virtualY &&
            (x + cursor->bits->width > 0) &&
            (y + cursor->bits->height > 0);
    } else {
        sprite_priv->sprite_visible = FALSE;
    }

    ms->drmmode.sprites_visible += sprite_priv->sprite_visible - sprite_visible;
}

static void drmmode_sprite_set_cursor(DeviceIntPtr pDev, ScreenPtr pScreen,
                                      CursorPtr pCursor, int x, int y)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);
    msSpritePrivPtr sprite_priv = msGetSpritePriv(pDev, ms, pScreen);

    sprite_priv->cursor = pCursor;
    drmmode_sprite_do_set_cursor(sprite_priv, scrn, x, y);

    if (ms->drmmode.tearfree_enable)
        ms_compositor_set_cursor(scrn, &sprite_priv->sw_cursor, pCursor, x, y);
    else
        ms->SpriteFuncs->SetCursor(pDev, pScreen, pCursor, x, y);
}

static void drmmode_sprite_move_cursor(DeviceIntPtr pDev, ScreenPtr pScreen,
                                       int x, int y)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);
    msSpritePrivPtr sprite_priv = msGetSpritePriv(pDev, ms, pScreen);

    drmmode_sprite_do_set_cursor(sprite_priv, scrn, x, y);

    if (ms->drmmode.tearfree_enable)
        ms_compositor_move_cursor(scrn, &sprite_priv->sw_cursor,
                                  sprite_priv->cursor, x, y);
    else
        ms->SpriteFuncs->MoveCursor(pDev, pScreen, x, y);
}

static Bool drmmode_sprite_realize_realize_cursor(DeviceIntPtr pDev,
                                                  ScreenPtr pScreen,
                                                  CursorPtr pCursor)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);

    return ms->SpriteFuncs->RealizeCursor(pDev, pScreen, pCursor);
}

static Bool drmmode_sprite_realize_unrealize_cursor(DeviceIntPtr pDev,
                                                    ScreenPtr pScreen,
                                                    CursorPtr pCursor)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);

    return ms->SpriteFuncs->UnrealizeCursor(pDev, pScreen, pCursor);
}

static Bool drmmode_sprite_device_cursor_initialize(DeviceIntPtr pDev,
                                                    ScreenPtr pScreen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);

    return ms->SpriteFuncs->DeviceCursorInitialize(pDev, pScreen);
}

static void drmmode_sprite_device_cursor_cleanup(DeviceIntPtr pDev,
                                                 ScreenPtr pScreen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(pScreen);
    modesettingPtr ms = modesettingPTR(scrn);

    if (ms->drmmode.tearfree_enable && pDev->spriteInfo->spriteOwner)
        ms_compositor_set_cursor(scrn, &msGetSpritePriv(pDev, ms, pScreen)->sw_cursor,
                                 NULL, 0, 0);

    ms->SpriteFuncs->DeviceCursorCleanup(pDev, pScreen);
}

miPointerSpriteFuncRec drmmode_sprite_funcs = {
    .RealizeCursor = drmmode_sprite_realize_realize_cursor,
    .UnrealizeCursor = drmmode_sprite_realize_unrealize_cursor,
    .SetCursor = drmmode_sprite_set_cursor,
    .MoveCursor = drmmode_sprite_move_cursor,
    .DeviceCursorInitialize = drmmode_sprite_device_cursor_initialize,
    .DeviceCursorCleanup = drmmode_sprite_device_cursor_cleanup,
};
