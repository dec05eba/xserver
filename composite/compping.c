/*
 * Copyright © 2026 dec05eba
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
 */

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <X11/Xproto.h>

#include "compint.h"
#include "present.h"

#define COMP_SERVER_PING_MARKER 0x64656335
#define COMP_SERVER_MAX_MISSED_REDRAWS 2
#define COMP_SERVER_RESIZE_PAUSE_MS 1000

static Bool
compServerClientDrawsAfterPings(CompServerPingRec *ping, CARD32 now)
{
    Bool paused = now - ping->resizedAt > COMP_SERVER_RESIZE_PAUSE_MS;

    ping->resizedAt = now;
    if (paused && ping->answered)
        ping->missedRedraws = 0;
    return ping->missedRedraws < COMP_SERVER_MAX_MISSED_REDRAWS;
}

void
compServerSendPing(CompServerPingRec *ping, WindowPtr pClient)
{
    static CARD32 serial;
    Atom protocols = compServerAtom("WM_PROTOCOLS");
    Atom pingAtom = compServerAtom("_NET_WM_PING");
    xEvent event = { .u.clientMessage.window = pClient->drawable.id };

    ping->sent = FALSE;
    if (!compServerPropertyHasAtom(pClient, protocols, pingAtom) ||
        !compServerClientDrawsAfterPings(ping, GetTimeInMillis()))
        return;

    ping->serial = ++serial;
    ping->sent = TRUE;
    ping->answered = FALSE;
    ping->newSizeDrawn = FALSE;

    event.u.u.type = ClientMessage;
    event.u.u.detail = 32;
    event.u.clientMessage.u.l.type = protocols;
    event.u.clientMessage.u.l.longs0 = pingAtom;
    event.u.clientMessage.u.l.longs1 = currentTime.milliseconds;
    event.u.clientMessage.u.l.longs2 = pClient->drawable.id;
    event.u.clientMessage.u.l.longs3 = ping->serial;
    event.u.clientMessage.u.l.longs4 = COMP_SERVER_PING_MARKER;
    TryClientEvents(wClient(pClient), NULL, &event, 1, NoEventMask, NoEventMask, NullGrab);
}

Bool
compServerIsPingReply(const xEvent *event)
{
    return (event->u.u.type & 0x7f) == ClientMessage &&
        event->u.u.detail == 32 &&
        event->u.clientMessage.u.l.longs4 == COMP_SERVER_PING_MARKER &&
        event->u.clientMessage.u.l.type == compServerAtom("WM_PROTOCOLS") &&
        event->u.clientMessage.u.l.longs0 == compServerAtom("_NET_WM_PING");
}

Bool
compServerPingAnswered(CompServerPingRec *ping, WindowPtr pClient, const xEvent *reply)
{
    if (ping->answered || (CARD32) reply->u.clientMessage.u.l.longs3 != ping->serial)
        return FALSE;

    ping->answered = TRUE;
    ping->lastFrame = present_window_last_frame(pClient);
    if (!ping->sent)
        ping->missedRedraws = 0;
    return ping->sent;
}

Bool
compServerFrameDrawnAfterPing(CompServerPingRec *ping, uint64_t frame)
{
    if (!ping->sent)
        return TRUE;

    if (!ping->answered || frame <= ping->lastFrame) {
        ping->newSizeDrawn = TRUE;
        return FALSE;
    }

    ping->missedRedraws = 0;
    return TRUE;
}

void
compServerPingTimedOut(CompServerPingRec *ping)
{
    if (ping->sent && ping->newSizeDrawn)
        ping->missedRedraws++;
}
