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

/** @file vblank.c
 *
 * Support for tracking the DRM's vblank events.
 */

#ifdef HAVE_DIX_CONFIG_H
#include "dix-config.h"
#endif

#include <errno.h>
#include <unistd.h>

#include <xf86.h>
#include <xf86Crtc.h>
#include "driver.h"
#include "drmmode_display.h"

/**
 * Tracking for outstanding events queued to the kernel.
 *
 * Each list entry is a struct ms_drm_queue, which has a uint32_t
 * value generated from drm_seq that identifies the event and a
 * reference back to the crtc/screen associated with the event.  It's
 * done this way rather than in the screen because we want to be able
 * to drain the list of event handlers that should be called at server
 * regen time, even though we don't close the drm fd and have no way
 * to actually drain the kernel events.
 */
static struct xorg_list ms_drm_queue;
static uint32_t ms_drm_seq;

#define MS_VBLANK_WATCHDOG_MSEC 250

static void ms_vblank_watchdog_arm(xf86CrtcPtr crtc);

static void box_intersect(BoxPtr dest, BoxPtr a, BoxPtr b)
{
    dest->x1 = a->x1 > b->x1 ? a->x1 : b->x1;
    dest->x2 = a->x2 < b->x2 ? a->x2 : b->x2;
    if (dest->x1 >= dest->x2) {
        dest->x1 = dest->x2 = dest->y1 = dest->y2 = 0;
        return;
    }

    dest->y1 = a->y1 > b->y1 ? a->y1 : b->y1;
    dest->y2 = a->y2 < b->y2 ? a->y2 : b->y2;
    if (dest->y1 >= dest->y2)
        dest->x1 = dest->x2 = dest->y1 = dest->y2 = 0;
}

static void rr_crtc_box(RRCrtcPtr crtc, BoxPtr crtc_box)
{
    if (crtc->mode) {
        crtc_box->x1 = crtc->x;
        crtc_box->y1 = crtc->y;
        switch (crtc->rotation) {
            case RR_Rotate_0:
            case RR_Rotate_180:
            default:
                crtc_box->x2 = crtc->x + crtc->mode->mode.width;
                crtc_box->y2 = crtc->y + crtc->mode->mode.height;
                break;
            case RR_Rotate_90:
            case RR_Rotate_270:
                crtc_box->x2 = crtc->x + crtc->mode->mode.height;
                crtc_box->y2 = crtc->y + crtc->mode->mode.width;
                break;
        }
    } else
        crtc_box->x1 = crtc_box->x2 = crtc_box->y1 = crtc_box->y2 = 0;
}

static int box_area(BoxPtr box)
{
    return (int)(box->x2 - box->x1) * (int)(box->y2 - box->y1);
}

static Bool rr_crtc_on(RRCrtcPtr crtc, Bool crtc_is_xf86_hint)
{
    if (!crtc) {
        return FALSE;
    }
    if (crtc_is_xf86_hint && crtc->devPrivate) {
         return xf86_crtc_on(crtc->devPrivate);
    } else {
        return !!crtc->mode;
    }
}

Bool
xf86_crtc_on(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return crtc->enabled && drmmode_crtc->dpms_mode == DPMSModeOn;
}


/*
 * Return the crtc covering 'box'. If two crtcs cover a portion of
 * 'box', then prefer the crtc with greater coverage.
 */
static RRCrtcPtr
rr_crtc_covering_box(ScreenPtr pScreen, BoxPtr box, Bool screen_is_xf86_hint,
                     int *coverage_out)
{
    rrScrPrivPtr pScrPriv;
    RROutputPtr primary_output;
    RRCrtcPtr crtc, best_crtc, primary_crtc;
    int coverage, best_coverage;
    int c;
    BoxRec crtc_box, cover_box;

    best_crtc = NULL;
    best_coverage = 0;
    if (coverage_out)
        *coverage_out = 0;

    if (!dixPrivateKeyRegistered(rrPrivKey))
        return NULL;

    pScrPriv = rrGetScrPriv(pScreen);

    if (!pScrPriv)
        return NULL;

    primary_crtc = NULL;
    primary_output = RRFirstOutput(pScreen);
    if (primary_output)
        primary_crtc = primary_output->crtc;

    for (c = 0; c < pScrPriv->numCrtcs; c++) {
        crtc = pScrPriv->crtcs[c];

        /* If the CRTC is off, treat it as not covering */
        if (!rr_crtc_on(crtc, screen_is_xf86_hint))
            continue;

        rr_crtc_box(crtc, &crtc_box);
        box_intersect(&cover_box, &crtc_box, box);
        coverage = box_area(&cover_box);
        if ((coverage > best_coverage) ||
            (coverage == best_coverage && crtc == primary_crtc)) {
            best_crtc = crtc;
            best_coverage = coverage;
        }
    }

    if (coverage_out)
        *coverage_out = best_coverage;
    return best_crtc;
}

static RRCrtcPtr
rr_crtc_covering_box_on_secondary(ScreenPtr pScreen, BoxPtr box,
                                  int *coverage_out)
{
    RRCrtcPtr best_crtc = NULL;
    int best_coverage = 0;

    if (!pScreen->isGPU) {
        ScreenPtr secondary;

        xorg_list_for_each_entry(secondary, &pScreen->secondary_list, secondary_head) {
            RRCrtcPtr crtc;
            int coverage;

            if (!secondary->is_output_secondary)
                continue;

            crtc = rr_crtc_covering_box(secondary, box, FALSE, &coverage);
            if (crtc && coverage > best_coverage) {
                best_crtc = crtc;
                best_coverage = coverage;
            }
        }
    }

    *coverage_out = best_coverage;
    return best_crtc;
}

xf86CrtcPtr
ms_dri2_crtc_covering_drawable(DrawablePtr pDraw)
{
    ScreenPtr pScreen = pDraw->pScreen;
    RRCrtcPtr crtc = NULL;
    BoxRec box;

    box.x1 = pDraw->x;
    box.y1 = pDraw->y;
    box.x2 = box.x1 + pDraw->width;
    box.y2 = box.y1 + pDraw->height;

    crtc = rr_crtc_covering_box(pScreen, &box, TRUE, NULL);
    if (crtc) {
        return crtc->devPrivate;
    }
    return NULL;
}

RRCrtcPtr
ms_randr_crtc_covering_drawable(DrawablePtr pDraw)
{
    ScreenPtr pScreen = pDraw->pScreen;
    RRCrtcPtr crtc, secondary_crtc;
    int coverage, secondary_coverage;
    BoxRec box;

    box.x1 = pDraw->x;
    box.y1 = pDraw->y;
    box.x2 = box.x1 + pDraw->width;
    box.y2 = box.y1 + pDraw->height;

    crtc = rr_crtc_covering_box(pScreen, &box, TRUE, &coverage);
    secondary_crtc = rr_crtc_covering_box_on_secondary(pScreen, &box,
                                                       &secondary_coverage);
    if (secondary_crtc && secondary_coverage > coverage)
        return secondary_crtc;
    return crtc;
}

static void
ms_drm_sequence_handler(int fd, uint64_t frame, uint64_t ns, Bool is64bit,
                        uint64_t user_data);
static void
ms_drm_set_seq_queued(uint32_t seq, uint64_t msc);

/*
 * Some kernel drivers, such as nvidia-drm, don't support vblank queries or
 * events, only page flip events. Emulate vblanks for them from the refresh
 * rate of the mode, aligned to the page flip completion timestamps.
 */
static void
ms_emulate_vblank(modesettingPtr ms, ScrnInfoPtr scrn)
{
    if (ms->emulate_vblank)
        return;

    ms->emulate_vblank = TRUE;
    xf86DrvMsg(scrn->scrnIndex, X_INFO,
               "Kernel doesn't support vblank events, emulating them\n");
}

static uint64_t
ms_crtc_frame_period_ns(xf86CrtcPtr crtc)
{
    double refresh = xf86ModeVRefresh(&crtc->mode);

    return refresh > 0.0 ? 1000000000.0 / refresh : 16666667;
}

uint64_t
ms_crtc_frame_usec(xf86CrtcPtr crtc)
{
    double refresh = xf86ModeVRefresh(&crtc->mode);

    return refresh > 0.0 ? 1000000.0 / refresh : 0;
}

uint64_t
ms_crtc_vblank_usec(xf86CrtcPtr crtc)
{
    DisplayModePtr mode = &crtc->mode;

    if (mode->Clock <= 0 || mode->VTotal <= mode->VDisplay)
        return 0;
    return (uint64_t) (mode->VTotal - mode->VDisplay) * mode->HTotal * 1000 /
        mode->Clock;
}

static void
ms_vblank_emul_at(xf86CrtcPtr crtc, uint64_t now, uint64_t *msc,
                  uint64_t *ust)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_vblank_emul_rec *emul = &drmmode_crtc->vblank_emul;
    uint64_t period_ns = ms_crtc_frame_period_ns(crtc);
    uint64_t frames;

    if (!emul->base_ust || emul->period_ns != period_ns) {
        if (emul->base_ust && now > emul->base_ust)
            emul->base_msc += (now - emul->base_ust) * 1000 / emul->period_ns;
        emul->base_ust = now;
        emul->period_ns = period_ns;
    }

    frames = now > emul->base_ust ?
        (now - emul->base_ust) * 1000 / period_ns : 0;
    *msc = emul->base_msc + frames;
    *ust = emul->base_ust + frames * period_ns / 1000;
}

void
ms_vblank_emul_committed(xf86CrtcPtr crtc, uint32_t seq, uint64_t start,
                         uint64_t returned, uint64_t target)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    drmmode_crtc->vblank_emul.flip = (drmmode_vblank_emul_flip_rec) {
        .seq = seq,
        .start = start,
        .returned = returned,
        .target = target,
    };
}

#define MS_VBLANK_EMUL_STALLED_COMMIT_USEC 2000
#define MS_VBLANK_EMUL_IMMEDIATE_SLACK_USEC 50
#define MS_VBLANK_EMUL_IMMEDIATE_EARLY_USEC 300
#define MS_VBLANK_EMUL_RELOCK_LATE_USEC 500
#define MS_VBLANK_EMUL_RELOCK_AGREE_USEC 300
#define MS_VBLANK_EMUL_RELOCK_COUNT 3

/* nvidia-drm sometimes completes a flip right after it was committed instead
 * of at the next vblank, and a commit that blocked in the kernel completes at
 * an unrelated time.
 */
static Bool
ms_vblank_emul_flip_at_vblank(xf86CrtcPtr crtc, uint32_t seq, uint64_t ust)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    const drmmode_vblank_emul_flip_rec *flip = &drmmode_crtc->vblank_emul.flip;

    if (flip->seq != seq)
        return TRUE;
    if (flip->returned - flip->start > MS_VBLANK_EMUL_STALLED_COMMIT_USEC)
        return FALSE;
    return ust >= flip->returned + ms_crtc_vblank_usec(crtc) +
        MS_VBLANK_EMUL_IMMEDIATE_SLACK_USEC ||
        ust + MS_VBLANK_EMUL_IMMEDIATE_EARLY_USEC >= flip->target;
}

static int64_t
ms_vblank_emul_phase_offset(const drmmode_vblank_emul_rec *emul, uint64_t a,
                            uint64_t b)
{
    int64_t period = emul->period_ns;
    int64_t offset = ((int64_t) a - (int64_t) b) * 1000 % period;

    if (offset > period / 2)
        offset -= period;
    else if (offset <= -period / 2)
        offset += period;
    return offset / 1000;
}

static Bool
ms_vblank_emul_relock(drmmode_vblank_emul_rec *emul, uint64_t ust,
                      uint64_t *base)
{
    drmmode_vblank_emul_relock_rec *relock = &emul->relock;
    int64_t offset = relock->count ?
        ms_vblank_emul_phase_offset(emul, ust, relock->earliest) : 0;

    if (!relock->count || offset > MS_VBLANK_EMUL_RELOCK_AGREE_USEC ||
        offset < -MS_VBLANK_EMUL_RELOCK_AGREE_USEC) {
        relock->count = 1;
        relock->earliest = ust;
        return FALSE;
    }

    if (offset < 0)
        relock->earliest = ust;
    if (++relock->count < MS_VBLANK_EMUL_RELOCK_COUNT)
        return FALSE;

    relock->count = 0;
    *base = offset > 0 ? ust - offset : ust;
    return TRUE;
}

/* nvidia-drm timestamps flip events when it sends them, which can be a few ms
 * after the vblank. An earlier timestamp than expected corrects the phase, a
 * later one only nudges it unless several agree on a new phase.
 */
static uint64_t
ms_vblank_emul_flipped(xf86CrtcPtr crtc, uint32_t seq, uint64_t ust)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_vblank_emul_rec *emul = &drmmode_crtc->vblank_emul;
    uint64_t msc, vblank_ust, base;
    int64_t err;

    ms_vblank_emul_at(crtc, ust, &msc, &vblank_ust);
    if (ust > vblank_ust && ust - vblank_ust > emul->period_ns / 2000) {
        msc++;
        vblank_ust = emul->base_ust +
            (msc - emul->base_msc) * emul->period_ns / 1000;
    }
    err = (int64_t) ust - (int64_t) vblank_ust;

    if (!ms_vblank_emul_flip_at_vblank(crtc, seq, ust))
        return msc;

    if (err < 0) {
        emul->relock.count = 0;
        emul->base_msc = msc;
        emul->base_ust = ust;
    } else if (err > MS_VBLANK_EMUL_RELOCK_LATE_USEC &&
               ms_vblank_emul_relock(emul, ust, &base)) {
        emul->base_msc = msc;
        emul->base_ust = base;
    } else if (err <= emul->period_ns / 4000) {
        if (err <= MS_VBLANK_EMUL_RELOCK_LATE_USEC)
            emul->relock.count = 0;
        emul->base_msc = msc;
        emul->base_ust = vblank_ust + err / 8;
    }
    return msc;
}

static CARD32
ms_vblank_emul_timeout(OsTimerPtr timer, CARD32 time, void *arg);

static void
ms_vblank_emul_arm(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_vblank_emul_rec *emul = &drmmode_crtc->vblank_emul;
    uint64_t target = UINT64_MAX, now = GetTimeInMicros(), msc, ust, when;
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->crtc == crtc && q->kernel_queued && q->msc < target)
            target = q->msc;
    }

    if (target == UINT64_MAX) {
        TimerCancel(emul->timer);
        return;
    }

    ms_vblank_emul_at(crtc, now, &msc, &ust);
    when = target > msc ? ust + (target - msc) * emul->period_ns / 1000 : now;
    emul->timer = TimerSet(emul->timer, 0,
                           max((when - min(when, now) + 999) / 1000, 1),
                           ms_vblank_emul_timeout, crtc);
}

static CARD32
ms_vblank_emul_timeout(OsTimerPtr timer, CARD32 time, void *arg)
{
    xf86CrtcPtr crtc = arg;
    struct ms_drm_queue *q;
    uint64_t msc, ust;

    ms_vblank_emul_at(crtc, GetTimeInMicros(), &msc, &ust);
    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->crtc == crtc && q->kernel_queued && q->msc <= msc) {
            ms_drm_sequence_handler(-1, msc, ust * 1000, TRUE, q->seq);
            break;
        }
    }

    ms_vblank_emul_arm(crtc);
    return 0;
}

static Bool
ms_vblank_emul_queue(xf86CrtcPtr crtc, ms_queue_flag flags, uint64_t msc,
                     uint64_t *msc_queued, uint32_t seq)
{
    uint64_t now_msc, ust;

    if (!xf86_crtc_on(crtc))
        return FALSE;

    ms_vblank_emul_at(crtc, GetTimeInMicros(), &now_msc, &ust);
    if (flags & MS_QUEUE_RELATIVE)
        msc += now_msc;
    else if ((flags & MS_QUEUE_NEXT_ON_MISS) && msc <= now_msc)
        msc = now_msc + 1;

    ms_drm_set_seq_queued(seq, msc);
    if (msc_queued)
        *msc_queued = msc;
    ms_vblank_emul_arm(crtc);
    return TRUE;
}

void
ms_vblank_crtc_fini(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    TimerFree(drmmode_crtc->vblank_emul.timer);
    drmmode_crtc->vblank_emul.timer = NULL;
    TimerFree(drmmode_crtc->vblank_watchdog.timer);
    drmmode_crtc->vblank_watchdog.timer = NULL;
    drmmode_crtc->vblank_watchdog.armed = FALSE;
}

static Bool
ms_get_kernel_ust_msc(xf86CrtcPtr crtc,
                      uint64_t *msc, uint64_t *ust)
{
    ScrnInfoPtr scrn = crtc->scrn;
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmVBlank vbl;
    int ret;

    if (ms->emulate_vblank) {
        if (!xf86_crtc_on(crtc))
            return FALSE;
        ms_vblank_emul_at(crtc, GetTimeInMicros(), msc, ust);
        return TRUE;
    }

    if (ms->has_queue_sequence || !ms->tried_queue_sequence) {
        uint64_t ns;
        ms->tried_queue_sequence = TRUE;

        ret = drmCrtcGetSequence(ms->fd, drmmode_crtc->mode_crtc->crtc_id,
                                 msc, &ns);
        if (ret == -1 && errno == EOPNOTSUPP) {
            ms_emulate_vblank(ms, scrn);
            return ms_get_kernel_ust_msc(crtc, msc, ust);
        }
        if (ret != -1 || (errno != ENOTTY && errno != EINVAL)) {
            ms->has_queue_sequence = TRUE;
            if (ret == 0)
                *ust = ns / 1000;
            return ret == 0;
        }
    }
    /* Get current count */
    vbl.request.type = DRM_VBLANK_RELATIVE | drmmode_crtc->vblank_pipe;
    vbl.request.sequence = 0;
    vbl.request.signal = 0;
    ret = drmWaitVBlank(ms->fd, &vbl);
    if (ret && errno == EOPNOTSUPP) {
        ms_emulate_vblank(ms, scrn);
        return ms_get_kernel_ust_msc(crtc, msc, ust);
    }
    if (ret) {
        *msc = 0;
        *ust = 0;
        return FALSE;
    } else {
        *msc = vbl.reply.sequence;
        *ust = (CARD64) vbl.reply.tval_sec * 1000000 + vbl.reply.tval_usec;
        return TRUE;
    }
}

static void
ms_drm_set_seq_msc(uint32_t seq, uint64_t msc)
{
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->seq == seq) {
            q->msc = msc;
            break;
        }
    }
}

static void
ms_drm_set_seq_queued(uint32_t seq, uint64_t msc)
{
    drmmode_crtc_private_ptr drmmode_crtc;
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->seq == seq) {
            drmmode_crtc = q->crtc->driver_private;
            if (msc < drmmode_crtc->next_msc)
                drmmode_crtc->next_msc = msc;
            q->msc = msc;
            q->kernel_queued = TRUE;
            break;
        }
    }
}

static Bool
ms_queue_coalesce(xf86CrtcPtr crtc, uint32_t seq, uint64_t msc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    /* If the next MSC is too late, then this event can't be coalesced */
    if (msc < drmmode_crtc->next_msc)
        return FALSE;

    /* Set the target MSC on this sequence number */
    ms_drm_set_seq_msc(seq, msc);
    return TRUE;
}

static void
ms_kernel_vblank_queued(xf86CrtcPtr crtc, uint32_t seq, uint64_t msc,
                        uint64_t *msc_queued)
{
    ms_drm_set_seq_queued(seq, msc);
    if (msc_queued)
        *msc_queued = msc;
    ms_vblank_watchdog_arm(crtc);
}

static Bool
ms_queue_kernel_vblank(xf86CrtcPtr crtc, ms_queue_flag flags,
                       uint64_t msc, uint64_t *msc_queued, uint32_t seq)
{
    ScrnInfoPtr scrn = crtc->scrn;
    modesettingPtr ms = modesettingPTR(scrn);
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmVBlank vbl;
    int ret;

    for (;;) {
        if (ms->emulate_vblank)
            return ms_vblank_emul_queue(crtc, flags, msc, msc_queued, seq);

        /* Queue an event at the specified sequence */
        if (ms->has_queue_sequence || !ms->tried_queue_sequence) {
            uint32_t drm_flags = 0;
            uint64_t kernel_queued;

            ms->tried_queue_sequence = TRUE;

            if (flags & MS_QUEUE_RELATIVE)
                drm_flags |= DRM_CRTC_SEQUENCE_RELATIVE;
            if (flags & MS_QUEUE_NEXT_ON_MISS)
                drm_flags |= DRM_CRTC_SEQUENCE_NEXT_ON_MISS;

            ret = drmCrtcQueueSequence(ms->fd, drmmode_crtc->mode_crtc->crtc_id,
                                       drm_flags, msc, &kernel_queued, seq);
            if (ret == 0) {
                msc = ms_kernel_msc_to_crtc_msc(crtc, kernel_queued, TRUE);
                ms_kernel_vblank_queued(crtc, seq, msc, msc_queued);
                ms->has_queue_sequence = TRUE;
                return TRUE;
            }

            if (ret == -1 && errno == EOPNOTSUPP) {
                ms_emulate_vblank(ms, scrn);
                continue;
            }
            if (ret != -1 || (errno != ENOTTY && errno != EINVAL)) {
                ms->has_queue_sequence = TRUE;
                goto check;
            }
        }
        vbl.request.type = DRM_VBLANK_EVENT | drmmode_crtc->vblank_pipe;
        if (flags & MS_QUEUE_RELATIVE)
            vbl.request.type |= DRM_VBLANK_RELATIVE;
        else
            vbl.request.type |= DRM_VBLANK_ABSOLUTE;
        if (flags & MS_QUEUE_NEXT_ON_MISS)
            vbl.request.type |= DRM_VBLANK_NEXTONMISS;

        vbl.request.sequence = msc;
        vbl.request.signal = seq;
        ret = drmWaitVBlank(ms->fd, &vbl);
        if (ret == 0) {
            msc = ms_kernel_msc_to_crtc_msc(crtc, vbl.reply.sequence, FALSE);
            ms_kernel_vblank_queued(crtc, seq, msc, msc_queued);
            return TRUE;
        }
    check:
        if (errno == EOPNOTSUPP) {
            ms_emulate_vblank(ms, scrn);
            continue;
        }
        if (errno != EBUSY)
            return FALSE;
        ms_flush_drm_events(xf86ScrnToScreen(scrn));
    }
}

Bool
ms_queue_vblank(xf86CrtcPtr crtc, ms_queue_flag flags,
                uint64_t msc, uint64_t *msc_queued, uint32_t seq)
{
    /* Try coalescing this event into another to avoid event queue exhaustion */
    if (flags == MS_QUEUE_ABSOLUTE && ms_queue_coalesce(crtc, seq, msc))
        return TRUE;

    if (ms_queue_kernel_vblank(crtc, flags, msc, msc_queued, seq))
        return TRUE;

    ms_drm_abort_seq(crtc->scrn, seq);
    return FALSE;
}

/**
 * Convert a 32-bit or 64-bit kernel MSC sequence number to a 64-bit local
 * sequence number, adding in the high 32 bits, and dealing with 32-bit
 * wrapping if needed.
 */
uint64_t
ms_kernel_msc_to_crtc_msc(xf86CrtcPtr crtc, uint64_t sequence, Bool is64bit)
{
    drmmode_crtc_private_rec *drmmode_crtc = crtc->driver_private;

    if (!is64bit) {
        /* sequence is provided as a 32 bit value from one of the 32 bit apis,
         * e.g., drmWaitVBlank(), classic vblank events, or pageflip events.
         *
         * Track and handle 32-Bit wrapping, somewhat robust against occasional
         * out-of-order not always monotonically increasing sequence values.
         */
        if ((int64_t) sequence < ((int64_t) drmmode_crtc->msc_prev - 0x40000000))
            drmmode_crtc->msc_high += 0x100000000L;

        if ((int64_t) sequence > ((int64_t) drmmode_crtc->msc_prev + 0x40000000))
            drmmode_crtc->msc_high -= 0x100000000L;

        drmmode_crtc->msc_prev = sequence;

        return drmmode_crtc->msc_high + sequence;
    }

    /* True 64-Bit sequence from Linux 4.15+ 64-Bit drmCrtcGetSequence /
     * drmCrtcQueueSequence apis and events. Pass through sequence unmodified,
     * but update the 32-bit tracking variables with reliable ground truth.
     *
     * With 64-Bit api in use, the only !is64bit input is from pageflip events,
     * and any pageflip event is usually preceded by some is64bit input from
     * swap scheduling, so this should provide reliable mapping for pageflip
     * events based on true 64-bit input as baseline as well.
     */
    drmmode_crtc->msc_prev = sequence;
    drmmode_crtc->msc_high = sequence & 0xffffffff00000000;

    return sequence;
}

int
ms_get_crtc_ust_msc(xf86CrtcPtr crtc, CARD64 *ust, CARD64 *msc)
{
    ScrnInfoPtr scrn = crtc->scrn;
    modesettingPtr ms = modesettingPTR(scrn);
    uint64_t kernel_msc;

    if (!ms_get_kernel_ust_msc(crtc, &kernel_msc, ust))
        return BadMatch;
    *msc = ms->emulate_vblank ? kernel_msc :
        ms_kernel_msc_to_crtc_msc(crtc, kernel_msc, ms->has_queue_sequence);

    return Success;
}

/**
 * Check for pending DRM events and process them.
 */
static void
ms_drm_socket_handler(int fd, int ready, void *data)
{
    ScreenPtr screen = data;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);

    if (data == NULL)
        return;

    drmHandleEvent(fd, &ms->event_context);
}

/*
 * Enqueue a potential drm response; when the associated response
 * appears, we've got data to pass to the handler from here
 */
uint32_t
ms_drm_queue_alloc(xf86CrtcPtr crtc,
                   void *data,
                   ms_drm_handler_proc handler,
                   ms_drm_abort_proc abort)
{
    ScrnInfoPtr scrn = crtc->scrn;
    struct ms_drm_queue *q;

    q = calloc(1, sizeof(struct ms_drm_queue));

    if (!q)
        return 0;
    if (!ms_drm_seq)
        ++ms_drm_seq;
    q->seq = ms_drm_seq++;
    q->msc = UINT64_MAX;
    q->scrn = scrn;
    q->crtc = crtc;
    q->data = data;
    q->handler = handler;
    q->abort = abort;

    /* Keep the list formatted in ascending order of sequence number */
    xorg_list_append(&q->list, &ms_drm_queue);

    return q->seq;
}

/**
 * Abort one queued DRM entry, removing it
 * from the list, calling the abort function and
 * freeing the memory
 */
static void
ms_drm_abort_one(struct ms_drm_queue *q)
{
    if (q->aborted)
        return;

    ms_cursor_flip_done(q->crtc, q->seq);
    ms_overlay_event_aborted(q->crtc, q->seq);

    /* Don't remove vblank events if they were queued in the kernel */
    if (q->kernel_queued) {
        q->abort(q->data);
        q->aborted = TRUE;
    } else {
        xorg_list_del(&q->list);
        q->abort(q->data);
        free(q);
    }
}

/**
 * Abort all queued entries on a specific scrn, used
 * when resetting the X server
 */
static void
ms_drm_abort_scrn(ScrnInfoPtr scrn)
{
    struct ms_drm_queue *q, *tmp;

    xorg_list_for_each_entry_safe(q, tmp, &ms_drm_queue, list) {
        if (q->scrn == scrn)
            ms_drm_abort_one(q);
    }
}

/**
 * Abort by drm queue sequence number.
 */
void
ms_drm_abort_seq(ScrnInfoPtr scrn, uint32_t seq)
{
    struct ms_drm_queue *q, *tmp;

    xorg_list_for_each_entry_safe(q, tmp, &ms_drm_queue, list) {
        if (q->seq == seq) {
            ms_drm_abort_one(q);
            break;
        }
    }
}

/*
 * Externally usable abort function that uses a callback to match a single
 * queued entry to abort
 */
void
ms_drm_abort(ScrnInfoPtr scrn, Bool (*match)(void *data, void *match_data),
             void *match_data)
{
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (!q->aborted && match(q->data, match_data)) {
            ms_drm_abort_one(q);
            break;
        }
    }
}

/*
 * General DRM kernel handler. Looks for the matching sequence number in the
 * drm event queue and calls the handler for it.
 */
static Bool
ms_event_at_vblank(xf86CrtcPtr crtc, uint32_t seq)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

    return !ms_cursor_only_event(crtc, seq) &&
        seq != drmmode_crtc->async_flip_seq;
}

static uint64_t
ms_event_msc(xf86CrtcPtr crtc, uint32_t seq, uint64_t frame, uint64_t ns,
             Bool is64bit)
{
    modesettingPtr ms = modesettingPTR(crtc->scrn);
    uint64_t msc, ust;

    if (!ms->emulate_vblank)
        return ms_kernel_msc_to_crtc_msc(crtc, frame, is64bit);

    /* With emulated vblanks only page flip events come from the kernel */
    if (is64bit)
        return frame;
    if (ms_event_at_vblank(crtc, seq))
        return ms_vblank_emul_flipped(crtc, seq, ns / 1000);
    ms_vblank_emul_at(crtc, ns / 1000, &msc, &ust);
    return msc;
}

static struct ms_drm_queue *
ms_drm_first_lost(xf86CrtcPtr crtc)
{
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->crtc == crtc && q->lost)
            return q;
    }
    return NULL;
}

static void
ms_drm_handle_lost(xf86CrtcPtr crtc, uint64_t next_msc, uint64_t msc, uint64_t ust)
{
    struct ms_drm_queue *q;

    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->crtc == crtc && !q->kernel_queued && q->msc < next_msc)
            q->lost = TRUE;
    }

    while ((q = ms_drm_first_lost(crtc))) {
        xorg_list_del(&q->list);
        q->handler(msc, ust, q->data);
        free(q);
    }
}

static void
ms_drm_handle_expired(xf86CrtcPtr crtc, uint64_t msc, uint64_t ust)
{
    struct ms_drm_queue *q, *tmp;

    xorg_list_for_each_entry_safe(q, tmp, &ms_drm_queue, list) {
        if (q->crtc == crtc && q->msc <= msc) {
            xorg_list_del(&q->list);
            if (!q->aborted)
                q->handler(msc, ust, q->data);
            free(q);
        }
    }
}

static void
ms_drm_queue_next(xf86CrtcPtr crtc, uint64_t msc, uint64_t ust)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint64_t unqueued_msc = UINT64_MAX, next_msc = UINT64_MAX;
    struct ms_drm_queue *q;
    uint32_t seq = 0;

    /* Find this CRTC's next queued MSC and next non-queued MSC to be handled */
    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->crtc == crtc) {
            if (q->kernel_queued) {
                if (q->msc < next_msc)
                    next_msc = q->msc;
            } else if (q->msc < unqueued_msc) {
                unqueued_msc = q->msc;
                seq = q->seq;
            }
        }
    }

    /* Queue an event if the next queued MSC isn't soon enough */
    drmmode_crtc->next_msc = next_msc;
    if (unqueued_msc < next_msc &&
        !ms_queue_kernel_vblank(crtc, MS_QUEUE_ABSOLUTE, unqueued_msc, NULL, seq)) {
        xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                   "failed to queue next vblank event, handling waiting events now\n");
        ms_drm_handle_lost(crtc, next_msc, msc, ust);
    }
}

/* The kernel only delivers a vblank event while the count is at most 2^23 past
 * the event's target. amdgpu's count can jump by almost 2^24 when the hardware
 * counter is reset, and events queued before that are only sent when the CRTC
 * is turned off.
 */
static CARD32
ms_vblank_watchdog_expired(OsTimerPtr timer, CARD32 now, void *data)
{
    xf86CrtcPtr crtc = data;
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    uint64_t msc, ust;

    drmmode_crtc->vblank_watchdog.armed = FALSE;
    if (drmmode_crtc->next_msc == UINT64_MAX || ms_get_crtc_ust_msc(crtc, &ust, &msc) != Success)
        return 0;

    if (msc > drmmode_crtc->next_msc) {
        ms_drm_handle_expired(crtc, msc, ust);
        ms_drm_queue_next(crtc, msc, ust);
    }

    if (drmmode_crtc->next_msc != UINT64_MAX)
        ms_vblank_watchdog_arm(crtc);
    return 0;
}

static void
ms_vblank_watchdog_arm(xf86CrtcPtr crtc)
{
    drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;
    drmmode_vblank_watchdog_rec *watchdog = &drmmode_crtc->vblank_watchdog;

    if (watchdog->armed)
        return;

    watchdog->timer = TimerSet(watchdog->timer, 0, MS_VBLANK_WATCHDOG_MSEC, ms_vblank_watchdog_expired, crtc);
    watchdog->armed = watchdog->timer != NULL;
}

static void
ms_drm_sequence_handler(int fd, uint64_t frame, uint64_t ns, Bool is64bit, uint64_t user_data)
{
    struct ms_drm_queue *q;
    uint32_t seq = (uint32_t) user_data;
    xf86CrtcPtr crtc = NULL;
    drmmode_crtc_private_ptr drmmode_crtc;
    uint64_t msc;

    /* Handle the seq for this event first in order to get the CRTC */
    xorg_list_for_each_entry(q, &ms_drm_queue, list) {
        if (q->seq == seq) {
            crtc = q->crtc;
            drmmode_crtc = crtc->driver_private;
            if (drmmode_crtc->flip_event_seq == seq)
                drmmode_crtc->flip_event_seq = 0;
            msc = ms_event_msc(crtc, seq, frame, ns, is64bit);

            /* Write the current MSC to this event to ensure its handler runs in
             * the loop below. This is done because we don't want to run the
             * handler right now, since we need to ensure all events are handled
             * in FIFO order with respect to one another. Otherwise, if this
             * event were handled first just because it was queued to the
             * kernel, it could run before older events expiring at this MSC.
             */
            q->msc = msc;
            break;
        }
    }

    if (!crtc)
        return;

    ms_drm_handle_expired(crtc, msc, ns / 1000);
    ms_cursor_flip_done(crtc, seq);
    ms_overlay_event_done(crtc, seq, msc, ns / 1000);
    if (ms_tearfree_is_active_on_crtc(crtc))
        SetBlockHandlerDeadline(GetTimeInMicros());

    ms_drm_queue_next(crtc, msc, ns / 1000);
}

static void
ms_drm_sequence_handler_64bit(int fd, uint64_t frame, uint64_t ns, uint64_t user_data)
{
    /* frame is true 64 bit wrapped into 64 bit */
    ms_drm_sequence_handler(fd, frame, ns, TRUE, user_data);
}

static void
ms_drm_handler(int fd, uint32_t frame, uint32_t sec, uint32_t usec,
               void *user_ptr)
{
    /* frame is 32 bit wrapped into 64 bit */
    ms_drm_sequence_handler(fd, frame, ((uint64_t) sec * 1000000 + usec) * 1000,
                            FALSE, (uint32_t) (uintptr_t) user_ptr);
}

Bool
ms_drm_queue_is_empty(void)
{
    return xorg_list_is_empty(&ms_drm_queue);
}

Bool
ms_vblank_screen_init(ScreenPtr screen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    modesettingEntPtr ms_ent = ms_ent_priv(scrn);
    xorg_list_init(&ms_drm_queue);

    ms->event_context.version = 4;
    ms->event_context.vblank_handler = ms_drm_handler;
    ms->event_context.page_flip_handler = ms_drm_handler;
    ms->event_context.sequence_handler = ms_drm_sequence_handler_64bit;

    /* We need to re-register the DRM fd for the synchronisation
     * feedback on every server generation, so perform the
     * registration within ScreenInit and not PreInit.
     */
    if (ms_ent->fd_wakeup_registered != serverGeneration) {
        SetNotifyFd(ms->fd, ms_drm_socket_handler, X_NOTIFY_READ, screen);
        ms_ent->fd_wakeup_registered = serverGeneration;
        ms_ent->fd_wakeup_ref = 1;
    } else
        ms_ent->fd_wakeup_ref++;

    return TRUE;
}

void
ms_vblank_close_screen(ScreenPtr screen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    modesettingPtr ms = modesettingPTR(scrn);
    modesettingEntPtr ms_ent = ms_ent_priv(scrn);
    int c;

    ms_drm_abort_scrn(scrn);

    for (c = 0; c < config->num_crtc; c++)
        ms_vblank_crtc_fini(config->crtc[c]);

    if (ms_ent->fd_wakeup_registered == serverGeneration &&
        !--ms_ent->fd_wakeup_ref) {
        RemoveNotifyFd(ms->fd);
    }
}
