/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Foobar; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

#include "qbsp.h"

/*
====================
DoublesideSurfaceValidGeometry

Shape validation for q3map_doubleside candidates. Keeps malformed
patches/index buffers out of the reverse-copy construction.
====================
*/
static qboolean DoublesideSurfaceValidGeometry(const mapDrawSurface_t *ds)
{
    int i;

    if (ds->numVerts <= 0)
        return qfalse;

    // Mirror FilterDrawsurfsIntoTree() dispatch: miscModel is emitted as
    // MST_TRIANGLE_SOUP even if the patch flag is also set.
    if (ds->miscModel)
    {
        if (ds->numVerts < 3 || ds->numIndexes < 3 || !ds->indexes)
            return qfalse;
        if ((ds->numIndexes % 3) != 0)
            return qfalse;
        for (i = 0; i < ds->numIndexes; i++)
        {
            if (ds->indexes[i] < 0 || ds->indexes[i] >= ds->numVerts)
                return qfalse;
        }
        return qtrue;
    }

    if (ds->patch)
    {
        if (ds->patchWidth <= 1 || ds->patchHeight <= 1)
            return qfalse;
        if (ds->numVerts != ds->patchWidth * ds->patchHeight)
            return qfalse;
        if (ds->numIndexes > 0)
        {
            if (!ds->indexes || (ds->numIndexes % 3) != 0)
                return qfalse;
            for (i = 0; i < ds->numIndexes; i++)
            {
                if (ds->indexes[i] < 0 || ds->indexes[i] >= ds->numVerts)
                    return qfalse;
            }
        }
        return qtrue;
    }

    if (ds->side)
    {
        if (ds->side->planenum < 0 || ds->side->planenum >= nummapplanes)
            return qfalse;
        if ((ds->side->planenum ^ 1) < 0 || (ds->side->planenum ^ 1) >= nummapplanes)
            return qfalse;
        return qtrue;
    }

    return qfalse;
}

/*
====================
IsDoublesideEligible

Locked eligibility gate for q3map_doubleside.
====================
*/
static qboolean IsDoublesideEligible(const mapDrawSurface_t *ds)
{
    const shaderInfo_t *si;
    unsigned int flags;
    unsigned int contents;
    unsigned int rejectFlags;
    unsigned int rejectContents;

    if (!ds->shaderInfo)
        return qfalse;
    si = ds->shaderInfo;

    if (!si->doubleSidedLit)
        return qfalse;
    if (si->twoSided)
        return qfalse;
    if (!si->hasPasses || si->autosprite)
        return qfalse;
    if (si->backShader[0] || si->flareShader[0])
        return qfalse;

    if (ds->flareSurface || ds->isHalo || ds->isDecal || ds->doublesideBack)
        return qfalse;
    if (ds->side && ds->side->backSide)
        return qfalse;

    if (!DoublesideSurfaceValidGeometry(ds))
        return qfalse;

    flags = (unsigned int)si->surfaceFlags;
    contents = (unsigned int)si->contents;
    if (ds->side)
    {
        flags |= (unsigned int)ds->side->surfaceFlags;
        contents |= (unsigned int)ds->side->contents;
    }

    if (!(contents & (unsigned int)CONTENTS_TRANSLUCENT))
        return qfalse;

    rejectFlags = SURF_NODRAW | SURF_SKY | SURF_SKIP | SURF_HINT |
                  SURF_NOLIGHTMAP | SURF_POINTLIGHT;
    if (flags & rejectFlags)
        return qfalse;

    rejectContents = (unsigned int)(CONTENTS_STRUCTURAL | CONTENTS_FOG |
                                    CONTENTS_LAVA | CONTENTS_SLIME |
                                    CONTENTS_WATER | CONTENTS_TRISOUP |
                                    CONTENTS_ORIGIN | CONTENTS_AREAPORTAL |
                                    CONTENTS_CLUSTERPORTAL | CONTENTS_TRIGGER |
                                    CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP |
                                    CONTENTS_BOTCLIP | CONTENTS_NOBOTCLIP |
                                    CONTENTS_DONOTENTER | CONTENTS_MOVER);
    if (contents & rejectContents)
        return qfalse;

    return qtrue;
}

static void NegateVertexNormal(drawVert_t *v)
{
    v->normal[0] = -v->normal[0];
    v->normal[1] = -v->normal[1];
    v->normal[2] = -v->normal[2];
}

/*
====================
CloneDoublesideSurface

Creates the reverse copy of an eligible mapDrawSurface_t. All geometry
buffers are owned by the copy; references (shader, side, brush, epairs,
resolved properties) are inherited.
====================
*/
static void CloneDoublesideSurface(int sourceIndex)
{
    mapDrawSurface_t *src = &mapDrawSurfs[sourceIndex];
    mapDrawSurface_t *dst = AllocDrawSurf();
    int i;

    *dst = *src;

    dst->nextOnShader = NULL;
    dst->doublesideBack = qtrue;
    dst->doublesideSource = sourceIndex;
    dst->lightmapNum = -1;
    dst->lightmapX = dst->lightmapY = 0;
    dst->lightmapWidth = dst->lightmapHeight = 0;
    dst->verts = NULL;
    dst->indexes = NULL;

    // Pre-allocation fallback; allocators recompute this where needed.
    dst->lightmapVecs[2][0] = -dst->lightmapVecs[2][0];
    dst->lightmapVecs[2][1] = -dst->lightmapVecs[2][1];
    dst->lightmapVecs[2][2] = -dst->lightmapVecs[2][2];

    dst->verts = malloc(src->numVerts * sizeof(drawVert_t));
    if (!dst->verts)
        Error("q3map_doubleside: out of memory allocating %d vertices", src->numVerts);

    if (src->miscModel)
    {
        for (i = 0; i < src->numVerts; i++)
        {
            dst->verts[i] = src->verts[i];
            NegateVertexNormal(&dst->verts[i]);
        }

        if (src->numIndexes > 0)
        {
            dst->indexes = malloc(src->numIndexes * sizeof(int));
            if (!dst->indexes)
                Error("q3map_doubleside: out of memory allocating %d indexes", src->numIndexes);
            memcpy(dst->indexes, src->indexes, src->numIndexes * sizeof(int));
            for (i = 0; i + 2 < src->numIndexes; i += 3)
            {
                int t = dst->indexes[i + 1];
                dst->indexes[i + 1] = dst->indexes[i + 2];
                dst->indexes[i + 2] = t;
            }
        }
    }
    else if (src->patch)
    {
        int W = src->patchWidth;
        int H = src->patchHeight;
        int x, y;

        for (y = 0; y < H; y++)
        {
            for (x = 0; x < W; x++)
            {
                dst->verts[y * W + x] = src->verts[y * W + (W - 1 - x)];
                NegateVertexNormal(&dst->verts[y * W + x]);
            }
        }

        if (src->numIndexes > 0)
        {
            dst->indexes = malloc(src->numIndexes * sizeof(int));
            if (!dst->indexes)
                Error("q3map_doubleside: out of memory allocating %d patch indexes", src->numIndexes);
            for (i = 0; i < src->numIndexes; i += 3)
            {
                int map[3];
                int k;
                for (k = 0; k < 3; k++)
                {
                    int sIdx = src->indexes[i + k];
                    int sY = sIdx / W;
                    int sX = sIdx % W;
                    map[k] = sY * W + (W - 1 - sX);
                }
                dst->indexes[i + 0] = map[0];
                dst->indexes[i + 1] = map[2];
                dst->indexes[i + 2] = map[1];
            }
        }
    }
    else
    {
        // Planar brush surface: reverse vertex order and negate normals.
        int n = src->numVerts;
        for (i = 0; i < n; i++)
        {
            dst->verts[i] = src->verts[n - 1 - i];
            NegateVertexNormal(&dst->verts[i]);
        }

        if (src->numIndexes > 0)
        {
            dst->indexes = malloc(src->numIndexes * sizeof(int));
            if (!dst->indexes)
                Error("q3map_doubleside: out of memory allocating %d indexes", src->numIndexes);
            for (i = 0; i < src->numIndexes; i += 3)
            {
                int map[3];
                int k;
                for (k = 0; k < 3; k++)
                    map[k] = (n - 1) - src->indexes[i + k];
                dst->indexes[i + 0] = map[0];
                dst->indexes[i + 1] = map[2];
                dst->indexes[i + 2] = map[1];
            }
        }

        dst->planeNum = src->side->planenum ^ 1;
    }
}

/*
====================
GenerateDoublesideSurfaces

Emits a receiver-only reverse copy for eligible q3map_doubleside surfaces.
Runs after trisoup UV generation and before lightmap allocation/filtering.
====================
*/
void GenerateDoublesideSurfaces(entity_t *e)
{
    int originalCount;
    int eligibleCount = 0;
    int duplicateCount = 0;
    int planarCount = 0;
    int patchCount = 0;
    int trisoupCount = 0;
    int uniqueShaders = 0;
    int i;
    shaderInfo_t **shaders = NULL;
    int firstSurf;

    qprintf("----- GenerateDoublesideSurfaces -----\n");

    originalCount = numMapDrawSurfs;
    firstSurf = e->firstDrawSurf;
    if (firstSurf < 0)
        firstSurf = 0;

    for (i = firstSurf; i < originalCount; i++)
    {
        if (IsDoublesideEligible(&mapDrawSurfs[i]))
            eligibleCount++;
    }

    if (eligibleCount == 0)
        return;

    if (originalCount + eligibleCount > game->maxMapDrawSurfs)
    {
        Error("q3map_doubleside: need %d additional drawsurfs (%d + %d > %d max)",
              eligibleCount, originalCount, eligibleCount, game->maxMapDrawSurfs);
    }

    shaders = malloc(eligibleCount * sizeof(*shaders));
    if (!shaders)
        Error("q3map_doubleside: out of memory");

    for (i = firstSurf; i < originalCount; i++)
    {
        mapDrawSurface_t *src = &mapDrawSurfs[i];
        if (!IsDoublesideEligible(src))
            continue;

        {
            int s;
            qboolean found = qfalse;
            for (s = 0; s < uniqueShaders; s++)
            {
                if (shaders[s] == src->shaderInfo)
                {
                    found = qtrue;
                    break;
                }
            }
            if (!found)
                shaders[uniqueShaders++] = src->shaderInfo;
        }

        if (src->patch)
            patchCount++;
        else if (src->miscModel)
            trisoupCount++;
        else
            planarCount++;

        CloneDoublesideSurface(i);
        duplicateCount++;
    }

    free(shaders);

    if (duplicateCount > 0)
    {
        _printf("Doubleside: %d surfaces from %d shaders\n", duplicateCount, uniqueShaders);
        qprintf("  planar: %d, patch: %d, trisoup: %d\n",
                planarCount, patchCount, trisoupCount);
    }
}
