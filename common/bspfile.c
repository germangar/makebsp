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

#include <limits.h>
#include "cmdlib.h"
#include "mathlib.h"
#include "bspfile.h"
#include "../shared/globals.h"
#include "scriplib.h"
#include "../shared/globals.h"

void GetLeafNums(void);

typedef struct
{
    int planeNum;
    int shaderNum;
} ibspBrushSide_t;

typedef struct
{
    vec3_t xyz;
    float st[2];
    float lightmap[2];
    vec3_t normal;
    byte color[4];
} ibspDrawVert_t;

typedef struct
{
    int shaderNum;
    int fogNum;
    int surfaceType;

    int firstVert;
    int numVerts;

    int firstIndex;
    int numIndexes;

    int lightmapNum;
    int lightmapX, lightmapY;
    int lightmapWidth, lightmapHeight;

    vec3_t lightmapOrigin;
    vec3_t lightmapVecs[3];

    int patchWidth;
    int patchHeight;
} ibspSurface_t;

//=============================================================================

int nummodels;
dmodel_t dmodels[MAX_MAP_MODELS];

int numShaders;
dshader_t dshaders[MAX_MAP_SHADERS];

int entdatasize;
char dentdata[MAX_MAP_ENTSTRING];

int numleafs;
dleaf_t *dleafs = NULL;

int numplanes;
dplane_t *dplanes = NULL;

int numnodes;
dnode_t *dnodes = NULL;

int numleafsurfaces;
int *dleafsurfaces = NULL;

int numleafbrushes;
int *dleafbrushes = NULL;

int numbrushes;
dbrush_t dbrushes[MAX_MAP_BRUSHES];

int numbrushsides;
dbrushside_t *dbrushsides = NULL;

int numLightBytes;
byte *lightBytes = NULL;

int numGridPoints;
bspGridPoint_t *gridData = NULL;

int numLightArray;
unsigned short *lightArray = NULL;

byte *gridInvalidMask = NULL;

/*
================
IsFBSPVersion

FBSP family versions (1 and the WIP 2) share the lump layout. Version 2
adds the mandatory lightgrid invalid-cell sentinel; version 1 never
carries it.
================
*/
qboolean IsFBSPVersion(int version)
{
    return (version == 1 || version == FBSP_VERSION_2) ? qtrue : qfalse;
}

int numVisBytes;
byte visBytes[MAX_MAP_VISIBILITY];

int numDrawVerts;
drawVert_t *drawVerts = NULL;

int numDrawIndexes;
int *drawIndexes = NULL;

int numDrawSurfaces;
dsurface_t *drawSurfaces = NULL;

int numFogs;
dfog_t dfogs[MAX_MAP_FOGS];

//=============================================================================

/*
=============
SwapBlock

If all values are 32 bits, this can be used to swap everything
=============
*/
void SwapBlock(int *block, int sizeOfBlock)
{
    int i;

    sizeOfBlock >>= 2;
    for (i = 0; i < sizeOfBlock; i++)
    {
        block[i] = LittleLong(block[i]);
    }
}

int CopyLump(dheader_t *header, int lump, void *dest, int size)
{
    int length, ofs;

    length = header->lumps[lump].filelen;
    ofs = header->lumps[lump].fileofs;

    if (length % size)
    {
        Error("LoadBSPFile: odd lump size");
    }

    if (dest)
    {
        memcpy(dest, (byte *)header + ofs, length);
    }

    return length / size;
}

/*
=============
LoadBSPFile
=============
*/
void LoadBSPFile(const char *filename)
{
    dheader_t *header;
    int i, j, k;
    int ident, version;

    // load the file header
    LoadFile(filename, (void **)&header);

    ident = LittleLong(header->ident);
    version = LittleLong(header->version);

    // Check if the current game profile already matches this BSP format.
    // This allows the -game switch to take precedence over automatic detection.
    if (game)
    {
        int activeIdent = *(int *)game->bspIdent;
        if (ident != activeIdent || version != (int)game->bspVersion)
        {
            game = NULL;
        }
    }

    if (!game)
    {
        for (i = numGames - 1; i >= 0; i--)
        {
            int gameIdent = *(int *)gameTemplates[i].bspIdent;
            if (ident == gameIdent && version == (int)gameTemplates[i].bspVersion)
            {
                game = &gameTemplates[i];
                break;
            }
        }
    }

    if (!game)
    {
        // The FBSP family check refines the diagnostic: a FBSP file of an
        // unknown version must NOT silently bind to a known-version template,
        // since a rewrite would demote the file's format (e.g. a version 2
        // file re-emitted as version 1, losing the invalid-cell sentinel).
        int fbspIdent = *(int *)gameTemplates[0].bspIdent;
        if (ident == fbspIdent && !IsFBSPVersion(version))
        {
            Error("%s is an unsupported FBSP version %d (known: 1, %d)", filename, version, FBSP_VERSION_2);
        }
        Error("%s is an unknown BSP format (ident: %c%c%c%c, version: %d)", filename,
              ident & 0xFF, (ident >> 8) & 0xFF, (ident >> 16) & 0xFF,
              (ident >> 24) & 0xFF, version);
    }

    // swap the header
    for (i = 0; i < game->lumpCount; i++)
    {
        header->lumps[i].fileofs = LittleLong(header->lumps[i].fileofs);
        header->lumps[i].filelen = LittleLong(header->lumps[i].filelen);
    }

#define ALLOC_AND_COPY_LUMP(header, lump, dest, type, num) \
    do { \
        num = CopyLump(header, lump, NULL, sizeof(type)); \
        if (num > 0) { \
            dest = malloc(num * sizeof(type)); \
            CopyLump(header, lump, dest, sizeof(type)); \
        } else { \
            dest = NULL; \
        } \
    } while(0)

    numShaders = CopyLump(header, LUMP_SHADERS, dshaders, sizeof(dshader_t));
    nummodels = CopyLump(header, LUMP_MODELS, dmodels, sizeof(dmodel_t));
    ALLOC_AND_COPY_LUMP(header, LUMP_PLANES, dplanes, dplane_t, numplanes);
    ALLOC_AND_COPY_LUMP(header, LUMP_LEAFS, dleafs, dleaf_t, numleafs);
    ALLOC_AND_COPY_LUMP(header, LUMP_NODES, dnodes, dnode_t, numnodes);
    ALLOC_AND_COPY_LUMP(header, LUMP_LEAFSURFACES, dleafsurfaces, int, numleafsurfaces);
    ALLOC_AND_COPY_LUMP(header, LUMP_LEAFBRUSHES, dleafbrushes, int, numleafbrushes);
    numbrushes = CopyLump(header, LUMP_BRUSHES, dbrushes, sizeof(dbrush_t));

    if (ident == FBSP_IDENT)
    {
        ALLOC_AND_COPY_LUMP(header, LUMP_BRUSHSIDES, dbrushsides, dbrushside_t, numbrushsides);
        ALLOC_AND_COPY_LUMP(header, LUMP_DRAWVERTS, drawVerts, drawVert_t, numDrawVerts);
        ALLOC_AND_COPY_LUMP(header, LUMP_SURFACES, drawSurfaces, dsurface_t, numDrawSurfaces);
        ALLOC_AND_COPY_LUMP(header, LUMP_LIGHTGRID, gridData, bspGridPoint_t, numGridPoints);
        
        numLightArray = CopyLump(header, LUMP_LIGHTARRAY, NULL, 2);
        if (numLightArray > 0) {
            lightArray = malloc(numLightArray * 2);
            CopyLump(header, LUMP_LIGHTARRAY, lightArray, 2);
        } else {
            lightArray = NULL;
        }

        // The on-disk FBSP lightgrid is palette-compressed: gridData holds
        // only the unique points and lightArray maps every grid cell to its
        // palette index. Expand to the canonical in-memory form (one point
        // per cell) so the shared CompressGrid() in WriteBSPFile
        // re-compresses losslessly. Without this, loading an already-lit
        // BSP and writing it back (makebsp -onlyents) would treat the
        // palette as the full cell grid and destroy the cell mapping.
        if (numLightArray > 0 && numGridPoints > 0)
        {
            bspGridPoint_t *expanded = malloc(numLightArray * sizeof(bspGridPoint_t));
            if (!expanded)
                Error("LoadBSPFile: lightgrid expansion failed");

            // Preserve the invalid-cell sentinel across loads: 0xFFFF entries
            // expand to zeroed (black) cells and are recorded in gridInvalidMask
            // so a plain rewrite (-onlyents, -vis, -light re-bake) re-emits them
            // faithfully instead of dragging them into the palette dedup.
            if (gridInvalidMask)
                free(gridInvalidMask);
            gridInvalidMask = malloc(numLightArray * sizeof(byte));
            if (!gridInvalidMask)
                Error("LoadBSPFile: gridInvalidMask alloc failed");
            memset(gridInvalidMask, 0, numLightArray * sizeof(byte));

            for (i = 0; i < numLightArray; i++)
            {
                int idx = lightArray[i];
                if (idx == LIGHTGRID_INVALID_INDEX)
                {
                    memset(&expanded[i], 0, sizeof(expanded[i]));
                    gridInvalidMask[i] |= GRID_FLAG_INVALID;
                    continue;
                }
                if (idx < 0 || idx >= numGridPoints)
                    idx = 0; // corrupt index guard
                expanded[i] = gridData[idx];
            }
            free(gridData);
            gridData = expanded;
            numGridPoints = numLightArray;
            // lightArray is kept as loaded; CompressGrid() frees and
            // rebuilds it at write time
        }
    }
    else
    {
        ibspBrushSide_t *isides;
        numbrushsides = CopyLump(header, LUMP_BRUSHSIDES, NULL, sizeof(ibspBrushSide_t));
        isides = malloc(numbrushsides * sizeof(ibspBrushSide_t));
        CopyLump(header, LUMP_BRUSHSIDES, isides, sizeof(ibspBrushSide_t));
        
        dbrushsides = malloc(numbrushsides * sizeof(dbrushside_t));
        for (i = 0; i < numbrushsides; i++)
        {
            dbrushsides[i].planeNum = isides[i].planeNum;
            dbrushsides[i].shaderNum = isides[i].shaderNum;
            dbrushsides[i].surfaceNum = -1;
        }
        free(isides);

        // up-convert IBSP
        ibspDrawVert_t *iv;
        int numiv = CopyLump(header, LUMP_DRAWVERTS, NULL, sizeof(ibspDrawVert_t));
        iv = malloc(numiv * sizeof(ibspDrawVert_t));
        CopyLump(header, LUMP_DRAWVERTS, iv, sizeof(ibspDrawVert_t));
        numDrawVerts = numiv;
        
        drawVerts = malloc(numDrawVerts * sizeof(drawVert_t));
        for (i = 0; i < numiv; i++)
        {
            memset(&drawVerts[i], 0, sizeof(drawVerts[i]));
            VectorCopy(iv[i].xyz, drawVerts[i].xyz);
            drawVerts[i].st[0] = iv[i].st[0];
            drawVerts[i].st[1] = iv[i].st[1];
            drawVerts[i].lightmap[0][0] = iv[i].lightmap[0];
            drawVerts[i].lightmap[0][1] = iv[i].lightmap[1];
            VectorCopy(iv[i].normal, drawVerts[i].normal);
            for (j = 0; j < 4; j++)
            {
                drawVerts[i].color[0][j] = iv[i].color[j];
            }
            // initialize auxiliary layers
            for (j = 1; j < 4; j++)
            {
                drawVerts[i].lightmap[j][0] = 0;
                drawVerts[i].lightmap[j][1] = 0;
                for (k = 0; k < 4; k++)
                {
                    drawVerts[i].color[j][k] = 255;
                }
            }
        }
        free(iv);

        ibspSurface_t *is;
        int numis = CopyLump(header, LUMP_SURFACES, NULL, sizeof(ibspSurface_t));
        is = malloc(numis * sizeof(ibspSurface_t));
        CopyLump(header, LUMP_SURFACES, is, sizeof(ibspSurface_t));
        numDrawSurfaces = numis;
        
        drawSurfaces = malloc(numDrawSurfaces * sizeof(dsurface_t));
        for (i = 0; i < numis; i++)
        {
            memset(&drawSurfaces[i], 0, sizeof(drawSurfaces[i]));
            drawSurfaces[i].shaderNum = is[i].shaderNum;
            drawSurfaces[i].fogNum = is[i].fogNum;
            drawSurfaces[i].surfaceType = is[i].surfaceType;
            drawSurfaces[i].firstVert = is[i].firstVert;
            drawSurfaces[i].numVerts = is[i].numVerts;
            drawSurfaces[i].firstIndex = is[i].firstIndex;
            drawSurfaces[i].numIndexes = is[i].numIndexes;

            drawSurfaces[i].lightmapNum[0] = is[i].lightmapNum;
            drawSurfaces[i].lightmapStyles[0] = 0; // LS_NORMAL
            drawSurfaces[i].vertexStyles[0] = 0;
            for (j = 1; j < 4; j++)
            {
                drawSurfaces[i].lightmapNum[j] = -1;
                drawSurfaces[i].lightmapStyles[j] = 0xFF; // LS_NONE
                drawSurfaces[i].vertexStyles[j] = 0xFF;
            }
            drawSurfaces[i].lightmapOffset[0][0] = is[i].lightmapX;
            drawSurfaces[i].lightmapOffset[0][1] = is[i].lightmapY;
            drawSurfaces[i].lightmapWidth = is[i].lightmapWidth;
            drawSurfaces[i].lightmapHeight = is[i].lightmapHeight;
            VectorCopy(is[i].lightmapOrigin, drawSurfaces[i].lightmapOrigin);
            for (j = 0; j < 3; j++)
                VectorCopy(is[i].lightmapVecs[j], drawSurfaces[i].lightmapVecs[j]);
            drawSurfaces[i].patchWidth = is[i].patchWidth;
            drawSurfaces[i].patchHeight = is[i].patchHeight;
        }
        free(is);

        v46GridPoint_t *ig;
        int numig = CopyLump(header, LUMP_LIGHTGRID, NULL, 8);
        ig = malloc(numig * 8);
        CopyLump(header, LUMP_LIGHTGRID, ig, 8);
        numGridPoints = numig;
        
        gridData = malloc(numGridPoints * sizeof(bspGridPoint_t));
        for (i = 0; i < numig; i++)
        {
            memset(&gridData[i], 0, sizeof(gridData[i]));
            VectorCopy(ig[i].ambient, gridData[i].ambient[0]);
            VectorCopy(ig[i].directed, gridData[i].directed[0]);
            gridData[i].latLong[0] = ig[i].latLong[0];
            gridData[i].latLong[1] = ig[i].latLong[1];
            gridData[i].styles[0] = 0;    // LS_NORMAL
            gridData[i].styles[1] = 0xFF; // LS_NONE
            gridData[i].styles[2] = 0xFF;
            gridData[i].styles[3] = 0xFF;
        }
        free(ig);
        numLightArray = 0;
    }

    numFogs = CopyLump(header, LUMP_FOGS, dfogs, sizeof(dfog_t));
    ALLOC_AND_COPY_LUMP(header, LUMP_DRAWINDEXES, drawIndexes, int, numDrawIndexes);

    if (header->lumps[LUMP_VISIBILITY].filelen > MAX_MAP_VISIBILITY)
        Error("LoadBSPFile: visibility lump (%i bytes) exceeds MAX_MAP_VISIBILITY (%i)",
              header->lumps[LUMP_VISIBILITY].filelen, MAX_MAP_VISIBILITY);
    numVisBytes = CopyLump(header, LUMP_VISIBILITY, visBytes, 1);
    
    numLightBytes = CopyLump(header, LUMP_LIGHTMAPS, NULL, 1);
    if (numLightBytes)
    {
        if (lightBytes) Q_Free(lightBytes);
        lightBytes = Q_Alloc(numLightBytes);
        if (!lightBytes) Error("Failed to allocate %d bytes for lightBytes", numLightBytes);
        CopyLump(header, LUMP_LIGHTMAPS, lightBytes, 1);
    }
    else
    {
        if (lightBytes) { Q_Free(lightBytes); lightBytes = NULL; }
    }

    entdatasize = CopyLump(header, LUMP_ENTITIES, dentdata, 1);

    free(header); // everything has been copied out

    // swap everything
}

//============================================================================

#define LG_EPSILON 4

qboolean GridPointEqual(bspGridPoint_t *p1, bspGridPoint_t *p2)
{
    int i, j;

    for (i = 0; i < 4; i++)
    {
        if (p1->styles[i] != p2->styles[i])
            return qfalse;
        for (j = 0; j < 3; j++)
        {
            if (abs((int)p1->ambient[i][j] - (int)p2->ambient[i][j]) > LG_EPSILON)
                return qfalse;
            if (abs((int)p1->directed[i][j] - (int)p2->directed[i][j]) > LG_EPSILON)
                return qfalse;
        }
    }

    for (i = 0; i < 2; i++)
    {
        int d = abs((int)p1->latLong[i] - (int)p2->latLong[i]);
        if (d > LG_EPSILON && d < (255 - LG_EPSILON))
            return qfalse;
    }

    return qtrue;
}

void CompressGrid(void)
{
    int i, j;
    bspGridPoint_t *palette;
    int numPalette = 0;
    int maxPalette;
    qboolean flagInvalid;

    if (!IsFBSPVersion(game->bspVersion))
        return;
    if (numGridPoints == 0)
        return;

    _printf("--- CompressGrid ---\n");

    // Extended capability: invalid-cell marking. In FBSP version 2 the
    // sentinel is part of the format: fully buried lattice positions carry
    // the LIGHTGRID_INVALID_INDEX sentinel in LIGHTARRAY instead of a
    // palette entry (see bsp_extended_capabilities.md). Version 1 files
    // never carry it. The _lightgridFlagInvalid worldspawn key injected at
    // write time is informational; the BSP version is authoritative.
    flagInvalid = (game->bspVersion == FBSP_VERSION_2) ? qtrue : qfalse;

    // With the feature on, 0xFFFF is reserved so palette indices must stay
    // below it; without it the full unsigned short range is available.
    // Either way, fail with a clean error instead of silently wrapping the
    // index (the old code truncated and corrupted the lightArray).
    maxPalette = flagInvalid ? 0xFFFF : 0x10000;

    numLightArray = numGridPoints; // Store original grid count
    palette = malloc(numGridPoints * sizeof(bspGridPoint_t));

    if (lightArray) free(lightArray);
    lightArray = malloc(numGridPoints * sizeof(unsigned short));
    if (!lightArray) Error("CompressGrid: malloc failed for lightArray");

    for (i = 0; i < numGridPoints; i++)
    {
        if (flagInvalid && gridInvalidMask && (gridInvalidMask[i] & GRID_FLAG_INVALID))
        {
            lightArray[i] = LIGHTGRID_INVALID_INDEX;
            continue;
        }

        for (j = 0; j < numPalette; j++)
        {
            if (GridPointEqual(&gridData[i], &palette[j]))
            {
                break;
            }
        }
        if (j == numPalette)
        {
            if (numPalette >= maxPalette)
                Error("CompressGrid: lightgrid palette exhausted (%i unique cells). "
                      "Increase the gridsize to reduce the cell count.", numPalette);
            j = numPalette++;
            palette[j] = gridData[i];
        }
        lightArray[i] = (unsigned short)j;
    }

    _printf("%i points compressed to %i unique points\n", numGridPoints, numPalette);

    memcpy(gridData, palette, numPalette * sizeof(bspGridPoint_t));
    numGridPoints = numPalette;

    free(palette);
}

/*
=============
AddLump
=============
*/
void AddLump(FILE *bspfile, dheader_t *header, int lumpnum, const void *data, int len)
{
    lump_t *lump;

    lump = &header->lumps[lumpnum];

    lump->fileofs = LittleLong(ftell(bspfile));
    lump->filelen = LittleLong(len);
    SafeWrite(bspfile, data, (len + 3) & ~3);
}

/*
=============
BSP_AllocateForWrite

Allocates the massive global BSP arrays to their maximum bucket size
as defined by the current game profile. This is required for makebsp
which builds the map from scratch.
=============
*/
void BSP_AllocateForWrite(void)
{
    if (!game)
        Error("BSP_AllocateForWrite: game profile not set");

    dleafs = malloc(game->maxMapLeafs * sizeof(dleaf_t));
    dplanes = malloc(game->maxMapPlanes * sizeof(dplane_t));
    dnodes = malloc(game->maxMapNodes * sizeof(dnode_t));
    dleafsurfaces = malloc(game->maxMapLeafSurfaces * sizeof(int));
    dleafbrushes = malloc(game->maxMapLeafBrushes * sizeof(int));
    dbrushsides = malloc(game->maxMapBrushSides * sizeof(dbrushside_t));
    
    // Lightgrid (uses MAX_MAP_LIGHTGRID natively, but we allocate based on standard 33MB / 2MB scale)
    // Note: gridData limit is not in game_t right now, but we'll allocate it based on MAX_MAP_LIGHTGRID.
    gridData = malloc(MAX_MAP_LIGHTGRID);
    lightArray = malloc(MAX_MAP_LIGHTGRID);

    drawVerts = malloc(game->maxMapDrawVerts * sizeof(drawVert_t));
    drawIndexes = malloc(game->maxMapDrawIndexes * sizeof(int));
    drawSurfaces = malloc(game->maxMapDrawSurfs * sizeof(dsurface_t));

    if (!dleafs || !dplanes || !dnodes || !dleafsurfaces || !dleafbrushes || !dbrushsides || 
        !gridData || !lightArray || !drawVerts || !drawIndexes || !drawSurfaces)
    {
        Error("BSP_AllocateForWrite: Failed to allocate massive global BSP arrays. Out of memory.");
    }
}

static int drawIndexesCapacity = 0;

void EnsureDrawIndexesCapacity(int required)
{
    if (drawIndexesCapacity == 0)
        drawIndexesCapacity = game->maxMapDrawIndexes;
    if (required <= drawIndexesCapacity)
        return;

    int newCap = drawIndexesCapacity > 0 ? drawIndexesCapacity : 0x100000;
    while (newCap < required)
    {
        if (newCap > INT_MAX / 2)
            Error("EnsureDrawIndexesCapacity: capacity overflow (%d)", required);
        newCap *= 2;
    }

    int *newBuf = realloc(drawIndexes, (size_t)newCap * sizeof(int));
    if (!newBuf)
        Error("EnsureDrawIndexesCapacity: out of memory (%d indexes)", newCap);

    drawIndexes = newBuf;
    drawIndexesCapacity = newCap;
}

/*
=============
CompactVisData

Post-vis PVS compaction: clusters whose visibility rows AND incoming
columns are both byte-identical are merged into one row and all cluster
indices renumbered, shrinking the visdata lump. Row equality alone is not
sufficient: computed PVS is slightly asymmetric at grazing boundaries, so
a third cluster may see A without seeing B even when A and B see exactly
the same things. Requiring column equality as well makes the merge exact
- the PVS relation is preserved bit for bit. Runs at BSP write time,
covering the inline vis, -visonly, and the makelight round trip alike;
a no-op on data without mergeable rows.
=============
*/
#define PVS_HEADER_SIZE 8

static byte *g_cvdRows;
static int g_cvdLeafbytes, g_cvdValidbytes;
static unsigned int *g_cvdHashes;

static int CompactRowCmp(const void *a, const void *b)
{
    int ia = *(const int *)a, ib = *(const int *)b;

    if (g_cvdHashes[ia] != g_cvdHashes[ib])
        return g_cvdHashes[ia] < g_cvdHashes[ib] ? -1 : 1;
    return memcmp(g_cvdRows + ia * g_cvdLeafbytes,
                  g_cvdRows + ib * g_cvdLeafbytes, g_cvdValidbytes);
}

// all clusters' visibility bits at positions a and b must agree
static qboolean CompactColumnsMatch(int a, int b, int numclusters)
{
    int r;

    for (r = 0; r < numclusters; r++)
    {
        byte *row = g_cvdRows + r * g_cvdLeafbytes;
        if (((row[a >> 3] >> (a & 7)) & 1) != ((row[b >> 3] >> (b & 7)) & 1))
            return qfalse;
    }
    return qtrue;
}

static void CompactVisData(void)
{
    int numclusters, leafbytes, validbytes, newleafbytes;
    int i, n, unique, newcount, colrep;
    unsigned int *hashes;
    int *order, *remap, *rep;
    byte *newvis;

    if (numVisBytes <= PVS_HEADER_SIZE)
        return;

    numclusters = ((int *)visBytes)[0];
    leafbytes = ((int *)visBytes)[1];
    if (numclusters <= 0 || leafbytes <= 0 ||
        numVisBytes < PVS_HEADER_SIZE + numclusters * leafbytes)
        return;
    validbytes = (numclusters + 7) >> 3;

    hashes = malloc(numclusters * sizeof(*hashes));
    order = malloc(numclusters * sizeof(*order));
    remap = malloc(numclusters * sizeof(*remap));
    if (!hashes || !order || !remap)
        Error("CompactVisData: alloc failed");

    // hash each row (FNV-1a over the valid bits)
    for (i = 0; i < numclusters; i++)
    {
        unsigned int h = 2166136261u;
        byte *row = visBytes + PVS_HEADER_SIZE + i * leafbytes;
        for (n = 0; n < validbytes; n++)
        {
            h ^= row[n];
            h *= 16777619u;
        }
        hashes[i] = h;
        order[i] = i;
    }

    // sort row indices: identical rows end up adjacent
    g_cvdRows = visBytes + PVS_HEADER_SIZE;
    g_cvdLeafbytes = leafbytes;
    g_cvdValidbytes = validbytes;
    g_cvdHashes = hashes;
    qsort(order, numclusters, sizeof(order[0]), CompactRowCmp);

    // walk sorted order: rows identical AND incoming columns identical
    // merge into one cluster; column equality is transitive so checking
    // against the group's last accepted member is sufficient
    unique = 1;
    remap[order[0]] = 0;
    colrep = order[0];
    for (i = 1; i < numclusters; i++)
    {
        int cur = order[i];
        if (hashes[cur] == hashes[colrep] &&
            memcmp(visBytes + PVS_HEADER_SIZE + colrep * leafbytes,
                   visBytes + PVS_HEADER_SIZE + cur * leafbytes,
                   validbytes) == 0 &&
            CompactColumnsMatch(colrep, cur, numclusters))
        {
            remap[cur] = remap[colrep]; // exact merge with the group
        }
        else
        {
            remap[cur] = unique++;
            colrep = cur; // starts a new group
        }
    }

    if (unique == numclusters)
    {
        free(hashes);
        free(order);
        free(remap);
        return; // nothing to compact
    }

    newcount = unique;
    newleafbytes = ((newcount + 63) & ~63) >> 3;

    rep = malloc(newcount * sizeof(*rep));
    newvis = malloc(PVS_HEADER_SIZE + newcount * newleafbytes);
    if (!rep || !newvis)
        Error("CompactVisData: alloc failed (2)");
    memset(newvis, 0, PVS_HEADER_SIZE + newcount * newleafbytes);
    ((int *)newvis)[0] = newcount;
    ((int *)newvis)[1] = newleafbytes;

    // group representatives: first member of each run in sorted order
    rep[remap[order[0]]] = order[0];
    for (i = 1; i < numclusters; i++)
    {
        if (remap[order[i]] != remap[order[i - 1]])
            rep[remap[order[i]]] = order[i];
    }

    // rebuild each unique row with renumbered bits
    for (n = 0; n < newcount; n++)
    {
        byte *src = visBytes + PVS_HEADER_SIZE + rep[n] * leafbytes;
        byte *dst = newvis + PVS_HEADER_SIZE + n * newleafbytes;
        for (i = 0; i < numclusters; i++)
        {
            if (src[i >> 3] & (1 << (i & 7)))
            {
                int nn = remap[i];
                dst[nn >> 3] |= (1 << (nn & 7));
            }
        }
    }

    memcpy(visBytes, newvis, PVS_HEADER_SIZE + newcount * newleafbytes);
    numVisBytes = PVS_HEADER_SIZE + newcount * newleafbytes;
    free(newvis);

    // renumber the leaf cluster references
    for (i = 0; i < numleafs; i++)
    {
        if (dleafs[i].cluster >= 0 && dleafs[i].cluster < numclusters)
            dleafs[i].cluster = remap[dleafs[i].cluster];
    }

    _printf("Compacted PVS: %i clusters -> %i unique (%i duplicate rows removed)\n",
            numclusters, newcount, numclusters - newcount);

    free(hashes);
    free(order);
    free(remap);
    free(rep);
}

/*
=============
WriteBSPFile

Swaps the bsp file in place, so it should not be referenced again
=============
*/
void WriteBSPFile(const char *filename)
{
    dheader_t outheader, *header;
    FILE *bspfile;
    int i, j;

    _printf("--- WriteBSPFile ---\n");

    header = &outheader;
    memset(header, 0, sizeof(dheader_t));

    // identifier and version from game
    header->ident = LittleLong(*(int *)game->bspIdent);
    header->version = LittleLong(game->bspVersion);

    // Zero the unused lightmap/vertex-color style channels (1..3). The
    // pipeline only fills style 0; the rest carried uninitialized heap
    // bytes into the BSP. The engine never samples unused styles, but the
    // garbage broke reproducible builds (byte-diffs between identical
    // compiles) and leaked heap memory into distributed files.
    for (i = 0; i < numDrawVerts; i++)
    {
        memset(&drawVerts[i].lightmap[1][0], 0,
               sizeof(drawVerts[i].lightmap) - sizeof(drawVerts[i].lightmap[0]));
        memset(&drawVerts[i].color[1][0], 0,
               sizeof(drawVerts[i].color) - sizeof(drawVerts[i].color[0]));
    }

    // Zero the lightmap UVs of surfaces without a lightmap atlas
    // (lightmapNum[0] < 0, e.g. q3map_nolightmap decal patches): their
    // lm[0] was never assigned, so uninitialized heap bytes rode into the
    // BSP. The engine never samples lm coords for such surfaces, but the
    // garbage broke build reproducibility.
    for (i = 0; i < numDrawSurfaces; i++)
    {
        if (drawSurfaces[i].lightmapNum[0] >= 0)
            continue;
        for (j = drawSurfaces[i].firstVert;
             j < drawSurfaces[i].firstVert + drawSurfaces[i].numVerts; j++)
            memset(&drawVerts[j].lightmap[0][0], 0, sizeof(drawVerts[j].lightmap[0]));
    }

    // merge byte-identical PVS rows and renumber clusters (exact, no-op
    // when there are no duplicates)
    CompactVisData();

    // Extended capability: the invalid-cell sentinel convention (LIGHTARRAY
    // 0xFFFF) is structural to FBSP version 2. The _lightgridFlagInvalid key
    // is injected informationally there (the BSP version is authoritative);
    // version 1 rewrites strip stale keys from earlier experimental builds
    // since they no longer carry the sentinel.
    if (IsFBSPVersion(game->bspVersion))
    {
        if (game->bspVersion == FBSP_VERSION_2)
            SetKeyValue(&entities[0], "_lightgridFlagInvalid", "1");
        else
            RemoveKeyValue(&entities[0], "_lightgridFlagInvalid");
    }

    // swap everything in place (internal format)

    bspfile = SafeOpenWrite(filename);
    SafeWrite(bspfile, header, sizeof(dheader_t)); // overwritten later

    // UnparseEntities...
    UnparseEntities();
    AddLump(bspfile, header, LUMP_ENTITIES, dentdata, entdatasize);

    AddLump(bspfile, header, LUMP_SHADERS, dshaders, numShaders * sizeof(dshader_t));
    AddLump(bspfile, header, LUMP_PLANES, dplanes, numplanes * sizeof(dplane_t));
    AddLump(bspfile, header, LUMP_LEAFS, dleafs, numleafs * sizeof(dleaf_t));
    AddLump(bspfile, header, LUMP_NODES, dnodes, numnodes * sizeof(dnode_t));
    AddLump(bspfile, header, LUMP_BRUSHES, dbrushes, numbrushes * sizeof(dbrush_t));

    if (IsFBSPVersion(game->bspVersion))
    {
        // FBSP: engine expects dbrushside_t (12 bytes: planeNum, shaderNum, surfaceNum)
        AddLump(bspfile, header, LUMP_BRUSHSIDES, dbrushsides, numbrushsides * sizeof(dbrushside_t));
    }
    else
    {
        // IBSP: standard 8-byte brushsides
        ibspBrushSide_t *isides = malloc(numbrushsides * sizeof(ibspBrushSide_t));
        for (int k = 0; k < numbrushsides; k++)
        {
            isides[k].planeNum = dbrushsides[k].planeNum;
            isides[k].shaderNum = dbrushsides[k].shaderNum;
        }
        AddLump(bspfile, header, LUMP_BRUSHSIDES, isides, numbrushsides * sizeof(ibspBrushSide_t));
        free(isides);
    }
    AddLump(bspfile, header, LUMP_LEAFSURFACES, dleafsurfaces, numleafsurfaces * sizeof(dleafsurfaces[0]));
    AddLump(bspfile, header, LUMP_LEAFBRUSHES, dleafbrushes, numleafbrushes * sizeof(dleafbrushes[0]));
    AddLump(bspfile, header, LUMP_MODELS, dmodels, nummodels * sizeof(dmodel_t));
    AddLump(bspfile, header, LUMP_DRAWINDEXES, drawIndexes, numDrawIndexes * sizeof(drawIndexes[0]));
    AddLump(bspfile, header, LUMP_VISIBILITY, visBytes, numVisBytes);
    AddLump(bspfile, header, LUMP_LIGHTMAPS, lightBytes, numLightBytes);
    AddLump(bspfile, header, LUMP_FOGS, dfogs, numFogs * sizeof(dfog_t));

    if (IsFBSPVersion(game->bspVersion))
    {
        // FBSP (v1 and v2 share the lump layout)
        CompressGrid();
        AddLump(bspfile, header, LUMP_DRAWVERTS, drawVerts, numDrawVerts * sizeof(drawVert_t));
        AddLump(bspfile, header, LUMP_SURFACES, drawSurfaces, numDrawSurfaces * sizeof(dsurface_t));
        AddLump(bspfile, header, LUMP_LIGHTGRID, gridData, numGridPoints * sizeof(bspGridPoint_t));
        AddLump(bspfile, header, LUMP_LIGHTARRAY, lightArray, numLightArray * 2);
    }
    else
    {
        // IBSP v46
        // We need to down-convert.

        ibspDrawVert_t *iv = malloc(numDrawVerts * sizeof(ibspDrawVert_t));
        for (i = 0; i < numDrawVerts; i++)
        {
            VectorCopy(drawVerts[i].xyz, iv[i].xyz);
            iv[i].st[0] = LittleFloat(drawVerts[i].st[0]);
            iv[i].st[1] = LittleFloat(drawVerts[i].st[1]);
            iv[i].lightmap[0] = LittleFloat(drawVerts[i].lightmap[0][0]);
            iv[i].lightmap[1] = LittleFloat(drawVerts[i].lightmap[0][1]);
            VectorCopy(drawVerts[i].normal, iv[i].normal);
            for (j = 0; j < 3; j++)
            {
                iv[i].xyz[j] = LittleFloat(iv[i].xyz[j]);
                iv[i].normal[j] = LittleFloat(iv[i].normal[j]);
                iv[i].color[j] = drawVerts[i].color[0][j];
            }
            iv[i].color[3] = drawVerts[i].color[0][3];
        }
        AddLump(bspfile, header, LUMP_DRAWVERTS, iv, numDrawVerts * sizeof(ibspDrawVert_t));
        free(iv);

        ibspSurface_t *is = malloc(numDrawSurfaces * sizeof(ibspSurface_t));
        for (i = 0; i < numDrawSurfaces; i++)
        {
            is[i].shaderNum = LittleLong(drawSurfaces[i].shaderNum);
            is[i].fogNum = LittleLong(drawSurfaces[i].fogNum);
            is[i].surfaceType = LittleLong(drawSurfaces[i].surfaceType);
            is[i].firstVert = LittleLong(drawSurfaces[i].firstVert);
            is[i].numVerts = LittleLong(drawSurfaces[i].numVerts);
            is[i].firstIndex = LittleLong(drawSurfaces[i].firstIndex);
            is[i].numIndexes = LittleLong(drawSurfaces[i].numIndexes);
            is[i].lightmapNum = LittleLong(drawSurfaces[i].lightmapNum[0]);
            is[i].lightmapX = LittleLong(drawSurfaces[i].lightmapOffset[0][0]);
            is[i].lightmapY = LittleLong(drawSurfaces[i].lightmapOffset[0][1]);
            is[i].lightmapWidth = LittleLong(drawSurfaces[i].lightmapWidth);
            is[i].lightmapHeight = LittleLong(drawSurfaces[i].lightmapHeight);
            for (j = 0; j < 3; j++)
            {
                is[i].lightmapOrigin[j] = LittleFloat(drawSurfaces[i].lightmapOrigin[j]);
                is[i].lightmapVecs[0][j] = LittleFloat(drawSurfaces[i].lightmapVecs[0][j]);
                is[i].lightmapVecs[1][j] = LittleFloat(drawSurfaces[i].lightmapVecs[1][j]);
                is[i].lightmapVecs[2][j] = LittleFloat(drawSurfaces[i].lightmapVecs[2][j]);
            }
            is[i].patchWidth = LittleLong(drawSurfaces[i].patchWidth);
            is[i].patchHeight = LittleLong(drawSurfaces[i].patchHeight);
        }
        AddLump(bspfile, header, LUMP_SURFACES, is, numDrawSurfaces * sizeof(ibspSurface_t));
        free(is);

        v46GridPoint_t *ig = malloc(numGridPoints * 8);
        for (i = 0; i < numGridPoints; i++)
        {
            VectorCopy(gridData[i].ambient[0], ig[i].ambient);
            VectorCopy(gridData[i].directed[0], ig[i].directed);
            ig[i].latLong[0] = gridData[i].latLong[0];
            ig[i].latLong[1] = gridData[i].latLong[1];
        }
        AddLump(bspfile, header, LUMP_LIGHTGRID, ig, numGridPoints * 8);
        free(ig);
    }

    fseek(bspfile, 0, SEEK_SET);
    SafeWrite(bspfile, header, sizeof(dheader_t));
    fclose(bspfile);

    _printf("BSP written to %s\n", filename);
}

//============================================================================

/*
=============
PrintBSPFileSizes

Dumps info about current file
=============
*/
void PrintBSPFileSizes(void)
{
    if (!num_entities)
    {
        ParseEntities();
    }

    printf("%6i models       %7i\n", nummodels, (int)(nummodels * sizeof(dmodel_t)));
    printf("%6i shaders      %7i\n", numShaders, (int)(numShaders * sizeof(dshader_t)));
    printf("%6i brushes      %7i\n", numbrushes, (int)(numbrushes * sizeof(dbrush_t)));
    printf("%6i brushsides   %7i\n", numbrushsides, (int)(numbrushsides * sizeof(dbrushside_t)));
    printf("%6i fogs         %7i\n", numFogs, (int)(numFogs * sizeof(dfog_t)));
    printf("%6i planes       %7i\n", numplanes, (int)(numplanes * sizeof(dplane_t)));
    printf("%6i entdata      %7i\n", num_entities, entdatasize);

    printf("\n");

    printf("%6i nodes        %7i\n", numnodes, (int)(numnodes * sizeof(dnode_t)));
    printf("%6i leafs        %7i\n", numleafs, (int)(numleafs * sizeof(dleaf_t)));
    printf("%6i leafsurfaces %7i\n", numleafsurfaces, (int)(numleafsurfaces * sizeof(dleafsurfaces[0])));
    printf("%6i leafbrushes  %7i\n", numleafbrushes, (int)(numleafbrushes * sizeof(dleafbrushes[0])));
    printf("%6i drawverts    %7i\n", numDrawVerts, (int)(numDrawVerts * sizeof(drawVerts[0])));
    printf("%6i drawindexes  %7i\n", numDrawIndexes, (int)(numDrawIndexes * sizeof(drawIndexes[0])));
    printf("%6i drawsurfaces %7i\n", numDrawSurfaces, (int)(numDrawSurfaces * sizeof(drawSurfaces[0])));

    printf("%6i lightmaps    %7i\n", numLightBytes / (LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3), numLightBytes);
    printf("       visibility   %7i\n", numVisBytes);
}

//============================================

int num_entities;
entity_t entities[MAX_MAP_ENTITIES];

void StripTrailing(char *e)
{
    char *s;

    s = e + strlen(e) - 1;
    while (s >= e && *s <= 32)
    {
        *s = 0;
        s--;
    }
}

/*
=================
ParseEpair
=================
*/
epair_t *ParseEpair(void)
{
    epair_t *e;

    e = malloc(sizeof(epair_t));
    memset(e, 0, sizeof(epair_t));

    if (strlen(token) >= MAX_KEY - 1)
    {
        Error("ParseEpar: token too long");
    }
    e->key = copystring(token);
    GetToken(qfalse);
    if (strlen(token) >= MAX_VALUE - 1)
    {
        Error("ParseEpar: token too long");
    }
    e->value = copystring(token);

    // strip trailing spaces that sometimes get accidentally
    // added in the editor
    StripTrailing(e->key);
    StripTrailing(e->value);

    return e;
}

/*
================
KeyAliasBase / KeyAliasRank

A single leading '_' is an alias of the unprefixed key (e.g. "_color" and
"color"). The prefixed spelling has priority. Double-underscore keys are
internal and never alias.
================
*/
static const char *KeyAliasBase(const char *key)
{
    if (key[0] == '_' && key[1] != '_')
    {
        return key + 1;
    }
    return key;
}

static int KeyAliasRank(const char *key)
{
    return (key[0] == '_' && key[1] != '_') ? 1 : 0;
}

static qboolean KeysAreAliases(const char *a, const char *b)
{
    return !Q_stricmp(KeyAliasBase(a), KeyAliasBase(b));
}

/*
================
AddEntityEpair

Inserts a parsed epair, collapsing alias spellings into a single entry.
The underscore-prefixed spelling wins; on equal rank the earlier entry is
kept and the duplicate is discarded.
================
*/
void AddEntityEpair(entity_t *ent, epair_t *e)
{
    epair_t *ep;
    epair_t *prev = NULL;

    for (ep = ent->epairs; ep; prev = ep, ep = ep->next)
    {
        if (KeysAreAliases(ep->key, e->key))
        {
            if (KeyAliasRank(e->key) > KeyAliasRank(ep->key))
            {
                // The prefixed spelling has priority: drop the clean entry and
                // add the new one in its place (as a normal insertion).
                if (prev)
                {
                    prev->next = ep->next;
                }
                else
                {
                    ent->epairs = ep->next;
                }
                free(ep->key);
                free(ep->value);
                free(ep);

                e->next = ent->epairs;
                ent->epairs = e;
            }
            else
            {
                free(e->key);
                free(e->value);
                free(e);
            }
            return;
        }
    }

    e->next = ent->epairs;
    ent->epairs = e;
}

/*
================
ParseEntity
================
*/
qboolean ParseEntity(void)
{
    epair_t *e;
    entity_t *mapent;

    if (!GetToken(qtrue))
    {
        return qfalse;
    }

    if (strcmp(token, "{"))
    {
        Error("ParseEntity: { not found");
    }
    if (num_entities == MAX_MAP_ENTITIES)
    {
        Error("num_entities == MAX_MAP_ENTITIES");
    }
    mapent = &entities[num_entities];
    num_entities++;

    do
    {
        if (!GetToken(qtrue))
        {
            Error("ParseEntity: EOF without closing brace");
        }
        if (!strcmp(token, "}"))
        {
            break;
        }
        e = ParseEpair();
        AddEntityEpair(mapent, e);
    } while (1);

    // W2: the loop above prepends each epair, so the list is in reverse source
    // order. UnparseEntities() walks forward, which made every light-stage run
    // reverse all key order and flip the BSP hash run-to-run. Reverse the list
    // back to source order so the entity lump (and its hash) is stable.
    {
        epair_t *prev = NULL;
        epair_t *cur = mapent->epairs;
        epair_t *next;

        while (cur)
        {
            next = cur->next;
            cur->next = prev;
            prev = cur;
            cur = next;
        }
        mapent->epairs = prev;
    }

    return qtrue;
}

/*
================
ParseEntities

Parses the dentdata string into entities
================
*/
void ParseEntities(void)
{
    num_entities = 0;
    ParseFromMemory(dentdata, entdatasize, "BSP Entities", qfalse);

    while (ParseEntity())
    {
    }
}

static qboolean IsValidColorString(const char *value)
{
    int numTokens = 0;
    const char *p = value;
    qboolean inToken = qfalse;
    char firstChar = 0;

    while (*p)
    {
        if (*p > ' ')
        {
            if (!firstChar)
                firstChar = *p;
            if (!inToken)
            {
                numTokens++;
                inToken = qtrue;
            }
        }
        else
        {
            inToken = qfalse;
        }
        p++;
    }

    if (numTokens == 1 && firstChar == '#')
    {
        return qtrue;
    }
    if (numTokens == 3)
    {
        return qtrue;
    }

    return qfalse;
}

/*
================
UnparseEntities

Generates the dentdata string from all the entities
This allows the utilities to add or remove key/value pairs
to the data created by the map editor.
================
*/
void UnparseEntities(void)
{
    char *buf, *end;
    epair_t *ep;
    char line[2048];
    int i;
    char key[1024], value[1024];

    buf = dentdata;
    end = buf;
    *end = 0;

    for (i = 0; i < num_entities; i++)
    {
        ep = entities[i].epairs;
        if (!ep)
        {
            continue; // ent got removed
        }

        // Strip compiler-only entities that have no brushes/model.
        // func_trisoup is freed in ProcessMapEntities (its geometry keys live
        // on the surfaces), but keep this guard as a safety net for any path
        // that still leaves the slot populated.
        const char *classname = ValueForKey(&entities[i], "classname");
        if (!strcmp(classname, "func_group") || !strcmp(classname, "func_light") ||
            !strcmp(classname, "func_trisoup") || !strcmp(classname, "misc_prefab") ||
            !strcmp(classname, "_decal") || !strcmp(classname, "misc_decal") ||
            !strcmp(classname, "misc_text_decal") ||
            (!game->keepLights && !strcmp(classname, "light")))
        {
            if (!ValueForKey(&entities[i], "model")[0])
            {
                continue;
            }
        }

        strcat(end, "{\n");
        end += 2;

        for (ep = entities[i].epairs; ep; ep = ep->next)
        {
            strcpy(key, ep->key);
            StripTrailing(key);
            strcpy(value, ep->value);
            StripTrailing(value);

            if (Q_stristr(key, "color") != NULL)
            {
                if (IsValidColorString(value))
                {
                    vec3_t color;
                    ParseColor(value, color);
                    sprintf(value, "%f %f %f", color[0], color[1], color[2]);
                }
            }

            sprintf(line, "\"%s\" \"%s\"\n", key, value);
            strcat(end, line);
            end += strlen(line);
        }
        strcat(end, "}\n");
        end += 2;

        if (end > buf + MAX_MAP_ENTSTRING)
        {
            Error("Entity text too long");
        }
    }
    entdatasize = end - buf + 1;
}

void PrintEntity(const entity_t *ent)
{
    epair_t *ep;

    printf("------- entity %p -------\n", ent);
    for (ep = ent->epairs; ep; ep = ep->next)
    {
        printf("%s = %s\n", ep->key, ep->value);
    }
}

void SetEpairValue(epair_t **epairs, const char *key, const char *value)
{
    epair_t *ep;

    for (ep = *epairs; ep; ep = ep->next)
    {
        if (KeysAreAliases(ep->key, key))
        {
            // Keep the surviving entry, upgrading it to the priority spelling
            // when the write uses the prefixed form.
            if (KeyAliasRank(key) > KeyAliasRank(ep->key))
            {
                free(ep->key);
                ep->key = copystring(key);
            }
            free(ep->value);
            ep->value = copystring(value);
            return;
        }
    }
    ep = malloc(sizeof(*ep));
    ep->next = *epairs;
    *epairs = ep;
    ep->key = copystring(key);
    ep->value = copystring(value);
}

void SetKeyValue(entity_t *ent, const char *key, const char *value)
{
    SetEpairValue(&ent->epairs, key, value);
}

void RemoveKeyValue(entity_t *ent, const char *key)
{
    epair_t *ep, *prev;

    prev = NULL;
    for (ep = ent->epairs; ep; prev = ep, ep = ep->next)
    {
        if (KeysAreAliases(ep->key, key))
        {
            if (prev)
            {
                prev->next = ep->next;
            }
            else
            {
                ent->epairs = ep->next;
            }
            free(ep->key);
            free(ep->value);
            free(ep);
            return;
        }
    }
}

/*
================
KeyMatches

Unified case-insensitive key comparison with optional single '_' prefix handling.
Used to identify if keyInMap (from the map file) matches keyRequested (from the code).
================
*/
qboolean KeyMatches(const char *keyInMap, const char *keyRequested)
{
    return KeysAreAliases(keyInMap, keyRequested);
}

const char *ValueForEpair(epair_t *epairs, const char *key)
{
    epair_t *ep;

    for (ep = epairs; ep; ep = ep->next)
    {
        if (KeyMatches(ep->key, key))
        {
            return ep->value;
        }
    }

    return "";
}

const char *ValueForKey(const entity_t *ent, const char *key)
{
    return ValueForEpair(ent->epairs, key);
}

vec_t FloatForEpair(epair_t *epairs, const char *key)
{
    const char *k;

    k = ValueForEpair(epairs, key);
    return atof(k);
}

vec_t FloatForKey(const entity_t *ent, const char *key)
{
    return FloatForEpair(ent->epairs, key);
}

qboolean BoolForEpair(epair_t *epairs, const char *key)
{
    const char *v = ValueForEpair(epairs, key);

    if (!v[0])
        return qfalse;
    if (!Q_stricmp(v, "1") || !Q_stricmp(v, "true") ||
        !Q_stricmp(v, "yes") || !Q_stricmp(v, "on"))
        return qtrue;
    return qfalse;
}

qboolean BoolForKey(const entity_t *ent, const char *key)
{
    return BoolForEpair(ent->epairs, key);
}

void GetVectorForEpair(epair_t *epairs, const char *key, vec3_t vec)
{
    const char *k;
    double v1, v2, v3;

    k = ValueForEpair(epairs, key);

    // scanf into doubles, then assign, so it is vec_t size independent
    v1 = v2 = v3 = 0;
    sscanf(k, "%lf %lf %lf", &v1, &v2, &v3);
    vec[0] = v1;
    vec[1] = v2;
    vec[2] = v3;
}

void GetVectorForKey(const entity_t *ent, const char *key, vec3_t vec)
{
    GetVectorForEpair(ent->epairs, key, vec);
}
