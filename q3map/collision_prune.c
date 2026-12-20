/*
===========================================================================
Collision optimizer (-optimizecollision: remove covered collision fragments).

Standalone pass over an existing BSP's final leaf brushlists. It checks
whether detail collision fragments are entirely covered by other collision
fragments in the same leaf:

  - solid (fullclip) can cover solid, playerclip and monsterclip;
  - playerclip can only cover playerclip (plus solid covers it);
  - monsterclip can only cover monsterclip (plus solid covers it).

Fragments covered by a single kept fragment or by the union of kept
fragments are removed from the leaf brushlist. Union attempts that hit the
residual piece cap are conservatively retained.

Rendering, brushes, brush sides, planes and the BSP tree are untouched; only
leaf brush references are compacted and the BSP is rewritten in place.

To remove this feature: delete this file, the prototype in qbsp.h, the
CollisionPruneBSP() call in bsp.c and the .srf detail bitset appended in
WriteSurfaceExtraFile() (bsp.c) / recorded in EmitBrushes() (writebsp.c).
===========================================================================
*/

#include "qbsp.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <omp.h>

// Containment tolerance (world units). Vertices within this distance outside
// a covering plane are still treated as covered.
#define PRUNE_COVER_EPSILON 0.05f

// Residual pieces below this volume are treated as numerically empty.
// Deliberately much smaller than SplitBrush's MIN_BRUSH_VOLUME (1.0), so thin
// uncovered slivers are not silently classified as covered.
#define PRUNE_VOLUME_EPSILON 0.001f

// Safety cap for convex subtraction residual pieces per candidate.
#define PRUNE_MAX_RESIDUAL_PIECES 64

// ---------------------------------------------------------------------------
// Content classes (blocking masks).
//
// A coverer may only cover a candidate if it blocks at least the same trace
// categories. Solid (fullclip) blocks everything and can cover any supported
// class. A clip class can only cover the same clip class (not the other one),
// even if a particular game happens to make playerclip block monsters too.
// ---------------------------------------------------------------------------

typedef enum
{
    PRUNE_CLASS_NONE = 0,
    PRUNE_CLASS_SOLID = 1 << 0,
    PRUNE_CLASS_PLAYERCLIP = 1 << 1,
    PRUNE_CLASS_MONSTERCLIP = 1 << 2
} pruneClass_t;

// Trace/query categories a brush blocks. Solid blocks every supported
// category; clips only block their own. A coverer must block a superset of
// the candidate's categories.
typedef enum
{
    PRUNE_BLOCK_SOLID = 1 << 0,
    PRUNE_BLOCK_PLAYER = 1 << 1,
    PRUNE_BLOCK_MONSTER = 1 << 2
} pruneBlock_t;

static int PruneBlockMask(pruneClass_t cls)
{
    int mask = 0;

    if (cls & PRUNE_CLASS_SOLID)
        return PRUNE_BLOCK_SOLID | PRUNE_BLOCK_PLAYER | PRUNE_BLOCK_MONSTER;
    if (cls & PRUNE_CLASS_PLAYERCLIP)
        mask |= PRUNE_BLOCK_PLAYER;
    if (cls & PRUNE_CLASS_MONSTERCLIP)
        mask |= PRUNE_BLOCK_MONSTER;
    return mask;
}

static int PruneNormalizeContents(int contents)
{
    // DETAIL/STRUCTURAL are bookkeeping flags; TRANSLUCENT is a q3map/light
    // marker that does not stop the brush from colliding as solid (generated
    // misc_model collision brushes and translucent detail brushes carry it).
    // TRISOUP marks generated misc_model collision hulls; treat it like the
    // other flags so those hulls prune as ordinary solid collision.
    return contents & ~(CONTENTS_DETAIL | CONTENTS_STRUCTURAL |
                        CONTENTS_TRANSLUCENT | CONTENTS_TRISOUP);
}

static pruneClass_t PruneClassifyContents(int contents)
{
    int normalized = PruneNormalizeContents(contents);
    int supported = CONTENTS_SOLID | CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP;
    int cls = PRUNE_CLASS_NONE;

    // Only prune brushes whose collision behavior is fully described by the
    // supported contents bits. Liquids, fog, portals, etc. are ignored.
    if (normalized & ~supported)
        return PRUNE_CLASS_NONE;

    if (normalized & CONTENTS_SOLID)
        cls |= PRUNE_CLASS_SOLID;
    if (normalized & CONTENTS_PLAYERCLIP)
        cls |= PRUNE_CLASS_PLAYERCLIP;
    if (normalized & CONTENTS_MONSTERCLIP)
        cls |= PRUNE_CLASS_MONSTERCLIP;

    return (pruneClass_t)cls;
}

static qboolean PruneCanCover(pruneClass_t candidate, pruneClass_t coverer)
{
    int candidateBlocks = PruneBlockMask(candidate);
    int covererBlocks = PruneBlockMask(coverer);

    if (!candidateBlocks)
        return qfalse;
    return (covererBlocks & candidateBlocks) == candidateBlocks;
}

// ---------------------------------------------------------------------------

typedef enum
{
    PRUNE_COVER_NONE = 0,
    PRUNE_COVER_SINGLE,
    PRUNE_COVER_UNION
} pruneCover_t;

typedef struct
{
    bspbrush_t *brush;
    pruneClass_t cls;
    qboolean detail;
    vec_t volume;
    vec3_t mins, maxs;
    int origId;
    int sourceIndex; // caller-owned reference index (standalone BSP mode)
} pruneFragment_t;

typedef struct
{
    int leaves;
    int candidateLeaves;
    int leafBrushRefs;
    int detailRefs;
    int candidateFragments;
    int candidateSolid;
    int candidatePlayerClip;
    int candidateMonsterClip;
    int coveredFragments;
    int coveredSingle;
    int coveredUnion;
    int removedFragments;
    int removedSingle;
    int removedUnion;
    int removedSolid;
    int removedPlayerClip;
    int removedMonsterClip;
    int removeFailures;
    int capAborts;
    int totalCandidateOriginals;
    int fullyCoveredOriginals;
    int fullyRemovedOriginals;
    double elapsedSeconds;
} pruneStats_t;

// ---------------------------------------------------------------------------
// Geometry helpers
// ---------------------------------------------------------------------------

static qboolean PruneBoundsOverlap(const vec3_t amins, const vec3_t amaxs,
                                   const vec3_t bmins, const vec3_t bmaxs)
{
    int i;
    for (i = 0; i < 3; i++)
    {
        if (amaxs[i] < bmins[i] - PRUNE_COVER_EPSILON ||
            bmaxs[i] < amins[i] - PRUNE_COVER_EPSILON)
            return qfalse;
    }
    return qtrue;
}

static qboolean PruneBoundsContain(const vec3_t amins, const vec3_t amaxs,
                                   const vec3_t bmins, const vec3_t bmaxs)
{
    int i;
    for (i = 0; i < 3; i++)
    {
        if (amins[i] < bmins[i] - PRUNE_COVER_EPSILON ||
            amaxs[i] > bmaxs[i] + PRUNE_COVER_EPSILON)
            return qfalse;
    }
    return qtrue;
}

static int PruneBrushMostlyOnSide(bspbrush_t *brush, plane_t *plane)
{
    int i, j;
    winding_t *w;
    vec_t d, max;
    int side;

    max = 0;
    side = PSIDE_FRONT;
    for (i = 0; i < brush->numsides; i++)
    {
        w = brush->sides[i].winding;
        if (!w)
            continue;
        for (j = 0; j < w->numpoints; j++)
        {
            d = DotProduct(w->points[j], plane->normal) - plane->dist;
            if (d > max)
            {
                max = d;
                side = PSIDE_FRONT;
            }
            if (-d > max)
            {
                max = -d;
                side = PSIDE_BACK;
            }
        }
    }
    return side;
}

/*
==================
PruneClipBrushByPlane

Local analogue of SplitBrush() with PRUNE_VOLUME_EPSILON instead of
MIN_BRUSH_VOLUME. Front is the side the plane normal points to (outside a
brush side plane); back is the inside side. Does not free the input.
==================
*/
static void PruneClipBrushByPlane(bspbrush_t *brush, int planenum,
                                  bspbrush_t **front, bspbrush_t **back)
{
    bspbrush_t *b[2];
    int i, j;
    winding_t *w, *cw[2], *midwinding;
    plane_t *plane, *plane2;
    side_t *s, *cs;
    vec_t d, d_front, d_back;

    *front = *back = NULL;
    plane = &mapplanes[planenum];

    d_front = d_back = 0;
    for (i = 0; i < brush->numsides; i++)
    {
        w = brush->sides[i].winding;
        if (!w)
            continue;
        for (j = 0; j < w->numpoints; j++)
        {
            d = DotProduct(w->points[j], plane->normal) - plane->dist;
            if (d > 0 && d > d_front)
                d_front = d;
            if (d < 0 && d < d_back)
                d_back = d;
        }
    }
    if (d_front <= PRUNE_COVER_EPSILON)
    {
        *back = CopyBrush(brush);
        return;
    }
    if (d_back >= -PRUNE_COVER_EPSILON)
    {
        *front = CopyBrush(brush);
        return;
    }

    w = BaseWindingForPlane(plane->normal, plane->dist);
    for (i = 0; i < brush->numsides && w; i++)
    {
        if (brush->sides[i].backSide)
            continue;
        plane2 = &mapplanes[brush->sides[i].planenum ^ 1];
        ChopWindingInPlace(&w, plane2->normal, plane2->dist, 0);
    }

    if (!w || WindingIsTiny(w))
    {
        int side;
        if (w)
            FreeWinding(w);
        side = PruneBrushMostlyOnSide(brush, plane);
        if (side == PSIDE_FRONT)
            *front = CopyBrush(brush);
        if (side == PSIDE_BACK)
            *back = CopyBrush(brush);
        return;
    }

    midwinding = w;

    for (i = 0; i < 2; i++)
    {
        b[i] = AllocBrush(brush->numsides + 1);
        memcpy(b[i], brush, sizeof(bspbrush_t) - sizeof(brush->sides));
        b[i]->numsides = 0;
        b[i]->next = NULL;
        b[i]->original = brush->original;
        b[i]->epairs = NULL;
    }

    for (i = 0; i < brush->numsides; i++)
    {
        s = &brush->sides[i];
        w = s->winding;
        if (!w)
            continue;
        ClipWindingEpsilon(w, plane->normal, plane->dist, 0, &cw[0], &cw[1]);
        for (j = 0; j < 2; j++)
        {
            if (!cw[j])
                continue;
            cs = &b[j]->sides[b[j]->numsides];
            b[j]->numsides++;
            *cs = *s;
            cs->winding = cw[j];
        }
    }

    for (i = 0; i < 2; i++)
    {
        cs = &b[i]->sides[b[i]->numsides];
        b[i]->numsides++;
        cs->planenum = planenum ^ i ^ 1;
        cs->shaderInfo = NULL;
        if (i == 0)
            cs->winding = CopyWinding(midwinding);
        else
            cs->winding = midwinding;
    }

    for (i = 0; i < 2; i++)
    {
        if (!BoundBrush(b[i]) || b[i]->numsides < 3 ||
            BrushVolume(b[i]) < PRUNE_VOLUME_EPSILON)
        {
            FreeBrush(b[i]);
            b[i] = NULL;
        }
    }

    *front = b[0];
    *back = b[1];
}

/*
==================
PruneBrushInsideBrush

Returns true if every vertex of candidate is behind (or within
PRUNE_COVER_EPSILON of) every plane of cover. Both are convex polytopes.
==================
*/
static qboolean PruneBrushInsideBrush(bspbrush_t *candidate, bspbrush_t *cover)
{
    int i, j, k;
    winding_t *w;

    for (i = 0; i < candidate->numsides; i++)
    {
        side_t *as = &candidate->sides[i];
        if (!as->winding || as->backSide)
            continue;
        w = as->winding;
        for (j = 0; j < w->numpoints; j++)
        {
            for (k = 0; k < cover->numsides; k++)
            {
                side_t *ks = &cover->sides[k];
                plane_t *plane;
                if (!ks->winding || ks->backSide)
                    continue;
                plane = &mapplanes[ks->planenum];
                if (DotProduct(w->points[j], plane->normal) - plane->dist >
                    PRUNE_COVER_EPSILON)
                    return qfalse;
            }
        }
    }
    return qtrue;
}

static void PruneFreePieces(bspbrush_t **pieces, int count)
{
    int i;
    for (i = 0; i < count; i++)
    {
        if (pieces[i])
        {
            FreeBrush(pieces[i]);
            pieces[i] = NULL;
        }
    }
}

/*
==================
PruneSubtractPiece

Takes ownership of piece and subtracts the convex cover brush from it,
appending the remaining outside pieces to out[]. Returns qfalse if the
piece cap is exceeded (capHit set), after freeing everything it owns.
==================
*/
static qboolean PruneSubtractPiece(bspbrush_t *piece, bspbrush_t *cover,
                                   bspbrush_t **out, int *outCount,
                                   qboolean *capHit)
{
    bspbrush_t *current = piece;
    int s;

    for (s = 0; s < cover->numsides && current; s++)
    {
        side_t *cs = &cover->sides[s];
        bspbrush_t *front, *back;

        if (!cs->winding || cs->backSide)
            continue;

        PruneClipBrushByPlane(current, cs->planenum, &front, &back);
        FreeBrush(current);
        current = back;

        if (front)
        {
            if (*outCount >= PRUNE_MAX_RESIDUAL_PIECES)
            {
                FreeBrush(front);
                if (current)
                    FreeBrush(current);
                *capHit = qtrue;
                return qfalse;
            }
            out[(*outCount)++] = front;
        }
    }

    // Whatever remains is inside the cover brush.
    if (current)
        FreeBrush(current);
    return qtrue;
}

/*
==================
PruneTestCoverage

Tests whether cand is fully covered by the kept fragments, either by a
single kept fragment or by the union of several. Updates stats counters.
==================
*/
static pruneCover_t PruneTestCoverage(pruneFragment_t *cand,
                                      pruneFragment_t *kept, int keptCount,
                                      pruneStats_t *stats)
{
    bspbrush_t *resBufA[PRUNE_MAX_RESIDUAL_PIECES];
    bspbrush_t *resBufB[PRUNE_MAX_RESIDUAL_PIECES];
    bspbrush_t **residual = resBufA;
    bspbrush_t **other = resBufB;
    int resCount = 0;
    int k;
    qboolean anyOverlap = qfalse;

    // Fast path: contained in a single kept fragment.
    for (k = 0; k < keptCount; k++)
    {
        pruneFragment_t *cover = &kept[k];
        if (!PruneCanCover(cand->cls, cover->cls))
            continue;
        if (!PruneBoundsOverlap(cand->mins, cand->maxs, cover->mins, cover->maxs))
            continue;
        anyOverlap = qtrue;
        if (!PruneBoundsContain(cand->mins, cand->maxs, cover->mins, cover->maxs))
            continue;
        if (PruneBrushInsideBrush(cand->brush, cover->brush))
            return PRUNE_COVER_SINGLE;
    }

    if (!anyOverlap)
        return PRUNE_COVER_NONE;

    // Slow path: subtract kept fragments one by one from residual pieces.
    residual[0] = CopyBrush(cand->brush);
    resCount = 1;

    for (k = 0; k < keptCount; k++)
    {
        pruneFragment_t *cover = &kept[k];
        int nextCount = 0;
        int p;
        qboolean capHit = qfalse;

        if (!PruneCanCover(cand->cls, cover->cls))
            continue;
        if (!PruneBoundsOverlap(cand->mins, cand->maxs, cover->mins, cover->maxs))
            continue;

        for (p = 0; p < resCount; p++)
        {
            bspbrush_t *piece = residual[p];
            residual[p] = NULL;
            if (!piece)
                continue;
            if (!PruneSubtractPiece(piece, cover->brush, other, &nextCount, &capHit))
            {
                // Cap hit: free remaining residual and newly produced pieces.
                PruneFreePieces(residual + p + 1, resCount - p - 1);
                PruneFreePieces(other, nextCount);
                stats->capAborts++;
                return PRUNE_COVER_NONE;
            }
        }

        // Swap residual/other buffers.
        {
            bspbrush_t **tmp = residual;
            residual = other;
            other = tmp;
            resCount = nextCount;
        }

        if (resCount == 0)
            return PRUNE_COVER_UNION;
    }

    PruneFreePieces(residual, resCount);
    return PRUNE_COVER_NONE;
}

// ---------------------------------------------------------------------------
// Leaf / tree traversal
// ---------------------------------------------------------------------------

static int PruneCompareFragment(const void *va, const void *vb)
{
    const pruneFragment_t *a = (const pruneFragment_t *)va;
    const pruneFragment_t *b = (const pruneFragment_t *)vb;

    if (a->volume > b->volume)
        return -1;
    if (a->volume < b->volume)
        return 1;
    if (a->origId < b->origId)
        return -1;
    if (a->origId > b->origId)
        return 1;
    return 0;
}

static void PruneInitFragment(pruneFragment_t *f, bspbrush_t *b)
{
    memset(f, 0, sizeof(*f));
    f->brush = b;
    f->cls = PruneClassifyContents(b->contents);
    f->detail = b->detail;
    f->volume = BrushVolume(b);
    VectorCopy(b->mins, f->mins);
    VectorCopy(b->maxs, f->maxs);
    f->origId = b->original ? b->original->outputNumber : -1;
}

/*
==================
PruneProcessFragments

Shared per-leaf selection logic. frags[] contains only usable supported
fragments; the callback removes a covered fragment from its owning leaf
list and returns qtrue on success. A failed/declined removal keeps the
fragment as a coverer for later candidates.
==================
*/
typedef qboolean (*pruneRemoveFn)(void *ctx, pruneFragment_t *frag);

static void PruneProcessFragments(pruneFragment_t *frags, int fragCount,
                                  int *origTotal, int *origCovered,
                                  int *origRemoved, int origCap,
                                  pruneStats_t *stats,
                                  pruneRemoveFn removeFn, void *removeCtx)
{
    pruneFragment_t *cands = NULL;
    pruneFragment_t *kept = NULL;
    int candCount = 0;
    int keptCount = 0;
    int i;

    if (fragCount <= 0)
        return;

    cands = (pruneFragment_t *)malloc(sizeof(*cands) * fragCount);
    kept = (pruneFragment_t *)malloc(sizeof(*kept) * fragCount);
    if (!cands || !kept)
    {
        free(cands);
        free(kept);
        return;
    }

    for (i = 0; i < fragCount; i++)
    {
        pruneFragment_t *f = &frags[i];
        if (f->detail)
        {
            cands[candCount++] = *f;
            stats->candidateFragments++;
            if (f->cls & PRUNE_CLASS_SOLID)
                stats->candidateSolid++;
            if (f->cls & PRUNE_CLASS_PLAYERCLIP)
                stats->candidatePlayerClip++;
            if (f->cls & PRUNE_CLASS_MONSTERCLIP)
                stats->candidateMonsterClip++;
            if (f->origId >= 0 && f->origId < origCap)
                origTotal[f->origId]++;
        }
        else
        {
            kept[keptCount++] = *f;
        }
    }

    if (candCount > 0)
        stats->candidateLeaves++;

    qsort(cands, candCount, sizeof(*cands), PruneCompareFragment);

    for (i = 0; i < candCount; i++)
    {
        pruneFragment_t *cand = &cands[i];
        pruneCover_t cover = PruneTestCoverage(cand, kept, keptCount, stats);

        if (cover == PRUNE_COVER_SINGLE || cover == PRUNE_COVER_UNION)
        {
            stats->coveredFragments++;
            if (cover == PRUNE_COVER_SINGLE)
                stats->coveredSingle++;
            else
                stats->coveredUnion++;
            if (cand->origId >= 0 && cand->origId < origCap)
                origCovered[cand->origId]++;
            if (removeFn && removeFn(removeCtx, cand))
            {
                stats->removedFragments++;
                if (cover == PRUNE_COVER_SINGLE)
                    stats->removedSingle++;
                else
                    stats->removedUnion++;
                if (cand->cls & PRUNE_CLASS_SOLID)
                    stats->removedSolid++;
                if (cand->cls & PRUNE_CLASS_PLAYERCLIP)
                    stats->removedPlayerClip++;
                if (cand->cls & PRUNE_CLASS_MONSTERCLIP)
                    stats->removedMonsterClip++;
                if (cand->origId >= 0 && cand->origId < origCap)
                    origRemoved[cand->origId]++;
                continue; // deleted; must not cover later candidates
            }
            stats->removeFailures++;
        }

        // Still present in the leaf, so it remains available as a coverer.
        kept[keptCount++] = *cand;
    }

    free(cands);
    free(kept);
}

// ---------------------------------------------------------------------------
// Stats reporting
// ---------------------------------------------------------------------------

static void PruneReportStats(pruneStats_t *stats,
                             int *origTotal, int *origCovered,
                             int *origRemoved, int origCap)
{
    int i;

    for (i = 0; i < origCap; i++)
    {
        if (origTotal[i] > 0)
        {
            stats->totalCandidateOriginals++;
            if (origCovered[i] >= origTotal[i])
                stats->fullyCoveredOriginals++;
            if (origRemoved[i] >= origTotal[i])
                stats->fullyRemovedOriginals++;
        }
    }

    _printf("%5i leaves, %5i with candidate collision detail fragments\n",
            stats->leaves, stats->candidateLeaves);
    _printf("%6i leaf brush refs, %6i detail refs, %6i candidate fragments (solid %i, playerclip %i, monsterclip %i)\n",
            stats->leafBrushRefs, stats->detailRefs, stats->candidateFragments,
            stats->candidateSolid, stats->candidatePlayerClip, stats->candidateMonsterClip);
    if (stats->candidateFragments > 0)
    {
        _printf("%6i covered fragments (%.2f%%): %6i single-brush, %6i union, %i cap aborts\n",
                stats->coveredFragments,
                100.0 * (double)stats->coveredFragments / (double)stats->candidateFragments,
                stats->coveredSingle, stats->coveredUnion, stats->capAborts);
        _printf("%6i fragments removed: %6i single-brush, %6i union, %i removal failures\n",
                stats->removedFragments, stats->removedSingle, stats->removedUnion,
                stats->removeFailures);
        _printf("  removed by class: solid %i, playerclip %i, monsterclip %i; leaf brush refs %i -> %i\n",
                stats->removedSolid, stats->removedPlayerClip, stats->removedMonsterClip,
                stats->leafBrushRefs, stats->leafBrushRefs - stats->removedFragments);
        _printf("%5i of %5i detail brushes fully removed (%.2f%%), %5i fully covered\n",
                stats->fullyRemovedOriginals, stats->totalCandidateOriginals,
                stats->totalCandidateOriginals > 0
                    ? 100.0 * (double)stats->fullyRemovedOriginals /
                          (double)stats->totalCandidateOriginals
                    : 0.0,
                stats->fullyCoveredOriginals);
    }
    _printf("%8.3f seconds elapsed\n", stats->elapsedSeconds);
}

// ---------------------------------------------------------------------------
// Standalone BSP rewrite (-optimizecollision)
// ---------------------------------------------------------------------------

typedef struct
{
    bspbrush_t *brush;
    qboolean built;
} pruneBspBrushCache_t;

typedef struct
{
    pruneStats_t *stats;
    int *origTotal;
    int *origCovered;
    int *origRemoved;
    int origCap;
    pruneBspBrushCache_t *cache;
    qboolean *removeRefs;
    int *pathPlanes;
    int *pathSides;
    int pathDepthCap;
    unsigned char *detailBits; // per-brush detail bitset from .srf, or NULL
} pruneBspCtx_t;

// Load the per-brush detail bitset appended to cache/<map>.srf by the compile.
// Returns NULL when absent, stale (brush count mismatch), or malformed.
static unsigned char *PruneLoadDetailBits(int expectedBrushes)
{
    char baseName[256];
    char baseDir[1024];
    char cacheDir[1024];
    char fileName[260];
    char srfPath[1024];
    static const char magic[4] = { 'M', 'B', 'D', 'T' };
    FILE *f;
    int count, version, nbrushes, bytes;
    char fileMagic[4];
    unsigned char *bits;

    ExtractFileBase(source, baseName);
    GetMapOutputDir(source, baseDir);
    if (!Q_ComposePath(cacheDir, sizeof(cacheDir), baseDir, "cache"))
        return NULL;
    snprintf(fileName, sizeof(fileName), "%s.srf", baseName);
    if (!Q_ComposePath(srfPath, sizeof(srfPath), cacheDir, fileName))
        return NULL;

    f = fopen(srfPath, "rb");
    if (!f)
        return NULL;

    if (fread(&count, sizeof(int), 1, f) != 1 || count < 0 ||
        fseek(f, (long)((size_t)count * sizeof(extraSurface_t)), SEEK_CUR) != 0 ||
        fread(fileMagic, 1, sizeof(fileMagic), f) != sizeof(fileMagic) ||
        memcmp(fileMagic, magic, sizeof(magic)) != 0 ||
        fread(&version, sizeof(int), 1, f) != 1 || version != 1 ||
        fread(&nbrushes, sizeof(int), 1, f) != 1 ||
        nbrushes != expectedBrushes || nbrushes < 0)
    {
        fclose(f);
        return NULL;
    }

    bytes = (nbrushes + 7) >> 3;
    bits = (unsigned char *)malloc((size_t)(bytes > 0 ? bytes : 1));
    if (!bits)
    {
        fclose(f);
        return NULL;
    }
    if (bytes > 0 && fread(bits, 1, (size_t)bytes, f) != (size_t)bytes)
    {
        free(bits);
        fclose(f);
        return NULL;
    }
    fclose(f);
    return bits;
}

static qboolean PruneLoadBspPlanes(void)
{
    int i;
    int cap = numplanes;

    if (game && game->maxMapPlanes > cap)
        cap = game->maxMapPlanes;
    if (cap < 2)
        cap = 2;

    mapplanes = (plane_t *)calloc((size_t)cap, sizeof(plane_t));
    if (!mapplanes)
        return qfalse;

    for (i = 0; i < numplanes; i++)
    {
        VectorCopy(dplanes[i].normal, mapplanes[i].normal);
        mapplanes[i].dist = dplanes[i].dist;
        mapplanes[i].type = PlaneTypeForNormal(mapplanes[i].normal);
        mapplanes[i].hash_chain = NULL;
    }
    nummapplanes = numplanes;
    return qtrue;
}

static bspbrush_t *PruneGetBspBrush(pruneBspCtx_t *ctx, int brushNum)
{
    pruneBspBrushCache_t *ce;
    dbrush_t *db;
    bspbrush_t *b;
    int i;

    if (brushNum < 0 || brushNum >= numbrushes)
        return NULL;

    ce = &ctx->cache[brushNum];
    if (ce->built)
        return ce->brush;

    ce->built = qtrue;
    ce->brush = NULL;
    db = &dbrushes[brushNum];
    if (db->numSides < 3 || db->numSides > MAX_BRUSH_SIDES ||
        db->firstSide < 0 || db->firstSide + db->numSides > numbrushsides)
        return NULL;

    b = AllocBrush(db->numSides);
    b->numsides = db->numSides;
    b->outputNumber = brushNum;
    b->original = b;
    if (db->shaderNum >= 0 && db->shaderNum < numShaders)
        b->contents = dshaders[db->shaderNum].contentFlags;
    else
        b->contents = 0;

    // The BSP does not store the compiler's brush detail bit. Prefer the
    // per-brush bitset the compile appended to the .srf sidecar; fall back to
    // deriving it from the shader content flags the same way
    // SetBrushContents() does when the sidecar is unavailable or stale.
    if (ctx->detailBits)
        b->detail = (ctx->detailBits[brushNum >> 3] &
                     (unsigned char)(1 << (brushNum & 7))) != 0;
    else
        b->detail = ((b->contents & (CONTENTS_DETAIL | CONTENTS_TRISOUP)) != 0) ||
                    ((b->contents & CONTENTS_TRANSLUCENT) &&
                     !(b->contents & CONTENTS_STRUCTURAL));

    for (i = 0; i < db->numSides; i++)
    {
        int planeNum = dbrushsides[db->firstSide + i].planeNum;
        if (planeNum < 0 || planeNum >= numplanes ||
            (planeNum ^ 1) < 0 || (planeNum ^ 1) >= numplanes)
        {
            FreeBrush(b);
            return NULL;
        }
        b->sides[i].planenum = planeNum;
        b->sides[i].contents = b->contents;
    }

    if (!CreateBrushWindings(b))
    {
        FreeBrush(b);
        return NULL;
    }

    ce->brush = b;
    return b;
}

static bspbrush_t *PruneClipBspToLeaf(bspbrush_t *orig,
                                      const int *pathPlanes,
                                      const int *pathSides, int depth)
{
    bspbrush_t *piece = CopyBrush(orig);
    int d;

    for (d = 0; d < depth && piece; d++)
    {
        bspbrush_t *front = NULL;
        bspbrush_t *back = NULL;

        PruneClipBrushByPlane(piece, pathPlanes[d], &front, &back);
        FreeBrush(piece);
        if (pathSides[d] == 0)
        {
            if (back)
                FreeBrush(back);
            piece = front;
        }
        else
        {
            if (front)
                FreeBrush(front);
            piece = back;
        }
    }
    return piece;
}

static qboolean PruneBspRemoveRef(void *removeCtx, pruneFragment_t *frag)
{
    pruneBspCtx_t *ctx = (pruneBspCtx_t *)removeCtx;

    if (frag->sourceIndex < 0 || frag->sourceIndex >= numleafbrushes)
        return qfalse;
    if (ctx->removeRefs[frag->sourceIndex])
        return qfalse;
    ctx->removeRefs[frag->sourceIndex] = qtrue;
    return qtrue;
}

static void PruneProcessBspLeaf(pruneBspCtx_t *ctx, int leafIndex, int depth)
{
    dleaf_t *leaf;
    pruneFragment_t *frags;
    int first, count, j, i;
    int fragCount = 0;

    if (leafIndex < 0 || leafIndex >= numleafs)
        return;

    leaf = &dleafs[leafIndex];
    first = leaf->firstLeafBrush;
    count = leaf->numLeafBrushes;
    ctx->stats->leaves++;
    if (first < 0 || count < 0 || first + count > numleafbrushes)
        return;

    ctx->stats->leafBrushRefs += count;
    for (j = 0; j < count; j++)
    {
        bspbrush_t *orig = PruneGetBspBrush(ctx, dleafbrushes[first + j]);
        if (orig && orig->detail)
            ctx->stats->detailRefs++;
    }

    if (leaf->cluster == -1 || count == 0)
        return;

    frags = (pruneFragment_t *)malloc(sizeof(*frags) * count);
    if (!frags)
        return;

    for (j = 0; j < count; j++)
    {
        int brushNum = dleafbrushes[first + j];
        bspbrush_t *orig = PruneGetBspBrush(ctx, brushNum);
        bspbrush_t *piece;

        if (!orig)
            continue;
        if (PruneClassifyContents(orig->contents) == PRUNE_CLASS_NONE)
            continue;
        if (BrushVolume(orig) <= PRUNE_VOLUME_EPSILON)
            continue;

        piece = PruneClipBspToLeaf(orig, ctx->pathPlanes, ctx->pathSides, depth);
        if (!piece)
            continue;

        PruneInitFragment(&frags[fragCount], piece);
        if (frags[fragCount].cls == PRUNE_CLASS_NONE ||
            frags[fragCount].volume <= PRUNE_VOLUME_EPSILON)
        {
            FreeBrush(piece);
            continue;
        }
        frags[fragCount].origId = brushNum;
        frags[fragCount].sourceIndex = first + j;
        fragCount++;
    }

    PruneProcessFragments(frags, fragCount, ctx->origTotal, ctx->origCovered,
                          ctx->origRemoved, ctx->origCap, ctx->stats,
                          PruneBspRemoveRef, ctx);

    for (i = 0; i < fragCount; i++)
        FreeBrush(frags[i].brush);
    free(frags);
}

static void PruneWalkBspNode(pruneBspCtx_t *ctx, int nodeNum, int depth)
{
    dnode_t *n;

    if (nodeNum < 0)
    {
        PruneProcessBspLeaf(ctx, -nodeNum - 1, depth);
        return;
    }
    if (nodeNum >= numnodes)
        return;

    n = &dnodes[nodeNum];
    if (n->planeNum < 0 || n->planeNum >= numplanes)
        return;
    if (depth >= ctx->pathDepthCap)
        return;

    ctx->pathPlanes[depth] = n->planeNum;
    ctx->pathSides[depth] = 0;
    PruneWalkBspNode(ctx, n->children[0], depth + 1);
    ctx->pathSides[depth] = 1;
    PruneWalkBspNode(ctx, n->children[1], depth + 1);
}

void CollisionPruneBSP(void)
{
    char out[1024];
    pruneStats_t stats;
    pruneBspCtx_t ctx;
    int *origTotal = NULL;
    int *origCovered = NULL;
    int *origRemoved = NULL;
    int *newLeafBrushes = NULL;
    int origCap;
    int cacheCap;
    int i;
    int writeIndex;
    double startTime;

    out[0] = '\0';
    if (!Q_AppendString(out, sizeof(out), source) ||
        !Q_AppendString(out, sizeof(out), ".bsp"))
        Error("BSP filename is too long");

    LoadBSPFile(out);
    ParseEntities();

    if (!PruneLoadBspPlanes())
        Error("CollisionPruneBSP: could not allocate BSP planes");

    memset(&stats, 0, sizeof(stats));
    memset(&ctx, 0, sizeof(ctx));
    origCap = (numbrushes > 0) ? numbrushes : 1;
    cacheCap = origCap;
    origTotal = (int *)calloc((size_t)origCap, sizeof(int));
    origCovered = (int *)calloc((size_t)origCap, sizeof(int));
    origRemoved = (int *)calloc((size_t)origCap, sizeof(int));
    ctx.cache = (pruneBspBrushCache_t *)calloc((size_t)cacheCap, sizeof(pruneBspBrushCache_t));
    ctx.removeRefs = (qboolean *)calloc((size_t)(numleafbrushes > 0 ? numleafbrushes : 1),
                                        sizeof(qboolean));
    ctx.pathDepthCap = (numnodes > 0) ? numnodes + 1 : 1;
    ctx.pathPlanes = (int *)calloc((size_t)ctx.pathDepthCap, sizeof(int));
    ctx.pathSides = (int *)calloc((size_t)ctx.pathDepthCap, sizeof(int));
    if (!origTotal || !origCovered || !origRemoved || !ctx.cache ||
        !ctx.removeRefs || !ctx.pathPlanes || !ctx.pathSides)
        Error("CollisionPruneBSP: out of memory");

    ctx.stats = &stats;
    ctx.origTotal = origTotal;
    ctx.origCovered = origCovered;
    ctx.origRemoved = origRemoved;
    ctx.origCap = origCap;
    ctx.detailBits = PruneLoadDetailBits(numbrushes);
    if (ctx.detailBits)
        qprintf("Collision Prune: loaded per-brush detail flags from .srf sidecar\n");
    else
        qprintf("Collision Prune: no matching .srf detail table; using shader heuristic\n");

    startTime = omp_get_wtime();
    if (numnodes > 0)
        PruneWalkBspNode(&ctx, 0, 0);
    else
        PruneProcessBspLeaf(&ctx, 0, 0);
    stats.elapsedSeconds = omp_get_wtime() - startTime;

    newLeafBrushes = (int *)malloc((size_t)(numleafbrushes > 0 ? numleafbrushes : 1) * sizeof(int));
    if (!newLeafBrushes)
        Error("CollisionPruneBSP: out of memory");

    writeIndex = 0;
    for (i = 0; i < numleafs; i++)
    {
        dleaf_t *leaf = &dleafs[i];
        int first = leaf->firstLeafBrush;
        int count = leaf->numLeafBrushes;
        int j;
        int newFirst = writeIndex;
        int newCount = 0;

        if (first < 0 || count < 0 || first + count > numleafbrushes)
            Error("CollisionPruneBSP: invalid leaf brush range in leaf %i", i);

        for (j = 0; j < count; j++)
        {
            int refIndex = first + j;
            if (ctx.removeRefs[refIndex])
                continue;
            newLeafBrushes[writeIndex++] = dleafbrushes[refIndex];
            newCount++;
        }
        leaf->firstLeafBrush = newFirst;
        leaf->numLeafBrushes = newCount;
    }

    free(dleafbrushes);
    dleafbrushes = newLeafBrushes;
    numleafbrushes = writeIndex;

    _printf("\n");
    _printf("--- OptimizeCollision ---\n");
    if (verbose)
    {
        PruneReportStats(&stats, origTotal, origCovered,
                         origRemoved, origCap);
    }
    else
    {
        _printf("%i collision fragments pruned (%i single-brush, %i union)\n",
                stats.removedFragments, stats.removedSingle, stats.removedUnion);
        if (stats.removeFailures > 0)
            _printf("WARNING: %i fragment removals failed\n", stats.removeFailures);
    }

    for (i = 0; i < numbrushes; i++)
    {
        if (ctx.cache[i].brush)
            FreeBrush(ctx.cache[i].brush);
    }
    free(ctx.cache);
    free(ctx.removeRefs);
    free(ctx.pathPlanes);
    free(ctx.pathSides);
    free(ctx.detailBits);
    free(origTotal);
    free(origCovered);
    free(origRemoved);
    free(mapplanes);
    mapplanes = NULL;
    nummapplanes = 0;

    WriteBSPFile(out);
}
