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
 *     Dave Airlie <airlied@redhat.com>
 *     Aaron Plattner <aplattner@nvidia.com>
 *
 */
#ifndef DRMMODE_DISPLAY_H
#define DRMMODE_DISPLAY_H

#include "xf86drmMode.h"
#ifdef CONFIG_UDEV_KMS
#include "libudev.h"
#endif

#include "dumb_bo.h"
#include "hdr_map.h"

struct gbm_device;

enum drmmode_plane_property {
    DRMMODE_PLANE_TYPE = 0,
    DRMMODE_PLANE_FB_ID,
    DRMMODE_PLANE_IN_FORMATS,
    DRMMODE_PLANE_CRTC_ID,
    DRMMODE_PLANE_SRC_X,
    DRMMODE_PLANE_SRC_Y,
    DRMMODE_PLANE_SRC_W,
    DRMMODE_PLANE_SRC_H,
    DRMMODE_PLANE_CRTC_X,
    DRMMODE_PLANE_CRTC_Y,
    DRMMODE_PLANE_CRTC_W,
    DRMMODE_PLANE_CRTC_H,
    DRMMODE_PLANE_IN_FENCE_FD,
    DRMMODE_PLANE_PIXEL_BLEND_MODE,
    DRMMODE_PLANE__COUNT
};

enum drmmode_plane_type {
    DRMMODE_PLANE_TYPE_PRIMARY = 0,
    DRMMODE_PLANE_TYPE_CURSOR,
    DRMMODE_PLANE_TYPE_OVERLAY,
    DRMMODE_PLANE_TYPE__COUNT
};

enum drmmode_plane_blend {
    DRMMODE_PLANE_BLEND_PREMULTIPLIED = 0,
    DRMMODE_PLANE_BLEND__COUNT
};

enum drmmode_connector_property {
    DRMMODE_CONNECTOR_CRTC_ID,
    DRMMODE_CONNECTOR_HDR_OUTPUT_METADATA,
    DRMMODE_CONNECTOR_COLORSPACE,
    DRMMODE_CONNECTOR_MAX_BPC,
    DRMMODE_CONNECTOR_CONTENT_TYPE,
    DRMMODE_CONNECTOR__COUNT
};

enum drmmode_colorspace {
    DRMMODE_COLORSPACE_DEFAULT,
    DRMMODE_COLORSPACE_BT2020_RGB,
    DRMMODE_COLORSPACE__COUNT
};

enum drmmode_content_type {
    DRMMODE_CONTENT_TYPE_GRAPHICS,
    DRMMODE_CONTENT_TYPE__COUNT
};

enum drmmode_crtc_property {
    DRMMODE_CRTC_ACTIVE,
    DRMMODE_CRTC_MODE_ID,
    DRMMODE_CRTC_DEGAMMA_LUT,
    DRMMODE_CRTC_DEGAMMA_LUT_SIZE,
    DRMMODE_CRTC_GAMMA_LUT,
    DRMMODE_CRTC_GAMMA_LUT_SIZE,
    DRMMODE_CRTC_CTM,
    DRMMODE_CRTC__COUNT
};

enum drmmode_hdr_mode {
    DRMMODE_HDR_OFF,
    DRMMODE_HDR_DESKTOP,
    DRMMODE_HDR_PASSTHROUGH,
    DRMMODE_HDR_TONEMAP,
};

typedef struct {
    enum drmmode_hdr_mode mode;
    int sdr_white_level;
    struct hdr_output_metadata metadata;
    Bool plane_sdr_to_pq;
    ms_hdr_pq_map_rec pq_map;
} drmmode_hdr_state_rec;

typedef struct {
    drmmode_hdr_state_rec current;
    drmmode_hdr_state_rec pending;
    Bool has_pending;
    Bool failed;
} drmmode_hdr_rec;

typedef struct {
    uint32_t width;
    uint32_t height;
    struct dumb_bo *dumb;
#ifdef HAVE_GBM
    Bool used_modifiers;
    struct gbm_bo *gbm;
#endif
} drmmode_bo;

typedef struct {
    int fd;
    unsigned fb_id;
    drmModeFBPtr mode_fb;
    int cpp;
    int kbpp;
    ScrnInfoPtr scrn;

    struct gbm_device *gbm;

#ifdef CONFIG_UDEV_KMS
    struct udev_monitor *uevent_monitor;
    InputHandlerProc uevent_handler;
#endif
    drmEventContext event_context;
    drmmode_bo front_bo;
    Bool sw_cursor;

    /* Broken-out options. */
    OptionInfoPtr Options;

    Bool glamor;
    Bool shadow_enable;
    Bool shadow_enable2;
    /** Is Option "PageFlip" enabled? */
    Bool pageflip;
    Bool force_24_32;
    void *shadow_fb;
    void *shadow_fb2;

    DevPrivateKeyRec pixmapPrivateKeyRec;
    DevScreenPrivateKeyRec spritePrivateKeyRec;
    DevPrivateKeyRec vrrPrivateKeyRec;
    /* Number of SW cursors currently visible on this screen */
    int sprites_visible;

    Bool reverse_prime_offload_mode;

    Bool is_secondary;

    PixmapPtr fbcon_pixmap;

    Bool dri2_flipping;
    Bool present_flipping;
    Bool flip_bo_import_failed;

    Bool can_async_flip;
    Bool async_flip_secondaries;
    Bool dri2_enable;
    Bool present_enable;
    Bool tearfree_enable;
    Bool compositing;

    uint32_t vrr_prop_id;
    Bool use_ctm;
    Bool identity_color_tables;
    Bool overlay_src_offsets;
    Bool overlay_offscreen;
    Bool turn_off_inherited_panels;
    uint64_t panel_min_off_usec;
    Bool release_primary_for_modeset;
    Bool plane_color_pipeline;

    Bool hdr_default;
    int sdr_white_level_default;

    Bool pending_modeset;
} drmmode_rec, *drmmode_ptr;

typedef struct {
    const char *name;
    Bool valid;
    uint64_t value;
} drmmode_prop_enum_info_rec, *drmmode_prop_enum_info_ptr;

typedef struct {
    const char *name;
    uint32_t prop_id;
    uint64_t value;
    unsigned int num_enum_values;
    drmmode_prop_enum_info_rec *enum_values;
} drmmode_prop_info_rec, *drmmode_prop_info_ptr;

typedef struct {
    drmModeModeInfo mode_info;
    uint32_t blob_id;
    struct xorg_list entry;
} drmmode_mode_rec, *drmmode_mode_ptr;

typedef struct {
    uint32_t format;
    uint32_t num_modifiers;
    uint64_t *modifiers;
} drmmode_format_rec, *drmmode_format_ptr;

typedef struct {
    drmmode_bo bo;
    uint32_t fb_id;
    PixmapPtr px;
    RegionRec dmg;
} drmmode_shadow_fb_rec, *drmmode_shadow_fb_ptr;

typedef struct {
    uint32_t format;
    uint64_t modifier;
    uint32_t pitch;
} drmmode_fb_layout_rec;

typedef struct {
    PixmapPtr pixmap;
    uint64_t image_id;
    uint32_t fb_id;
} drmmode_flip_fb_rec;

typedef struct {
    drmmode_flip_fb_rec fbs[4];
    int next;
} drmmode_flip_fb_cache_rec;

typedef struct {
    WindowPtr window;
    PixmapPtr pixmap;
    PixmapPtr failed_pixmap;
    uint32_t fb_id;
    uint32_t flip_fb_id;
    uint64_t flip_target;
    drmmode_flip_fb_cache_rec fb_cache;
    Bool async;
    Bool covered;
    WindowPtr output_mode_window;
    Bool output_mode_dirty;
} drmmode_scanout_rec;

typedef struct {
    PixmapPtr intermediate;
    Bool pq;
    int sdr_white_level;
} drmmode_composition_rec;

typedef struct {
    uint64_t usec;
    uint64_t until;
} drmmode_compose_hold_rec;

typedef struct {
    uint64_t usec;
    drmmode_compose_hold_rec hold;
} drmmode_compose_timing_rec;

typedef struct {
    int fd;
    uint64_t at;
} drmmode_timer_rec;

typedef enum {
    DRMMODE_OVERLAY_NONE,
    DRMMODE_OVERLAY_MOVING,
    DRMMODE_OVERLAY_PRESENTED,
} drmmode_overlay_owner;

#define DRMMODE_TEARFREE_BUFFERS 3

typedef struct {
    xf86CrtcPtr crtc;
    uint32_t seq;
    uint64_t target_msc;
    uint64_t start;
    int fence_fd;
    Bool committed;
    drmmode_overlay_owner overlay_owner;
} drmmode_tearfree_frame_rec, *drmmode_tearfree_frame_ptr;

typedef struct {
    drmmode_tearfree_frame_rec frame[DRMMODE_TEARFREE_BUFFERS];
    uint32_t order[DRMMODE_TEARFREE_BUFFERS - 1];
    int count;
} drmmode_tearfree_frames_rec;

typedef struct {
    uint32_t id;
    uint32_t bypass_prop;
} drmmode_colorop_rec, *drmmode_colorop_ptr;

typedef struct {
    int index;
    uint32_t value_prop;
    uint64_t curve;
    uint64_t size;
} drmmode_colorop_use_rec, *drmmode_colorop_use_ptr;

typedef struct {
    uint32_t prop;
    uint64_t default_value;
    uint64_t linear_value;
} drmmode_plane_degamma_tf_rec, *drmmode_plane_degamma_tf_ptr;

typedef struct {
    uint32_t blob;
    uint64_t matrix[12];
} drmmode_plane_ctm_rec;

typedef struct {
    drmmode_colorop_use_rec eotf;
    drmmode_colorop_use_rec multiplier;
    drmmode_colorop_use_rec matrix;
    drmmode_colorop_use_rec inverse_eotf;
    drmmode_plane_ctm_rec ctm;
} drmmode_plane_sdr_to_pq_rec;

typedef struct {
    drmmode_colorop_use_rec shaper;
    drmmode_colorop_use_rec lut3d;
    uint32_t shaper_blob;
    uint32_t lut3d_blob;
    ms_hdr_pq_map_rec map;
} drmmode_plane_pq_map_rec;

typedef enum {
    DRMMODE_PLANE_COLOR_BYPASS,
    DRMMODE_PLANE_COLOR_SDR_TO_PQ,
    DRMMODE_PLANE_COLOR_PQ_MAP,
} drmmode_plane_color_mode;

typedef struct {
    uint32_t pipeline_prop;
    uint64_t pipeline;
    int num_ops;
    drmmode_colorop_rec ops[16];
    drmmode_plane_sdr_to_pq_rec sdr_to_pq;
    drmmode_plane_pq_map_rec pq_map;
    drmmode_plane_degamma_tf_rec degamma_tf;
} drmmode_plane_color_rec, *drmmode_plane_color_ptr;

typedef struct {
    drmmode_shadow_fb_rec buf[DRMMODE_TEARFREE_BUFFERS];
    drmmode_tearfree_frames_rec frames;
    drmmode_composition_rec composition;
    drmmode_scanout_rec scanout;
    struct xorg_list dri_flip_list;
    struct xorg_list plane_flip_list;
    uint32_t dri_vblank_seq;
    uint32_t front_idx;
    uint32_t flip_seq;
    drmmode_compose_timing_rec compose;
    drmmode_timer_rec deadline;
} drmmode_tearfree_rec, *drmmode_tearfree_ptr;

typedef struct {
    PixmapPtr source;
    PixmapPtr imported;
} drmmode_prime_import_rec;

typedef struct {
    WindowPtr window;
    PixmapPtr pixmap;
    PixmapPtr source;
    Bool scanout_source;
    Bool partial;
    BoxRec rect;
    Bool covered;
    BoxRec cover_box;
    Bool pq;
    Bool has_metadata;
    struct hdr_output_metadata metadata;
    drmmode_prime_import_rec imports[4];
} drmmode_prime_direct_rec;

typedef struct {
    PixmapPtr pixmap;
    uint32_t fb_id;
} drmmode_prime_fb_rec;

typedef struct {
    drmmode_prime_fb_rec pending;
    drmmode_prime_fb_rec front;
} drmmode_prime_direct_fbs_rec;

typedef struct {
    PixmapPtr cover;
    PixmapPtr cover_sdr;
    PixmapPtr import;
    int dmabuf_fd;
} drmmode_prime_overlay_rec;

typedef struct {
    int fd;
    uint64_t at;
    uint64_t vblank;
    uint64_t msc;
    Bool on_time;
} drmmode_prime_deadline_rec;

typedef struct {
    uint32_t seq;
    uint32_t fb_id;
    int buf_idx;
    int fence_fd;
    Bool watching_fence;
    Bool reads_client;
    Bool ticked;
    uint64_t compose_start;
} drmmode_prime_content_rec;

typedef struct {
    drmmode_prime_content_rec content[2];
    int count;
} drmmode_prime_queue_rec;

typedef struct {
    Bool active;
    uint64_t last_late;
} drmmode_prime_triple_rec;

typedef struct {
    uint32_t seq;
    int buf_idx;
    drmmode_prime_fb_rec fb;
    Bool overlay;
    Bool cursor;
} drmmode_prime_flight_rec;

typedef struct {
    drmmode_prime_queue_rec queue;
    drmmode_prime_flight_rec flight;
    uint64_t last_target;
    uint64_t extra_margin;
    drmmode_prime_deadline_rec deadline;
    uint32_t tick_seq;
    uint64_t compose_start;
    drmmode_prime_triple_rec triple;
} drmmode_prime_commit_rec;

typedef struct {
    int count;
    uint64_t until;
} drmmode_prime_presenters_rec;

typedef struct {
    PixmapPtr pixmap;
    uint32_t seq;
    int fence_fd;
} drmmode_prime_source_wait_rec;

typedef struct {
    Bool pq;
    Bool composed;
    Bool has_metadata;
    struct hdr_output_metadata metadata;
    Bool reads_client;
    Bool ticked;
    uint64_t compose_start;
} drmmode_prime_frame_rec;

typedef struct {
    Bool pending;
    uint32_t seq;
    int buf_idx;
    PixmapPtr staging;
    drmmode_prime_frame_rec frame;
} drmmode_prime_copy_rec;

typedef struct {
    PixmapPtr pixmap;
    uint32_t seq;
} drmmode_prime_copy_wait_rec;

typedef struct {
    Bool copy_pending;
    int copy_fence_fd;
} drmmode_prime_staging_rec;

typedef struct {
    drmmode_shadow_fb_rec buf[3];
    uint32_t back_idx;
    uint32_t front_idx;
    drmmode_prime_staging_rec staging[2];
    int staging_idx;
    drmmode_composition_rec composition;
    Bool composition_has_metadata;
    struct hdr_output_metadata composition_metadata;
    drmmode_prime_direct_rec direct;
    drmmode_prime_direct_fbs_rec direct_fbs;
    drmmode_prime_overlay_rec overlay;
    drmmode_prime_source_wait_rec source_wait;
    drmmode_prime_copy_rec copy;
    drmmode_prime_copy_wait_rec copy_wait;
    drmmode_prime_commit_rec commit;
    drmmode_prime_presenters_rec presenters;
    Bool kick;
} drmmode_prime_scanout_rec;

typedef struct {
    drmmode_shadow_fb_rec buf[2];
    uint32_t back_idx;
    Bool pending;
    PixmapPtr cover_sdr;
} drmmode_overlay_buffers_rec;

typedef struct {
    WindowPtr window;
    RegionRec region;
    uint64_t serial;
    Bool pq;
} drmmode_overlay_cover_rec;

typedef struct {
    BoxRec box;
    int src_x;
    int src_y;
} drmmode_overlay_position_rec;

typedef struct {
    WindowPtr window;
    uint64_t serial;
    int buffer;
    int fence_fd;
    Bool pq;
    drmmode_overlay_position_rec position;
} drmmode_overlay_moving_rec;

typedef struct {
    XID window_id;
    uint32_t flips;
    uint64_t first_flip;
    uint64_t last_flip;
} drmmode_overlay_flip_rate_rec;

typedef struct {
    uint32_t pending;
    uint32_t shown;
    uint32_t retired;
    uint32_t flight_seq;
    PixmapPtr pixmap;
    XID pixmap_id;
} drmmode_overlay_fbs_rec;

typedef struct {
    XID window_id;
    uint64_t since;
} drmmode_overlay_realloc_rec;

typedef struct {
    XID window_id;
    uint64_t until;
} drmmode_overlay_recent_rec;

typedef struct {
    WindowPtr window;
    XID rejected_id;
    drmmode_overlay_flip_rate_rec rate;
    drmmode_overlay_realloc_rec realloc;
    drmmode_overlay_recent_rec recent;
    drmmode_overlay_fbs_rec fbs;
    drmmode_overlay_position_rec position;
} drmmode_overlay_presented_rec;

typedef struct {
    uint32_t plane_id;
    uint32_t fb_id;
    uint32_t next_fb_id;
    int next_fence_fd;
    drmmode_overlay_position_rec position;
    drmmode_overlay_position_rec next_position;
    drmmode_overlay_owner queued_owner;
    drmmode_overlay_owner shown_owner;
    drmmode_plane_color_rec color;
    drmmode_overlay_buffers_rec buffers;
    drmmode_overlay_cover_rec cover;
    drmmode_overlay_moving_rec moving;
    drmmode_overlay_presented_rec presented;
} drmmode_overlay_plane_rec;

typedef struct {
    uint32_t seq;
    uint64_t start;
    uint64_t returned;
    uint64_t target;
} drmmode_vblank_emul_flip_rec;

typedef struct {
    int count;
    uint64_t earliest;
} drmmode_vblank_emul_relock_rec;

typedef struct {
    uint64_t base_ust;
    uint64_t base_msc;
    uint64_t period_ns;
    OsTimerPtr timer;
    drmmode_vblank_emul_flip_rec flip;
    drmmode_vblank_emul_relock_rec relock;
} drmmode_vblank_emul_rec;

typedef struct {
    OsTimerPtr timer;
    Bool armed;
} drmmode_vblank_watchdog_rec;

typedef struct {
    Bool enabled;
    Bool pending;
    Bool pending_enabled;
} drmmode_crtc_vrr_rec;

typedef struct {
    struct dumb_bo *bo;
    uint32_t fb_id;
    int width, height;
} drmmode_cursor_buffer_rec;

typedef struct {
    int x, y;
} drmmode_cursor_position_rec;

typedef struct {
    Bool needed;
    int fence_fd;
} drmmode_cursor_scanout_wait_rec;

typedef struct {
    uint32_t id;
    int shown;
    int flight;
    uint32_t flight_seq;
    Bool flight_alone;
    uint64_t flight_start;
    drmmode_cursor_scanout_wait_rec scanout_wait;
} drmmode_cursor_plane_rec;

typedef struct {
    drmmode_cursor_buffer_rec buf[3];
    int image;
    int width, height;
    int x, y;
    Bool up;
    drmmode_cursor_plane_rec plane;
    Bool moved;
} drmmode_cursor_rec;

typedef struct {
    uint16_t *ramp;
    int size;
} drmmode_gamma_ramp_rec;

typedef struct {
    drmmode_ptr drmmode;
    drmModeCrtcPtr mode_crtc;
    uint32_t vblank_pipe;
    int dpms_mode;
    drmmode_cursor_rec cursor;
    uint16_t lut_r[256], lut_g[256], lut_b[256];

    drmmode_prop_info_rec props[DRMMODE_CRTC__COUNT];
    drmmode_prop_info_rec props_plane[DRMMODE_PLANE__COUNT];
    uint32_t plane_id;
    drmmode_overlay_plane_rec overlay_plane;
    drmmode_plane_color_rec plane_color;
    drmmode_mode_ptr current_mode;
    uint32_t num_formats;
    drmmode_format_rec *formats;

    drmmode_bo rotate_bo;
    unsigned rotate_fb_id;
    drmmode_tearfree_rec tearfree;

    PixmapPtr prime_pixmap;
    PixmapPtr prime_pixmap_back;
    unsigned prime_pixmap_x;
    drmmode_prime_scanout_rec prime_scanout;

    int src_x, src_y;
    drmmode_fb_layout_rec scanout_layout;
    uint32_t async_flip_seq;
    uint32_t flip_event_seq;

    /**
     * @{ MSC (vblank count) handling for the PRESENT extension.
     *
     * The kernel's vblank counters are 32 bits and apparently full of
     * lies, and we need to give a reliable 64-bit msc for GL, so we
     * have to track and convert to a userland-tracked 64-bit msc.
     */
    uint32_t msc_prev;
    uint64_t msc_high;
    /** @} */

    uint64_t next_msc;
    drmmode_vblank_emul_rec vblank_emul;
    drmmode_vblank_watchdog_rec vblank_watchdog;

    Bool need_modeset;
    struct xorg_list mode_list;

    Bool enable_flipping;
    Bool flipping_active;

    drmmode_crtc_vrr_rec vrr;
    Bool use_gamma_lut;
    drmmode_gamma_ramp_rec applied_gamma;

    drmmode_hdr_rec hdr;
} drmmode_crtc_private_rec, *drmmode_crtc_private_ptr;

typedef struct {
    drmModePropertyPtr mode_prop;
    uint64_t value;
    int num_atoms;              /* if range prop, num_atoms == 1; if enum prop, num_atoms == num_enums + 1 */
    Atom *atoms;
} drmmode_prop_rec, *drmmode_prop_ptr;

typedef struct {
    Bool pq_supported;
    struct hdr_output_metadata display_metadata;
    Bool enabled;
    int sdr_white_level;
    Atom atom;
    Atom capable_atom;
    Atom sdr_white_level_atom;
    Atom metadata_atom;
} drmmode_output_hdr_rec;

typedef struct {
    drmmode_ptr drmmode;
    int output_id;
    drmModeConnectorPtr mode_output;
    drmModeEncoderPtr *mode_encoders;
    drmModePropertyBlobPtr edid_blob;
    drmModePropertyBlobPtr tile_blob;
    int dpms_enum_id;
    int dpms;
    int num_props;
    drmmode_prop_ptr props;
    drmmode_prop_info_rec props_connector[DRMMODE_CONNECTOR__COUNT];
    uint64_t sdr_props[DRMMODE_CONNECTOR__COUNT];
    int enc_mask;
    int enc_clone_mask;
    xf86CrtcPtr current_crtc;
    uint64_t panel_off_at;
    Atom ctm_atom;
    struct drm_color_ctm ctm;
    Bool vrr_capable;
    drmmode_output_hdr_rec hdr;
} drmmode_output_private_rec, *drmmode_output_private_ptr;

typedef struct {
    uint32_t    lessee_id;
} drmmode_lease_private_rec, *drmmode_lease_private_ptr;

typedef struct _msPixmapPriv {
    uint32_t fb_id;
    struct dumb_bo *backing_bo; /* if this pixmap is backed by a dumb bo */

    DamagePtr secondary_damage;

    /** Sink fields for flipping shared pixmaps */
    int flip_seq; /* seq of current page flip event handler */
    Bool wait_for_damage; /* if we have requested damage notification from source */

    /** Source fields for flipping shared pixmaps */
    Bool defer_dirty_update; /* if we want to manually update */
    PixmapDirtyUpdatePtr dirty; /* cached dirty ent to avoid searching list */
    RegionRec painted; /* painted since the sink last copied the pixmap */
    DrawablePtr secondary_src; /* if we exported shared pixmap, dirty tracking src */
    Bool notify_on_damage; /* if sink has requested damage notification */
    int dmabuf_fd;
} msPixmapPrivRec, *msPixmapPrivPtr;

#define msGetPixmapPriv(drmmode, p) ((msPixmapPrivPtr)dixGetPrivateAddr(&(p)->devPrivates, &(drmmode)->pixmapPrivateKeyRec))

typedef struct {
    struct xorg_list entry;
    Bool listed;
    PicturePtr picture;
    BoxRec box;
} ms_sw_cursor_rec, *ms_sw_cursor_ptr;

typedef struct _msSpritePriv {
    CursorPtr cursor;
    Bool sprite_visible;
    ms_sw_cursor_rec sw_cursor;
} msSpritePrivRec, *msSpritePrivPtr;

extern miPointerSpriteFuncRec drmmode_sprite_funcs;

Bool drmmode_is_format_supported(ScrnInfoPtr scrn, uint32_t format,
                                 uint64_t modifier);
int drmmode_bo_import(drmmode_ptr drmmode, drmmode_bo *bo,
                      uint32_t *fb_id);
int drmmode_bo_destroy(drmmode_ptr drmmode, drmmode_bo *bo);
uint32_t drmmode_bo_get_pitch(drmmode_bo *bo);
uint32_t drmmode_bo_get_handle(drmmode_bo *bo);
Bool drmmode_glamor_handle_new_screen_pixmap(drmmode_ptr drmmode);
void *drmmode_map_secondary_bo(drmmode_ptr drmmode, msPixmapPrivPtr ppriv);
Bool drmmode_SetSlaveBO(PixmapPtr ppix,
                        drmmode_ptr drmmode,
                        int fd_handle, int pitch, int size);

Bool drmmode_EnableSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode,
                                        PixmapPtr front, PixmapPtr back);
Bool drmmode_SharedPixmapPresentOnVBlank(PixmapPtr frontTarget, xf86CrtcPtr crtc,
                                         drmmode_ptr drmmode);
Bool drmmode_SharedPixmapFlip(PixmapPtr frontTarget, xf86CrtcPtr crtc,
                              drmmode_ptr drmmode);
Bool drmmode_SharedPixmapPresentNow(PixmapPtr ppix, xf86CrtcPtr crtc,
                                    drmmode_ptr drmmode);
void drmmode_DisableSharedPixmapFlipping(xf86CrtcPtr crtc, drmmode_ptr drmmode);
Bool drmmode_prime_output_supports_hdr(RROutputPtr randr_output);
Bool drmmode_driver_is(int fd, const char *name);
int drmmode_bo_import_alpha(drmmode_ptr drmmode, drmmode_bo *bo,
                            uint32_t *fb_id);
void drmmode_plane_color_init(xf86CrtcPtr crtc, uint32_t plane_id,
                              drmmode_plane_color_ptr color);
Bool drmmode_plane_color_supported(xf86CrtcPtr crtc);
void drmmode_plane_color_fini(xf86CrtcPtr crtc, drmmode_plane_color_ptr color);
Bool drmmode_plane_color_maps_pq(const drmmode_plane_color_rec *color,
                                 const ms_hdr_pq_map_rec *map);
int drmmode_plane_color_add_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                                  uint32_t plane_id, drmmode_plane_color_ptr color,
                                  drmmode_plane_color_mode mode,
                                  const drmmode_hdr_state_rec *state, Bool reprogram);
int drmmode_plane_color_refresh_degamma(drmModeAtomicReq *req,
                                        xf86CrtcPtr crtc, uint32_t plane_id,
                                        const drmmode_plane_color_rec *color);
Bool drmmode_crtc_overlay_content(xf86CrtcPtr crtc, Bool *pq);
PixmapPtr drmmode_shadow_fb_create(xf86CrtcPtr crtc, void *data, int width,
                                   int height, int depth, drmmode_bo *bo,
                                   uint32_t *fb_id);
void drmmode_shadow_fb_destroy(xf86CrtcPtr crtc, PixmapPtr pixmap,
                               void *data, drmmode_bo *bo, uint32_t *fb_id);
void drmmode_clear_pixmap(PixmapPtr pixmap);
Bool drmmode_crtc_can_fence_flip(xf86CrtcPtr crtc);

extern Bool drmmode_pre_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode, int cpp);
extern Bool drmmode_init(ScrnInfoPtr pScrn, drmmode_ptr drmmode);
void drmmode_adjust_frame(ScrnInfoPtr pScrn, drmmode_ptr drmmode, int x, int y);
extern Bool drmmode_set_desired_modes(ScrnInfoPtr pScrn, drmmode_ptr drmmode,
                                      Bool set_hw, Bool ign_err);
extern Bool drmmode_setup_colormap(ScreenPtr pScreen, ScrnInfoPtr pScrn);

extern void drmmode_update_kms_state(drmmode_ptr drmmode, Bool probe_all,
                                     uint32_t probe_connector);
extern void drmmode_uevent_init(ScrnInfoPtr scrn, drmmode_ptr drmmode);
extern void drmmode_uevent_fini(ScrnInfoPtr scrn, drmmode_ptr drmmode);

Bool drmmode_create_initial_bos(ScrnInfoPtr pScrn, drmmode_ptr drmmode);
void *drmmode_map_front_bo(drmmode_ptr drmmode);
Bool drmmode_overlay_test(xf86CrtcPtr crtc);
int drmmode_overlay_add_moved_props(drmModeAtomicReq *req, xf86CrtcPtr crtc,
                                    uint32_t fb_id,
                                    const drmmode_overlay_position_rec *position);
int drmmode_plane_add_prop(drmModeAtomicReq *req,
                           drmmode_crtc_private_ptr drmmode_crtc,
                           uint32_t plane_id, enum drmmode_plane_property prop,
                           uint64_t val);
Bool drmmode_hdr_cursor_expects_pq(const drmmode_hdr_state_rec *state);
void drmmode_free_bos(ScrnInfoPtr pScrn, drmmode_ptr drmmode);
void drmmode_get_default_bpp(ScrnInfoPtr pScrn, drmmode_ptr drmmmode,
                             int *depth, int *bpp);

void drmmode_copy_fb(ScrnInfoPtr pScrn, drmmode_ptr drmmode);
void drmmode_compose_damage(xf86CrtcPtr crtc, PixmapPtr dst, RegionPtr damage,
                            Bool empty);
int drmmode_compose_damage_fenced(xf86CrtcPtr crtc, PixmapPtr dst,
                                  RegionPtr damage);

int drmmode_crtc_flip(xf86CrtcPtr crtc, uint32_t fb_id, int x, int y,
                      uint32_t flags, int in_fence_fd, void *data);

Bool drmmode_crtc_get_fb_id(xf86CrtcPtr crtc, uint32_t *fb_id, int *x, int *y);

void drmmode_set_dpms(ScrnInfoPtr scrn, int PowerManagementMode, int flags);
void drmmode_crtc_set_vrr(xf86CrtcPtr crtc, Bool enabled);
void drmmode_crtc_set_vrr_with_next_flip(xf86CrtcPtr crtc, Bool enabled);
void drmmode_forget_applied_gamma(ScrnInfoPtr scrn);
drmmode_shadow_fb_ptr drmmode_prime_front_buffer(drmmode_prime_scanout_rec *prime_scanout);
void drmmode_reset_vrr(ScrnInfoPtr scrn);
Bool drmmode_crtc_set_scanout_content(xf86CrtcPtr crtc, Bool pq,
                                      const struct hdr_output_metadata *metadata,
                                      Bool composed, Bool with_next_flip);
Bool drmmode_crtc_has_pending_hdr(xf86CrtcPtr crtc);
void drmmode_crtc_disable_hdr(xf86CrtcPtr crtc);
Bool drmmode_crtc_can_convert_sdr_to_pq(xf86CrtcPtr crtc);
void drmmode_close_fb(int fd, uint32_t fb_id);
void drmmode_release_primaries(ScrnInfoPtr scrn);
Bool drmmode_crtc_hdr_enabled(xf86CrtcPtr crtc);
Bool drmmode_crtc_can_show_pq(xf86CrtcPtr crtc);
int drmmode_crtc_sdr_white_level(xf86CrtcPtr crtc);
int drmmode_crtc_display_peak(xf86CrtcPtr crtc);
const struct drm_color_ctm *drmmode_crtc_user_ctm(xf86CrtcPtr crtc);

#endif
