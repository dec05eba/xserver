/*
 * Copyright (c) 2006, Oracle and/or its affiliates.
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
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * Copyright © 2003 Keith Packard
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of Keith Packard not be used in
 * advertising or publicity pertaining to distribution of the software without
 * specific, written prior permission.  Keith Packard makes no
 * representations about the suitability of this software for any purpose.  It
 * is provided "as is" without express or implied warranty.
 *
 * KEITH PACKARD DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL KEITH PACKARD BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#ifndef _COMPINT_H_
#define _COMPINT_H_

#include "misc.h"
#include "scrnintstr.h"
#include "os.h"
#include "regionstr.h"
#include "validate.h"
#include "windowstr.h"
#include "input.h"
#include "resource.h"
#include "colormapst.h"
#include "cursorstr.h"
#include "dixstruct.h"
#include "gcstruct.h"
#include "servermd.h"
#include "dixevents.h"
#include "globals.h"
#include "picturestr.h"
#include "extnsionst.h"
#include "privates.h"
#include "mi.h"
#include "damage.h"
#include "damageextint.h"
#include "xfixes.h"
#include "list.h"
#include "misyncstr.h"
#include <X11/extensions/compositeproto.h>
#include "compositeext.h"
#include <assert.h>

/*
 *  enable this for debugging

    #define COMPOSITE_DEBUG
 */

typedef struct _CompClientWindow {
    struct _CompClientWindow *next;
    XID id;
    int update;
} CompClientWindowRec, *CompClientWindowPtr;

typedef struct _CompWindow {
    RegionRec borderClip;
    DamagePtr damage;           /* for automatic update mode */
    Bool damageRegistered;
    Bool damaged;
    int update;
    CompClientWindowPtr clients;
    int oldx;
    int oldy;
    PixmapPtr pOldPixmap;
    int borderClipX, borderClipY;
} CompWindowRec, *CompWindowPtr;

#define COMP_ORIGIN_INVALID	    0x80000000

typedef struct _CompSubwindows {
    int update;
    CompClientWindowPtr clients;
} CompSubwindowsRec, *CompSubwindowsPtr;

#ifndef COMP_INCLUDE_RGB24_VISUAL
#define COMP_INCLUDE_RGB24_VISUAL 0
#endif

typedef struct _CompOverlayClientRec *CompOverlayClientPtr;

typedef struct _CompOverlayClientRec {
    CompOverlayClientPtr pNext;
    ClientPtr pClient;
    ScreenPtr pScreen;
    XID resource;
} CompOverlayClientRec;

typedef struct _CompImplicitRedirectException {
    XID parentVisual;
    XID winVisual;
} CompImplicitRedirectException;

typedef struct _CompServerSource {
    WindowPtr pWin;
    PixmapPtr pPixmap;
    int x, y;
    Bool hdr;
} CompServerSourceRec, *CompServerSourcePtr;

typedef struct _CompServerLayer {
    CompServerSourceRec src;
    RegionRec region;
    RegionRec exposed;
    CARD16 opacity;
} CompServerLayerRec, *CompServerLayerPtr;

typedef struct _CompServerSublayer {
    WindowPtr pWin;
    WindowPtr pToplevel;
    int level;
    Bool hdr;
} CompServerSublayerRec, *CompServerSublayerPtr;

typedef struct _CompServerLayers {
    CompServerLayerPtr layers;
    int count;
    CompServerSublayerPtr sublayers;
    int numSublayers;
    RegionRec covered;
    RegionRec above;
} CompServerLayersRec, *CompServerLayersPtr;

typedef struct _CompServerHeldLayer {
    CompServerSourceRec src;
    RegionRec region;
} CompServerHeldLayerRec, *CompServerHeldLayerPtr;

typedef struct _CompServerHeldFrame {
    CompServerHeldLayerPtr layers;
    int count;
    RegionRec region;
} CompServerHeldFrameRec;

typedef enum {
    COMP_SERVER_DEFERRED_CONFIGURE,
    COMP_SERVER_DEFERRED_EVENT,
} CompServerDeferredKind;

typedef struct _CompServerDeferredConfigure {
    Mask mask;
    INT16 x, y;
    CARD16 width, height, borderWidth;
} CompServerDeferredConfigureRec;

typedef struct _CompServerDeferredEvent {
    Mask eventMask;
    xEvent event;
} CompServerDeferredEventRec;

typedef struct _CompServerDeferredOp {
    struct xorg_list entry;
    CompServerDeferredKind kind;
    XID window;
    union {
        CompServerDeferredConfigureRec configure;
        CompServerDeferredEventRec event;
    } u;
} CompServerDeferredOpRec, *CompServerDeferredOpPtr;

typedef struct _CompServerDeferredWm {
    ClientPtr client;
    struct xorg_list ops;
} CompServerDeferredWmRec, *CompServerDeferredWmPtr;

typedef struct _CompServerSyncRequest {
    SyncTrigger trigger;
    int64_t value;
    uint64_t lastFrame;
    Bool sent;
    Bool waiting;
    Bool newSizeDrawn;
    int missedAcks;
} CompServerSyncRequestRec;

typedef struct _CompServerPing {
    CARD32 serial;
    CARD32 resizedAt;
    uint64_t lastFrame;
    Bool sent;
    Bool answered;
    Bool newSizeDrawn;
    int missedRedraws;
} CompServerPingRec;

typedef struct _CompServerFrameWait {
    Bool active;
    Bool clientResized;
    OsTimerPtr timer;
    CompServerSyncRequestRec sync;
    CompServerPingRec ping;
    CompServerDeferredWmRec deferred;
} CompServerFrameWaitRec;

typedef struct _CompServerWindow {
    struct xorg_list entry;
    WindowPtr pWin;
    WindowPtr pAbove;
    RegionRec painted;
    Bool seen;
    Bool hidden;
    uint64_t damageSerial;
    CARD64 movedAt;
    CARD64 resizedAt;
    CARD32 presentCount;
    CompServerHeldFrameRec held;
    CompServerFrameWaitRec wait;
} CompServerWindowRec, *CompServerWindowPtr;

typedef struct _CompServerDeferredUpdate {
    Bool active;
    Bool stale;
    int x, y;
} CompServerDeferredUpdateRec;

typedef struct _CompServerDirectWindow {
    struct xorg_list entry;
    WindowPtr pWin;
    Bool hdr;
    RegionRec painted;
    CompServerDeferredUpdateRec deferred;
} CompServerDirectWindowRec, *CompServerDirectWindowPtr;

typedef struct _CompServerFrameAck {
    int64_t value;
    uint64_t presented;
    uint32_t interval;
    Bool scheduled;
    OsTimerPtr timer;
} CompServerFrameAckRec;

typedef struct _CompServerFrameClient {
    struct xorg_list entry;
    WindowPtr pWin;
    SyncTrigger trigger;
    CompServerFrameAckRec ack;
} CompServerFrameClientRec, *CompServerFrameClientPtr;

typedef struct _CompServerFrameTiming {
    struct xorg_list clients;
    Bool active;
    Bool advertiseQueued;
    Bool appending;
} CompServerFrameTimingRec;

typedef struct _CompServer {
    Bool compositing;
    DamagePtr pRootDamage;
    RegionRec damage;
    uint64_t damageSerial;
    uint64_t layoutSerial;
    struct xorg_list windows;
    struct xorg_list directWindows;
    WindowPtr planeWindow;
    WindowPtr presentPlaneWindow;
    CompositeServerPaintHdrProcPtr PaintHdr;
    Atom opacityAtom;
    Bool cmSelectionClaimed;
    GetImageProcPtr GetImage;
    ClearToBackgroundProcPtr ClearToBackground;
    CompServerFrameTimingRec frameTiming;
} CompServerRec, *CompServerPtr;

typedef struct _CompScreen {
    PositionWindowProcPtr PositionWindow;
    CopyWindowProcPtr CopyWindow;
    CreateWindowProcPtr CreateWindow;
    DestroyWindowProcPtr DestroyWindow;
    RealizeWindowProcPtr RealizeWindow;
    UnrealizeWindowProcPtr UnrealizeWindow;
    ClipNotifyProcPtr ClipNotify;
    /*
     * Called from ConfigureWindow, these
     * three track changes to the offscreen storage
     * geometry
     */
    ConfigNotifyProcPtr ConfigNotify;
    MoveWindowProcPtr MoveWindow;
    ResizeWindowProcPtr ResizeWindow;
    ChangeBorderWidthProcPtr ChangeBorderWidth;
    /*
     * Reparenting has an effect on Subwindows redirect
     */
    ReparentWindowProcPtr ReparentWindow;

    /*
     * Colormaps for new visuals better not get installed
     */
    InstallColormapProcPtr InstallColormap;

    /*
     * Fake backing store via automatic redirection
     */
    ChangeWindowAttributesProcPtr ChangeWindowAttributes;

    Bool pendingScreenUpdate;

    CloseScreenProcPtr CloseScreen;
    int numAlternateVisuals;
    VisualID *alternateVisuals;
    int numImplicitRedirectExceptions;
    CompImplicitRedirectException *implicitRedirectExceptions;

    WindowPtr pOverlayWin;
    Window overlayWid;
    CompOverlayClientPtr pOverlayClients;

    SourceValidateProcPtr SourceValidate;

    CompServerPtr server;
} CompScreenRec, *CompScreenPtr;

extern DevPrivateKeyRec CompScreenPrivateKeyRec;

#define CompScreenPrivateKey (&CompScreenPrivateKeyRec)

extern DevPrivateKeyRec CompWindowPrivateKeyRec;

#define CompWindowPrivateKey (&CompWindowPrivateKeyRec)

extern DevPrivateKeyRec CompSubwindowsPrivateKeyRec;

#define CompSubwindowsPrivateKey (&CompSubwindowsPrivateKeyRec)

extern DevPrivateKeyRec CompServerWindowPrivateKeyRec;

#define CompServerWindowPrivateKey (&CompServerWindowPrivateKeyRec)

#define GetCompScreen(s) ((CompScreenPtr) \
    dixLookupPrivate(&(s)->devPrivates, CompScreenPrivateKey))
#define GetCompWindow(w) ((CompWindowPtr) \
    dixLookupPrivate(&(w)->devPrivates, CompWindowPrivateKey))
#define GetCompSubwindows(w) ((CompSubwindowsPtr) \
    dixLookupPrivate(&(w)->devPrivates, CompSubwindowsPrivateKey))
#define GetCompServerWindow(w) ((CompServerWindowPtr) \
    dixLookupPrivate(&(w)->devPrivates, CompServerWindowPrivateKey))

extern RESTYPE CompositeClientSubwindowsType;
extern RESTYPE CompositeClientOverlayType;

/*
 * compalloc.c
 */

Bool
 compRedirectWindow(ClientPtr pClient, WindowPtr pWin, int update);

void
 compFreeClientWindow(WindowPtr pWin, XID id);

int
 compUnredirectWindow(ClientPtr pClient, WindowPtr pWin, int update);

int
 compRedirectSubwindows(ClientPtr pClient, WindowPtr pWin, int update);

void
 compFreeClientSubwindows(WindowPtr pWin, XID id);

int
 compUnredirectSubwindows(ClientPtr pClient, WindowPtr pWin, int update);

int
 compRedirectOneSubwindow(WindowPtr pParent, WindowPtr pWin);

int
 compUnredirectOneSubwindow(WindowPtr pParent, WindowPtr pWin);

Bool
 compAllocPixmap(WindowPtr pWin);

void
 compSetParentPixmap(WindowPtr pWin);

void
 compRestoreWindow(WindowPtr pWin, PixmapPtr pPixmap);

Bool

compReallocPixmap(WindowPtr pWin, int x, int y,
                  unsigned int w, unsigned int h, int bw);

void compMarkAncestors(WindowPtr pWin);

/*
 * compinit.c
 */

Bool
 compScreenInit(ScreenPtr pScreen);

/*
 * compoverlay.c
 */

void
 compFreeOverlayClient(CompOverlayClientPtr pOcToDel);

CompOverlayClientPtr
compFindOverlayClient(ScreenPtr pScreen, ClientPtr pClient);

CompOverlayClientPtr
compCreateOverlayClient(ScreenPtr pScreen, ClientPtr pClient);

Bool
 compCreateOverlayWindow(ScreenPtr pScreen);

void
 compDestroyOverlayWindow(ScreenPtr pScreen);

/*
 * compserver.c
 */

CompServerPtr
 compServerGet(ScreenPtr pScreen);

Atom
 compServerAtom(const char *name);

Bool
 compServerPropertyHasAtom(WindowPtr pWin, Atom property, Atom atom);

Bool
 compServerWindowHasAlpha(WindowPtr pWin);

void
 compServerCloseScreen(ScreenPtr pScreen);

void
 compServerAddDamage(CompServerPtr server, RegionPtr pRegion);

void
 compServerCollectDamage(WindowPtr pWin);

void
 compServerDestroyWindow(WindowPtr pWin);

void
 compServerUnredirectManual(WindowPtr pWin);

void
 compServerInitPixmap(WindowPtr pWin, PixmapPtr pPixmap);

WindowPtr
 compServerToplevel(WindowPtr pWin);

Bool
 compServerTreeServerOwned(WindowPtr pWin);

Bool
 compServerPaintsWindow(WindowPtr pWin);

Bool
 compServerIsPlaneWindow(WindowPtr pWin);

Bool
 compServerIsPresentPlaneWindow(WindowPtr pWin);

#define COMP_SERVER_OPAQUE 0xffff

CARD16
 compServerWindowOpacity(CompServerPtr server, WindowPtr pWin);

void
 compServerPaintLayer(CompServerPtr server, CompServerLayerPtr pLayer,
                      PicturePtr pDst, int x, int y, void *closure);

Bool
 compServerBuildWindowLayers(CompServerPtr server, WindowPtr pWin,
                             CompServerLayersPtr pLayers);

void
 compServerFreeLayers(CompServerLayersPtr pLayers);

/*
 * comphold.c
 */

void
 compServerHoldFrame(CompServerWindowPtr sw);

void
 compServerMoveHeldFrame(CompServerWindowPtr sw, int dx, int dy);

void
 compServerUpdateHeldFrame(CompServerWindowPtr sw, PixmapPtr pFrame);

void
 compServerReleaseHeldFrame(CompServerWindowPtr sw);

void
 compServerFreeHeldFrame(CompServerWindowPtr sw);

Bool
 compServerWindowHeld(WindowPtr pWin);

Bool
 compServerHeldFrameOverlaps(WindowPtr pWin, BoxPtr pBox);

void
 compServerDisplayedRegion(WindowPtr pWin, RegionPtr pRegion);


void
 compServerReleaseHeldWindow(CompServerPtr server, WindowPtr pWin);

/*
 * compsync.c
 */

Bool
 compServerInitFrameSync(void);

void
 compServerCloseFrameSync(void);

void
 compServerReconfigureFrame(WindowPtr pWin, PixmapPtr pOld, int x, int y,
                            int w, int h);

void
 compServerReconfigureClient(WindowPtr pWin, PixmapPtr pOld, int w, int h);

void
 compServerPingResizedClient(WindowPtr pWin);

void
 compServerInitFrameWait(CompServerWindowPtr sw);

void
 compServerFreeFrameWait(CompServerWindowPtr sw);

void
 compServerDeliverWmEvent(ClientPtr client, WindowPtr pWin, Mask eventMask,
                          xEvent *event);

/*
 * compping.c
 */

void
 compServerSendPing(CompServerPingRec *ping, WindowPtr pClient);

Bool
 compServerIsPingReply(const xEvent *event);

Bool
 compServerPingAnswered(CompServerPingRec *ping, WindowPtr pClient, const xEvent *reply);

Bool
 compServerFrameDrawnAfterPing(CompServerPingRec *ping, uint64_t frame);

void
 compServerPingTimedOut(CompServerPingRec *ping);

/*
 * compdefer.c
 */

void
 compServerInitDeferred(CompServerDeferredWmPtr deferred);

Bool
 compServerHasDeferred(CompServerDeferredWmPtr deferred);

Bool
 compServerDeferConfigure(CompServerDeferredWmPtr deferred, ClientPtr client,
                          WindowPtr pWin, Mask mask, const CARD32 *values);

Bool
 compServerDeferEvent(CompServerDeferredWmPtr deferred, ClientPtr client,
                      WindowPtr pWin, Mask eventMask, const xEvent *event);

Bool
 compServerDeferredResizes(CompServerDeferredWmPtr deferred, WindowPtr pWin);

void
 compServerReplayDeferred(CompServerDeferredWmPtr deferred);

void
 compServerFreeDeferred(CompServerDeferredWmPtr deferred);

/*
 * compframe.c
 */

void
 compServerInitFrameTiming(CompServerPtr server);

void
 compServerCloseFrameTiming(CompServerPtr server);

void
 compServerFramePropertyChanged(CompServerPtr server, PropertyStateRec *rec);

/*
 * compdirect.c
 */

int
 compServerTreeLevel(WindowPtr pWin);

Bool
 compServerDeferUpdate(WindowPtr pWin);

void
 compServerFlushInferiors(WindowPtr pWin);

void
 compServerUndeferTree(WindowPtr pWin);

void
 compServerUpdateDeferred(CompServerPtr server);

void
 compServerForgetDeferred(WindowPtr pWin);

Bool
 compServerIsHdrWindow(CompServerPtr server, WindowPtr pWin);

void
 compServerDestroyDirectWindow(CompServerPtr server, WindowPtr pWin);

void
 compServerFreeDirectWindows(CompServerPtr server);

/*
 * compwindow.c
 */

#ifdef COMPOSITE_DEBUG
void
 compCheckTree(ScreenPtr pScreen);
#else
#define compCheckTree(s)
#endif

void
 compSetPixmap(WindowPtr pWin, PixmapPtr pPixmap, int bw);

Bool
 compCheckRedirect(WindowPtr pWin);

Bool
 compPositionWindow(WindowPtr pWin, int x, int y);

Bool
 compRealizeWindow(WindowPtr pWin);

Bool
 compUnrealizeWindow(WindowPtr pWin);

void
 compClipNotify(WindowPtr pWin, int dx, int dy);

void
 compMoveWindow(WindowPtr pWin, int x, int y, WindowPtr pSib, VTKind kind);

void

compResizeWindow(WindowPtr pWin, int x, int y,
                 unsigned int w, unsigned int h, WindowPtr pSib);

void
 compChangeBorderWidth(WindowPtr pWin, unsigned int border_width);

void
 compReparentWindow(WindowPtr pWin, WindowPtr pPriorParent);

Bool
 compCreateWindow(WindowPtr pWin);

Bool
 compDestroyWindow(WindowPtr pWin);

void
 compSetRedirectBorderClip(WindowPtr pWin, RegionPtr pRegion);

RegionPtr
 compGetRedirectBorderClip(WindowPtr pWin);

void
 compCopyWindow(WindowPtr pWin, DDXPointRec ptOldOrg, RegionPtr prgnSrc);

void
 compPaintChildrenToWindow(WindowPtr pWin);

void
 compWindowUpdateParent(WindowPtr pWin, RegionPtr pRegion);

WindowPtr
 CompositeRealChildHead(WindowPtr pWin);

int
 DeleteWindowNoInputDevices(void *value, XID wid);

int

compConfigNotify(WindowPtr pWin, int x, int y, int w, int h,
                 int bw, WindowPtr pSib);

void PanoramiXCompositeInit(void);
void PanoramiXCompositeReset(void);

#endif                          /* _COMPINT_H_ */
