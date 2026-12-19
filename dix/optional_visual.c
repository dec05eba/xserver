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

#include <dix-config.h>

#include <stdlib.h>
#include <string.h>

#include "client.h"
#include "dixstruct.h"
#include "optional_visual.h"
#include "scrnintstr.h"

static Bool
IsOptional30BitDepth(int depth, int rootDepth)
{
    return depth == 30 && rootDepth != 30;
}

xDepth *
NextConnectionDepth(xDepth *depth)
{
    return (xDepth *) ((char *) (depth + 1) + depth->nVisuals * sizeof(xVisualType));
}

static char *
CreateConnectionInfoWithout30BitVisuals(char *connectionInfo, size_t connectionInfoLength, size_t screensOffset, size_t *length)
{
    int numRoots = ((xConnSetup *) connectionInfo)->numRoots;
    xWindowRoot *root = (xWindowRoot *) (connectionInfo + screensOffset);
    size_t written = screensOffset;
    Bool removedDepth = FALSE;
    char *filteredConnectionInfo;

    filteredConnectionInfo = malloc(connectionInfoLength);
    if (!filteredConnectionInfo)
        return NULL;

    memcpy(filteredConnectionInfo, connectionInfo, screensOffset);

    for (int i = 0; i < numRoots; i++) {
        xWindowRoot *filteredRoot = (xWindowRoot *) (filteredConnectionInfo + written);
        xDepth *depth = (xDepth *) (root + 1);

        *filteredRoot = *root;
        filteredRoot->nDepths = 0;
        written += sizeof(xWindowRoot);

        for (int j = 0; j < root->nDepths; j++) {
            xDepth *nextDepth = NextConnectionDepth(depth);
            size_t depthLength = (char *) nextDepth - (char *) depth;

            if (IsOptional30BitDepth(depth->depth, root->rootDepth)) {
                removedDepth = TRUE;
            } else {
                memcpy(filteredConnectionInfo + written, depth, depthLength);
                written += depthLength;
                filteredRoot->nDepths++;
            }

            depth = nextDepth;
        }

        root = (xWindowRoot *) depth;
    }

    if (!removedDepth) {
        free(filteredConnectionInfo);
        return NULL;
    }

    *length = written;
    return filteredConnectionInfo;
}

static Bool
ClientEnables30BitVisual(ClientPtr client)
{
    static const char *const enableEntries[] = {
        "X_ENABLE_30BIT_VISUAL=1",
        "ENABLE_HDR_WSI=1",
    };

    return ProcessEnvironmentContainsAny(DetermineClientPid(client), enableEntries, ARRAY_SIZE(enableEntries));
}

char *
CreateConnectionInfoForClient(ClientPtr client, char *connectionInfo, size_t connectionInfoLength, size_t screensOffset,
                              size_t *length)
{
    char *connectionInfoWithout30BitVisuals =
        CreateConnectionInfoWithout30BitVisuals(connectionInfo, connectionInfoLength, screensOffset, length);

    client->hide30BitVisual = connectionInfoWithout30BitVisuals && !ClientEnables30BitVisual(client);
    if (!client->hide30BitVisual) {
        free(connectionInfoWithout30BitVisuals);
        return NULL;
    }

    return connectionInfoWithout30BitVisuals;
}

Bool
IsVisualHiddenFromClient(ClientPtr client, ScreenPtr pScreen, VisualID visual)
{
    if (!client->hide30BitVisual)
        return FALSE;

    for (int i = 0; i < pScreen->numDepths; i++) {
        const DepthRec *depth = &pScreen->allowedDepths[i];

        if (!IsOptional30BitDepth(depth->depth, pScreen->rootDepth))
            continue;

        for (int j = 0; j < depth->numVids; j++) {
            if (depth->vids[j] == visual)
                return TRUE;
        }
    }

    return FALSE;
}
