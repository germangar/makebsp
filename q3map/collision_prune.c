/*
===========================================================================
Collision prune pass (Phase 2: remove single-brush-covered fragments).

Self-contained post-BSP pass over final leaf brushlists. It checks whether
detail solid collision fragments are entirely covered by other solid
fragments in the same leaf. Fragments covered by a single kept solid or by
the union of kept solids are unlinked from the leaf brushlist and freed.
Union attempts that hit the residual piece cap are conservatively retained.

Rendering, original brushes and the BSP tree are untouched. Only redundant
leaf brush references are removed.

To remove this feature: delete this file, the prototype in qbsp.h and the
CollisionPruneBrushes() call in ProcessWorldModel() (bsp.c).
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
// Content classes. Phase 1 only classifies plain solid collision brushes.
// Phase 3 will extend PruneCanCover() with blocking-mask rules for clips.
// ---------------------------------------------------------------------------

typedef enum
{
    PRUNE_CLASS_NONE = 0,
    PRUNE_CLASS_SOLID
} pruneClass_t;

static int PruneNormalizeContents(int contents)
{
    // DETAIL/STRUCTURAL are bookkeeping flags; TRANSLUCENT is a q3map/light
    // marker that does not stop the brush from colliding as solid (generated
    // misc_model collision brushes and translucent detail brushes carry it).
    return contents & ~(CONTENTS_DETAIL | CONTENTS_STRUCTURAL | CONTENTS_TRANSLUCENT);
}

static pruneClass_t PruneClassifyContents(int contents)
{
    if (PruneNormalizeContents(contents) == CONTENTS_SOLID)
        return PRUNE_CLASS_SOLID;
    return PRUNE_CLASS_NONE;
}

static qboolean PruneCanCover(pruneClass_t candidate, pruneClass_t coverer)
{
    if (candidate == PRUNE_CLASS_NONE)
        return qfalse;
    return coverer == candidate;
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
} pruneFragment_t;

typedef struct
{
    int leaves;
    int candidateLeaves;
    int leafBrushRefs;
    int detailRefs;
    int candidateFragments;
    int coveredFragments;
    int coveredSingle;
    int coveredUnion;
    int removedFragments;
    int removedSingle;
    int removedUnion;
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
PruneRemoveLeafBrush

Unlinks a fragment from the leaf brushlist and frees it. Returns false if the
brush was not found (the caller keeps it in that case).
==================
*/
static qboolean PruneRemoveLeafBrush(node_t *node, bspbrush_t *brush)
{
    bspbrush_t **link;

    for (link = &node->brushlist; *link; link = &(*link)->next)
    {
        if (*link == brush)
        {
            *link = brush->next;
            FreeBrush(brush);
            return qtrue;
        }
    }
    return qfalse;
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

static void PruneProcessLeaf(node_t *node, pruneStats_t *stats,
                             int *origTotal, int *origCovered,
                             int *origRemoved, int origCap)
{
    bspbrush_t *b;
    pruneFragment_t *frags = NULL;
    pruneFragment_t *cands = NULL;
    pruneFragment_t *kept = NULL;
    int numLeafRefs = 0;
    int fragCount = 0;
    int candCount = 0;
    int keptCount = 0;
    int i;

    for (b = node->brushlist; b; b = b->next)
    {
        numLeafRefs++;
        if (b->detail)
            stats->detailRefs++;
    }
    stats->leafBrushRefs += numLeafRefs;

    if (node->opaque || numLeafRefs == 0)
        return;

    frags = (pruneFragment_t *)malloc(sizeof(*frags) * numLeafRefs);
    cands = (pruneFragment_t *)malloc(sizeof(*cands) * numLeafRefs);
    kept = (pruneFragment_t *)malloc(sizeof(*kept) * numLeafRefs);
    if (!frags || !cands || !kept)
    {
        free(frags);
        free(cands);
        free(kept);
        return;
    }

    for (b = node->brushlist; b; b = b->next)
    {
        if (b->nosolid)
            continue;
        PruneInitFragment(&frags[fragCount], b);
        if (frags[fragCount].cls == PRUNE_CLASS_NONE)
            continue;
        if (frags[fragCount].volume <= PRUNE_VOLUME_EPSILON)
            continue;
        fragCount++;
    }

    if (fragCount == 0)
    {
        free(frags);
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
            if (PruneRemoveLeafBrush(node, cand->brush))
            {
                stats->removedFragments++;
                if (cover == PRUNE_COVER_SINGLE)
                    stats->removedSingle++;
                else
                    stats->removedUnion++;
                if (cand->origId >= 0 && cand->origId < origCap)
                    origRemoved[cand->origId]++;
                continue; // deleted; must not cover later candidates
            }
            stats->removeFailures++;
        }

        // Still present in the leaf, so it remains available as a coverer.
        kept[keptCount++] = *cand;
    }

    free(frags);
    free(cands);
    free(kept);
}

static void PruneWalkNode(node_t *node, pruneStats_t *stats,
                          int *origTotal, int *origCovered,
                          int *origRemoved, int origCap)
{
    if (!node)
        return;

    if (node->planenum != PLANENUM_LEAF)
    {
        PruneWalkNode(node->children[0], stats, origTotal, origCovered,
                      origRemoved, origCap);
        PruneWalkNode(node->children[1], stats, origTotal, origCovered,
                      origRemoved, origCap);
        return;
    }

    stats->leaves++;
    PruneProcessLeaf(node, stats, origTotal, origCovered, origRemoved, origCap);
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

void CollisionPruneBrushes(node_t *headnode)
{
    pruneStats_t stats;
    int *origTotal = NULL;
    int *origCovered = NULL;
    int *origRemoved = NULL;
    int origCap;
    int i;
    double startTime;

    if (!headnode)
        return;

    memset(&stats, 0, sizeof(stats));
    origCap = (numbrushes > 0) ? numbrushes : 1;
    origTotal = (int *)calloc((size_t)origCap, sizeof(int));
    origCovered = (int *)calloc((size_t)origCap, sizeof(int));
    origRemoved = (int *)calloc((size_t)origCap, sizeof(int));
    if (!origTotal || !origCovered || !origRemoved)
    {
        free(origTotal);
        free(origCovered);
        free(origRemoved);
        return;
    }

    startTime = omp_get_wtime();
    PruneWalkNode(headnode, &stats, origTotal, origCovered, origRemoved, origCap);
    stats.elapsedSeconds = omp_get_wtime() - startTime;

    for (i = 0; i < origCap; i++)
    {
        if (origTotal[i] > 0)
        {
            stats.totalCandidateOriginals++;
            if (origCovered[i] >= origTotal[i])
                stats.fullyCoveredOriginals++;
            if (origRemoved[i] >= origTotal[i])
                stats.fullyRemovedOriginals++;
        }
    }

    _printf("----- Collision Prune -----\n");
    _printf("%5i leaves, %5i with candidate solid detail fragments\n",
            stats.leaves, stats.candidateLeaves);
    _printf("%6i leaf brush refs, %6i detail refs, %6i solid-detail candidate fragments\n",
            stats.leafBrushRefs, stats.detailRefs, stats.candidateFragments);
    if (stats.candidateFragments > 0)
    {
        _printf("%6i covered fragments (%.2f%%): %6i single-brush, %6i union, %i cap aborts\n",
                stats.coveredFragments,
                100.0 * (double)stats.coveredFragments / (double)stats.candidateFragments,
                stats.coveredSingle, stats.coveredUnion, stats.capAborts);
        _printf("%6i fragments removed: %6i single-brush, %6i union, %i removal failures; leaf brush refs %i -> %i\n",
                stats.removedFragments, stats.removedSingle, stats.removedUnion,
                stats.removeFailures, stats.leafBrushRefs,
                stats.leafBrushRefs - stats.removedFragments);
        _printf("%5i of %5i detail brushes fully removed (%.2f%%), %5i fully covered\n",
                stats.fullyRemovedOriginals, stats.totalCandidateOriginals,
                stats.totalCandidateOriginals > 0
                    ? 100.0 * (double)stats.fullyRemovedOriginals /
                          (double)stats.totalCandidateOriginals
                    : 0.0,
                stats.fullyCoveredOriginals);
    }
    _printf("%8.3f seconds elapsed\n", stats.elapsedSeconds);

    free(origTotal);
    free(origCovered);
    free(origRemoved);
}
