/*
 * Copyright © 2009 NVIDIA Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#ifndef _COMPOSITEEXT_H_
#define _COMPOSITEEXT_H_

#include "misc.h"
#include "scrnintstr.h"
#include "picture.h"

extern _X_EXPORT Bool CompositeRegisterAlternateVisuals(ScreenPtr pScreen,
                                                        VisualID * vids,
                                                        int nVisuals);

extern _X_EXPORT Bool CompositeRegisterImplicitRedirectionException(ScreenPtr pScreen,
                                                                    VisualID parentVisual,
                                                                    VisualID winVisual);


extern _X_EXPORT Bool compIsAlternateVisual(ScreenPtr pScreen, XID visual);
Bool CompositeIsImplicitRedirectException(ScreenPtr pScreen,
                                          XID parentVisual, XID winVisual);
extern _X_EXPORT RESTYPE CompositeClientWindowType;

typedef Bool (*CompositeServerPaintHdrProcPtr) (PicturePtr pDst, int x, int y,
                                                WindowPtr pWin,
                                                PixmapPtr pSrc,
                                                int src_x, int src_y,
                                                RegionPtr pRegion,
                                                RegionPtr pExposed,
                                                CARD16 opacity,
                                                void *closure);

extern _X_EXPORT Bool CompositeServerInit(ScreenPtr pScreen,
                                          CompositeServerPaintHdrProcPtr PaintHdr,
                                          Bool compositing);

extern _X_EXPORT Bool CompositeServerActive(ScreenPtr pScreen);

extern _X_EXPORT Bool CompositeServerCompositing(ScreenPtr pScreen);

extern _X_EXPORT Bool CompositeServerWindowHidden(WindowPtr pWin);

extern _X_EXPORT Bool CompositeIsServerRoot(WindowPtr pWin);

extern _X_EXPORT Bool CompositeIsServerRedirected(WindowPtr pWin);

extern _X_EXPORT void CompositeServerFlush(ScreenPtr pScreen,
                                           RegionPtr pDamage);

extern _X_EXPORT void CompositeServerPaint(ScreenPtr pScreen, PicturePtr pDst,
                                           int x, int y, RegionPtr pRegion,
                                           void *closure);

extern _X_EXPORT WindowPtr CompositeServerScanoutWindow(ScreenPtr pScreen,
                                                        BoxPtr pBox);

extern _X_EXPORT WindowPtr CompositeServerCoveredScanoutWindow(ScreenPtr pScreen,
                                                               BoxPtr pBox,
                                                               RegionPtr pCover);

extern _X_EXPORT Bool CompositeServerCanScanoutWindow(WindowPtr pWin,
                                                      BoxPtr pBox,
                                                      RegionPtr pCover);

extern _X_EXPORT WindowPtr CompositeServerPartialScanoutWindow(ScreenPtr pScreen,
                                                               BoxPtr pBox,
                                                               BoxPtr pRect);

extern _X_EXPORT uint64_t CompositeServerCoverSerial(WindowPtr pWin,
                                                    RegionPtr pRegion);

extern _X_EXPORT void CompositeServerPaintCover(PicturePtr pDst, int x, int y,
                                                RegionPtr pRegion,
                                                WindowPtr pWin,
                                                void *closure);

extern _X_EXPORT void CompositeServerSetHdrWindow(WindowPtr pWin, Bool hdr);

extern _X_EXPORT WindowPtr CompositeServerHdrWindow(ScreenPtr pScreen,
                                                    BoxPtr pBox);

extern _X_EXPORT void CompositeServerPresented(WindowPtr pWin,
                                               PixmapPtr pPixmap,
                                               uint64_t frame);

extern _X_EXPORT Bool CompositeServerRedirectPresentWindow(WindowPtr pWin);

extern _X_EXPORT WindowPtr CompositeServerMovingWindow(ScreenPtr pScreen,
                                                       CARD64 since);

extern _X_EXPORT void CompositeServerSetPlaneWindow(ScreenPtr pScreen,
                                                    WindowPtr pWin);

extern _X_EXPORT WindowPtr CompositeServerPlaneWindow(ScreenPtr pScreen);

extern _X_EXPORT void CompositeServerSetPresentPlaneWindow(ScreenPtr pScreen,
                                                           WindowPtr pWin);

extern _X_EXPORT WindowPtr CompositeServerPresentPlaneWindow(ScreenPtr pScreen);

extern _X_EXPORT Bool CompositeServerWindowUnobscured(WindowPtr pWin);

extern _X_EXPORT Bool CompositeServerWindowResized(WindowPtr pWin, CARD64 since);

extern _X_EXPORT uint64_t CompositeServerWindowSerial(WindowPtr pWin);

extern _X_EXPORT void CompositeServerPaintWindow(PicturePtr pDst, int x, int y,
                                                 WindowPtr pWin);

#endif                          /* _COMPOSITEEXT_H_ */
