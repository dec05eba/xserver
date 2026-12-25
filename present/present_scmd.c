/*
 * Copyright © 2013 Keith Packard
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation, and
 * that the name of the copyright holders not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.  The copyright holders make no representations
 * about the suitability of this software for any purpose.  It is provided "as
 * is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
 * OF THIS SOFTWARE.
 */
#include <dix-config.h>

#include "present_priv.h"
#include <misync.h>
#include <misyncstr.h>
#ifdef COMPOSITE
#include "compositeext.h"
#endif

/*
 * Screen flip mode
 *
 * Provides the default mode for drivers, that do not
 * support flips and the full screen flip mode.
 *
 */

static uint64_t present_scmd_event_id;

static struct xorg_list present_exec_queue;
static struct xorg_list present_flip_queue;

static void
present_execute(present_vblank_ptr vblank, uint64_t ust, uint64_t crtc_msc);

static Bool
present_window_flips(ScreenPtr screen)
{
#ifdef COMPOSITE
    return CompositeServerActive(screen);
#else
    return FALSE;
#endif
}

static WindowPtr
present_flip_pixmap_window(WindowPtr window)
{
    while (window->parent && window->redirectDraw == RedirectDrawNone)
        window = window->parent;
    return window->parent ? window : NULL;
}

static present_flip_slot_ptr
present_get_flip_slot(present_screen_priv_ptr screen_priv,
                      WindowPtr pixmap_window)
{
    present_flip_slot_ptr slot;

    if (!screen_priv)
        return NULL;
    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
        if (slot->pixmap_window == pixmap_window &&
            slot->window_flip == (pixmap_window != NULL))
            return slot;
    }
    return NULL;
}

static Bool
present_flip_slot_key(WindowPtr window, WindowPtr *pixmap_window)
{
    *pixmap_window = NULL;
    if (!present_window_flips(window->drawable.pScreen))
        return TRUE;

    *pixmap_window = present_flip_pixmap_window(window);
    return *pixmap_window != NULL;
}

static present_flip_slot_ptr
present_get_window_flip_slot(present_screen_priv_ptr screen_priv,
                             WindowPtr window)
{
    WindowPtr pixmap_window;

    if (!present_flip_slot_key(window, &pixmap_window))
        return NULL;
    return present_get_flip_slot(screen_priv, pixmap_window);
}

static present_flip_slot_ptr
present_create_window_flip_slot(present_screen_priv_ptr screen_priv,
                                WindowPtr window)
{
    present_flip_slot_ptr slot;
    WindowPtr pixmap_window;

    if (!present_flip_slot_key(window, &pixmap_window))
        return NULL;

    slot = present_get_flip_slot(screen_priv, pixmap_window);
    if (slot)
        return slot;

    slot = calloc(1, sizeof(*slot));
    if (!slot)
        return NULL;
    slot->pixmap_window = pixmap_window;
    slot->window_flip = pixmap_window != NULL;
    xorg_list_add(&slot->entry, &screen_priv->flip_slots);
    return slot;
}

static void
present_maybe_free_flip_slot(present_flip_slot_ptr slot)
{
    if (slot->pending_flips || slot->flip_pixmap || slot->unflip_event_id ||
        slot->window_pixmap)
        return;
    xorg_list_del(&slot->entry);
    free(slot);
}

static Bool
present_slot_pixmap_pending(present_flip_slot_ptr slot, PixmapPtr pixmap)
{
    present_vblank_ptr vblank;

    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        if (vblank->flip_slot == slot && !vblank->queued &&
            vblank->pixmap == pixmap)
            return TRUE;
    }
    return FALSE;
}

static Bool
present_pixmap_is_flipping(present_screen_priv_ptr screen_priv,
                           PixmapPtr pixmap)
{
    present_flip_slot_ptr slot;

    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
        if (slot->flip_pixmap == pixmap)
            return TRUE;
        if (slot->pending_flips && present_slot_pixmap_pending(slot, pixmap))
            return TRUE;
    }
    return FALSE;
}

static Bool
present_window_matches_pixmap_window(WindowPtr window, WindowPtr pixmap_window)
{
    return !wBorderWidth(pixmap_window) &&
        window->drawable.x == pixmap_window->drawable.x &&
        window->drawable.y == pixmap_window->drawable.y &&
        window->drawable.width == pixmap_window->drawable.width &&
        window->drawable.height == pixmap_window->drawable.height &&
        RegionEqual(&window->clipList, &window->winSize);
}

static Bool
present_window_covers_crtc(WindowPtr window)
{
    rrScrPrivPtr pScrPriv;
    int i;

    if (!dixPrivateKeyRegistered(rrPrivKey))
        return FALSE;

    pScrPriv = rrGetScrPriv(window->drawable.pScreen);
    if (!pScrPriv)
        return FALSE;

    for (i = 0; i < pScrPriv->numCrtcs; i++) {
        RRCrtcPtr crtc = pScrPriv->crtcs[i];

        if (crtc->mode &&
            window->drawable.x == crtc->x && window->drawable.y == crtc->y &&
            window->drawable.width == crtc->mode->mode.width &&
            window->drawable.height == crtc->mode->mode.height)
            return TRUE;
    }
    return FALSE;
}

static Bool
present_can_flip_pixmap_window(present_screen_priv_ptr screen_priv,
                               WindowPtr window)
{
    WindowPtr pixmap_window = present_flip_pixmap_window(window);

    return pixmap_window &&
        screen_priv->info->version >= 2 && screen_priv->info->window_flip &&
        CompositeIsServerRedirected(pixmap_window) &&
        present_window_matches_pixmap_window(window, pixmap_window);
}

static Bool
present_valid_covers(RegionPtr valid, int width, int height)
{
    BoxRec box = { .x1 = 0, .y1 = 0, .x2 = width, .y2 = height };
    RegionRec region;
    Bool equal;

    RegionInit(&region, &box, 1);
    equal = RegionEqual(valid, &region);
    RegionUninit(&region);
    return equal;
}

static Bool
present_ask_driver_to_flip(present_screen_priv_ptr screen_priv,
                           RRCrtcPtr crtc,
                           WindowPtr window,
                           PixmapPtr pixmap,
                           Bool sync_flip,
                           PresentFlipReason *reason,
                           PresentFlipReason *tmp_reason)
{
    if (screen_priv->info->version >= 1 && screen_priv->info->check_flip2) {
        if (!(*screen_priv->info->check_flip2) (crtc, window, pixmap, sync_flip, tmp_reason)) {
            DebugPresent(("\td %08" PRIx32 " -> %08" PRIx32 "\n", window->drawable.id, pixmap ? pixmap->drawable.id : 0));
            /* It's fine to return now unless the page flip failure reason is
             * PRESENT_FLIP_REASON_BUFFER_FORMAT; we must only output that
             * reason if all the other checks pass.
             */
            if (!reason || *tmp_reason != PRESENT_FLIP_REASON_BUFFER_FORMAT) {
                if (reason)
                    *reason = *tmp_reason;
                return FALSE;
            }
        }
    } else if (screen_priv->info->check_flip) {
        if (!(*screen_priv->info->check_flip) (crtc, window, pixmap, sync_flip)) {
            DebugPresent(("\td %08" PRIx32 " -> %08" PRIx32 "\n", window->drawable.id, pixmap ? pixmap->drawable.id : 0));
            return FALSE;
        }
    }
    return TRUE;
}

static Bool
present_check_window_flip(present_screen_priv_ptr screen_priv,
                          RRCrtcPtr crtc,
                          WindowPtr window,
                          PixmapPtr pixmap,
                          Bool sync_flip,
                          RegionPtr valid,
                          int16_t x_off,
                          int16_t y_off,
                          PresentFlipReason *reason)
{
    PresentFlipReason tmp_reason = PRESENT_FLIP_REASON_UNKNOWN;

    if (reason)
        *reason = PRESENT_FLIP_REASON_DRIVER_TEARFREE;

    if (!present_can_flip_pixmap_window(screen_priv, window))
        return FALSE;

    if (x_off || y_off ||
        (valid && !present_valid_covers(valid, window->drawable.width,
                                        window->drawable.height)))
        return FALSE;

    if (window->drawable.width != pixmap->drawable.width ||
        window->drawable.height != pixmap->drawable.height ||
        window->drawable.depth != pixmap->drawable.depth ||
        present_flip_pixmap_window(window)->drawable.depth !=
        pixmap->drawable.depth)
        return FALSE;

    if (!present_ask_driver_to_flip(screen_priv, crtc, window, pixmap,
                                    sync_flip, reason, &tmp_reason))
        return FALSE;

    if (tmp_reason == PRESENT_FLIP_REASON_BUFFER_FORMAT) {
        if (reason)
            *reason = tmp_reason;
        return FALSE;
    }

    return TRUE;
}

static Bool
present_check_screen_flip(present_screen_priv_ptr screen_priv,
                          RRCrtcPtr crtc,
                          WindowPtr window,
                          PixmapPtr pixmap,
                          Bool sync_flip,
                          RegionPtr valid,
                          int16_t x_off,
                          int16_t y_off,
                          PresentFlipReason *reason)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    WindowPtr                   root = screen->root;
    PixmapPtr                   window_pixmap;
    PresentFlipReason           tmp_reason = PRESENT_FLIP_REASON_UNKNOWN;

    /* Check to see if the driver supports flips at all */
    if (!screen_priv->info->flip)
        return FALSE;

    /* Ask the driver for permission. Do this now to see if there's TearFree. */
    if (!present_ask_driver_to_flip(screen_priv, crtc, window, pixmap,
                                    sync_flip, reason, &tmp_reason))
        return FALSE;

    /* Make sure the window hasn't been redirected with Composite */
    window_pixmap = screen->GetWindowPixmap(window);
    if (window_pixmap != screen->GetScreenPixmap(screen) &&
        !present_pixmap_is_flipping(screen_priv, window_pixmap))
        return FALSE;

    /* Check for full-screen window */
    if (!RegionEqual(&window->clipList, &root->winSize)) {
        return FALSE;
    }

    /* Source pixmap must align with window exactly */
    if (x_off || y_off) {
        return FALSE;
    }

    /* Make sure the area marked as valid fills the screen */
    if (valid && !RegionEqual(valid, &root->winSize)) {
        return FALSE;
    }

    /* Does the window match the pixmap exactly? */
    if (window->drawable.x != 0 || window->drawable.y != 0 ||
#if defined(COMPOSITE) || defined(ROOTLESS)
        window->drawable.x != pixmap->screen_x || window->drawable.y != pixmap->screen_y ||
#endif
        window->drawable.width != pixmap->drawable.width ||
        window->drawable.height != pixmap->drawable.height) {
        return FALSE;
    }

    if (tmp_reason == PRESENT_FLIP_REASON_BUFFER_FORMAT) {
        if (reason)
            *reason = tmp_reason;
        return FALSE;
    }

    return TRUE;
}

static Bool
present_check_flip(RRCrtcPtr            crtc,
                   WindowPtr            window,
                   PixmapPtr            pixmap,
                   Bool                 sync_flip,
                   RegionPtr            valid,
                   int16_t              x_off,
                   int16_t              y_off,
                   PresentFlipReason   *reason)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

    if (crtc && !present_window_flips(screen)) {
       screen_priv = present_screen_priv(crtc->pScreen);
    }
    if (reason)
        *reason = PRESENT_FLIP_REASON_UNKNOWN;

    if (!screen_priv)
        return FALSE;

    if (!screen_priv->info)
        return FALSE;

    if (!crtc)
        return FALSE;

    if (present_window_flips(screen))
        return present_check_window_flip(screen_priv, crtc, window, pixmap,
                                         sync_flip, valid, x_off, y_off,
                                         reason);

    return present_check_screen_flip(screen_priv, crtc, window, pixmap,
                                     sync_flip, valid, x_off, y_off, reason);
}

static Bool
present_flip(RRCrtcPtr crtc,
             uint64_t event_id,
             uint64_t target_msc,
             PixmapPtr pixmap,
             Bool sync_flip)
{
    ScreenPtr                   screen = crtc->pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

    return (*screen_priv->info->flip) (crtc, event_id, target_msc, pixmap, sync_flip);
}

static int
present_get_ust_msc(ScreenPtr screen, RRCrtcPtr crtc, uint64_t *ust, uint64_t *msc);

static void
present_skip_window_flips(present_flip_slot_ptr slot, present_vblank_ptr latest)
{
    ScreenPtr                   screen = slot->pixmap_window->drawable.pScreen;
    present_screen_info_ptr     info = present_screen_priv(screen)->info;
    present_vblank_ptr          vblank, tmp;

    if (!info->cancel_window_flip)
        return;

    xorg_list_for_each_entry_safe(vblank, tmp, &present_flip_queue, event_queue) {
        uint64_t ust = 0, msc = 0;

        if (vblank == latest || vblank->flip_slot != slot || vblank->queued ||
            vblank->sync_flip ||
            !info->cancel_window_flip(vblank->crtc, vblank->event_id))
            continue;

        xorg_list_del(&vblank->event_queue);
        vblank->flip_slot = NULL;
        slot->pending_flips--;
        present_get_ust_msc(screen, vblank->crtc, &ust, &msc);
        present_vblank_scrap(vblank);
        present_vblank_notify(vblank, PresentCompleteKindPixmap,
                              PresentCompleteModeSkip, ust, msc);
        present_vblank_destroy(vblank);
    }
}

static Bool
present_window_flip(present_flip_slot_ptr slot, present_vblank_ptr vblank)
{
    WindowPtr                   pixmap_window = slot->pixmap_window;
    ScreenPtr                   screen = pixmap_window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    PixmapPtr                   old_pixmap =
        screen->GetWindowPixmap(pixmap_window);
    PixmapPtr                   pixmap = vblank->pixmap;

    if (!(*screen_priv->info->window_flip) (vblank->crtc, vblank->event_id,
                                            pixmap_window, pixmap,
                                            vblank->sync_flip))
        return FALSE;

    pixmap->screen_x = old_pixmap->screen_x;
    pixmap->screen_y = old_pixmap->screen_y;
    present_set_tree_pixmap(pixmap_window, old_pixmap, pixmap);
    pixmap->refcnt++;
    vblank->executed = TRUE;
    CompositeServerPresented(vblank->window, pixmap, vblank->frame);

    if (slot->window_pixmap &&
        (old_pixmap == slot->flip_pixmap ||
         present_slot_pixmap_pending(slot, old_pixmap))) {
        dixDestroyPixmap(old_pixmap, old_pixmap->drawable.id);
    }
    else {
        if (slot->window_pixmap)
            dixDestroyPixmap(slot->window_pixmap,
                             slot->window_pixmap->drawable.id);
        slot->window_pixmap = old_pixmap;
    }

    present_skip_window_flips(slot, vblank);
    return TRUE;
}

static Bool
present_flip_slot(ScreenPtr screen, present_flip_slot_ptr slot,
                  present_vblank_ptr vblank)
{
    if (slot->window_flip)
        return present_window_flip(slot, vblank);

    if (!present_flip(vblank->crtc, vblank->event_id, vblank->target_msc,
                      vblank->pixmap, vblank->sync_flip))
        return FALSE;

    /* Fix window pixmaps:
     *  1) Restore previous flip window pixmap
     *  2) Set current flip window pixmap to the new pixmap
     */
    if (slot->flip_window && slot->flip_window != vblank->window)
        present_set_tree_pixmap(slot->flip_window, slot->flip_pixmap,
                                (*screen->GetScreenPixmap)(screen));
    present_set_tree_pixmap(vblank->window, NULL, vblank->pixmap);
    present_set_tree_pixmap(screen->root, NULL, vblank->pixmap);
    return TRUE;
}

PixmapPtr
present_window_flip_pixmap(WindowPtr pixmap_window)
{
    ScreenPtr                   screen = pixmap_window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr       slot;
    PixmapPtr                   pixmap;

    slot = present_get_flip_slot(screen_priv, pixmap_window);
    if (!slot || !slot->window_pixmap)
        return NULL;

    pixmap = screen->GetWindowPixmap(pixmap_window);
    if (pixmap == slot->flip_pixmap ||
        (slot->flip_pending && pixmap == slot->flip_pending->pixmap))
        return pixmap;
    return NULL;
}

static RRCrtcPtr
present_scmd_get_crtc(present_screen_priv_ptr screen_priv, WindowPtr window)
{
    if (!screen_priv->info)
        return NULL;

    if (!screen_priv->info->get_crtc)
        return NULL;

    return (*screen_priv->info->get_crtc)(window);
}

static uint32_t
present_scmd_query_capabilities(present_screen_priv_ptr screen_priv)
{
    if (!screen_priv->info)
        return 0;

    return screen_priv->info->capabilities;
}

static int
present_get_ust_msc(ScreenPtr screen, RRCrtcPtr crtc, uint64_t *ust, uint64_t *msc)
{
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_screen_priv_ptr     crtc_screen_priv = screen_priv;
    if (crtc)
        crtc_screen_priv = present_screen_priv(crtc->pScreen);

    if (crtc == NULL)
        return present_fake_get_ust_msc(screen, ust, msc);
    else
        return (*crtc_screen_priv->info->get_ust_msc)(crtc, ust, msc);
}

static void
present_flush(WindowPtr window)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

    if (!screen_priv)
        return;

    if (!screen_priv->info)
        return;

    if (!screen_priv->info->flush)
        return;

    (*screen_priv->info->flush) (window);
}

static int
present_queue_vblank(ScreenPtr screen,
                     WindowPtr window,
                     RRCrtcPtr crtc,
                     uint64_t event_id,
                     uint64_t msc)
{
    Bool                        ret;

    if (crtc == NULL)
        ret = present_fake_queue_vblank(screen, event_id, msc);
    else
    {
        present_screen_priv_ptr     screen_priv = present_screen_priv(crtc->pScreen);
        ret = (*screen_priv->info->queue_vblank) (crtc, event_id, msc);
    }
    return ret;
}

/*
 * When the wait fence or previous flip is completed, it's time
 * to re-try the request
 */
static void
present_re_execute(present_vblank_ptr vblank)
{
    uint64_t            ust = 0, crtc_msc = 0;

    (void) present_get_ust_msc(vblank->screen, vblank->crtc, &ust, &crtc_msc);

    present_execute(vblank, ust, crtc_msc);
}

static Bool
present_flip_slot_busy(present_flip_slot_ptr slot)
{
    return slot && (slot->unflip_event_id ||
                    (slot->flip_pending && !slot->window_flip));
}

static void
present_frame_presented(present_vblank_ptr vblank)
{
    present_window_priv_ptr window_priv;

    if (vblank->async)
        return;

    window_priv = present_get_window_priv(vblank->window, TRUE);
    if (window_priv)
        window_priv->unlatched_event_id = vblank->event_id;
}

static Bool
present_frame_unlatched(present_vblank_ptr vblank)
{
    ScreenPtr screen = vblank->window ? vblank->window->drawable.pScreen : NULL;
    present_screen_info_ptr info = screen ? present_screen_priv(screen)->info : NULL;
    present_window_priv_ptr window_priv;

    if (!info || !info->frame_latched || vblank->async || !vblank->pixmap || vblank->executed)
        return FALSE;

    window_priv = present_window_priv(vblank->window);
    if (!window_priv || !window_priv->unlatched_event_id)
        return FALSE;

    if (info->frame_latched(screen, window_priv->unlatched_event_id)) {
        window_priv->unlatched_event_id = 0;
        return FALSE;
    }
    return TRUE;
}

static Bool
present_flip_waits(present_flip_slot_ptr slot, present_vblank_ptr vblank)
{
    return present_flip_slot_busy(slot) || present_frame_unlatched(vblank);
}

static Bool present_latched_retry_queued;

static present_vblank_ptr
present_first_latched_frame(void)
{
    present_vblank_ptr vblank;

    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        present_flip_slot_ptr slot;

        if (!vblank->queued || !vblank->flip_ready || !vblank->window)
            continue;

        slot = present_get_window_flip_slot(present_screen_priv(vblank->screen), vblank->window);
        if (!present_flip_waits(slot, vblank))
            return vblank;
    }
    return NULL;
}

static Bool
present_retry_unlatched_frames(ClientPtr client, void *closure)
{
    present_vblank_ptr vblank;

    present_latched_retry_queued = FALSE;
    while ((vblank = present_first_latched_frame())) {
        xorg_list_del(&vblank->event_queue);
        xorg_list_append(&vblank->event_queue, &present_exec_queue);
        vblank->flip_ready = FALSE;
        present_re_execute(vblank);
    }
    return TRUE;
}

void
present_frames_latched(void)
{
    if (!present_latched_retry_queued)
        present_latched_retry_queued = QueueWorkProc(present_retry_unlatched_frames, serverClient, NULL);
}

Bool
present_frames_latched_pending(void)
{
    return present_latched_retry_queued;
}

static void
present_flip_try_ready(ScreenPtr screen)
{
    present_screen_priv_ptr screen_priv = present_screen_priv(screen);
    present_vblank_ptr  vblank;

    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        if (vblank->queued && vblank->window &&
            !present_flip_waits(present_get_window_flip_slot(screen_priv, vblank->window), vblank)) {
            present_re_execute(vblank);
            return;
        }
    }
}

static void
present_slot_idle(ScreenPtr screen, present_flip_slot_ptr slot)
{
    if (slot->flip_pixmap) {
        present_pixmap_idle(slot->flip_pixmap, slot->flip_window,
                            slot->flip_serial, slot->flip_idle_fence);
        if (slot->flip_idle_fence)
            present_fence_destroy(slot->flip_idle_fence);
        dixDestroyPixmap(slot->flip_pixmap, slot->flip_pixmap->drawable.id);
        slot->flip_window = NULL;
        slot->flip_serial = 0;
        slot->flip_pixmap = NULL;
        slot->flip_idle_fence = NULL;
    }
}

static PixmapPtr
present_slot_current_pixmap(present_flip_slot_ptr slot)
{
    return slot->flip_pending ? slot->flip_pending->pixmap : slot->flip_pixmap;
}

static void
present_restore_screen_slot(ScreenPtr screen, present_flip_slot_ptr slot)
{
    PixmapPtr screen_pixmap = (*screen->GetScreenPixmap)(screen);
    PixmapPtr flip_pixmap = present_slot_current_pixmap(slot);
    WindowPtr flip_window;

    if (slot->flip_pending)
        flip_window = slot->flip_pending->window;
    else
        flip_window = slot->flip_window;

    assert (flip_pixmap);

    /* Update the screen pixmap with the current flip pixmap contents
     * Only do this the first time for a particular unflip operation, or
     * we'll probably scribble over other windows
     */
    if (screen->root && screen->GetWindowPixmap(screen->root) == flip_pixmap)
        present_copy_region(&screen_pixmap->drawable, flip_pixmap, NULL, 0, 0);

    /* Switch back to using the screen pixmap now to avoid
     * 2D applications drawing to the wrong pixmap.
     */
    if (flip_window)
        present_set_tree_pixmap(flip_window, flip_pixmap, screen_pixmap);
    if (screen->root)
        present_set_tree_pixmap(screen->root, NULL, screen_pixmap);
}

static void
present_restore_window_slot(ScreenPtr screen, present_flip_slot_ptr slot)
{
    PixmapPtr window_pixmap = slot->window_pixmap;
    PixmapPtr flip_pixmap = present_slot_current_pixmap(slot);

    if (!window_pixmap)
        return;

    slot->window_pixmap = NULL;

    if (slot->pixmap_window && flip_pixmap &&
        screen->GetWindowPixmap(slot->pixmap_window) == flip_pixmap) {
        present_copy_region(&window_pixmap->drawable, flip_pixmap, NULL, 0, 0);
        window_pixmap->screen_x = flip_pixmap->screen_x;
        window_pixmap->screen_y = flip_pixmap->screen_y;
        present_set_tree_pixmap(slot->pixmap_window, flip_pixmap,
                                window_pixmap);
        dixDestroyPixmap(flip_pixmap, flip_pixmap->drawable.id);
    }
    else {
        dixDestroyPixmap(window_pixmap, window_pixmap->drawable.id);
    }
}

static void
present_restore_slot(ScreenPtr screen, present_flip_slot_ptr slot)
{
    if (slot->window_flip)
        present_restore_window_slot(screen, slot);
    else
        present_restore_screen_slot(screen, slot);
}

void
present_restore_screen_pixmap(ScreenPtr screen)
{
    present_screen_priv_ptr screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr   slot;

    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
        if (slot->flip_pending || slot->flip_pixmap)
            present_restore_slot(screen, slot);
    }
}

static void
present_set_abort_flip_slot(ScreenPtr screen, present_flip_slot_ptr slot)
{
    if (slot->flip_pending && !slot->flip_pending->abort_flip) {
        present_restore_slot(screen, slot);
        slot->flip_pending->abort_flip = TRUE;
    }
}

void
present_set_abort_flip(ScreenPtr screen)
{
    present_screen_priv_ptr screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr   slot;

    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry)
        present_set_abort_flip_slot(screen, slot);
}

static void
present_unflip_slot(ScreenPtr screen, present_flip_slot_ptr slot)
{
    present_screen_priv_ptr screen_priv = present_screen_priv(screen);

    assert (!slot->unflip_event_id);
    assert (!slot->flip_pending);

    present_restore_slot(screen, slot);

    slot->unflip_event_id = ++present_scmd_event_id;
    DebugPresent(("u %" PRIu64 "\n", slot->unflip_event_id));

    if (slot->window_flip)
        (*screen_priv->info->window_unflip) (screen, slot->pixmap_window,
                                             slot->unflip_event_id);
    else
        (*screen_priv->info->unflip) (screen, slot->unflip_event_id);
}

static void
present_flip_notify(present_vblank_ptr vblank, uint64_t ust, uint64_t crtc_msc)
{
    ScreenPtr                   screen = vblank->screen;
    present_flip_slot_ptr       slot = vblank->flip_slot;
    CARD8                       mode = present_vblank_suboptimal(vblank) ?
        PresentCompleteModeSuboptimalCopy : PresentCompleteModeFlip;

    DebugPresent(("\tn %" PRIu64 " %p %" PRIu64 " %" PRIu64 ": %08" PRIx32 " -> %08" PRIx32 "\n",
                  vblank->event_id, vblank, vblank->exec_msc, vblank->target_msc,
                  vblank->pixmap ? vblank->pixmap->drawable.id : 0,
                  vblank->window ? vblank->window->drawable.id : 0));

    assert (slot && slot->pending_flips > 0);

    present_slot_idle(screen, slot);

    xorg_list_del(&vblank->event_queue);

    /* Transfer reference for pixmap and fence from vblank to the slot */
    slot->crtc = vblank->crtc;
    slot->flip_window = vblank->window;
    slot->flip_serial = vblank->serial;
    slot->flip_pixmap = vblank->pixmap;
    slot->flip_sync = vblank->sync_flip;
    slot->flip_idle_fence = vblank->idle_fence;

    vblank->pixmap = NULL;
    vblank->idle_fence = NULL;
    vblank->flip_slot = NULL;

    slot->pending_flips--;
    if (slot->flip_pending == vblank)
        slot->flip_pending = NULL;

    if (vblank->abort_flip && !slot->pending_flips)
        present_unflip_slot(screen, slot);

    present_vblank_notify(vblank, PresentCompleteKindPixmap, mode, ust, crtc_msc);
    present_vblank_destroy(vblank);

    present_flip_try_ready(screen);
}

void
present_event_notify(uint64_t event_id, uint64_t ust, uint64_t msc)
{
    present_vblank_ptr  vblank;
    int                 s;

    if (!event_id)
        return;
    DebugPresent(("\te %" PRIu64 " ust %" PRIu64 " msc %" PRIu64 "\n", event_id, ust, msc));
    xorg_list_for_each_entry(vblank, &present_exec_queue, event_queue) {
        int64_t match = event_id - vblank->event_id;
        if (match == 0) {
            present_execute(vblank, ust, msc);
            return;
        }
    }
    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        if (vblank->event_id == event_id) {
            if (vblank->queued)
                present_execute(vblank, ust, msc);
            else
                present_flip_notify(vblank, ust, msc);
            return;
        }
    }

    for (s = 0; s < screenInfo.numScreens; s++) {
        ScreenPtr               screen = screenInfo.screens[s];
        present_screen_priv_ptr screen_priv = present_screen_priv(screen);
        present_flip_slot_ptr   slot;

        if (!screen_priv)
            continue;

        xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
            if (event_id == slot->unflip_event_id) {
                DebugPresent(("\tun %" PRIu64 "\n", event_id));
                slot->unflip_event_id = 0;
                present_slot_idle(screen, slot);
                present_maybe_free_flip_slot(slot);
                present_flip_try_ready(screen);
                return;
            }
        }
    }
}

static void
present_vblank_copy_instead(present_vblank_ptr vblank)
{
    vblank->flip = FALSE;
    if (vblank->reason < PRESENT_FLIP_REASON_DRIVER_TEARFREE)
        vblank->exec_msc = vblank->target_msc;
}

/*
 * 'window' is being reconfigured. Check to see if it is involved
 * in flipping and clean up as necessary
 */
static void
present_check_flip_window (WindowPtr window)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_window_priv_ptr     window_priv = present_window_priv(window);
    present_flip_slot_ptr       slot;
    present_vblank_ptr          vblank;
    PresentFlipReason           reason;

    /* If this window hasn't ever been used with Present, it can't be
     * flipping
     */
    if (!window_priv)
        return;

restart:
    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
        if (slot->unflip_event_id)
            continue;
        if (slot->flip_pending) {
            present_vblank_ptr flip_pending = slot->flip_pending;

            if (flip_pending->window == window &&
                !present_check_flip(flip_pending->crtc, window, flip_pending->pixmap,
                                    flip_pending->sync_flip, NULL, 0, 0, NULL))
                present_set_abort_flip_slot(screen, slot);
        } else if (slot->flip_window == window) {
            if (!present_check_flip(slot->crtc, window, slot->flip_pixmap,
                                    slot->flip_sync, NULL, 0, 0, NULL)) {
                /* The driver may complete the unflip synchronously, which
                 * frees slots (this one and possibly others) */
                present_unflip_slot(screen, slot);
                goto restart;
            }
        }
    }

    /* Now check any queued vblanks */
    xorg_list_for_each_entry(vblank, &window_priv->vblank, window_list) {
        if (vblank->queued && vblank->flip && !present_check_flip(vblank->crtc, window, vblank->pixmap, vblank->sync_flip, NULL, 0, 0, &reason)) {
            /* Don't spuriously flag this as a TearFree presentation */
            if (reason < PRESENT_FLIP_REASON_DRIVER_TEARFREE)
                vblank->reason = reason;
            present_vblank_copy_instead(vblank);
        }
    }
}

static Bool
present_scmd_can_window_flip(WindowPtr window)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    PixmapPtr                   window_pixmap;
    WindowPtr                   root = screen->root;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

    if (!screen_priv)
        return FALSE;

    if (!screen_priv->info)
        return FALSE;

    if (present_window_flips(screen))
        return present_can_flip_pixmap_window(screen_priv, window) &&
            present_window_covers_crtc(present_flip_pixmap_window(window));

    /* Check to see if the driver supports flips at all */
    if (!screen_priv->info->flip)
        return FALSE;

    /* Make sure the window hasn't been redirected with Composite */
    window_pixmap = screen->GetWindowPixmap(window);
    if (window_pixmap != screen->GetScreenPixmap(screen) &&
        !present_pixmap_is_flipping(screen_priv, window_pixmap))
        return FALSE;

    /* Check for full-screen window */
    if (!RegionEqual(&window->clipList, &root->winSize)) {
        return FALSE;
    }

    /* Does the window match the pixmap exactly? */
    if (window->drawable.x != 0 || window->drawable.y != 0) {
        return FALSE;
    }

    return TRUE;
}

/*
 * Clean up any pending or current flips for this window
 */
static void
present_scmd_clear_window_flip(WindowPtr window)
{
    ScreenPtr                   screen = window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr       slot;
    present_vblank_ptr          vblank;

    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        if (!vblank->queued && vblank->window == window)
            vblank->window = NULL;
    }

restart:
    xorg_list_for_each_entry(slot, &screen_priv->flip_slots, entry) {
        if (slot->flip_pending && slot->flip_pending->window == window) {
            present_set_abort_flip_slot(screen, slot);
            slot->flip_pending->window = NULL;
        }
        if (slot->flip_window == window) {
            slot->flip_window = NULL;
            if (slot->window_flip && !slot->flip_pending &&
                !slot->unflip_event_id) {
                /* The driver may complete the unflip synchronously, which
                 * frees this slot */
                present_unflip_slot(screen, slot);
                goto restart;
            }
            present_restore_slot(screen, slot);
        }
        if (slot->window_flip && slot->pixmap_window == window)
            slot->pixmap_window = NULL;
    }
}

/*
 * Once the required MSC has been reached, execute the pending request.
 *
 * For requests to actually present something, either blt contents to
 * the screen or queue a frame buffer swap.
 *
 * For requests to just get the current MSC/UST combo, skip that part and
 * go straight to event delivery
 */

static void
present_execute(present_vblank_ptr vblank, uint64_t ust, uint64_t crtc_msc)
{
    WindowPtr                   window = vblank->window;
    ScreenPtr                   screen = window->drawable.pScreen;
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr       slot = NULL;
    present_vblank_ptr          previous_pending;
    if (vblank && vblank->crtc && !present_window_flips(screen)) {
        screen_priv=present_screen_priv(vblank->crtc->pScreen);
    }

    if (present_execute_wait(vblank, crtc_msc))
        return;

    if (vblank->flip && vblank->pixmap && vblank->window) {
        slot = present_create_window_flip_slot(screen_priv, vblank->window);
        if (!slot)
            vblank->flip = FALSE;
    }

    if (present_flip_waits(slot, vblank)) {
        DebugPresent(("\tr %" PRIu64 " %p\n", vblank->event_id, vblank));
        xorg_list_del(&vblank->event_queue);
        xorg_list_append(&vblank->event_queue, &present_flip_queue);
        vblank->flip_ready = TRUE;
        return;
    }

    xorg_list_del(&vblank->event_queue);
    xorg_list_del(&vblank->window_list);
    vblank->queued = FALSE;

    if (vblank->pixmap && vblank->window &&
        (vblank->reason < PRESENT_FLIP_REASON_DRIVER_TEARFREE ||
         vblank->exec_msc != vblank->target_msc)) {

        if (vblank->flip) {

            DebugPresent(("\tf %" PRIu64 " %p %" PRIu64 ": %08" PRIx32 " -> %08" PRIx32 "\n",
                          vblank->event_id, vblank, crtc_msc,
                          vblank->pixmap->drawable.id, vblank->window->drawable.id));

            /* Prepare to flip by placing it in the flip queue and
             * and sticking it into the flip_pending field
             */
            previous_pending = slot->flip_pending;
            slot->flip_pending = vblank;
            slot->pending_flips++;
            vblank->flip_slot = slot;

            xorg_list_add(&vblank->event_queue, &present_flip_queue);
            /* Try to flip
             */
            if (present_flip_slot(screen, slot, vblank)) {
                RegionRec damage;

                if (slot->window_flip)
                    present_frame_presented(vblank);

                /* Report update region as damaged
                 */
                RegionNull(&damage);
                if (vblank->update) {
                    RegionCopy(&damage, vblank->update);
                    RegionTranslate(&damage, window->drawable.x,
                                    window->drawable.y);
                    RegionIntersect(&damage, &damage, &window->clipList);
                } else
                    RegionCopy(&damage, &window->clipList);

                DamageDamageRegion(&vblank->window->drawable, &damage);
                RegionUninit(&damage);
                return;
            }

            xorg_list_del(&vblank->event_queue);
            /* Oops, flip failed. Clear the flip_pending field
              */
            slot->flip_pending = previous_pending;
            slot->pending_flips--;
            vblank->flip_slot = NULL;
            present_maybe_free_flip_slot(slot);
            present_vblank_copy_instead(vblank);
        }
        DebugPresent(("\tc %p %" PRIu64 ": %08" PRIx32 " -> %08" PRIx32 "\n",
                      vblank, crtc_msc, vblank->pixmap->drawable.id, vblank->window->drawable.id));
        slot = present_get_window_flip_slot(screen_priv, window);
        if (slot && slot->flip_pending) {

            /* Check pending flip
             */
            if (window == slot->flip_pending->window)
                present_set_abort_flip_slot(screen, slot);
        } else if (slot && !slot->unflip_event_id) {

            /* Check current flip
             */
            if (window == slot->flip_window)
                present_unflip_slot(screen, slot);
        }

        present_execute_copy(vblank, crtc_msc);

        /* With TearFree, there's no way to tell exactly when the presentation
         * will be visible except by waiting for a notification from the kernel
         * driver indicating that the page flip is complete. This is because the
         * CRTC's MSC can change while the target MSC is calculated and even
         * while the page flip IOCTL is sent to the kernel due to scheduling
         * delays and/or unfortunate timing. Even worse, a page flip isn't
         * actually guaranteed to be finished after one vblank; it may be
         * several MSCs until a flip actually finishes depending on delays and
         * load in hardware.
         *
         * So, to get a notification from the driver with TearFree active, the
         * driver expects a present_flip() call with a NULL pixmap to indicate
         * that this is a fake flip for a pixmap that's already been copied to
         * the primary scanout, which will then be flipped by TearFree. TearFree
         * will then send a notification once the flip containing this pixmap is
         * complete.
         *
         * If the fake flip attempt fails, then fall back to just enqueuing a
         * vblank event targeting the next MSC.
         */
        if (!vblank->queued &&
            vblank->reason >= PRESENT_FLIP_REASON_DRIVER_TEARFREE) {
            uint64_t completion_msc = crtc_msc + 1;

            /* If TearFree is already flipping then the presentation will be
             * visible at the *next* next vblank. This calculation only matters
             * for the vblank event fallback.
             */
            if (vblank->reason == PRESENT_FLIP_REASON_DRIVER_TEARFREE_FLIPPING &&
                vblank->exec_msc < crtc_msc)
                    completion_msc++;

            /* Try the fake flip first and then fall back to a vblank event */
            Bool fake_flip = present_flip(vblank->crtc, vblank->event_id, 0, NULL, TRUE);

            if (fake_flip)
                present_frame_presented(vblank);
            if (fake_flip ||
                Success == screen_priv->queue_vblank(screen,
                                                     window,
                                                     vblank->crtc,
                                                     vblank->event_id,
                                                     completion_msc)) {
                /* Ensure present_execute_post() runs at the next execution */
                vblank->exec_msc = vblank->target_msc;
                vblank->queued = TRUE;
            }
        }

        if (vblank->queued) {
            xorg_list_add(&vblank->event_queue, &present_exec_queue);
            xorg_list_append(&vblank->window_list,
                             &present_get_window_priv(window, TRUE)->vblank);
            return;
        }
    }

    present_execute_post(vblank, ust, crtc_msc);
}

static void
present_scmd_update_window_crtc(WindowPtr window, RRCrtcPtr crtc, uint64_t new_msc)
{
    present_window_priv_ptr window_priv = present_get_window_priv(window, TRUE);
    uint64_t                old_ust, old_msc;
    Bool                    fake_crtc_behind = !crtc && msc_is_after(window_priv->msc, new_msc);

    /* Crtc unchanged, no offset. */
    if (crtc == window_priv->crtc && !fake_crtc_behind)
        return;

    /* No crtc earlier to offset against, just set the crtc. */
    if (window_priv->crtc == PresentCrtcNeverSet) {
        window_priv->crtc = crtc;
        return;
    }

    /* Crtc may have been turned off or be destroyed, just use whatever previous MSC we'd seen from this CRTC. */
    if (!RRCrtcExists(window->drawable.pScreen, window_priv->crtc) ||
        present_get_ust_msc(window->drawable.pScreen, window_priv->crtc, &old_ust, &old_msc) != Success ||
        msc_is_after(window_priv->msc, old_msc))
        old_msc = window_priv->msc;

    window_priv->msc_offset += new_msc - old_msc;
    window_priv->crtc = crtc;
}

static int
present_scmd_pixmap(WindowPtr window,
                    PixmapPtr pixmap,
                    CARD32 serial,
                    RegionPtr valid,
                    RegionPtr update,
                    int16_t x_off,
                    int16_t y_off,
                    RRCrtcPtr target_crtc,
                    SyncFence *wait_fence,
                    SyncFence *idle_fence,
#ifdef DRI3
                    struct dri3_syncobj *acquire_syncobj,
                    struct dri3_syncobj *release_syncobj,
                    uint64_t acquire_point,
                    uint64_t release_point,
#endif /* DRI3 */
                    uint32_t options,
                    uint64_t target_window_msc,
                    uint64_t divisor,
                    uint64_t remainder,
                    present_notify_ptr notifies,
                    int num_notifies)
{
    uint64_t                    ust = 0;
    uint64_t                    target_msc;
    uint64_t                    crtc_msc = 0;
    int                         ret;
    present_vblank_ptr          vblank, tmp;
    ScreenPtr                   screen = window->drawable.pScreen;
    present_window_priv_ptr     window_priv = present_get_window_priv(window, TRUE);
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

#ifdef DRI3
    if (acquire_syncobj || release_syncobj)
        return BadValue;
#endif /* DRI3 */

    if (!window_priv)
        return BadAlloc;

    if (pixmap && !valid && !x_off && !y_off && present_window_flips(screen) &&
        pixmap->drawable.width == window->drawable.width &&
        pixmap->drawable.height == window->drawable.height &&
        pixmap->drawable.depth == window->drawable.depth &&
        (CompositeServerCompositing(screen) || present_window_covers_crtc(window)))
        CompositeServerRedirectPresentWindow(window);

    if (!screen_priv || !screen_priv->info)
        target_crtc = NULL;
    else if (!target_crtc) {
        /* Update the CRTC if we have a pixmap or we don't have a CRTC
         */
        if (!pixmap)
            target_crtc = window_priv->crtc;

        if (!target_crtc || target_crtc == PresentCrtcNeverSet)
            target_crtc = present_get_crtc(window);
    }

    ret = present_get_ust_msc(screen, target_crtc, &ust, &crtc_msc);
    if (ret != Success && !pixmap) {
        target_crtc = present_get_crtc(window);
        ret = present_get_ust_msc(screen, target_crtc, &ust, &crtc_msc);
    }

    present_scmd_update_window_crtc(window, target_crtc, crtc_msc);

    if (ret == Success) {
        /* Stash the current MSC away in case we need it later
         */
        window_priv->msc = crtc_msc;
    }

    target_msc = window_priv->msc_offset +
        present_get_target_msc(target_window_msc,
                               crtc_msc - window_priv->msc_offset,
                               divisor,
                               remainder,
                               options);

    /*
     * Look for a matching presentation already on the list and
     * don't bother doing the previous one if this one will overwrite it
     * in the same frame
     */

    if (!update && pixmap) {
        xorg_list_for_each_entry_safe(vblank, tmp, &window_priv->vblank, window_list) {

            if (!vblank->pixmap)
                continue;

            if (!vblank->queued)
                continue;

            if (!vblank->throttled &&
                (vblank->crtc != target_crtc || vblank->target_msc != target_msc))
                continue;

            /* Too late to abort now if TearFree execution already happened */
            if (vblank->reason >= PRESENT_FLIP_REASON_DRIVER_TEARFREE &&
                vblank->exec_msc == vblank->target_msc)
                continue;

            present_vblank_scrap(vblank);
            if (vblank->flip_ready)
                present_re_execute(vblank);
        }
    }

    vblank = present_vblank_create(window,
                                   pixmap,
                                   serial,
                                   valid,
                                   update,
                                   x_off,
                                   y_off,
                                   target_crtc,
                                   wait_fence,
                                   idle_fence,
#ifdef DRI3
                                   acquire_syncobj,
                                   release_syncobj,
                                   acquire_point,
                                   release_point,
#endif /* DRI3 */
                                   options,
                                   screen_priv->info ? screen_priv->info->capabilities : 0,
                                   notifies,
                                   num_notifies,
                                   target_msc,
                                   crtc_msc);

    if (!vblank)
        return BadAlloc;

    vblank->event_id = ++present_scmd_event_id;

    /* The soonest presentation is crtc_msc+2 if TearFree is already flipping */
    if (vblank->reason == PRESENT_FLIP_REASON_DRIVER_TEARFREE_FLIPPING &&
        !msc_is_after(vblank->exec_msc, crtc_msc + 1))
        vblank->exec_msc -= 2;
    else if (vblank->reason >= PRESENT_FLIP_REASON_DRIVER_TEARFREE ||
             (vblank->flip && vblank->sync_flip))
        vblank->exec_msc--;

    xorg_list_append(&vblank->event_queue, &present_exec_queue);
    vblank->queued = TRUE;
    if (msc_is_after(vblank->exec_msc, crtc_msc)) {
        ret = present_queue_vblank(screen, window, target_crtc, vblank->event_id, vblank->exec_msc);
        if (ret == Success)
            return Success;

        DebugPresent(("present_queue_vblank failed\n"));
    }

    present_execute(vblank, ust, crtc_msc);

    return Success;
}

static void
present_scmd_abort_vblank(ScreenPtr screen, WindowPtr window, RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    present_vblank_ptr  vblank;

    if (crtc == NULL)
        present_fake_abort_vblank(screen, event_id, msc);
    else if (RRCrtcExists(screen, crtc))
    {
        present_screen_priv_ptr     screen_priv = present_screen_priv(screen);

        (*screen_priv->info->abort_vblank) (crtc, event_id, msc);
    }

    xorg_list_for_each_entry(vblank, &present_exec_queue, event_queue) {
        int64_t match = event_id - vblank->event_id;
        if (match == 0) {
            xorg_list_del(&vblank->event_queue);
            vblank->queued = FALSE;
            return;
        }
    }
    xorg_list_for_each_entry(vblank, &present_flip_queue, event_queue) {
        if (vblank->event_id == event_id) {
            xorg_list_del(&vblank->event_queue);
            vblank->queued = FALSE;
            return;
        }
    }
}

static void
present_scmd_flip_destroy(ScreenPtr screen)
{
    present_screen_priv_ptr     screen_priv = present_screen_priv(screen);
    present_flip_slot_ptr       slot, next;
    present_vblank_ptr          vblank, tmp;

    xorg_list_for_each_entry_safe(slot, next, &screen_priv->flip_slots, entry) {
        /* Reset window pixmaps back to the screen pixmap */
        present_set_abort_flip_slot(screen, slot);
        if (slot->window_flip)
            present_restore_window_slot(screen, slot);

        /* Drop reference to any pending flip or unflip pixmaps. */
        present_slot_idle(screen, slot);

        xorg_list_del(&slot->entry);
        free(slot);
    }

    /* Flips in flight are off their window's list, so destroying the window
     * didn't free them, and the driver completes them while closing the screen
     * after their slots are gone */
    xorg_list_for_each_entry_safe(vblank, tmp, &present_flip_queue, event_queue) {
        if (vblank->screen == screen)
            present_vblank_destroy(vblank);
    }
}

void
present_scmd_init_mode_hooks(present_screen_priv_ptr screen_priv)
{
    screen_priv->query_capabilities =   &present_scmd_query_capabilities;
    screen_priv->get_crtc           =   &present_scmd_get_crtc;

    screen_priv->check_flip         =   &present_check_flip;
    screen_priv->check_flip_window  =   &present_check_flip_window;
    screen_priv->can_window_flip    =   &present_scmd_can_window_flip;
    screen_priv->clear_window_flip  =   &present_scmd_clear_window_flip;

    screen_priv->present_pixmap     =   &present_scmd_pixmap;

    screen_priv->queue_vblank       =   &present_queue_vblank;
    screen_priv->flush              =   &present_flush;
    screen_priv->re_execute         =   &present_re_execute;

    screen_priv->abort_vblank       =   &present_scmd_abort_vblank;
    screen_priv->flip_destroy       =   &present_scmd_flip_destroy;
}

Bool
present_init(void)
{
    xorg_list_init(&present_exec_queue);
    xorg_list_init(&present_flip_queue);
    present_fake_queue_init();
    return TRUE;
}
