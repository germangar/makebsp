#include "light.h"
#include "../common/imagelib.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <float.h>

int *surfaceWorkOrder;
extern int *texelSurfaceDebug;

/*
====================
TraceSelfIndex

Maps a surface's self-trace ignore index to its original emitted face when it
is a receiver-only q3map_doubleside reverse copy. The original is the sole
Embree representation of the geometry, so self-hit semantics match a
single-surface compile.
====================
*/
static int TraceSelfIndex(int surfIdx)
{
    int parent;
    if (!localSurfaces)
        return surfIdx;
    parent = localSurfaces[surfIdx].doublesideSource;
    return (parent >= 0 && parent < numDrawSurfaces) ? parent : surfIdx;
}

// Ticket wavefront instrumentation (Phase 0 — print/count only; Phase 4:
// shared with the grid-point families in light_ambient.c, hence non-static).
// Integer event counts only: updates use #pragma omp atomic, so totals are
// exact regardless of order and output determinism is unaffected. No float
// sums ever use these.
long long c_ticketsGenerated;
long long c_ticketsSubmitted;
long long c_ticketsBlocked;
long long c_ticketsContributed;
long long c_ticketsRejected;
long long c_ticketGroups;
long long c_ticketFlushes;
long long c_groupOverflowGrow;
long long c_ticketStrandWarnings;  // guard: batch non-empty at texel start (RETIRED Phase 9, stays 0)
long long c_texelDoubleFoldWarnings;  // guard: averaging fold fired twice for a texel (Phase 9 tripwire)
long long c_packetUnmappedLanes;      // guard: packet lanes whose results did not survive the call (Phase 10 canary)
long long c_ticketAppendWarnings;  // guard: Append returned NULL (reserve failed)
long long c_ssCacheSurfacesAllocated;
long long c_ssCacheRecordsAllocated;
long long c_ssCacheBytesAllocated;
long long c_ssCacheBudgetSkips;
long long c_ssCacheAllocFailures;
long long c_ssCacheMetadataWarnings;
long long c_ssCacheHits;
long long c_ssCacheInvalid;
long long c_ssCacheFallbacks;
long long c_ticketsDropped;        // Phase 4: grid-cap tickets generated but never traced
long long c_gridCapSkips;          // Phase 4: grid sun skipped because the cap was full
long long c_pointInSolidCalls;     // profiling: PointInSolid_r entry count (approximate, benign races)
long long c_boxInSolidCalls;       // profiling: BoxInSolid_r entry count (approximate, benign races)
long long c_boxInOpaqueDetailCalls; // profiling: BoxInOpaqueDetail entry count (brush-leaf scans)
double c_traceSeconds;             // profiling: cumulative wall time inside TraceLineBatchEmbree

// Phase 5: shared ticket summary (counters + invariant check + guards).
// Called after each ticketed stage (TraceLights, post-radiosity) — the
// invariant runs on cumulative totals, so checking at both points stays
// valid and pinpoints the stage if a violation ever appears.
void PrintTicketSummary(const char *stageTag)
{
    qprintf("%s tickets: generated=%lld submitted=%lld dropped=%lld groups=%lld flushes=%lld blocked=%lld contributed=%lld rejected=%lld\n",
            stageTag, c_ticketsGenerated, c_ticketsSubmitted, c_ticketsDropped, c_ticketGroups, c_ticketFlushes,
            c_ticketsBlocked, c_ticketsContributed, c_ticketsRejected);
    qprintf("%s BSP probes: pointInSolid=%lld boxInSolid=%lld boxInOpaqueDetail=%lld traceTime=%.1fs\n",
            stageTag, c_pointInSolidCalls, c_boxInSolidCalls, c_boxInOpaqueDetailCalls, c_traceSeconds);
    if (c_ticketsSubmitted + c_ticketsDropped != c_ticketsGenerated ||
        c_ticketsBlocked + c_ticketsContributed + c_ticketsRejected != c_ticketsSubmitted)
    {
        _printf("WARNING: %s ticket invariants violated "
                "(submitted=%lld dropped=%lld generated=%lld blocked=%lld contributed=%lld rejected=%lld)\n",
                stageTag, c_ticketsSubmitted, c_ticketsDropped, c_ticketsGenerated,
                c_ticketsBlocked, c_ticketsContributed, c_ticketsRejected);
    }
    if (c_ticketStrandWarnings || c_ticketAppendWarnings || c_groupOverflowGrow || c_gridCapSkips || c_texelDoubleFoldWarnings || c_packetUnmappedLanes)
    {
        _printf("%s ticket guards: strand=%lld appendNULL=%lld overflowGrow=%lld capSkips=%lld doubleFold=%lld unmappedLanes=%lld\n",
                stageTag, c_ticketStrandWarnings, c_ticketAppendWarnings, c_groupOverflowGrow, c_gridCapSkips,
                c_texelDoubleFoldWarnings, c_packetUnmappedLanes);
    }
}

// ---------------------------------------------------------------------------
// Ticket batch helpers (Phase 1). Declared in light.h, unused until the
// Phase 3 conversion of TraceLights(). The trace loop below is the exact
// call TraceLine() will make per ticket; consumption (finish/accumulate)
// is added in Phases 2/3 between the trace loop and count reset.
// ---------------------------------------------------------------------------

void TicketBatch_Init(lightTicketBatch_t *batch, int capacity)
{
    batch->tickets = Q_Alloc((size_t)capacity * sizeof(lightTicket_t));
    if (!batch->tickets) {
        Error("TicketBatch_Init: failed to allocate %d tickets", capacity);
    }
    batch->count = 0;
    batch->capacity = capacity;
    batch->generated = 0;
}

lightTicket_t *TicketBatch_Append(lightTicketBatch_t *batch)
{
    if (batch->count >= batch->capacity) {
        return NULL;
    }
    // Phase 0 instrumentation: count per-batch, fold into the shared counter
    // at the flush boundary. A per-ticket atomic here ping-ponged one cache
    // line across every worker for billions of tickets (very sleepy showed
    // this function alone at ~3% of the ambient stage).
    batch->generated++;
    return &batch->tickets[batch->count++];
}

lightTicket_t *TicketBatch_AppendZeroed(lightTicketBatch_t *batch)
{
    lightTicket_t *slot = TicketBatch_Append(batch);
    if (slot)
        memset(slot, 0, sizeof(*slot));
    return slot;
}

int TicketBatch_FlushTraces(lightTicketBatch_t *batch, traceWork_t *tw)
{
    int n = batch->count;
    long long generated = batch->generated;

    // Ticket wavefront (Phase 10): packetized Stage 2 — both flush sites
    // route through TraceLineBatchEmbree (width knob in light.h). The
    // consume still reads tickets[0..n) after this call, before any new
    // Append.
    TraceLineBatchEmbree(batch->tickets, 0, n, tw);

    // One atomic add per flush instead of one per ticket.
    #pragma omp atomic
    c_ticketsSubmitted += n;
    #pragma omp atomic
    c_ticketsGenerated += generated;

    // Phase 3a: the consume step lives in TraceLights (TicketConsumeTickets),
    // reading tickets[0..n) AFTER this call and BEFORE any new Append — the
    // buffer is not overwritten until then, so returning the traced count is
    // safe. Reset happens here so a fresh group starts appending at 0.
    batch->count = 0;
    batch->generated = 0;

    #pragma omp atomic
    c_ticketFlushes++;

    return n;
}

// Phase 4a: trace a SUBSET of the buffered tickets [first, first+count)
// without touching batch->count — the caller manages the indices (adaptive
// flushing around the grid contribution cap) and drops the remainder by
// resetting count itself. Trace order = ticket order.
int TicketBatch_FlushTracesRange(lightTicketBatch_t *batch, int first, int count, traceWork_t *tw)
{
    TraceLineBatchEmbree(batch->tickets, first, count, tw);

    #pragma omp atomic
    c_ticketsSubmitted += count;

    #pragma omp atomic
    c_ticketFlushes++;

    return count;
}

void TicketBatch_Free(lightTicketBatch_t *batch)
{
    // Batches that drop buffered tickets (count reset without a flush) still
    // generated them; fold the remainder so the reported total is exact.
    if (batch->generated) {
        #pragma omp atomic
        c_ticketsGenerated += batch->generated;
        batch->generated = 0;
    }

    // Existing per-surface code frees Q_Alloc'd memory with plain free()
    // (e.g. light_direct.c frees localLights/tw) — same discipline, no new
    // allocation rules introduced in this phase.
    free(batch->tickets);
    batch->tickets = NULL;
    batch->count = 0;
    batch->capacity = 0;
}

// 8-point Rotated Grid (tilted ~26.6 degrees)
static const float ssPattern8[][2] = {
    {0.000f, 0.000f}, // center
    {-0.354f, -0.854f},
    {0.354f, -0.354f},
    {0.854f, 0.146f},
    {0.354f, 0.646f},
    {-0.146f, 0.354f},
    {-0.646f, -0.146f},
    {-0.854f, 0.354f},
};
#define SS_PATTERN8_COUNT 8

// 16-point Halton(2,3) quasi-random sequence
static const float ssPattern16[][2] = {
    {0.000f, 0.000f}, // center
    {0.000f, -0.333f},
    {-0.500f, 0.333f},
    {0.500f, -0.778f},
    {-0.750f, -0.111f},
    {0.250f, 0.556f},
    {-0.250f, -0.556f},
    {0.750f, 0.111f},
    {-0.875f, 0.778f},
    {0.125f, -0.926f},
    {-0.375f, -0.259f},
    {0.625f, 0.407f},
    {-0.625f, -0.704f},
    {0.375f, -0.037f},
    {-0.125f, 0.630f},
    {0.875f, -0.481f},
};
#define SS_PATTERN16_COUNT 16

/*
===============================================================

LIGHT TRACING EXECUTION

===============================================================
*/

float CalculateSpecificFalloff(float dot, shadingModel_t falloff, float bias)
{
    float val = (dot > 1.0f) ? 1.0f : dot;

    // Apply uniform soft bias to all falloff types
    val = val * (1.0f - bias) + bias;
    if (val < 0.0f)
        val = 0.0f;

    if (falloff == SHADING_MODEL_HALFLAMBERT)
    {
        return val * val;
    }
    else if (falloff == SHADING_MODEL_UNREAL)
    {
        // Unreal angular part is standard Lambert
        return val;
    }
    else if (falloff == SHADING_MODEL_QUADRATIC)
    {
        val = 1.0f - val;
        return 1.0f - (val * val);
    }
    else if (falloff == SHADING_MODEL_DOUBLEQUADRATIC)
    {
        val = 1.0f - val;
        return 1.0f - (val * val * val);
    }
    return val;
}

float CalculateShadingModel(float dot)
{
    return CalculateSpecificFalloff(dot, game->shadingModel, game->shadingSoftBias);
}

/*
=================
TriSoupSamplePoint

Finds the position and normal for a lightmap sample point (st in pixel space)
on a triangle soup surface using barycentric interpolation.
=================
*/
qboolean TriSoupSamplePoint(dsurface_t *ds, float st[2], vec3_t origin, vec3_t normal, vec3_t outCentroid)
{
    int j, k;
    float st0[2], st1[2], st2[2];
    float area, w0, w1, w2;
    float bestExtrapolatedDistSq = 999999.0f;
    vec3_t bestExtrapOrigin;
    vec3_t bestExtrapNormal;
    vec3_t bestExtrapCentroid;
    VectorClear(bestExtrapCentroid);

    for (j = 0; j < ds->numIndexes; j += 3)
    {
        int i0 = drawIndexes[ds->firstIndex + j];
        int i1 = drawIndexes[ds->firstIndex + j + 1];
        int i2 = drawIndexes[ds->firstIndex + j + 2];

        drawVert_t *v0 = &drawVerts[ds->firstVert + i0];
        drawVert_t *v1 = &drawVerts[ds->firstVert + i1];
        drawVert_t *v2 = &drawVerts[ds->firstVert + i2];

        st0[0] = v0->lightmap[0][0] * LIGHTMAP_WIDTH;
        st0[1] = v0->lightmap[0][1] * LIGHTMAP_HEIGHT;
        st1[0] = v1->lightmap[0][0] * LIGHTMAP_WIDTH;
        st1[1] = v1->lightmap[0][1] * LIGHTMAP_HEIGHT;
        st2[0] = v2->lightmap[0][0] * LIGHTMAP_WIDTH;
        st2[1] = v2->lightmap[0][1] * LIGHTMAP_HEIGHT;

        // Fast Bounding Box rejection
        float mins[2], maxs[2];
        mins[0] = st0[0] < st1[0] ? (st0[0] < st2[0] ? st0[0] : st2[0]) : (st1[0] < st2[0] ? st1[0] : st2[0]);
        mins[1] = st0[1] < st1[1] ? (st0[1] < st2[1] ? st0[1] : st2[1]) : (st1[1] < st2[1] ? st1[1] : st2[1]);
        maxs[0] = st0[0] > st1[0] ? (st0[0] > st2[0] ? st0[0] : st2[0]) : (st1[0] > st2[0] ? st1[0] : st2[0]);
        maxs[1] = st0[1] > st1[1] ? (st0[1] > st2[1] ? st0[1] : st2[1]) : (st1[1] > st2[1] ? st1[1] : st2[1]);

        if (st[0] < mins[0] - GUTTER || st[0] > maxs[0] + GUTTER ||
            st[1] < mins[1] - GUTTER || st[1] > maxs[1] + GUTTER)
        {
            continue;
        }

        if (PointInTriangle(st[0], st[1], st0, st1, st2))
        {
            // Calculate barycentric coordinates
            area = (st1[1] - st2[1]) * (st0[0] - st2[0]) +
                   (st2[0] - st1[0]) * (st0[1] - st2[1]);
            if (fabs(area) < 0.0001f)
                continue;

            w0 = ((st1[1] - st2[1]) * (st[0] - st2[0]) +
                  (st2[0] - st1[0]) * (st[1] - st2[1])) /
                 area;
            w1 = ((st2[1] - st0[1]) * (st[0] - st2[0]) +
                  (st0[0] - st2[0]) * (st[1] - st2[1])) /
                 area;
            w2 = 1.0f - w0 - w1;

            for (k = 0; k < 3; k++)
            {
                origin[k] = w0 * v0->xyz[k] + w1 * v1->xyz[k] + w2 * v2->xyz[k];
                normal[k] =
                    w0 * v0->normal[k] + w1 * v1->normal[k] + w2 * v2->normal[k];
            }
            VectorNormalize(normal, normal);
            if (outCentroid)
            {
                outCentroid[0] = (v0->xyz[0] + v1->xyz[0] + v2->xyz[0]) / 3.0f;
                outCentroid[1] = (v0->xyz[1] + v1->xyz[1] + v2->xyz[1]) / 3.0f;
                outCentroid[2] = (v0->xyz[2] + v1->xyz[2] + v2->xyz[2]) / 3.0f;
            }
            return qtrue;
        }

        // Extrapolation (Tracing Dilation): if not inside, check if we are within the gutter distance
        // We now allow this for ALL trisoups (including planar-derived) because xatlas introduces padding gaps
        // that must be mathematically bridged by the raytracer to prevent dead sub-pixels in Upscale.
        // if (!isPlanar)
        {
            float dSq, dMin = 999999.0f;
            float t, bestT = 0.0f;
            int edgeBest = -1;

            dSq = DistanceSqToSegment(st[0], st[1], st0, st1, &t);
            if (dSq < dMin)
            {
                dMin = dSq;
                edgeBest = 0;
                bestT = t;
            }
            dSq = DistanceSqToSegment(st[0], st[1], st1, st2, &t);
            if (dSq < dMin)
            {
                dMin = dSq;
                edgeBest = 1;
                bestT = t;
            }
            dSq = DistanceSqToSegment(st[0], st[1], st2, st0, &t);
            if (dSq < dMin)
            {
                dMin = dSq;
                edgeBest = 2;
                bestT = t;
            }

            // Check if better than previous extrapolation
            if (edgeBest >= 0 && dMin < bestExtrapolatedDistSq)
            {
                float ct = bestT;
                if (ct < 0.0f) ct = 0.0f;
                if (ct > 1.0f) ct = 1.0f;

                if (edgeBest == 0) {
                    w0 = 1.0f - ct; w1 = ct; w2 = 0.0f;
                } else if (edgeBest == 1) {
                    w0 = 0.0f; w1 = 1.0f - ct; w2 = ct;
                } else {
                    w0 = ct; w1 = 0.0f; w2 = 1.0f - ct;
                }

                for (k = 0; k < 3; k++)
                {
                    bestExtrapOrigin[k] = w0 * v0->xyz[k] + w1 * v1->xyz[k] + w2 * v2->xyz[k];
                    bestExtrapNormal[k] =
                        w0 * v0->normal[k] + w1 * v1->normal[k] + w2 * v2->normal[k];
                }
                VectorNormalize(bestExtrapNormal, bestExtrapNormal);
                bestExtrapCentroid[0] = (v0->xyz[0] + v1->xyz[0] + v2->xyz[0]) / 3.0f;
                bestExtrapCentroid[1] = (v0->xyz[1] + v1->xyz[1] + v2->xyz[1]) / 3.0f;
                bestExtrapCentroid[2] = (v0->xyz[2] + v1->xyz[2] + v2->xyz[2]) / 3.0f;
                bestExtrapolatedDistSq = dMin;
            }
        }
    }

    // If we found no exact match but found a valid extrapolation, use it.
    // Clamp to 1 texel distance to prevent pushing the origin into adjacent concave walls.
    float maxExtrapDistSq = (float)GUTTER * GUTTER * 1.0f;

    if (bestExtrapolatedDistSq < maxExtrapDistSq)
    {
        VectorCopy(bestExtrapOrigin, origin);
        VectorCopy(bestExtrapNormal, normal);
        if (outCentroid)
        {
            VectorCopy(bestExtrapCentroid, outCentroid);
        }
        return qtrue;
    }

    return qfalse;
}

/*
=================
PlanarSamplePointInside

Checks if a 2D lightmap sample point (st in pixel space) is strictly inside
the triangles of a MST_PLANAR surface.
=================
*/
qboolean PlanarSamplePointInside(dsurface_t *ds, float st[2], vec3_t outCentroid)
{
    int j;
    float st0[2], st1[2], st2[2];
    float area, w0, w1, w2;
    float bestExtrapolatedDistSq = 999999.0f;
    vec3_t bestExtrapCentroid;
    VectorClear(bestExtrapCentroid);

    if (ds->numIndexes <= 0)
    {
        if (outCentroid && ds->numVerts > 0)
        {
            VectorClear(outCentroid);
            for (j = 0; j < ds->numVerts; j++)
                VectorAdd(outCentroid, drawVerts[ds->firstVert + j].xyz, outCentroid);
            VectorScale(outCentroid, 1.0f / ds->numVerts, outCentroid);
        }
        return qtrue; // Fallback if no indices are present
    }

    for (j = 0; j < ds->numIndexes; j += 3)
    {
        int i0 = drawIndexes[ds->firstIndex + j];
        int i1 = drawIndexes[ds->firstIndex + j + 1];
        int i2 = drawIndexes[ds->firstIndex + j + 2];

        drawVert_t *v0 = &drawVerts[ds->firstVert + i0];
        drawVert_t *v1 = &drawVerts[ds->firstVert + i1];
        drawVert_t *v2 = &drawVerts[ds->firstVert + i2];

        st0[0] = v0->lightmap[0][0] * LIGHTMAP_WIDTH;
        st0[1] = v0->lightmap[0][1] * LIGHTMAP_HEIGHT;
        st1[0] = v1->lightmap[0][0] * LIGHTMAP_WIDTH;
        st1[1] = v1->lightmap[0][1] * LIGHTMAP_HEIGHT;
        st2[0] = v2->lightmap[0][0] * LIGHTMAP_WIDTH;
        st2[1] = v2->lightmap[0][1] * LIGHTMAP_HEIGHT;

        // Fast Bounding Box rejection
        float mins[2], maxs[2];
        mins[0] = st0[0] < st1[0] ? (st0[0] < st2[0] ? st0[0] : st2[0]) : (st1[0] < st2[0] ? st1[0] : st2[0]);
        mins[1] = st0[1] < st1[1] ? (st0[1] < st2[1] ? st0[1] : st2[1]) : (st1[1] < st2[1] ? st1[1] : st2[1]);
        maxs[0] = st0[0] > st1[0] ? (st0[0] > st2[0] ? st0[0] : st2[0]) : (st1[0] > st2[0] ? st1[0] : st2[0]);
        maxs[1] = st0[1] > st1[1] ? (st0[1] > st2[1] ? st0[1] : st2[1]) : (st1[1] > st2[1] ? st1[1] : st2[1]);

        if (st[0] < mins[0] - (float)GUTTER || st[0] > maxs[0] + (float)GUTTER ||
            st[1] < mins[1] - (float)GUTTER || st[1] > maxs[1] + (float)GUTTER)
        {
            continue;
        }

        area = (st1[0] - st0[0]) * (st2[1] - st0[1]) -
               (st2[0] - st0[0]) * (st1[1] - st0[1]);
        if (fabs(area) < 0.0001f)
            continue;

        w0 = ((st1[1] - st2[1]) * (st[0] - st2[0]) +
              (st2[0] - st1[0]) * (st[1] - st2[1])) /
             area;
        w1 = ((st2[1] - st0[1]) * (st[0] - st2[0]) +
              (st0[0] - st2[0]) * (st[1] - st2[1])) /
             area;
        w2 = 1.0f - w0 - w1;

        if (w0 >= -0.0001f && w1 >= -0.0001f && w2 >= -0.0001f)
        {
            if (outCentroid)
            {
                outCentroid[0] = (v0->xyz[0] + v1->xyz[0] + v2->xyz[0]) / 3.0f;
                outCentroid[1] = (v0->xyz[1] + v1->xyz[1] + v2->xyz[1]) / 3.0f;
                outCentroid[2] = (v0->xyz[2] + v1->xyz[2] + v2->xyz[2]) / 3.0f;
            }
            return qtrue; // strictly inside
        }
        
        // Dilation: if not inside, check if we are within the gutter distance
        {
            float dSq, dMin = 999999.0f;
            float t;

            dSq = DistanceSqToSegment(st[0], st[1], st0, st1, &t);
            if (dSq < dMin) dMin = dSq;

            dSq = DistanceSqToSegment(st[0], st[1], st1, st2, &t);
            if (dSq < dMin) dMin = dSq;

            dSq = DistanceSqToSegment(st[0], st[1], st2, st0, &t);
            if (dSq < dMin) dMin = dSq;

            if (dMin < bestExtrapolatedDistSq)
            {
                bestExtrapCentroid[0] = (v0->xyz[0] + v1->xyz[0] + v2->xyz[0]) / 3.0f;
                bestExtrapCentroid[1] = (v0->xyz[1] + v1->xyz[1] + v2->xyz[1]) / 3.0f;
                bestExtrapCentroid[2] = (v0->xyz[2] + v1->xyz[2] + v2->xyz[2]) / 3.0f;
                bestExtrapolatedDistSq = dMin;
            }
        }
    }

    if (bestExtrapolatedDistSq < 999999.0f)
    {
        if (outCentroid)
            VectorCopy(bestExtrapCentroid, outCentroid);
        return qtrue;
    }

    return qfalse;
}

/*
=================
PatchSamplePoint

Finds the position and normal for a lightmap sample point (st in pixel space)
on a Bezier patch mesh using barycentric interpolation on the subdivided quads.
=================
*/
qboolean PatchSamplePoint(mesh_t *mesh, float st[2], vec3_t origin, vec3_t normal, vec3_t outCentroid)
{
    int mx, my, k;
    qboolean found = qfalse;
    vec3_t bestExtrapOrigin, bestExtrapNormal;
    vec3_t bestExtrapCentroid;
    VectorClear(bestExtrapCentroid);
    float bestExtrapDistSq = 999999.0f;

    for (my = 0; my < mesh->height - 1; my++)
    {
        for (mx = 0; mx < mesh->width - 1; mx++)
        {
            drawVert_t *v00 = &mesh->verts[my * mesh->width + mx];
            drawVert_t *v10 = &mesh->verts[my * mesh->width + mx + 1];
            drawVert_t *v01 = &mesh->verts[(my + 1) * mesh->width + mx];
            drawVert_t *v11 = &mesh->verts[(my + 1) * mesh->width + mx + 1];

            float st00[2] = {v00->lightmap[0][0] * LIGHTMAP_WIDTH, v00->lightmap[0][1] * LIGHTMAP_HEIGHT};
            float st10[2] = {v10->lightmap[0][0] * LIGHTMAP_WIDTH, v10->lightmap[0][1] * LIGHTMAP_HEIGHT};
            float st01[2] = {v01->lightmap[0][0] * LIGHTMAP_WIDTH, v01->lightmap[0][1] * LIGHTMAP_HEIGHT};
            float st11[2] = {v11->lightmap[0][0] * LIGHTMAP_WIDTH, v11->lightmap[0][1] * LIGHTMAP_HEIGHT};

            // Fast Bounding Box rejection
            float mins[2], maxs[2];
            mins[0] = st00[0];
            maxs[0] = st00[0];
            if (st10[0] < mins[0])
                mins[0] = st10[0];
            if (st10[0] > maxs[0])
                maxs[0] = st10[0];
            if (st01[0] < mins[0])
                mins[0] = st01[0];
            if (st01[0] > maxs[0])
                maxs[0] = st01[0];
            if (st11[0] < mins[0])
                mins[0] = st11[0];
            if (st11[0] > maxs[0])
                maxs[0] = st11[0];

            mins[1] = st00[1];
            maxs[1] = st00[1];
            if (st10[1] < mins[1])
                mins[1] = st10[1];
            if (st10[1] > maxs[1])
                maxs[1] = st10[1];
            if (st01[1] < mins[1])
                mins[1] = st01[1];
            if (st01[1] > maxs[1])
                maxs[1] = st01[1];
            if (st11[1] < mins[1])
                mins[1] = st11[1];
            if (st11[1] > maxs[1])
                maxs[1] = st11[1];

            if (st[0] < mins[0] - GUTTER || st[0] > maxs[0] + GUTTER ||
                st[1] < mins[1] - GUTTER || st[1] > maxs[1] + GUTTER)
            {
                continue;
            }

            // Check if ST is within this quad's bounds (using a small epsilon)
            if (st[0] >= mins[0] - 0.001f && st[0] <= maxs[0] + 0.001f &&
                st[1] >= mins[1] - 0.001f && st[1] <= maxs[1] + 0.001f)
            {

                float u = (maxs[0] > mins[0]) ? (st[0] - mins[0]) / (maxs[0] - mins[0]) : 0.0f;
                float v = (maxs[1] > mins[1]) ? (st[1] - mins[1]) / (maxs[1] - mins[1]) : 0.0f;

                // Clamp to [0, 1] for safety
                if (u < 0.0f)
                    u = 0.0f;
                if (u > 1.0f)
                    u = 1.0f;
                if (v < 0.0f)
                    v = 0.0f;
                if (v > 1.0f)
                    v = 1.0f;

                float norm_u = u;
                float norm_v = v;

                for (k = 0; k < 3; k++)
                {
                    if (v > u) {
                        origin[k] = (1.0f - v) * v00->xyz[k] +
                                    (v - u) * v01->xyz[k] +
                                    u * v11->xyz[k];
                    } else {
                        origin[k] = (1.0f - u) * v00->xyz[k] +
                                    (u - v) * v10->xyz[k] +
                                    v * v11->xyz[k];
                    }

                    normal[k] = (1.0f - norm_u) * (1.0f - norm_v) * v00->normal[k] +
                                norm_u * (1.0f - norm_v) * v10->normal[k] +
                                (1.0f - norm_u) * norm_v * v01->normal[k] +
                                norm_u * norm_v * v11->normal[k];
                }
                if (outCentroid)
                {
                    for (k = 0; k < 3; k++)
                    {
                        outCentroid[k] = (v00->xyz[k] + v10->xyz[k] + v01->xyz[k] + v11->xyz[k]) * 0.25f;
                    }
                }
                found = qtrue;
                break;
            }

            // Extrapolation / Dilation fallback: track closest quad by center distance
            float center_s = (mins[0] + maxs[0]) * 0.5f;
            float center_t = (mins[1] + maxs[1]) * 0.5f;
            float dSq = (st[0] - center_s) * (st[0] - center_s) + (st[1] - center_t) * (st[1] - center_t);

            if (dSq < bestExtrapDistSq)
            {
                bestExtrapDistSq = dSq;
                float u = (maxs[0] > mins[0]) ? (st[0] - mins[0]) / (maxs[0] - mins[0]) : 0.0f;
                float v = (maxs[1] > mins[1]) ? (st[1] - mins[1]) / (maxs[1] - mins[1]) : 0.0f;

                float norm_u = u;
                float norm_v = v;

                for (k = 0; k < 3; k++)
                {
                    if (v > u) {
                        bestExtrapOrigin[k] = (1.0f - v) * v00->xyz[k] +
                                              (v - u) * v01->xyz[k] +
                                              u * v11->xyz[k];
                    } else {
                        bestExtrapOrigin[k] = (1.0f - u) * v00->xyz[k] +
                                              (u - v) * v10->xyz[k] +
                                              v * v11->xyz[k];
                    }

                    bestExtrapNormal[k] = (1.0f - norm_u) * (1.0f - norm_v) * v00->normal[k] +
                                          norm_u * (1.0f - norm_v) * v10->normal[k] +
                                          (1.0f - norm_u) * norm_v * v01->normal[k] +
                                          norm_u * norm_v * v11->normal[k];
                    
                    bestExtrapCentroid[k] = (v00->xyz[k] + v10->xyz[k] + v01->xyz[k] + v11->xyz[k]) * 0.25f;
                }
            }
        }
        if (found)
            break;
    }

    if (!found)
    {
        // Allow extrapolation if within reasonable gutter distance
        if (bestExtrapDistSq < (float)GUTTER * GUTTER * 4.0f)
        {
            for (k = 0; k < 3; k++)
            {
                origin[k] = bestExtrapOrigin[k];
                normal[k] = bestExtrapNormal[k];
            }
            if (outCentroid)
            {
                VectorCopy(bestExtrapCentroid, outCentroid);
            }
            VectorNormalize(normal, normal);
            return qtrue;
        }
        else
        {
            return qfalse;
        }
    }

    VectorNormalize(normal, normal);
    return qtrue;
}

/*
================
PointToPolygonFormFactor
================
*/
float PointToPolygonFormFactor(const vec3_t point, const vec3_t normal,
                               const winding_t *w)
{
    vec3_t triVector, triNormal;
    int i, j;
    vec3_t dirs[MAX_POINTS_ON_WINDING];
    float total;
    float dot, angle, facing;

    for (i = 0; i < w->numpoints; i++)
    {
        VectorSubtract(w->points[i], point, dirs[i]);
        VectorNormalize(dirs[i], dirs[i]);
    }

    // duplicate first vertex to avoid mod operation
    VectorCopy(dirs[0], dirs[i]);

    total = 0;
    for (i = 0; i < w->numpoints; i++)
    {
        j = i + 1;
        dot = DotProduct(dirs[i], dirs[j]);

        // roundoff can cause slight creep, which gives an IND from acos
        if (dot > 1.0)
        {
            dot = 1.0;
        }
        else if (dot < -1.0)
        {
            dot = -1.0;
        }

        angle = acos(dot);
        CrossProduct(dirs[i], dirs[j], triVector);
        if (VectorNormalize(triVector, triNormal) < 0.0001)
        {
            continue;
        }
        facing = DotProduct(normal, triNormal);
        total += facing * angle;

        if (total > 6.3 || total < -6.3)
        {
            static qboolean printed;

            if (!printed)
            {
                printed = qtrue;
                _printf("WARNING: bad PointToPolygonFormFactor: %f at %1.1f %1.1f "
                        "%1.1f from %1.1f %1.1f %1.1f\n",
                        total, w->points[i][0], w->points[i][1], w->points[i][2], point[0], point[1],
                        point[2]);
            }
            return 0;
        }
    }

    total /= 2 * 3.141592657; // now in the range of 0 to 1 over the entire
                              // incoming hemisphere

    return total;
}

/*
================
SunToPoint

Returns an amount of light to add at the point (grid)

Ticket wavefront (Phase 2): split into prepare/finish at the TraceLine() call.
The wrapper keeps the exact original behavior — nothing moved across the
trace boundary (golden trace-count invariant).
================
*/
static qboolean TicketPrepare_Sun(const vec3_t origin, lightTicket_t *t,
                                  qboolean applyColorFilter)
{
    if (!numSkyBrushes || !hasSun)
    {
        return qfalse;
    }

    t->light = NULL;
    VectorCopy(origin, t->origin);
    VectorMA(origin, MAX_WORLD_COORD * 2, sunDirection, t->end);
    t->dist = 0.0f;
    t->add = 0.0f;
    t->angle = 0.0f;
    t->applyColorFilter = applyColorFilter;
    t->testAll = qtrue;

    return qtrue;
}

// Sun-plane prepare (Phase 3a): the facing culls + falloff angle that Phase 2
// kept in the SunToPlane wrapper, followed by the sun body prepare. Used by
// BOTH the SunToPlane wrapper and the Phase 3 ticket generator, so the culls
// and angle exist in exactly one place. t->angle carries the falloff; the
// finish still does NOT set out->angle (TraceGrid relies on that).
static qboolean TicketPrepare_SunPlane(const vec3_t origin, const vec3_t normal,
                                       lightTicket_t *t, qboolean applyColorFilter,
                                       traceWork_t *tw)
{
    float angle;

    if (!numSkyBrushes || !hasSun)
    {
        return qfalse;
    }

    // if the sun is behind the surface
    if (tw->forceFrontOnly)
    {
        if (DotProduct(normal, sunDirection) < -0.125f)
        {
            return qfalse; // facing away
        }
    }
    else if (game->sunShadingModel != SHADING_MODEL_HALFLAMBERT &&
             game->sunShadingModel != SHADING_MODEL_LAMBERT)
    {
        if (DotProduct(normal, sunDirection) <= 0)
        {
            return qfalse; // facing away
        }
    }

    angle = CalculateSpecificFalloff(DotProduct(normal, sunDirection), game->sunShadingModel, EffectiveSunSoftBias());
    if (angle <= 0)
    {
        return qfalse; // facing away
    }

    // sun body prepare (re-checks sky, computes the far end point)
    if (!TicketPrepare_Sun(origin, t, applyColorFilter))
    {
        return qfalse;
    }
    t->angle = angle;
    VectorCopy(normal, t->normal);
    t->normalValid = qtrue;

    return qtrue;
}

static qboolean TicketFinish_Sun(lightTicket_t *t, contribution_t *out)
{
    // If the ray hit a solid occluder in Embree, it cannot be the sky!
    if (t->trace.passSolid)
    {
        return qfalse;
    }

    // We reached the void/sky without being blocked by a solid wall.
    // So we add sunlight.
    if (!t->applyColorFilter)
    {
        t->trace.filter[0] = t->trace.filter[1] = t->trace.filter[2] = 1.0f;
    }

    VectorCopy(sunDirection, out->dir);
    out->light = NULL;
    out->irradiance[0] = t->trace.filter[0] * sunLight[0];
    out->irradiance[1] = t->trace.filter[1] * sunLight[1];
    out->irradiance[2] = t->trace.filter[2] * sunLight[2];
    out->isGlow = qfalse;
    out->ambientClampScale = 1.0f;
    out->ambientAbsMax = sunGridMaxAmbient;
    out->directAbsMax = sunGridMaxDirect;
    out->gridAmbientScale = sunGridAmbientScale;
    out->gridDirectScale = sunGridDirectScale;
    out->familyCount = 1;

    return qtrue;
}

qboolean SunToPoint(const vec3_t origin, traceWork_t *tw, contribution_t *out,
                    qboolean applyColorFilter)
{
    lightTicket_t t;

    memset(&t, 0, sizeof(t));

    if (!TicketPrepare_Sun(origin, &t, applyColorFilter))
    {
        return qfalse;
    }

    TraceLine(t.origin, t.end, &t.trace, t.testAll, tw);

    return TicketFinish_Sun(&t, out);
}

/*
================
[Reference — NOT COMPILED]

Immediate-trace wrapper trio kept per jal 2026-11-25 as the semantic
oracle for the ticketed direct-light path (see TicketConsumeTickets).
The Phase 8 conversion retired its last callers (VertexLighting).
If it is ever resurrected, re-verify it against the CURRENT prepare/
finish helpers (TicketPrepare_SunPlane / TicketPrepare_Light /
TicketFinish_Sun / TicketFinish_Light) first — the ticket structs and
their contents have changed across Phases 3-5.
================
*/
#if 0
/*
================
SunToPlane
Returns an amount of light to add at the texel (surface)

Ticket wavefront (Phase 3a): the facing culls + falloff angle moved into
TicketPrepare_SunPlane (shared with the Phase 3 ticket generator); the
wrapper is now prepare/trace/finish with the angle carried in the ticket.
================
*/
qboolean SunToPlane(const vec3_t origin, const vec3_t normal,
                    contribution_t *out, qboolean applyColorFilter,
                    traceWork_t *tw)
{
    lightTicket_t t;

    memset(&t, 0, sizeof(t));

    if (!TicketPrepare_SunPlane(origin, normal, &t, applyColorFilter, tw))
    {
        return qfalse;
    }

    TraceLine(t.origin, t.end, &t.trace, t.testAll, tw);

    if (TicketFinish_Sun(&t, out))
    {
        out->angle = t.angle;
        return qtrue;
    }

    return qfalse;
}
#endif // [Reference — NOT COMPILED] SunToPlane

/*
========================
MergeAccumulatedState
========================
*/
void MergeAccumulatedState(vec3_t color, vec3_t dir, vec3_t energy,
                           const vec3_t addColor, const vec3_t addDir,
                           const vec3_t addEnergy, const vec3_t normal, float deluxeMinAngle)
{
    int i;
    vec3_t currentRadiance, addedRadiance, targetRadiance;
    for (i = 0; i < 3; i++)
    {
        currentRadiance[i] = color[i];
        addedRadiance[i] = addColor[i];
        targetRadiance[i] = currentRadiance[i] + addedRadiance[i];
    }

    // Step 2: Vector Blending (Luminance-weighted)
    float lumCurrent = currentRadiance[0] * 0.299f + currentRadiance[1] * 0.587f + currentRadiance[2] * 0.114f;
    float lumAdded = addedRadiance[0] * 0.299f + addedRadiance[1] * 0.587f + addedRadiance[2] * 0.114f;

    vec3_t vNew;
    for (i = 0; i < 3; i++)
        vNew[i] = lumCurrent * dir[i] + lumAdded * addDir[i];

    vec3_t dirNew;
    // Persistence Check: Only allow the direction to shift if the total energy 
    // is above the stability threshold. If it's too dim, we keep the previous 
    // direction (which might be a dilated vector or the normal) to prevent 
    // unstable "jitter" or the loss of high-quality dilated vectors.
    if (lumCurrent + lumAdded > MIN_DELUXE_ENERGY)
    {
        if (VectorNormalize(vNew, dirNew) < 0.0001f)
        {
            VectorCopy(normal, dirNew);
        }
    }
    else
    {
        VectorCopy(dir, dirNew);
    }

    // Step 3: In-Game Falloff Verification
    float w = DotProduct(normal, dirNew);
    if (w < 0.01f) w = 0.01f;

    float lumTarget = targetRadiance[0] * 0.299f + targetRadiance[1] * 0.587f + targetRadiance[2] * 0.114f;

    vec3_t energyNew;
    for (i = 0; i < 3; i++)
        energyNew[i] = energy[i] + addEnergy[i];
    float lumEnergyNew = energyNew[0] * 0.299f + energyNew[1] * 0.587f + energyNew[2] * 0.114f;

    // Step 4: Bending (if cap violated)
    if (lumEnergyNew > MIN_DELUXE_ENERGY && (lumTarget / w) > lumEnergyNew)
    {
        float wNeeded = lumTarget / lumEnergyNew;
        if (wNeeded > 1.0f) wNeeded = 1.0f;

        // 8-iteration binary search
        float tLo = 0.0f, tHi = 1.0f;
        for (int iter = 0; iter < 8; iter++)
        {
            float tMid = (tLo + tHi) * 0.5f;
            vec3_t candidate;
            for (i = 0; i < 3; i++)
                candidate[i] = dirNew[i] * (1.0f - tMid) + normal[i] * tMid;
            VectorNormalize(candidate, candidate);
            float wCandidate = DotProduct(normal, candidate);
            if (wCandidate < wNeeded)
                tLo = tMid;
            else
                tHi = tMid;
        }

        // Final corrected direction
        for (i = 0; i < 3; i++)
            dirNew[i] = dirNew[i] * (1.0f - tHi) + normal[i] * tHi;
        VectorNormalize(dirNew, dirNew);
        w = DotProduct(normal, dirNew);
        if (w < 0.01f) w = 0.01f;
    }

    // Step 4.5: Angle Floor (if enabled)
    float effDeluxeMinAngle = (deluxeMinAngle >= 0.0f) ? deluxeMinAngle : game->deluxeMinAngle;
    if (effDeluxeMinAngle > 0.0f)
    {
        // deluxeMinAngle is the angle TO THE SURFACE.
        // The angle to the normal is 90 - deluxeMinAngle.
        // cos(90 - A) = sin(A).
        float minCos = sin(effDeluxeMinAngle * (M_PI / 180.0f));
        if (w < minCos)
        {
            float wNeeded = minCos;
            float tLo = 0.0f, tHi = 1.0f;
            for (int iter = 0; iter < 8; iter++)
            {
                float tMid = (tLo + tHi) * 0.5f;
                vec3_t candidate;
                for (i = 0; i < 3; i++)
                    candidate[i] = dirNew[i] * (1.0f - tMid) + normal[i] * tMid;
                VectorNormalize(candidate, candidate);
                float wCandidate = DotProduct(normal, candidate);
                if (wCandidate < wNeeded)
                    tLo = tMid;
                else
                    tHi = tMid;
            }

            // Final corrected direction for angle floor
            for (i = 0; i < 3; i++)
                dirNew[i] = dirNew[i] * (1.0f - tHi) + normal[i] * tHi;
            VectorNormalize(dirNew, dirNew);
            w = DotProduct(normal, dirNew);
            if (w < 0.01f) w = 0.01f;
        }
    }

    // Step 5: Commit
    for (i = 0; i < 3; i++)
        color[i] = targetRadiance[i];

    VectorCopy(dirNew, dir);
    VectorCopy(energyNew, energy);
}

void AccumulateContribution(vec3_t color, vec3_t dir, vec3_t energy, const contribution_t *cont, const vec3_t normal, float deluxeMinAngle)
{
    if (!color)
        return;

    // Standard path: no deluxe data, just accumulate color
    if (!dir || !energy)
    {
        color[0] += cont->irradiance[0] * cont->angle;
        color[1] += cont->irradiance[1] * cont->angle;
        color[2] += cont->irradiance[2] * cont->angle;
        return;
    }

    // --- V2 Deluxe Iterative Algorithm ---
    vec3_t addColor, addDir, addEnergy;
    
    float angle = cont->angle;
    if (angle < 0.0f) angle = 0.0f;

    addColor[0] = cont->irradiance[0] * angle;
    addColor[1] = cont->irradiance[1] * angle;
    addColor[2] = cont->irradiance[2] * angle;

    if (cont->isGlow) {
        VectorCopy(normal, addDir);
    } else {
        VectorCopy(cont->dir, addDir);
    }

    VectorCopy(cont->irradiance, addEnergy);

    MergeAccumulatedState(color, dir, energy, addColor, addDir, addEnergy, normal, deluxeMinAngle);
}

/*
========================
LightContributionToPoint

Ticket wavefront (Phase 2): split into prepare/finish at the TraceLine() call.
Prepare = exactly the pre-trace logic of the original (area :906-941 /
point :1083-1173); finish = exactly the post-trace logic (area :950-1077 /
point :1177-1196). Nothing moved across the trace boundary — rejects that
today happen post-trace (form factor, glow, min_light_add) stay in finish,
so the golden trace count is unchanged.
========================
*/
static qboolean TicketPrepare_Light(const light_t *light, const vec3_t origin,
                                    const vec3_t normal, lightTicket_t *t)
{
    vec3_t n;
    float dist;

    // area light (Exact Point-To-Polygon Form Factor)
    if (light->type == emit_area)
    {
        float d;

        // instant reach check
        VectorSubtract(light->origin, origin, n);
        dist = VectorLength(n);
        if (dist > light->reach)
        {
            return qfalse;
        }

        // see if the light is behind the receiver's normal
        if (normal && DotProduct(n, normal) < 0)
        {
            if (!light->twosided)
            {
                // only cull if the shader doesn't explicitly allow back-glow
                if (!light->si || light->si->surfaceLightGlow <= 0.0f)
                {
                    return qfalse;
                }
            }
        }

        // see if the point is behind the light
        d = DotProduct(origin, light->normal) - light->dist;
        if (!light->twosided)
        {
            if (d < 1)
            {
                return qfalse;
            }
        }

        VectorSubtract(light->origin, origin, n);
        if (VectorNormalize(n, n) == 0)
        {
            return qfalse;
        }

        t->light = light;
        VectorCopy(origin, t->origin);
        VectorCopy(light->origin, t->end);
        t->dist = dist;
        VectorCopy(n, t->dir);
        if (normal) VectorCopy(normal, t->normal); // NULL on the grid path (no consume there)
        t->normalValid = (normal != NULL);
        t->add = 0.0f;
        t->angle = 0.0f;
        t->applyColorFilter = qfalse;
        t->testAll = qfalse;

        return qtrue;
    }

    // point or spotlight logic
    if (light->type == emit_point || light->type == emit_spotlight)
    {
        float add = 0;
        float surfaceAngle = 1.0f;
        float coneScale = 1.0f;

        VectorSubtract(light->origin, origin, n);
        dist = VectorNormalize(n, t->dir);
        if (dist > light->reach)
        {
            return qfalse;
        }
        if (dist < 16)
        {
            dist = 16;
        }

        // surface falloff
        if (normal)
        {
            surfaceAngle = CalculateSpecificFalloff(DotProduct(normal, t->dir), game->shadingModel, LightShadingBias(light));
            if (surfaceAngle <= 0)
            {
                return qfalse;
            }
        }

        add = CalculateAttenuation(light, dist, light->attenuationModel, light->prestep);

        // Early distance cull: skip expensive spotlight vector math if distance alone kills it
        if (add <= MIN_LIGHT_ADD)
        {
            return qfalse;
        }

        if (light->type == emit_spotlight)
        {
            float softness;
            float safetyFloor;
            float distByNormal;
            float sampleRadius;
            vec3_t pointAtDist;
            vec3_t distToSample;
            float radiusAtDist;

            distByNormal = -DotProduct(t->dir, light->normal) * dist;
            if (distByNormal < 0)
            {
                return qfalse;
            }
            VectorMA(light->origin, distByNormal, light->normal, pointAtDist);
            radiusAtDist = light->radiusByDist * distByNormal;
            VectorSubtract(origin, pointAtDist, distToSample);
            sampleRadius = VectorLength(distToSample);

            if (sampleRadius >= radiusAtDist)
            {
                return qfalse;
            }

            if (light->coneSoftness > 0.0f)
            {
                softness = SPOTLIGHT_SOFTNESS_RANGE * light->coneSoftness;
                if (softness < 0.01f)
                    softness = 0.01f;

                coneScale = (radiusAtDist - sampleRadius) / softness;

                // Safety Floor: ensure peak intensity at center doesn't drop below 20%
                // of what a standard linear cone would provide at that radius.
                safetyFloor = 0.05f * (radiusAtDist - sampleRadius) / radiusAtDist;

                if (coneScale < safetyFloor)
                    coneScale = safetyFloor;

                if (coneScale > 1.0f)
                    coneScale = 1.0f;
            }

            add *= coneScale;
        }

        // Second MIN_LIGHT_ADD reject (original :1247-1250): the spotlight
        // cone scale can drop `add` below the threshold after the first
        // reject passed. This is a PRE-trace reject — dropping it changes
        // the trace set (found via the Phase 2 gate bisect).
        if (add <= MIN_LIGHT_ADD)
        {
            return qfalse;
        }

        t->light = light;
        VectorCopy(origin, t->origin);
        VectorCopy(light->origin, t->end);
        t->dist = dist;
        t->add = add;
        t->angle = surfaceAngle;
        if (normal) VectorCopy(normal, t->normal); // NULL on the grid path (no consume there)
        t->normalValid = (normal != NULL);
        t->applyColorFilter = qfalse;
        t->testAll = qfalse;

        return qtrue;
    }

    return qfalse;
}

static qboolean TicketFinish_Light(lightTicket_t *t, const vec3_t origin,
                                   const vec3_t normal, contribution_t *out)
{
    const light_t *light = t->light;

    // area light finish
    if (light->type == emit_area)
    {
        // Original :1022-1025 — the area branch's occlusion reject lives
        // immediately after its TraceLine. Without it, blocked area rays
        // would contribute light through walls (filter stays 1,1,1).
        if (t->trace.passSolid)
        {
            return qfalse;
        }

        float factor;
        vec3_t n;
        float angle;
        float formFactorBase;
        float outAngle;
        qboolean outIsGlow = qfalse;

        // The original set out->dir (== n) pre-trace and reads it below;
        // same value, set here from the prepared ticket before any read.
        VectorCopy(t->dir, out->dir);
        VectorCopy(t->dir, n);

        // Liquid surfaces act as omnidirectional glowing volumes, not flat Lambertian emitters.
        // They emit "plain light" in all directions without cosine falloff.
        if (light->si && (light->si->contents & (CONTENTS_LAVA | CONTENTS_SLIME |
                                                 CONTENTS_WATER | CONTENTS_FOG)))
        {
            vec3_t toLight;
            VectorSubtract(light->origin, origin, toLight);
            float distToLightSq = DotProduct(toLight, toLight);
            factor = light->area / (distToLightSq + light->area);
        }
        else
        {
            // Standard Lambertian area light
            factor = PointToPolygonFormFactor(origin, n, light->w);
            if (factor <= 0)
            {
                if (light->twosided)
                {
                    factor = -factor;
                }
                else
                {
                    return qfalse;
                }
            }
        }

        angle = (factor < 0.0f) ? 0.0f : factor;
        if (angle <= 0)
        {
            return qfalse;
        }

        if (normal)
        {
            float dot = DotProduct(normal, out->dir);
            float receiveAngle = (dot < 0.0f) ? 0.0f : dot;
            if (receiveAngle <= 0)
            {
                // NOTICE: If we allow this light to go through it must not contribute to light direction (deluxemaps). It's a "glow"

                // for some light sources allow a small fraction of contribution on backfaces creating a "glow effect"
                float glowFactor = 0.0f;
                if (light->si)
                {
                    if (light->si->surfaceLightGlow >= 0.0f)
                    {
                        glowFactor = light->si->surfaceLightGlow;
                    }
                    else
                    {
                        // defaults if not explicitly configured
                        if (light->si->contents & CONTENTS_LAVA)
                        {
                            glowFactor = 0.25f;
                        }
                        else if (light->si->contents & CONTENTS_SLIME)
                        {
                            glowFactor = 0.10f;
                        }
                    }
                }

                if (glowFactor > 0.0f)
                {
                    formFactorBase = angle * glowFactor;
                    outAngle = 1.0f;
                    outIsGlow = qtrue;
                }
                else
                {
                    return qfalse;
                }
            }
            else
            {
                formFactorBase = angle / receiveAngle;
                outAngle = receiveAngle;
            }
        }
        else
        {
            formFactorBase = angle;
            outAngle = 1.0f;
        }

        /* Cutoff on the un-faded contribution first, then the fade: the reverse order hard-clips mid-ramp. */
        out->irradiance[0] = light->emitColor[0] * formFactorBase * t->trace.filter[0];
        out->irradiance[1] = light->emitColor[1] * formFactorBase * t->trace.filter[1];
        out->irradiance[2] = light->emitColor[2] * formFactorBase * t->trace.filter[2];

        float maxAdd = out->irradiance[0];
        if (out->irradiance[1] > maxAdd) maxAdd = out->irradiance[1];
        if (out->irradiance[2] > maxAdd) maxAdd = out->irradiance[2];

        if (maxAdd <= light->min_light_add)
        {
            return qfalse;
        }

        if (light->attnSoftnessRange > 0.0f)
        {
            float fadeStartDist = light->reach - light->attnSoftnessRange;
            if (t->dist > fadeStartDist)
            {
                float fadeScale = (light->reach - t->dist) / light->attnSoftnessRange;
                out->irradiance[0] *= fadeScale;
                out->irradiance[1] *= fadeScale;
                out->irradiance[2] *= fadeScale;
            }
        }

        out->angle = outAngle;
        out->isGlow = outIsGlow;
        out->light = light;
        int fCount = light->familyCount;
        if (fCount <= 0) fCount = 1;
        out->ambientClampScale = 1.0f / (float)fCount;
        out->ambientAbsMax = light->gridMaxAmbient;
        out->directAbsMax = light->gridMaxDirect;
        out->gridAmbientScale = light->gridAmbientScale;
        out->gridDirectScale = light->gridDirectScale;
        out->familyCount = fCount;
        return qtrue;
    }

    // point/spotlight finish (prepare guarantees point/spot here)
    if (t->trace.passSolid)
    {
        return qfalse;
    }

    VectorCopy(t->dir, out->dir);
    out->angle = t->angle;
    out->isGlow = qfalse;
    out->irradiance[0] = t->add * light->color[0] * t->trace.filter[0];
    out->irradiance[1] = t->add * light->color[1] * t->trace.filter[1];
    out->irradiance[2] = t->add * light->color[2] * t->trace.filter[2];
    out->light = light;

    int fCount = light->familyCount;
    if (fCount <= 0) fCount = 1;
    out->ambientClampScale = 1.0f / (float)fCount;
    out->ambientAbsMax = light->gridMaxAmbient;
    out->directAbsMax = light->gridMaxDirect;
    out->gridAmbientScale = light->gridAmbientScale;
    out->gridDirectScale = light->gridDirectScale;
    out->familyCount = fCount;

    return qtrue;
}

#if 0 // [Reference — NOT COMPILED] LightContributionToPoint (see SunToPlane note)
qboolean LightContributionToPoint(const light_t *light, const vec3_t origin,
                                  const vec3_t normal, contribution_t *out,
                                  traceWork_t *tw)
{
    lightTicket_t t;

    memset(&t, 0, sizeof(t));

    if (!TicketPrepare_Light(light, origin, normal, &t))
    {
        return qfalse;
    }

    TraceLine(t.origin, t.end, &t.trace, t.testAll, tw);

    return TicketFinish_Light(&t, origin, normal, out);
}
#endif // [Reference — NOT COMPILED] LightContributionToPoint

/*
========================
LightingAtSample
========================
*/
#if 0 // [Reference — NOT COMPILED] LightingAtSample (see SunToPlane note)
void LightingAtSample(const vec3_t origin, const vec3_t normal, vec3_t color,
                      vec3_t dir, vec3_t energy,
                      qboolean testOcclusion, qboolean forceSunLight,
                      qboolean applyColorFilter, light_t **lightList,
                      int numLights, traceWork_t *tw, float deluxeMinAngle)
{
    light_t *light;
    contribution_t cont;
    int i;

    VectorClear(color);

    // Initialize deluxe state if provided
    if (dir)
        VectorCopy(normal, dir);
    if (energy)
        VectorClear(energy);

    // trace directly to the sun FIRST among all actual light sources
    if (testOcclusion || forceSunLight)
    {
        if (SunToPlane(origin, normal, &cont, applyColorFilter, tw))
        {
            AccumulateContribution(color, dir, energy, &cont, normal, deluxeMinAngle);
        }
    }

    if (lightList)
    {
        for (i = 0; i < numLights; i++)
        {
            light = lightList[i];
            if (LightContributionToPoint(light, origin, normal, &cont, tw))
            {
                if (game->deluxeMap && light->noDeluxeInfluence && dir)
                {
                    VectorCopy(dir, cont.dir);
                    cont.isGlow = qfalse;
                }
                AccumulateContribution(color, dir, energy, &cont, normal, deluxeMinAngle);
            }
        }
    }
    else
    {
        for (light = lights; light; light = light->next)
        {
            if (LightContributionToPoint(light, origin, normal, &cont, tw))
            {
                if (game->deluxeMap && light->noDeluxeInfluence && dir)
                {
                    VectorCopy(dir, cont.dir);
                    cont.isGlow = qfalse;
                }
                AccumulateContribution(color, dir, energy, &cont, normal, deluxeMinAngle);
            }
        }
    }
}
#endif // [Reference — NOT COMPILED] LightingAtSample

/*
================
texelConsumeCtx_t / FoldTexelAveraging

Ticket wavefront (Phase 9, chunk widening): when the texel path passes a
context, the consume folds each group into the SLOT TABLE indexed by the
group's texelIdx (flushes now span texels) and fires each texel's averaging
fold exactly once, when its last group has been folded. NULL context =
single-accumulator behavior (the vertex path).

Trigger protocol (audit §9.5.1): generation counts pending[] per appended
non-empty group and sets closed[] after the texel's ss loop; the consume
decrements pending[] per folded group; the fold fires only when
pending == 0 && closed — checked at BOTH sites (generation at close
catches all-drained-mid-loop, consume catches drain-after-close). The two
sites are mutually exclusive; the folded[] flag is the standing tripwire.
================
*/
typedef struct {
    vec3_t *accumColor;      // extW*extH slot tables, texelIdx-indexed
    vec3_t *accumDir;        // NULL when !deluxe
    vec3_t *accumEnergy;
    vec3_t *accumNormal;
    byte *pending;           // running count of generated-but-unconsumed groups
    byte *closed;            // texel's ss loop finished
    byte *folded;            // averaging fold done (tripwire)
    byte *hitCount;          // supersamples attempted (generation-side)
    byte **sampleHit;
    byte **occluded;
    vec3_t **color;          // averaging writeback targets
    vec3_t **deluxe;
    vec3_t **lmenergy;
    vec3_t **normalArray;
    qboolean deluxeMode;
    int extH;
} texelConsumeCtx_t;

static void FoldTexelAveraging(texelConsumeCtx_t *ctx, int texelIdx)
{
    int i = texelIdx / ctx->extH;
    int j = texelIdx - i * ctx->extH;
    int k;

    if (ctx->folded[texelIdx])
    {
        #pragma omp atomic
        c_texelDoubleFoldWarnings++;
        return;
    }
    ctx->folded[texelIdx] = 1;

    if (ctx->hitCount[texelIdx] > 0)
    {
        ctx->sampleHit[i][j] = qtrue;
        ctx->occluded[i][j] = qfalse;
        float invHits = 1.0f / (float)ctx->hitCount[texelIdx];
        for (k = 0; k < 3; k++)
            ctx->color[i][j][k] = ctx->accumColor[texelIdx][k] * invHits;
        if (ctx->deluxeMode)
        {
            vec3_t avgDir;
            VectorScale(ctx->accumDir[texelIdx], invHits, avgDir);
            VectorNormalize(avgDir, ctx->deluxe[i][j]);
            VectorScale(ctx->accumEnergy[texelIdx], invHits, ctx->lmenergy[i][j]);
            vec3_t avgNrm;
            VectorScale(ctx->accumNormal[texelIdx], invHits, avgNrm);
            VectorNormalize(avgNrm, ctx->normalArray[i][j]);
        }
    }
    else
    {
        ctx->sampleHit[i][j] = qfalse;
        ctx->occluded[i][j] = qtrue;
    }
}

static void TicketConsumeTickets(lightTicket_t *tickets, int n,
                                 vec3_t accumColor, vec3_t accumDir,
                                 vec3_t accumEnergy, vec3_t accumNormal,
                                 qboolean deluxe, float deluxeMinAngle,
                                 texelConsumeCtx_t *ctx);

/*
=============
VertexLighting

Vertex lighting will completely ignore occlusion, because
shadows would not be resolvable anyway.
=============
*/
void VertexLighting(dsurface_t *ds, qboolean testOcclusion,
                    qboolean forceSunLight, float scale, light_t **lightList,
                    int numLights, traceWork_t *tw)
{
    int i;
    drawVert_t *dv;
    vec3_t sample, normal;
    float max;

    // Ticket wavefront (Phase 8): per-call stack batch, grown to fit one
    // whole vertex group (sun + all local lights) so a group is never
    // split; flushed + consumed per vertex (empty at each group start).
    // The texel batch (TraceLights) is Inited AFTER the vertex call sites,
    // so the two never coexist. VertexLighting has a single exit — one
    // Free here covers every path.
    lightTicketBatch_t batch;
    {
        int batchCapacity = TICKET_BATCH;
        if (batchCapacity < numLights + 1)
        {
            batchCapacity = numLights + 1;
            #pragma omp atomic
            c_groupOverflowGrow++;
        }
        TicketBatch_Init(&batch, batchCapacity);
    }

    VectorCopy(ds->lightmapVecs[2], normal);

    // generate vertex lighting
    for (i = 0; i < ds->numVerts; i++)
    {
        vec3_t v_origin;
        dv = &drawVerts[ds->firstVert + i];

        if (ds->patchWidth || ds->surfaceType == MST_TRIANGLE_SOUP)
        {
            VectorMA(dv->xyz, SAMPLE_NUDGE, dv->normal, v_origin);
        }
        else
        {
            VectorMA(dv->xyz, SAMPLE_NUDGE, normal, v_origin);
        }

        if (BoxInSolid(v_origin, 4.0f, qfalse))
        {
            VectorClear(sample);
        }
        else
        {
            // Ticket wavefront (Phase 8): one group per vertex — the exact
            // single-ss shape of the (retired) LightingAtSample call:
            // deluxe off, deluxeMinAngle 0, sun first, lights in
            // lightList[] order, accumulate into the cleared sample.
            // BoxInSolid-culled vertices do NOT count a group (they never
            // attempted a gather). The consume reads t->normal directly
            // (no normalValid check) — sNormal must be non-NULL, which
            // both call sites guarantee (real vertex/surface normals).
            float *sNormal = (ds->patchWidth || ds->surfaceType == MST_TRIANGLE_SOUP) ? dv->normal : normal;

            VectorClear(sample);

            #pragma omp atomic
            c_ticketGroups++;

            // sun member — the vertex-path guard; applyColorFilter = qtrue
            // (W8 2026-12-03: aligned with the texel path — the sun now
            // passes through alpha/color filters on vertices too, same as
            // light entities)
            if (testOcclusion || forceSunLight)
            {
                lightTicket_t t;
                memset(&t, 0, sizeof(t));
                if (TicketPrepare_SunPlane(v_origin, sNormal, &t, qtrue, tw))
                {
                    lightTicket_t *slot = TicketBatch_Append(&batch);
                    if (slot)
                    {
                        t.texelIdx = i;
                        t.ssIdx = 0;
                        *slot = t;
                    }
                    else
                    {
                        #pragma omp atomic
                        c_ticketAppendWarnings++;
                    }
                }
            }

            // local light members, in lightList[] order
            {
                int li;
                for (li = 0; li < numLights; li++)
                {
                    lightTicket_t t;
                    memset(&t, 0, sizeof(t));
                    if (TicketPrepare_Light(lightList[li], v_origin, sNormal, &t))
                    {
                        lightTicket_t *slot = TicketBatch_Append(&batch);
                        if (slot)
                        {
                            t.texelIdx = i;
                            t.ssIdx = 0;
                            *slot = t;
                        }
                        else
                        {
                            #pragma omp atomic
                            c_ticketAppendWarnings++;
                        }
                    }
                }
            }

            if (batch.count > 0)
            {
                vec3_t dummyDir = {0, 0, 0};
                vec3_t dummyEnergy = {0, 0, 0};
                vec3_t dummyNormal = {0, 0, 0};
                int n = TicketBatch_FlushTraces(&batch, tw);
                TicketConsumeTickets(batch.tickets, n,
                                     sample, dummyDir, dummyEnergy, dummyNormal,
                                     qfalse, 0.0f, NULL);
            }
        }

        if (scale >= 0)
            VectorScale(sample, scale, sample);

        // clamp with color normalization
        max = sample[0];
        if (sample[1] > max)
        {
            max = sample[1];
        }
        if (sample[2] > max)
        {
            max = sample[2];
        }
        if (max > 255)
        {
            VectorScale(sample, 255 / max, sample);
        }

        // save the high-precision result only
        if (internalDrawVerts)
        {
            internalDrawVerts[ds->firstVert + i].color[0][0] += sample[0];
            internalDrawVerts[ds->firstVert + i].color[0][1] += sample[1];
            internalDrawVerts[ds->firstVert + i].color[0][2] += sample[2];
        }
    }

    TicketBatch_Free(&batch);
}

/*
=================
LinearSubdivideMesh

For extra lighting, just midpoint one of the axis.
The edges are clamped at the original edges.
=================
*/
mesh_t *LinearSubdivideMesh(mesh_t *in)
{
    int i, j;
    mesh_t *out;
    drawVert_t *v1, *v2, *vout;

    out = Q_Alloc(sizeof(*out));

    out->width = in->width * 2;
    out->height = in->height;
    out->verts = Q_Alloc(out->width * out->height * sizeof(*out->verts));
    for (j = 0; j < in->height; j++)
    {
        out->verts[j * out->width + 0] = in->verts[j * in->width + 0];
        out->verts[j * out->width + out->width - 1] =
            in->verts[j * in->width + in->width - 1];
        for (i = 1; i < out->width - 1; i += 2)
        {
            v1 = in->verts + j * in->width + (i >> 1);
            v2 = v1 + 1;
            vout = out->verts + j * out->width + i;

            vout->xyz[0] = 0.75 * v1->xyz[0] + 0.25 * v2->xyz[0];
            vout->xyz[1] = 0.75 * v1->xyz[1] + 0.25 * v2->xyz[1];
            vout->xyz[2] = 0.75 * v1->xyz[2] + 0.25 * v2->xyz[2];

            vout->normal[0] = 0.75 * v1->normal[0] + 0.25 * v2->normal[0];
            vout->normal[1] = 0.75 * v1->normal[1] + 0.25 * v2->normal[1];
            vout->normal[2] = 0.75 * v1->normal[2] + 0.25 * v2->normal[2];

            VectorNormalize(vout->normal, vout->normal);

            vout++;

            vout->xyz[0] = 0.25 * v1->xyz[0] + 0.75 * v2->xyz[0];
            vout->xyz[1] = 0.25 * v1->xyz[1] + 0.75 * v2->xyz[1];
            vout->xyz[2] = 0.25 * v1->xyz[2] + 0.75 * v2->xyz[2];

            vout->normal[0] = 0.25 * v1->normal[0] + 0.75 * v2->normal[0];
            vout->normal[1] = 0.25 * v1->normal[1] + 0.75 * v2->normal[1];
            vout->normal[2] = 0.25 * v1->normal[2] + 0.75 * v2->normal[2];

            VectorNormalize(vout->normal, vout->normal);
        }
    }

    FreeMesh(in);

    return out;
}


/*
================
Phase 11: direct supersample geometry cache.

Only ss > 0 records are cached. The ss == 0 center paths remain inline
because they consult unreachableMask, which is not final until TraceLights
runs. The base center cache is untouched.

These caches are optional: use calloc/free (never Q_Alloc) so an allocation
failure can fall back to the existing inline manual evaluation.
================
*/
#define SUPERSAMPLE_CACHE_BUDGET_BYTES (256ull * 1024ull * 1024ull)

static supersampleCache_t *supersampleCaches = NULL;

void FreeSupersampleGeometryCache(void)
{
    if (!supersampleCaches)
        return;

    for (int i = 0; i < numDrawSurfaces; i++)
    {
        if (supersampleCaches[i].data)
        {
            free(supersampleCaches[i].data);
            supersampleCaches[i].data = NULL;
        }
    }

    free(supersampleCaches);
    supersampleCaches = NULL;
}

// Literal extraction of TraceLights' per-surface supersample selection.
static void ResolveSupersamplePattern(int surfIdx, dsurface_t *ds,
                                      const float (**outPattern)[2],
                                      int *outActualSamples,
                                      float *outJitterRadius)
{
    float ssRadius = localSurfaces[surfIdx].superSampleRadius;
    qboolean doSS = (ssRadius > 0.0f);
    const float (*pattern)[2] = ssPattern8;
    int actualSamples = 1;
    float jitterRadius = 0.0f;

    if (doSS)
    {
        int ssize = game->defaultSampleSize;
        shaderInfo_t *si = localSurfaces[surfIdx].si; // cached base shader

        if (si && si->lightmapSampleSize)
        {
            ssize = si->lightmapSampleSize;
        }
        if (ssize <= 0)
        {
            ssize = 4;
        }

        if (ssRadius > 0.5f * (float)ssize)
        {
            pattern = ssPattern16;
            actualSamples = SS_PATTERN16_COUNT;
        }
        else
        {
            pattern = ssPattern8;
            actualSamples = SS_PATTERN8_COUNT;
        }

        jitterRadius = ssRadius;
    }

    *outPattern = pattern;
    *outActualSamples = actualSamples;
    *outJitterRadius = jitterRadius;
}

// Literal extraction of TraceLights' per-surface direct layout.
static void GetDirectSurfaceLayout(int surfIdx, dsurface_t *ds,
                                   int *outScale, int *outGutter,
                                   int *outSampleWidth, int *outSampleHeight)
{
    int use_upscale = localSurfaces[surfIdx].upscale > 1;
    int isDilated = use_upscale || (ds->surfaceType == MST_TRIANGLE_SOUP);
    int scale = use_upscale ? UPSCALE_FACTOR : 1;
    int currentGutter = isDilated ? (GUTTER * scale) : 0;
    int sampleWidth, sampleHeight;

    if (ds->surfaceType == MST_PATCH)
    {
        sampleWidth = ds->lightmapWidth * scale + currentGutter * 2;
        sampleHeight = ds->lightmapHeight * scale + currentGutter * 2;
    }
    else
    {
        if (!isDilated)
        {
            sampleWidth = ds->lightmapWidth;
            sampleHeight = ds->lightmapHeight;
        }
        else
        {
            sampleWidth = ds->lightmapWidth * scale + currentGutter * 2;
            sampleHeight = ds->lightmapHeight * scale + currentGutter * 2;
        }
    }

    *outScale = scale;
    *outGutter = currentGutter;
    *outSampleWidth = sampleWidth;
    *outSampleHeight = sampleHeight;
}

// Literal extraction of the manual non-center supersample branch, including
// the direct-worker BoxInSolid(..., qtrue) cull. No unreachableMask check.
static qboolean EvaluateManualSupersample(dsurface_t *ds, mesh_t *mesh,
                                          int surfIdx, int i, int j, int ss,
                                          int actualSamples,
                                          const float (*pattern)[2],
                                          float jitterRadius, int scale,
                                          int currentGutter,
                                          const vec3_t lightmapOrigin,
                                          const vec3_t lightmapVecs[2],
                                          vec3_t origin, vec3_t normal)
{
    float jdx = 0.0f, jdy = 0.0f;
    if (jitterRadius > 0.0f && ss > 0)
    {
        int pidx = ss % actualSamples;
        jdx = pattern[pidx][0] * jitterRadius;
        jdy = pattern[pidx][1] * jitterRadius;
    }

    float u = (float)(i - currentGutter) + jdx + 0.5f;
    float v = (float)(j - currentGutter) + jdy + 0.5f;
    float step = 1.0f / (float)scale;

    vec3_t temp_origin;
    vec3_t centroid;
    qboolean hasCentroid = qfalse;

    if (ds->surfaceType == MST_TRIANGLE_SOUP)
    {
        float st[2];
        st[0] = (float)ds->lightmapOffset[0][0] + u * step;
        st[1] = (float)ds->lightmapOffset[0][1] + v * step;

        if (!TriSoupSamplePoint(ds, st, temp_origin, normal, centroid))
            return qfalse;
        hasCentroid = qtrue;
    }
    else if (ds->surfaceType == MST_PATCH)
    {
        float st[2] = {(float)ds->lightmapOffset[0][0] + u * step,
                       (float)ds->lightmapOffset[0][1] + v * step};

        if (!PatchSamplePoint(mesh, st, temp_origin, normal, centroid))
            return qfalse;
        hasCentroid = qtrue;
    }
    else
    {
        if (ds->surfaceType == MST_PLANAR)
        {
            float st[2];
            st[0] = (float)ds->lightmapOffset[0][0] + u * step;
            st[1] = (float)ds->lightmapOffset[0][1] + v * step;
            if (!PlanarSamplePointInside(ds, st, centroid))
                return qfalse;
            hasCentroid = qtrue;
        }

        for (int k = 0; k < 3; k++)
        {
            temp_origin[k] = lightmapOrigin[k] +
                             u * lightmapVecs[0][k] +
                             v * lightmapVecs[1][k];
        }
    }

    vec3_t nudgeOffset;
    VectorClear(nudgeOffset);

    if (hasCentroid)
    {
        vec3_t toCentroid;
        VectorSubtract(centroid, temp_origin, toCentroid);
        float dist = VectorLength(toCentroid);
        if (dist > 0.001f)
        {
            VectorScale(toCentroid, 1.0f / dist, toCentroid);
            float nudgeDist = SAMPLE_NUDGE;
            if (nudgeDist > dist * 0.5f)
            {
                nudgeDist = dist * 0.5f;
            }
            VectorScale(toCentroid, nudgeDist, nudgeOffset);
        }
    }

    double base[3];
    for (int k = 0; k < 3; k++)
    {
        base[k] = (double)temp_origin[k] +
                  (double)normal[k] * SAMPLE_NUDGE +
                  (double)nudgeOffset[k];
    }

    for (int k = 0; k < 3; k++)
    {
        base[k] += localSurfaces[surfIdx].entityOrigin[k];
    }

    for (int k = 0; k < 3; k++)
    {
        origin[k] = (float)base[k];
    }

    float texelSize = localSurfaces[surfIdx].sampleSize;
    if (texelSize < 1.0f)
        texelSize = (float)game->defaultSampleSize;
    texelSize /= scale;
    float margin = texelSize * 1.5f;

    if (localSurfaces[surfIdx].upscale > 1)
        margin *= 2.0f;

    if (BoxInSolid(origin, margin, qtrue))
        return qfalse;

    return qtrue;
}

/*
Allocate the optional per-surface supersample cache. Uses calloc/free, not
Q_Alloc, so an allocation failure can leave a surface on inline fallback.
*/
static void AllocateSupersampleGeometryCache(void)
{
    FreeSupersampleGeometryCache();

    c_ssCacheSurfacesAllocated = 0;
    c_ssCacheRecordsAllocated = 0;
    c_ssCacheBytesAllocated = 0;
    c_ssCacheBudgetSkips = 0;
    c_ssCacheAllocFailures = 0;
    c_ssCacheMetadataWarnings = 0;
    c_ssCacheHits = 0;
    c_ssCacheInvalid = 0;
    c_ssCacheFallbacks = 0;

    if (ambientonly || numDrawSurfaces <= 0)
        return;

    supersampleCaches = calloc(numDrawSurfaces, sizeof(supersampleCache_t));
    if (!supersampleCaches)
    {
        _printf("WARNING: Supersample geometry cache container allocation failed; using inline supersamples.\n");
        return;
    }

    size_t remaining = (size_t)SUPERSAMPLE_CACHE_BUDGET_BYTES;

    for (int i = 0; i < numDrawSurfaces; i++)
    {
        dsurface_t *ds = &drawSurfaces[i];
        if (ds->lightmapNum[0] < 0)
            continue;

        const float (*pattern)[2];
        int actualSamples, scale, currentGutter, sampleWidth, sampleHeight;
        float jitterRadius;
        ResolveSupersamplePattern(i, ds, &pattern, &actualSamples, &jitterRadius);
        GetDirectSurfaceLayout(i, ds, &scale, &currentGutter, &sampleWidth, &sampleHeight);

        if (actualSamples <= 1 || sampleWidth <= 0 || sampleHeight <= 0)
            continue;

        size_t texels = (size_t)sampleWidth * (size_t)sampleHeight;
        size_t slots = (size_t)(actualSamples - 1);
        if (slots == 0 || texels > (size_t)-1 / slots)
        {
            c_ssCacheBudgetSkips++;
            continue;
        }

        size_t records = texels * slots;
        if (records > (size_t)-1 / sizeof(supersampleRecord_t))
        {
            c_ssCacheBudgetSkips++;
            continue;
        }

        size_t bytes = records * sizeof(supersampleRecord_t);
        if (bytes > remaining)
        {
            c_ssCacheBudgetSkips++;
            continue;
        }

        supersampleRecord_t *data = calloc(records, sizeof(supersampleRecord_t));
        if (!data)
        {
            c_ssCacheAllocFailures++;
            continue;
        }

        supersampleCaches[i].width = sampleWidth;
        supersampleCaches[i].height = sampleHeight;
        supersampleCaches[i].samples = actualSamples;
        supersampleCaches[i].scale = scale;
        supersampleCaches[i].gutter = currentGutter;
        supersampleCaches[i].jitterRadius = jitterRadius;
        supersampleCaches[i].cullSampleSize = localSurfaces[i].sampleSize;
        supersampleCaches[i].records = records;
        supersampleCaches[i].data = data;

        remaining -= bytes;
        c_ssCacheSurfacesAllocated++;
        c_ssCacheRecordsAllocated += (long long)records;
        c_ssCacheBytesAllocated += (long long)bytes;
    }

    qprintf("Supersample geometry cache: surfaces=%lld records=%lld bytes=%.1f MiB (budget %.0f MiB, skipped=%lld allocFailed=%lld)\n",
            c_ssCacheSurfacesAllocated, c_ssCacheRecordsAllocated,
            (double)c_ssCacheBytesAllocated / (1024.0 * 1024.0),
            (double)SUPERSAMPLE_CACHE_BUDGET_BYTES / (1024.0 * 1024.0),
            c_ssCacheBudgetSkips, c_ssCacheAllocFailures);
}

/*
Fill one surface's supersample geometry records after the center cache has
been built. This mirrors TraceLights' manual non-center branch exactly,
including its qtrue cull. No unreachableMask is consulted for ss > 0.
*/
static void FillSupersampleGeometryCache(int surfIdx, dsurface_t *ds)
{
    if (!supersampleCaches)
        return;

    supersampleCache_t *cache = &supersampleCaches[surfIdx];
    if (!cache->data)
        return;

    const float (*pattern)[2];
    int actualSamples, scale, currentGutter, sampleWidth, sampleHeight;
    float jitterRadius;
    ResolveSupersamplePattern(surfIdx, ds, &pattern, &actualSamples, &jitterRadius);
    GetDirectSurfaceLayout(surfIdx, ds, &scale, &currentGutter, &sampleWidth, &sampleHeight);

    size_t expectedRecords = 0;
    if (actualSamples > 1)
        expectedRecords = (size_t)sampleWidth * (size_t)sampleHeight * (size_t)(actualSamples - 1);

    if (cache->width != sampleWidth || cache->height != sampleHeight ||
        cache->samples != actualSamples || cache->scale != scale ||
        cache->gutter != currentGutter ||
        cache->jitterRadius != jitterRadius ||
        cache->cullSampleSize != localSurfaces[surfIdx].sampleSize ||
        cache->records != expectedRecords)
    {
        _printf("WARNING: Supersample cache metadata mismatch on surface %d; using inline supersamples.\n", surfIdx);
        c_ssCacheMetadataWarnings++;
        free(cache->data);
        cache->data = NULL;
        cache->records = 0;
        return;
    }

    mesh_t *mesh = localSurfaces[surfIdx].patchMesh;
    vec3_t lightmapOrigin, lightmapVecs[2], normal;

    int use_upscale = localSurfaces[surfIdx].upscale > 1;
    int isDilated = use_upscale || (ds->surfaceType == MST_TRIANGLE_SOUP);

    if (ds->surfaceType != MST_PATCH)
    {
        VectorCopy(ds->lightmapVecs[2], normal);
        VectorCopy(ds->lightmapOrigin, lightmapOrigin);

        if (ds->surfaceType == MST_PLANAR)
        {
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[0], lightmapOrigin);
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[1], lightmapOrigin);
        }

        if (!isDilated)
        {
            VectorCopy(ds->lightmapVecs[0], lightmapVecs[0]);
            VectorCopy(ds->lightmapVecs[1], lightmapVecs[1]);
        }
        else
        {
            if (use_upscale)
            {
                float invScale = 1.0f / (float)cache->scale;
                VectorScale(ds->lightmapVecs[0], invScale, lightmapVecs[0]);
                VectorScale(ds->lightmapVecs[1], invScale, lightmapVecs[1]);
            }
            else
            {
                VectorCopy(ds->lightmapVecs[0], lightmapVecs[0]);
                VectorCopy(ds->lightmapVecs[1], lightmapVecs[1]);
            }
        }
    }

    for (int x = 0; x < cache->width; x++)
    {
        for (int y = 0; y < cache->height; y++)
        {
            int py = ds->lightmapOffset[0][1] * cache->scale + y - cache->gutter;
            int px = ds->lightmapOffset[0][0] * cache->scale + x - cache->gutter;

            if (px < 0 || px >= LIGHTMAP_WIDTH * cache->scale || py < 0 || py >= LIGHTMAP_HEIGHT * cache->scale)
                continue;

            size_t texelIdx = (size_t)x * (size_t)cache->height + (size_t)y;

            for (int ss = 1; ss < cache->samples; ss++)
            {
                size_t recordIndex = texelIdx * (size_t)(cache->samples - 1) + (size_t)(ss - 1);
                supersampleRecord_t *record = &cache->data[recordIndex];
                vec3_t origin;

                if (EvaluateManualSupersample(ds, mesh, surfIdx, x, y, ss,
                                              actualSamples, pattern,
                                              jitterRadius, cache->scale,
                                              cache->gutter, lightmapOrigin,
                                              lightmapVecs, origin, normal))
                {
                    VectorCopy(origin, record->origin);
                    VectorCopy(normal, record->normal);
                    record->valid = 1;
                }
            }
        }
    }
}

void PrecacheTexelGeometryThread(int i)
{
    int x, y, k;
    dsurface_t *ds;
    vec3_t lightmapOrigin, lightmapVecs[3];
    ds = &drawSurfaces[i];
    int surfWeight = ds->numVerts;
    if (ds->lightmapNum[0] >= 0) {
        surfWeight += ds->lightmapWidth * ds->lightmapHeight;
    }

    if (ds->lightmapNum[0] < 0) {
        ThreadCompletedWeighted(surfWeight);
        return;
    }

    int currentGutter = upscale ? (GUTTER * 2) : GUTTER;
    int scale = upscale ? 2 : 1;

    int sampleWidth = ds->lightmapWidth * scale + currentGutter * 2;
    int sampleHeight = ds->lightmapHeight * scale + currentGutter * 2;

    if (ds->surfaceType != MST_PATCH)
    {
        VectorCopy(ds->lightmapVecs[2], lightmapVecs[2]);
        VectorCopy(ds->lightmapOrigin, lightmapOrigin);
        if (ds->surfaceType == MST_PLANAR)
        {
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[0], lightmapOrigin);
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[1], lightmapOrigin);
        }
        VectorCopy(ds->lightmapVecs[0], lightmapVecs[0]);
        VectorCopy(ds->lightmapVecs[1], lightmapVecs[1]);
    }

    for (x = 0; x < sampleWidth; x++)
    {
        for (y = 0; y < sampleHeight; y++)
        {
            int py = ds->lightmapOffset[0][1] * scale + y - currentGutter;
            int px = ds->lightmapOffset[0][0] * scale + x - currentGutter;

            if (px < 0 || px >= LIGHTMAP_WIDTH * scale || py < 0 || py >= LIGHTMAP_HEIGHT * scale)
                continue;

            int idx = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT * scale + py) * LIGHTMAP_WIDTH * scale + px;

            float step = 1.0f / (float)scale;
            float u = ((float)(x - currentGutter) + 0.5f) * step;
            float v = ((float)(y - currentGutter) + 0.5f) * step;
            
            vec3_t origin, normal, centroid;
            qboolean hit = qtrue;
            float st[2];
            mesh_t *mesh = localSurfaces[i].patchMesh;
            
            st[0] = (float)ds->lightmapOffset[0][0] + u;
            st[1] = (float)ds->lightmapOffset[0][1] + v;

            if (ds->surfaceType == MST_TRIANGLE_SOUP)
            {
                if (!TriSoupSamplePoint(ds, st, origin, normal, centroid))
                    hit = qfalse;
            }
            else if (ds->surfaceType == MST_PATCH)
            {
                if (!mesh) {
                    hit = qfalse;
                } else {
                    if (!PatchSamplePoint(mesh, st, origin, normal, centroid))
                        hit = qfalse;
                }
            }
            else
            {
                for (k = 0; k < 3; k++)
                {
                    origin[k] = lightmapOrigin[k] + u * lightmapVecs[0][k] + v * lightmapVecs[1][k];
                    normal[k] = lightmapVecs[2][k];
                }
                
                // Validate if this texel actually falls inside the planar polygon
                if (!PlanarSamplePointInside(ds, st, centroid))
                    hit = qfalse;
            }

            if (hit)
            {
                float texelSize = localSurfaces[i].sampleSize;
                if (texelSize < 1.0f) texelSize = (float)game->defaultSampleSize;
                texelSize /= scale;
                
                float margin = texelSize * 1.5f;
                if (BoxInSolid(origin, margin, qfalse)) {
                    hit = qfalse; // Cull deeply buried texel
                }
            }

            if (hit)
            {
                vec3_t toCentroid;
                vec3_t nudgeOffset;
                VectorClear(nudgeOffset);

                VectorSubtract(centroid, origin, toCentroid);
                float dist = VectorLength(toCentroid);
                if (dist > 0.001f) {
                    VectorScale(toCentroid, 1.0f / dist, toCentroid);
                    float nudgeDist = SAMPLE_NUDGE;
                    if (nudgeDist > dist * 0.5f) {
                        nudgeDist = dist * 0.5f;
                    }
                    VectorScale(toCentroid, nudgeDist, nudgeOffset);
                }

                for (k = 0; k < 3; k++)
                {
                    texelOrigins[idx][k] = origin[k] + normal[k] * SAMPLE_NUDGE + nudgeOffset[k] + localSurfaces[i].entityOrigin[k];
                    texelNormals[idx][k] = normal[k];
                }
            }
            else
            {
                for (k = 0; k < 3; k++)
                {
                    texelOrigins[idx][k] = 0.0f;
                    texelNormals[idx][k] = 0.0f;
                }
            }

            if (texelSurfaceDebug[idx] != -1 && texelSurfaceDebug[idx] != i)
            {
                _printf("WARNING: Texel overlap! Surface %d overwriting %d at px=%d py=%d (lmNum=%d)\n",
                        i, texelSurfaceDebug[idx], px, py, ds->lightmapNum[0]);
            }
            texelSurfaceDebug[idx] = i;
        }
    }

    FillSupersampleGeometryCache(i, ds);

    ThreadCompletedWeighted(surfWeight);
}

void PrecacheTexelGeometry(void)
{
    int i;
    numTotalLuxels = 0;
    
    for (i = 0; i < numDrawSurfaces; i++) {
        int weight = drawSurfaces[i].numVerts;
        if (drawSurfaces[i].lightmapNum[0] >= 0)
            weight += drawSurfaces[i].lightmapWidth * drawSurfaces[i].lightmapHeight;
        numTotalLuxels += weight;
    }

    AllocateSupersampleGeometryCache();

    _printf("--- PrecacheTexelGeometry ---\n");
    RunThreadsOnWeighted(numDrawSurfaces, numTotalLuxels, qtrue, PrecacheTexelGeometryThread);
    _printf("\n");
}

/*
================
TicketConsumeTickets

Ticket wavefront (Phase 3b, Stage 3): consume a flushed batch of tickets in
order — finish each ticket, fold the per-group sub-state into the caller's
per-texel accumulators on group boundaries, and classify the counters.

Group state machine: chunk = one texel, so groups are delimited by ssIdx
(Phase 3b-widening must extend detection to texelIdx changes). The caller
guarantees no empty groups in the stream (empty groups fold inline in the
generation stage).

PARITY NOTES (see plan §6 Phase 3 audit corrections):
- The per-group subDir initializes to the sample NORMAL, not zeros
  (LightingAtSample does VectorCopy(normal, dir)) — replicating that here
  with the group's first ticket's normal.
- The fold belongs to the PREVIOUS group: curGroupNormal is tracked per
  group and updated on group change.
- Failed finishes count blocked/rejected and NOTHING ELSE (no override,
  no accumulate — the old code is guarded by the success return).
- The noDeluxeInfluence override applies to lights only, never the sun,
  and only when the deluxe accumulators exist.
- The sun's cont.angle is set here from the ticket (replicating the old
  SunToPlane post-finish set); TicketFinish_Sun deliberately does not set
  it (TraceGrid relies on that).
================
*/
static void TicketConsumeTickets(lightTicket_t *tickets, int n,
                                 vec3_t accumColor, vec3_t accumDir,
                                 vec3_t accumEnergy, vec3_t accumNormal,
                                 qboolean deluxe, float deluxeMinAngle,
                                 texelConsumeCtx_t *ctx)
{
    contribution_t cont;
    vec3_t subColor, subDir, subEnergy;
    vec3_t curGroupNormal;
    qboolean haveGroup = qfalse;
    int groupSS = 0;
    int groupTexel = 0;
    int i;
    long long contributed = 0, blocked = 0, rejected = 0;

    for (i = 0; i < n; i++)
    {
        lightTicket_t *t = &tickets[i];
        qboolean ok;

        // Phase 9: a flush may span texels — a group changes when EITHER
        // id differs (texelIdx is unique per texel, ssIdx resets per texel).
        if (!haveGroup || t->ssIdx != groupSS || t->texelIdx != groupTexel)
        {
            // fold the previous group's sub-state, then start a new group
            if (haveGroup)
            {
                if (ctx)
                {
                    if (deluxe)
                    {
                        VectorAdd(ctx->accumColor[groupTexel], subColor, ctx->accumColor[groupTexel]);
                        VectorAdd(ctx->accumDir[groupTexel], subDir, ctx->accumDir[groupTexel]);
                        VectorAdd(ctx->accumEnergy[groupTexel], subEnergy, ctx->accumEnergy[groupTexel]);
                        VectorAdd(ctx->accumNormal[groupTexel], curGroupNormal, ctx->accumNormal[groupTexel]);
                    }
                    else
                    {
                        VectorAdd(ctx->accumColor[groupTexel], subColor, ctx->accumColor[groupTexel]);
                    }
                }
                else if (deluxe)
                {
                    VectorAdd(accumColor, subColor, accumColor);
                    VectorAdd(accumDir, subDir, accumDir);
                    VectorAdd(accumEnergy, subEnergy, accumEnergy);
                    VectorAdd(accumNormal, curGroupNormal, accumNormal);
                }
                else
                {
                    VectorAdd(accumColor, subColor, accumColor);
                }

                // Phase 9: the folded group's texel may now be complete
                if (ctx)
                {
                    if (ctx->pending[groupTexel] > 0)
                        ctx->pending[groupTexel]--;
                    if (ctx->pending[groupTexel] == 0 && ctx->closed[groupTexel])
                        FoldTexelAveraging(ctx, groupTexel);
                }
            }

            // sub-state init exactly as LightingAtSample does it
            if (deluxe)
            {
                VectorClear(subColor);
                VectorCopy(t->normal, subDir);      // subDir starts as the sample normal!
                VectorClear(subEnergy);
            }
            else
            {
                VectorClear(subColor);
            }
            VectorCopy(t->normal, curGroupNormal);
            groupSS = t->ssIdx;
            groupTexel = t->texelIdx;
            haveGroup = qtrue;
        }

        if (t->light == NULL)
        {
            // sun ticket
            ok = TicketFinish_Sun(t, &cont);
            if (ok)
            {
                cont.angle = t->angle;
            }
        }
        else
        {
            ok = TicketFinish_Light(t, t->origin, t->normal, &cont);
        }

        if (ok)
        {
            contributed++;

            if (t->light != NULL && game->deluxeMap && t->light->noDeluxeInfluence && deluxe)
            {
                VectorCopy(subDir, cont.dir);
                cont.isGlow = qfalse;
            }

            AccumulateContribution(subColor, deluxe ? subDir : NULL, deluxe ? subEnergy : NULL,
                                   &cont, curGroupNormal, deluxeMinAngle);
        }
        else
        {
            if (t->trace.passSolid)
            {
                blocked++;
            }
            else
            {
                rejected++;
            }
        }
    }

    #pragma omp atomic
    c_ticketsContributed += contributed;
    #pragma omp atomic
    c_ticketsBlocked += blocked;
    #pragma omp atomic
    c_ticketsRejected += rejected;

    // fold the final group
    if (haveGroup)
    {
        if (ctx)
        {
            if (deluxe)
            {
                VectorAdd(ctx->accumColor[groupTexel], subColor, ctx->accumColor[groupTexel]);
                VectorAdd(ctx->accumDir[groupTexel], subDir, ctx->accumDir[groupTexel]);
                VectorAdd(ctx->accumEnergy[groupTexel], subEnergy, ctx->accumEnergy[groupTexel]);
                VectorAdd(ctx->accumNormal[groupTexel], curGroupNormal, ctx->accumNormal[groupTexel]);
            }
            else
            {
                VectorAdd(ctx->accumColor[groupTexel], subColor, ctx->accumColor[groupTexel]);
            }

            if (ctx->pending[groupTexel] > 0)
                ctx->pending[groupTexel]--;
            if (ctx->pending[groupTexel] == 0 && ctx->closed[groupTexel])
                FoldTexelAveraging(ctx, groupTexel);
        }
        else if (deluxe)
        {
            VectorAdd(accumColor, subColor, accumColor);
            VectorAdd(accumDir, subDir, accumDir);
            VectorAdd(accumEnergy, subEnergy, accumEnergy);
            VectorAdd(accumNormal, curGroupNormal, accumNormal);
        }
        else
        {
            VectorAdd(accumColor, subColor, accumColor);
        }
    }
}

/*
=============
TraceLights
=============
*/
void TraceLights(int num)
{
    int i, j, k;
    int realSurfIndex;
    dsurface_t *ds;
    light_t *light;
    float d;
    vec3_t v;
    double base[3];
    vec3_t origin, normal;
    traceWork_t *tw;
    lightTicketBatch_t batch;   // Ticket wavefront (Phase 3b)
    byte **occluded = NULL;
    byte *occluded_data = NULL;
    vec3_t **color = NULL;
    vec3_t *color_data = NULL;
    mesh_t *mesh = NULL;
    int sampleWidth, sampleHeight;
    int extW, extH;
    vec3_t lightmapOrigin, lightmapVecs[2];
    int surfWeight;
    light_t **localLights;
    int numLocalLights = 0;

    tw = Q_Alloc(sizeof(traceWork_t));
    if (!tw)
        Error("Failed to allocate TraceLights memory (traceWork_t)");
    memset(tw, 0, sizeof(traceWork_t));
    tw->ignoreSurface = -1;

    realSurfIndex = surfaceWorkOrder[num];
    ds = &drawSurfaces[realSurfIndex];
    shaderInfo_t *si = localSurfaces[realSurfIndex].si; // cached base shader

    surfWeight = (ds->lightmapNum[0] >= 0) ? (ds->lightmapWidth * ds->lightmapHeight) : 1;

    // Compiler-generated collision helper surfaces have no render/lightmap
    // role. The visible trisoup or original surface is already in the scene.
    if (si && (si->contents & CONTENTS_TRISOUP))
    {
        free(tw);
        ThreadCompletedWeighted(surfWeight);
        return;
    }

    // Build local light list for this surface
    localLights = Q_Alloc(numLights * sizeof(light_t *));
    numLocalLights = 0;

    // Pass 1: Lights that are processed first
    for (light = lights; light; light = light->next)
    {
        // If deluxeSort is ENABLED: Process standard lights first, no-influence lights LATER
        // If deluxeSort is DISABLED: Process no-influence lights first (Legacy/Anchor behavior)
        if (deluxeSort)
        {
            if (light->noDeluxeInfluence) continue;
        }
        else
        {
            if (!light->noDeluxeInfluence) continue;
        }

        // 1. Distance check
        VectorSubtract(light->origin, localSurfaces[realSurfIndex].origin, v);
        d = VectorLength(v);
        if (d > light->reach + localSurfaces[realSurfIndex].radius)
        {
            continue;
        }

        // 2. Normal check (terminator)
        if (ds->surfaceType == MST_PLANAR || ds->surfaceType == MST_TRIANGLE_SOUP)
        {
            // If we have a constant or average normal, we can cull
            // For now, let's use the surface normal for MST_PLANAR
            if (ds->surfaceType == MST_PLANAR)
            {
                if (light->type == emit_area)
                {
                    // Area lights always use standard lambertian falloff.
                }
                else if (d > 0.001f)
                {
                    VectorSubtract(light->origin, localSurfaces[realSurfIndex].origin, v);
                    VectorScale(v, 1.0f / d, v); // Safely normalize using precomputed distance

                    // Unified culling: use the light's resolved bias on the "best possible" dot
                    // product for this surface
                    float bestDot = DotProduct(v, ds->lightmapVecs[2]) + (localSurfaces[realSurfIndex].radius / d);
                    if (CalculateSpecificFalloff(bestDot, game->shadingModel, LightShadingBias(light)) <= 0)
                    {
                        continue;
                    }
                }
            }
        }

        localLights[numLocalLights++] = light;
    }

    // Pass 2: Lights that are processed last
    for (light = lights; light; light = light->next)
    {
        // If deluxeSort is ENABLED: Process no-influence lights now
        // If deluxeSort is DISABLED: Process standard lights now
        if (deluxeSort)
        {
            if (!light->noDeluxeInfluence) continue;
        }
        else
        {
            if (light->noDeluxeInfluence) continue;
        }

        // 1. Distance check
        VectorSubtract(light->origin, localSurfaces[realSurfIndex].origin, v);
        d = VectorLength(v);
        if (d > light->reach + localSurfaces[realSurfIndex].radius)
        {
            continue;
        }

        // 2. Normal check (terminator)
        if (ds->surfaceType == MST_PLANAR || ds->surfaceType == MST_TRIANGLE_SOUP)
        {
            // If we have a constant or average normal, we can cull
            // For now, let's use the surface normal for MST_PLANAR
            if (ds->surfaceType == MST_PLANAR)
            {
                if (light->type == emit_area)
                {
                    // Area lights always use standard lambertian falloff.
                }
                else if (d > 0.001f)
                {
                    VectorSubtract(light->origin, localSurfaces[realSurfIndex].origin, v);
                    VectorScale(v, 1.0f / d, v); // Safely normalize using precomputed distance

                    // Unified culling: use the light's resolved bias on the "best possible" dot
                    // product for this surface
                    float bestDot = DotProduct(v, ds->lightmapVecs[2]) + (localSurfaces[realSurfIndex].radius / d);
                    if (CalculateSpecificFalloff(bestDot, game->shadingModel, LightShadingBias(light)) <= 0)
                    {
                        continue;
                    }
                }
            }
        }

        localLights[numLocalLights++] = light;
    }

    // vertex-lit triangle model if no lightmap allocated
    if (ds->surfaceType == MST_TRIANGLE_SOUP && ds->lightmapNum[0] == -1)
    {
        tw->ignoreSurface = TraceSelfIndex(realSurfIndex);
        VertexLighting(ds, !si->noVertexShadows, si->forceSunLight, 1.0, localLights, numLocalLights, tw);
        free(localLights);
        free(tw);
        ThreadCompletedWeighted(surfWeight);
        return;
    }

    if (ds->lightmapNum[0] == -1)
    {
        free(localLights);
        free(tw);
        ThreadCompletedWeighted(surfWeight);
        return; // doesn't need lighting at all
    }

    if (!novertexlighting && !nodirect)
    {
        // calculate the vertex lighting for gouraud shade mode
        tw->ignoreSurface = TraceSelfIndex(realSurfIndex);
        VertexLighting(ds, si->vertexShadows, si->forceSunLight, si->vertexScale,
                       localLights, numLocalLights, tw);
    }

    if (ds->lightmapNum[0] < 0)
    {
        free(localLights);
        free(tw);
        ThreadCompletedWeighted(surfWeight);
        return; // doesn't need lightmap lighting
    }

    int use_upscale = localSurfaces[realSurfIndex].upscale > 1;
    int isDilated = use_upscale || (ds->surfaceType == MST_TRIANGLE_SOUP);

    tw->patchshadows = patchshadows;
    tw->forceFrontOnly = qtrue;

    int scale, currentGutter;
    GetDirectSurfaceLayout(realSurfIndex, ds, &scale, &currentGutter,
                           &sampleWidth, &sampleHeight);

    if (ds->surfaceType == MST_PATCH)
    {
        mesh = localSurfaces[realSurfIndex].patchMesh;
    }
    else
    {
        VectorCopy(ds->lightmapVecs[2], normal);
        VectorCopy(ds->lightmapOrigin, lightmapOrigin);

        if (ds->surfaceType == MST_PLANAR)
        {
            // Shift origin from center to the top-left edge to unify math with Patches/TriSoup
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[0], lightmapOrigin);
            VectorMA(lightmapOrigin, -0.5f, ds->lightmapVecs[1], lightmapOrigin);
        }

        if (!isDilated)
        {
            VectorCopy(ds->lightmapVecs[0], lightmapVecs[0]);
            VectorCopy(ds->lightmapVecs[1], lightmapVecs[1]);
        }
        else
        {
            // sample at a closer spacing for antialiasing
            if (use_upscale)
            {
                float invScale = 1.0f / (float)scale;
                VectorScale(ds->lightmapVecs[0], invScale, lightmapVecs[0]);
                VectorScale(ds->lightmapVecs[1], invScale, lightmapVecs[1]);
            }
            else
            {
                VectorCopy(ds->lightmapVecs[0], lightmapVecs[0]);
                VectorCopy(ds->lightmapVecs[1], lightmapVecs[1]);
            }
        }
    }

    extW = sampleWidth;
    extH = sampleHeight;

    occluded = Q_Alloc(extW * sizeof(byte *));
    occluded_data = Q_Alloc(extW * extH * sizeof(byte));
    color = Q_Alloc(extW * sizeof(vec3_t *));
    color_data = Q_Alloc(extW * extH * sizeof(vec3_t));
    byte *sampleHit_data = Q_Alloc(extW * extH * sizeof(byte));
    byte **sampleHit = Q_Alloc(extW * sizeof(byte *));

    // Deluxe arrays (direction + energy per texel)
    vec3_t *deluxe_data = NULL;
    vec3_t **deluxe = NULL;
    vec3_t *lmenergy_data = NULL;
    vec3_t **lmenergy = NULL;
    vec3_t *normalArray_data = NULL;
    vec3_t **normalArray = NULL;
    if (deluxeFloats)
    {
        deluxe_data = Q_Alloc(extW * extH * sizeof(vec3_t));
        deluxe = Q_Alloc(extW * sizeof(vec3_t *));
        lmenergy_data = Q_Alloc(extW * extH * sizeof(vec3_t));
        lmenergy = Q_Alloc(extW * sizeof(vec3_t *));
        normalArray_data = Q_Alloc(extW * extH * sizeof(vec3_t));
        normalArray = Q_Alloc(extW * sizeof(vec3_t *));
    }

    // Ticket wavefront (Phase 9, chunk widening): per-texel accumulator
    // SLOT tables — the consume folds into slots routed by texelIdx since
    // flushes now span texels. Zeroed once here; each slot is used by
    // exactly one texel (replaces the per-texel VectorClear block).
    vec3_t *accumColor_data = Q_Alloc(extW * extH * sizeof(vec3_t));
    byte *texPending = Q_Alloc(extW * extH * sizeof(byte));
    byte *texClosed = Q_Alloc(extW * extH * sizeof(byte));
    byte *texFolded = Q_Alloc(extW * extH * sizeof(byte));
    byte *texHitCount = Q_Alloc(extW * extH * sizeof(byte));
    vec3_t *accumDir_data = NULL, *accumEnergy_data = NULL, *accumNormal_data = NULL;
    if (deluxeFloats)
    {
        accumDir_data = Q_Alloc(extW * extH * sizeof(vec3_t));
        accumEnergy_data = Q_Alloc(extW * extH * sizeof(vec3_t));
        accumNormal_data = Q_Alloc(extW * extH * sizeof(vec3_t));
    }

    texelConsumeCtx_t tctx;
    memset(&tctx, 0, sizeof(tctx));
    tctx.accumColor = accumColor_data;
    tctx.accumDir = accumDir_data;
    tctx.accumEnergy = accumEnergy_data;
    tctx.accumNormal = accumNormal_data;
    tctx.pending = texPending;
    tctx.closed = texClosed;
    tctx.folded = texFolded;
    tctx.hitCount = texHitCount;
    tctx.sampleHit = sampleHit;
    tctx.occluded = occluded;
    tctx.color = color;
    tctx.deluxe = deluxe;
    tctx.lmenergy = lmenergy;
    tctx.normalArray = normalArray;
    tctx.deluxeMode = (deluxe != NULL);
    tctx.extH = extH;

    if (!occluded || !occluded_data || !color || !color_data || !sampleHit || !sampleHit_data ||
        !accumColor_data || !texPending || !texClosed || !texFolded || !texHitCount ||
        (deluxeFloats && (!accumDir_data || !accumEnergy_data || !accumNormal_data)))
    {
        _printf("WARNING: Failed to allocate TraceLights memory for surface %d (%dx%d)\n", realSurfIndex, extW, extH);
        if (occluded)
            free(occluded);
        if (occluded_data)
            free(occluded_data);
        if (color)
            free(color);
        if (color_data)
            free(color_data);
        if (sampleHit)
            free(sampleHit);
        if (sampleHit_data)
            free(sampleHit_data);
        if (accumColor_data)
            free(accumColor_data);
        if (accumDir_data)
            free(accumDir_data);
        if (accumEnergy_data)
            free(accumEnergy_data);
        if (accumNormal_data)
            free(accumNormal_data);
        if (texPending)
            free(texPending);
        if (texClosed)
            free(texClosed);
        if (texFolded)
            free(texFolded);
        if (texHitCount)
            free(texHitCount);
        free(localLights);
        free(tw);
        
        ThreadCompletedWeighted(surfWeight);
        return;
    }

    memset(color_data, 0, extW * extH * sizeof(vec3_t));
    memset(sampleHit_data, 0, extW * extH * sizeof(byte));
    // Phase 9: the slot tables must be zeroed too (Q_Alloc does not zero;
    // the per-texel VectorClear block they replace relied on this).
    memset(accumColor_data, 0, extW * extH * sizeof(vec3_t));
    memset(texPending, 0, extW * extH * sizeof(byte));
    memset(texClosed, 0, extW * extH * sizeof(byte));
    memset(texFolded, 0, extW * extH * sizeof(byte));
    memset(texHitCount, 0, extW * extH * sizeof(byte));
    if (deluxe_data)
    {
        memset(deluxe_data, 0, extW * extH * sizeof(vec3_t));
        memset(lmenergy_data, 0, extW * extH * sizeof(vec3_t));
        memset(normalArray_data, 0, extW * extH * sizeof(vec3_t));
        memset(accumDir_data, 0, extW * extH * sizeof(vec3_t));
        memset(accumEnergy_data, 0, extW * extH * sizeof(vec3_t));
        memset(accumNormal_data, 0, extW * extH * sizeof(vec3_t));
    }

    for (i = 0; i < extW; i++)
    {
        occluded[i] = occluded_data + i * extH;
        color[i] = color_data + i * extH;
        sampleHit[i] = sampleHit_data + i * extH;
        if (deluxe)
        {
            deluxe[i] = deluxe_data + i * extH;
            lmenergy[i] = lmenergy_data + i * extH;
            normalArray[i] = normalArray_data + i * extH;
        }
    }

    // Resolve per-surface supersampling and pattern selection
    const float (*pattern)[2];
    int actualSamples;
    float jitterRadius;
    ResolveSupersamplePattern(realSurfIndex, ds, &pattern, &actualSamples,
                              &jitterRadius);

    // Phase 11: validate the optional per-surface supersample cache.
    supersampleCache_t *ssCache = NULL;
    qboolean useSSCache = qfalse;
    size_t ssExpectedRecords = 0;
    if (supersampleCaches)
    {
        ssCache = &supersampleCaches[realSurfIndex];
        if (actualSamples > 1)
        {
            ssExpectedRecords = (size_t)extW * (size_t)extH *
                                (size_t)(actualSamples - 1);
        }

        useSSCache = ssCache->data && ssCache->width == extW &&
                     ssCache->height == extH &&
                     ssCache->samples == actualSamples &&
                     ssCache->scale == scale &&
                     ssCache->gutter == currentGutter &&
                     ssCache->jitterRadius == jitterRadius &&
                     ssCache->cullSampleSize == localSurfaces[realSurfIndex].sampleSize &&
                     ssCache->records == ssExpectedRecords;
    }

    // Ticket wavefront (Phase 3b): per-surface batch. Capacity is
    // TICKET_BATCH, grown to fit one whole group (sun + all local lights)
    // when needed, so a group is never split across flushes.
    {
        int batchCapacity = TICKET_BATCH;
        if (batchCapacity < numLocalLights + 1)
        {
            batchCapacity = numLocalLights + 1;
            #pragma omp atomic
            c_groupOverflowGrow++;
        }
        TicketBatch_Init(&batch, batchCapacity);
    }

    vec3_t ctxUnusedArg = {0, 0, 0}; // Phase 9: unused when the ctx carries the slot tables

    // determine which samples are occluded
    memset(occluded_data, 0, extW * extH * sizeof(byte));
    for (i = 0; i < sampleWidth; i++)
    {
        for (j = 0; j < sampleHeight; j++)
        {
            // Ticket wavefront (Phase 9, chunk widening): the per-texel
            // accumulators moved into the slot tables (routed by texelIdx —
            // a flush may now span texels). Slots are zeroed once at
            // surface alloc; each slot is used by exactly one texel.
            // The strand guard is retired: a non-empty batch at texel
            // start is NORMAL now (see the Phase 9 spec).
            int texelIdx = i * extH + j;
            int ss, k;

            // Map current sample to global lightmap index for PrecacheTexelGeometry lookup
            int py = ds->lightmapOffset[0][1] * scale + j - currentGutter;
            int px = ds->lightmapOffset[0][0] * scale + i - currentGutter;

            if (px < 0 || px >= LIGHTMAP_WIDTH * scale || py < 0 || py >= LIGHTMAP_HEIGHT * scale)
            {
                sampleHit[i][j] = qfalse;
                occluded[i][j] = qtrue;
                continue;
            }

            int p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT * scale + py) * LIGHTMAP_WIDTH * scale + px;

            for (ss = 0; ss < actualSamples; ss++)
            {
                int global_scale = upscale ? 2 : 1;
                if (ss == 0 && scale == global_scale)
                {
                    int native_px = px / scale;
                    int native_py = py / scale;
                    int native_p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + native_py) * LIGHTMAP_WIDTH + native_px;

                    if (unreachableMask && BITMAP_TEST(unreachableMask, native_p))
                        continue;

                    if (texelNormals[p][0] == 0.0f && texelNormals[p][1] == 0.0f && texelNormals[p][2] == 0.0f)
                        continue;

                    for (k = 0; k < 3; k++)
                    {
                        base[k] = texelOrigins[p][k];
                        normal[k] = texelNormals[p][k];
                        origin[k] = (float)base[k];
                    }
                }
                else
                {
                    int native_px = px / scale;
                    int native_py = py / scale;
                    int native_p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + native_py) * LIGHTMAP_WIDTH + native_px;

                    if (ss == 0 && unreachableMask && BITMAP_TEST(unreachableMask, native_p))
                        continue;

                    if (ss > 0 && useSSCache)
                    {
                        size_t recordIndex = (size_t)texelIdx * (size_t)(actualSamples - 1) +
                                             (size_t)(ss - 1);
                        if (recordIndex >= ssCache->records)
                        {
                            #pragma omp atomic
                            c_ssCacheMetadataWarnings++;
                            #pragma omp atomic
                            c_ssCacheFallbacks++;

                            if (!EvaluateManualSupersample(ds, mesh, realSurfIndex, i, j, ss,
                                                           actualSamples, pattern, jitterRadius,
                                                           scale, currentGutter, lightmapOrigin,
                                                           lightmapVecs, origin, normal))
                                continue;
                        }
                        else
                        {
                            supersampleRecord_t *record = &ssCache->data[recordIndex];
                            if (!record->valid)
                            {
                                #pragma omp atomic
                                c_ssCacheInvalid++;
                                continue;
                            }

                            VectorCopy(record->origin, origin);
                            VectorCopy(record->normal, normal);

                            #pragma omp atomic
                            c_ssCacheHits++;
                        }
                    }
                    else
                    {
                        if (ss > 0)
                        {
                            #pragma omp atomic
                            c_ssCacheFallbacks++;
                        }

                        if (!EvaluateManualSupersample(ds, mesh, realSurfIndex, i, j, ss,
                                                       actualSamples, pattern, jitterRadius,
                                                       scale, currentGutter, lightmapOrigin,
                                                       lightmapVecs, origin, normal))
                            continue;
                    }

                    if (ss == 0)
                    {
                        // Manual center path: preserve the exact double-to-float
                        // conversion from the original inline branch.
                        for (k = 0; k < 3; k++)
                        {
                            base[k] = (double)origin[k];
                            origin[k] = (float)base[k];
                        }
                    }
                }

                // Ticket wavefront (Phase 3b): one group per supersample.
                // Stage 1 generate (below), Stage 2 flush (trace), Stage 3
                // consume+fold (TicketConsumeTickets). The old immediate
                // LightingAtSample call block is fully replaced; the fold
                // below replicates today's exact VectorAdds.
                tw->ignoreSurface = TraceSelfIndex(realSurfIndex);
                #pragma omp atomic
                c_ticketGroups++;

                {
                    int before = batch.count;

                    if (!nodirect)
                    {
                        // Reserve: a group is at most sun + all local lights;
                        // flush buffered tickets first if this group would
                        // not fit, so a group is never split (flushes land
                        // on group boundaries only).
                        // Phase 9 FIX (found in gate bisection): `before` must
                        // be RE-captured after the reserve flush — the flush
                        // drains the buffer, so the stale pre-flush value made
                        // `batch.count > before` misclassify the group as
                        // empty (latent in Phase 3, unobservable while the
                        // reserve never fired mid-texel; chunking makes it
                        // routine and it skipped pending++).
                        if (batch.count + (numLocalLights + 1) > batch.capacity)
                        {
                            int n = TicketBatch_FlushTraces(&batch, tw);
                            TicketConsumeTickets(batch.tickets, n,
                                                 ctxUnusedArg, ctxUnusedArg, ctxUnusedArg, ctxUnusedArg,
                                                 deluxe ? qtrue : qfalse, si->deluxeMinAngle, &tctx);
                        }
                        before = batch.count;

                        // sun member — LightingAtSample's guard
                        // (testOcclusion || forceSunLight) is constant-true
                        // at this call site (literals qtrue/qfalse/qtrue at
                        // the old calls); applyColorFilter = qtrue as before.
                        {
                            lightTicket_t t;
                            memset(&t, 0, sizeof(t));
                            if (TicketPrepare_SunPlane(origin, normal, &t, qtrue, tw))
                            {
                                lightTicket_t *slot = TicketBatch_Append(&batch);
                                if (slot)
                                {
                                    t.texelIdx = i * extH + j;
                                    t.ssIdx = ss;
                                    *slot = t;
                                }
                                else
                                {
                                    #pragma omp atomic
                                    c_ticketAppendWarnings++;
                                }
                            }
                        }

                        // local light members, in localLights[] order
                        {
                            int li;
                            for (li = 0; li < numLocalLights; li++)
                            {
                                lightTicket_t t;
                                memset(&t, 0, sizeof(t));
                                if (TicketPrepare_Light(localLights[li], origin, normal, &t))
                                {
                                    lightTicket_t *slot = TicketBatch_Append(&batch);
                                    if (slot)
                                    {
                                        t.texelIdx = i * extH + j;
                                        t.ssIdx = ss;
                                        *slot = t;
                                    }
                                    else
                                    {
                                        #pragma omp atomic
                                        c_ticketAppendWarnings++;
                                    }
                                }
                            }
                        }
                    }

                    if (batch.count > before)
                    {
                        // group has tickets: left buffered; consumed at the
                        // next reserve flush, the next empty group, or the
                        // surface-end flush. Phase 9: count it as pending so
                        // this texel's averaging fold waits for it.
                        texPending[texelIdx]++;
                    }
                    else
                    {
                        // EMPTY group (all culls failed, or nodirect): flush
                        // buffered tickets FIRST (order!), then fold inline
                        // exactly as today — including the zero adds, which
                        // are bit-safe (accumulated color is non-negative).
                        // Phase 9: the folds target this texel's SLOT.
                        if (batch.count > 0)
                        {
                            int n = TicketBatch_FlushTraces(&batch, tw);
                            TicketConsumeTickets(batch.tickets, n,
                                                 ctxUnusedArg, ctxUnusedArg, ctxUnusedArg, ctxUnusedArg,
                                                 deluxe ? qtrue : qfalse, si->deluxeMinAngle, &tctx);
                        }
                        if (!nodirect)
                        {
                            vec3_t zeroVec;
                            VectorClear(zeroVec);
                            if (deluxe)
                            {
                                VectorAdd(tctx.accumColor[texelIdx], zeroVec, tctx.accumColor[texelIdx]);
                                VectorAdd(tctx.accumDir[texelIdx], normal, tctx.accumDir[texelIdx]);      // subDir inits to normal
                                VectorAdd(tctx.accumEnergy[texelIdx], zeroVec, tctx.accumEnergy[texelIdx]);
                                VectorAdd(tctx.accumNormal[texelIdx], normal, tctx.accumNormal[texelIdx]);
                            }
                            else
                            {
                                VectorAdd(tctx.accumColor[texelIdx], zeroVec, tctx.accumColor[texelIdx]);
                            }
                        }
                        else
                        {
                            if (deluxe) VectorAdd(tctx.accumNormal[texelIdx], normal, tctx.accumNormal[texelIdx]);
                        }
                    }
                }

                texHitCount[texelIdx]++;
            }

            // Ticket wavefront (Phase 9): texel closed — its group set is
            // final. If every group was already consumed by reserve/empty
            // flushes inside the loop, fold the averaging NOW; otherwise the
            // consume fires it when the last group drains (audit §9.5.1 —
            // the pending/closed protocol). sampleHit/occluded move into
            // FoldTexelAveraging (they were generation-side facts anyway).
            texClosed[texelIdx] = 1;
            if (texPending[texelIdx] == 0)
                FoldTexelAveraging(&tctx, texelIdx);
        }
    }

    // Ticket wavefront (Phase 9): surface-end flush — drains any groups
    // still buffered (the old per-texel texel-end flush is gone; the
    // chunk is the buffer). Their folds fire the remaining averaging
    // folds. New invariant: batch empty at surface end.
    if (batch.count > 0)
    {
        int n = TicketBatch_FlushTraces(&batch, tw);
        TicketConsumeTickets(batch.tickets, n,
                             ctxUnusedArg, ctxUnusedArg, ctxUnusedArg, ctxUnusedArg,
                             deluxe ? qtrue : qfalse, si->deluxeMinAngle, &tctx);
    }

    if (isDilated && use_upscale)
    {
        // W9 (2026-12-03): fold = average of the block's hit sub-texels
        // instead of the brightest one. The block mapping is exact
        // (baseI = i*scale + gutter covers exactly that output texel's
        // traced sub-samples), hits-only candidates keep the old
        // max-fold's robustness against invalid samples, and a fully
        // lit or fully dark block is unchanged. Visible difference is
        // limited to mask/shadow edge blocks, which now take a
        // coverage-weighted value instead of dilating the lit side by
        // one texel.
        for (i = 0; i < ds->lightmapWidth; i++)
        {
            for (j = 0; j < ds->lightmapHeight; j++)
            {
                float invHits;
                int hits = 0;

                int baseI = i * scale + currentGutter;
                int baseJ = j * scale + currentGutter;

                VectorClear(color[i][j]);
                if (deluxe)
                {
                    VectorClear(deluxe[i][j]);
                    VectorClear(lmenergy[i][j]);
                    VectorClear(normalArray[i][j]);
                }

                for (int sx = 0; sx < scale; sx++)
                {
                    for (int sy = 0; sy < scale; sy++)
                    {
                        int i2 = baseI + sx;
                        int j2 = baseJ + sy;
                        if (!sampleHit[i2][j2])
                        {
                            continue;
                        }
                        hits++;
                        VectorAdd(color[i2][j2], color[i][j], color[i][j]);
                        if (deluxe)
                        {
                            VectorAdd(deluxe[i2][j2], deluxe[i][j], deluxe[i][j]);
                            VectorAdd(lmenergy[i2][j2], lmenergy[i][j], lmenergy[i][j]);
                            VectorAdd(normalArray[i2][j2], normalArray[i][j], normalArray[i][j]);
                        }
                    }
                }

                if (hits > 0)
                {
                    invHits = 1.0f / (float)hits;
                    VectorScale(color[i][j], invHits, color[i][j]);
                    if (deluxe)
                    {
                        VectorScale(lmenergy[i][j], invHits, lmenergy[i][j]);
                        if (VectorNormalize(deluxe[i][j], deluxe[i][j]) == 0)
                        {
                            // all sub-texels unlit: keep the folded group's
                            // normal as the direction, like the consume path
                            VectorCopy(normalArray[i][j], deluxe[i][j]);
                            VectorNormalize(deluxe[i][j], deluxe[i][j]);
                        }
                        if (VectorNormalize(normalArray[i][j], normalArray[i][j]) == 0)
                        {
                            VectorSet(normalArray[i][j], 0.0f, 0.0f, 1.0f);
                        }
                    }
                    sampleHit[i][j] = qtrue;
                }
                else
                {
                    sampleHit[i][j] = qfalse;
                }
            }
        }
    }
    else if (isDilated && !use_upscale)
    {
        for (i = 0; i < ds->lightmapWidth; i++)
        {
            for (j = 0; j < ds->lightmapHeight; j++)
            {
                VectorCopy(color[i + currentGutter][j + currentGutter], color[i][j]);
                sampleHit[i][j] = sampleHit[i + currentGutter][j + currentGutter];
                if (deluxe)
                {
                    VectorCopy(deluxe[i + currentGutter][j + currentGutter], deluxe[i][j]);
                    VectorCopy(lmenergy[i + currentGutter][j + currentGutter], lmenergy[i][j]);
                    VectorCopy(normalArray[i + currentGutter][j + currentGutter], normalArray[i][j]);
                }
            }
        }
    }

    if (lightmapBorder)
    {
        for (i = 0; i < ds->lightmapWidth; i++)
        {
            color[i][0][0] = 255;
            color[i][0][1] = 0;
            color[i][0][2] = 0;
            color[i][ds->lightmapHeight - 1][0] = 255;
            color[i][ds->lightmapHeight - 1][1] = 0;
            color[i][ds->lightmapHeight - 1][2] = 0;
        }
        for (i = 0; i < ds->lightmapHeight; i++)
        {
            color[0][i][0] = 255;
            color[0][i][1] = 0;
            color[0][i][2] = 0;
            color[ds->lightmapWidth - 1][i][0] = 255;
            color[ds->lightmapWidth - 1][i][1] = 0;
            color[ds->lightmapWidth - 1][i][2] = 0;
        }
    }

    // Copy result back to global buffers
    for (i = 0; i < ds->lightmapWidth; i++)
    {
        for (j = 0; j < ds->lightmapHeight; j++)
        {
            k = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + j) *
                    LIGHTMAP_WIDTH +
                ds->lightmapOffset[0][0] + i;

            if (lightFloats)
            {
                if (k >= 0 && k < numLightBytes / 3)
                {
                    lightFloats[k * 3 + 0] += color[i][j][0];
                    lightFloats[k * 3 + 1] += color[i][j][1];
                    lightFloats[k * 3 + 2] += color[i][j][2];

                    if (deluxeFloats)
                    {
                        if (lightSurfaceIndex)
                        {
                            lightSurfaceIndex[k] = realSurfIndex;
                        }

                        // Write direction and energy
                        if (deluxe)
                        {
                            VectorCopy(deluxe[i][j], &deluxeFloats[k * 3]);
                        }
                        if (energyFloats && lmenergy)
                        {
                            VectorCopy(lmenergy[i][j], &energyFloats[k * 3]);
                        }
                        if (normalFloats && normalArray)
                        {
                            VectorCopy(normalArray[i][j], &normalFloats[k * 3]);
                        }
                    }
                }
            }

            if (lightAlphaMask)
            {
                if (k >= 0 && k < numLightBytes / 3)
                {
                    if (sampleHit[i][j])
                    {
                        lightAlphaMask[k] = ds->surfaceType;
                    }
                }
            }

            if (unreachableMask)
            {
                if (k >= 0 && k < numLightBytes / 3)
                {
                    if (!sampleHit[i][j])
                    {
                        #pragma omp atomic
                        unreachableMask[k >> 3] |= (1 << (k & 7));
                    }
                    else
                    {
                        #pragma omp atomic
                        unreachableMask[k >> 3] &= ~(1 << (k & 7));
                    }
                }
            }
        }
    }

    free(sampleHit);
    free(sampleHit_data);
    free(tw);
    free(occluded);
    free(occluded_data);
    free(color);
    free(color_data);
    if (deluxe) free(deluxe);
    if (deluxe_data) free(deluxe_data);
    if (lmenergy) free(lmenergy);
    if (lmenergy_data) free(lmenergy_data);
    if (normalArray) free(normalArray);
    if (normalArray_data) free(normalArray_data);
    if (accumColor_data) free(accumColor_data);
    if (accumDir_data) free(accumDir_data);
    if (accumEnergy_data) free(accumEnergy_data);
    if (accumNormal_data) free(accumNormal_data);
    if (texPending) free(texPending);
    if (texClosed) free(texClosed);
    if (texFolded) free(texFolded);
    if (texHitCount) free(texHitCount);
    TicketBatch_Free(&batch);
    free(localLights);
    ThreadCompletedWeighted(surfWeight);
}

#define MAX_CONTRIBUTIONS 1024



float lightgridMaxDisplayIntensity = 0.0f;

#define LIGHTGRID_AMBIENT_MAX_LUMA 0.10f
#define LIGHTGRID_MAO_GATHER_FRACTION 0.40f
#define LIGHTGRID_MAO_MAX_SATURATION 0.25f
#define LIGHTGRID_MAO_CALIBRATION 17.0f // Raw MAO values are tiny; this calibration lifts them to grid-scale energy. The profile/worldspawn knob is a relative multiplier to make it more user intuitive

/*
================
TicketConsumeGridLightTickets

Ticket wavefront (Phase 4a, Stage 3): consume grid direct tickets — finish
each one into the caller's contributions[] slot (in order), then apply the
selection fold exactly as the old inline loop did (tempColor/addSize/
totalAddSize/averageDir/maxAddSize/dominantDir). Returns the number of
tickets consumed; stops early when numCon reaches MAX_CONTRIBUTIONS (the
caller drops the rest — ToDo W4 documents the old code's sun-at-cap
overflow that this deliberately avoids).

Parity notes:
- Grid sun: cont.angle = 1.0f (TraceGrid always set it explicitly, :2912),
  NOT the sun-plane falloff.
- Grid lights have no receiver normal: pass NULL when !t->normalValid so
  TicketFinish_Light's pointer branches behave exactly as the old
  normal == NULL calls did.
- contributions[] is written ONLY on success; failed slots stay stale,
  which the old code also produced (its wrapper wrote partial fields into
  the slot, but the slot is either overwritten by the next success or
  never read — the folds iterate i < numCon).
================
*/
static int TicketConsumeGridLightTickets(lightTicket_t *tickets, int n,
                                         contribution_t *contributions, int *numCon,
                                         float *maxAddSize, float *totalAddSize,
                                         vec3_t averageDir, vec3_t dominantDir)
{
    contribution_t cont;
    int i;
    int consumed = n;
    long long contributed = 0, blocked = 0, rejected = 0;

    for (i = 0; i < n; i++)
    {
        lightTicket_t *t = &tickets[i];
        qboolean ok;

        if (t->light == NULL)
        {
            ok = TicketFinish_Sun(t, &cont);
            if (ok)
            {
                cont.angle = 1.0f; // grid semantics: SunToPoint never set angle
            }
        }
        else
        {
            ok = TicketFinish_Light(t, t->origin, t->normalValid ? t->normal : NULL, &cont);
        }

        if (ok)
        {
            vec3_t tempColor;

            contributed++;

            contributions[*numCon] = cont;

            VectorScale(contributions[*numCon].irradiance, contributions[*numCon].angle, tempColor);
            if (contributions[*numCon].gridAmbientScale > 0.0001f ||
                contributions[*numCon].gridDirectScale > 0.0001f)
            {
                float addSize = VectorLength(tempColor);
                *totalAddSize += addSize;
                VectorMA(averageDir, addSize, contributions[*numCon].dir, averageDir);
                if (addSize > *maxAddSize)
                {
                    *maxAddSize = addSize;
                    VectorCopy(contributions[*numCon].dir, dominantDir);
                }
            }
            (*numCon)++;

            if (*numCon >= MAX_CONTRIBUTIONS)
            {
                consumed = i + 1; // cap full: caller drops the rest (ToDo W4)
                break;
            }
        }
        else
        {
            if (t->trace.passSolid)
            {
                blocked++;
            }
            else
            {
                rejected++;
            }
        }
    }

    #pragma omp atomic
    c_ticketsContributed += contributed;
    #pragma omp atomic
    c_ticketsBlocked += blocked;
    #pragma omp atomic
    c_ticketsRejected += rejected;

    return consumed;
}

void TraceGrid(int num)
{
    int x, y, z;
    vec3_t origin;
    light_t *light;
    vec3_t color;
    int mod;
    vec3_t directedColor;
    vec3_t summedDir;
    contribution_t contributions[MAX_CONTRIBUTIONS];
    int numCon;
    int i;
    traceWork_t *tw;

    tw = Q_Alloc(sizeof(traceWork_t));
    if (!tw)
        Error("Failed to allocate traceWork_t");
    memset(tw, 0, sizeof(traceWork_t));
    tw->ignoreSurface = -1;
    tw->isLightgrid = qtrue;

    mod = num;
    z = mod / (gridBounds[0] * gridBounds[1]);
    mod -= z * (gridBounds[0] * gridBounds[1]);
    y = mod / gridBounds[0];
    mod -= y * gridBounds[0];
    x = mod;

    origin[0] = gridMins[0] + x * gridSize[0];
    origin[1] = gridMins[1] + y * gridSize[1];
    origin[2] = gridMins[2] + z * gridSize[2];

    if (gridInvalidMask[num] & GRID_FLAG_INVALID)
    {
        // Fully buried: the classification pass found no open point within
        // the nudge radius; the cell carries no light and stays zeroed.
        // CompressGrid writes the engine sentinel for it when writing FBSP
        // version 2 (see bsp_extended_capabilities.md).
        if (gridData32)
            memset(&gridData32[num], 0, sizeof(gridData32[num]));
        free(tw);
        return;
    }

    if (gridInvalidMask[num] & GRID_FLAG_SOLID)
    {
        // Lattice point sits inside solid geometry: sample at the open point
        // resolved once by the classification pass, so direct light, MAO
        // ambient and radiosity all describe the same location.
        VectorCopy(&gridResolvedOrigins[num * 3], origin);
    }

    float maxAddSize = 0.0f;
    float totalAddSize = 0.0f;
    vec3_t dominantDir = {0.0f, 0.0f, 0.0f};
    vec3_t averageDir = {0.0f, 0.0f, 0.0f};

    VectorSet(summedDir, 0.0f, 0.0f, -0.000001f);
    numCon = 0;
    if (!nodirect)
    {
        // Ticket wavefront (Phase 4a): grid direct via tickets. Same
        // iteration order as today — the raw `lights` list (the grid uses
        // the UNSORTED list, no deluxeSort here), then the sun.
        // One group per grid point (plan §4.3).
        #pragma omp atomic
        c_ticketGroups++;
        lightTicketBatch_t batch;
        int batchCapacity = TICKET_BATCH;
        if (batchCapacity < numLights + 2)
        {
            batchCapacity = numLights + 2;
            #pragma omp atomic
            c_groupOverflowGrow++;
        }
        TicketBatch_Init(&batch, batchCapacity);

        for (light = lights; light; light = light->next)
        {
            lightTicket_t t;
            memset(&t, 0, sizeof(t));
            if (TicketPrepare_Light(light, origin, NULL, &t))
            {
                lightTicket_t *slot = TicketBatch_Append(&batch);
                if (slot)
                {
                    t.texelIdx = num;
                    t.ssIdx = 0;
                    *slot = t;
                }
                else
                {
                    #pragma omp atomic
                    c_ticketAppendWarnings++;
                }
            }
        }
        {
            lightTicket_t t;
            memset(&t, 0, sizeof(t));
            if (TicketPrepare_Sun(origin, &t, qtrue))
            {
                lightTicket_t *slot = TicketBatch_Append(&batch);
                if (slot)
                {
                    t.texelIdx = num;
                    t.ssIdx = 0;
                    *slot = t;
                }
                else
                {
                    #pragma omp atomic
                    c_ticketAppendWarnings++;
                }
            }
        }

        // Stage 2+3: adaptive flush+consume (plan §6 Phase 4, section 4.0b).
        // 64-ticket chunks while the cap cannot be crossed inside a chunk
        // (numCon < 1024-64), then single tickets so the stop lands exactly
        // after the 1024th success — the old loop's trace set, exactly.
        {
            int consumed = 0;
            int total = batch.count;
            while (consumed < total)
            {
                int want;
                if (numCon >= MAX_CONTRIBUTIONS)
                    break; // cap full: remaining tickets (incl. the sun) dropped
                if (numCon >= MAX_CONTRIBUTIONS - 64)
                    want = 1;
                else
                {
                    want = 64;
                    if (want > total - consumed)
                        want = total - consumed;
                }
                TicketBatch_FlushTracesRange(&batch, consumed, want, tw);
                consumed += TicketConsumeGridLightTickets(&batch.tickets[consumed], want,
                                                          contributions, &numCon,
                                                          &maxAddSize, &totalAddSize,
                                                          averageDir, dominantDir);
            }
            if (consumed < total)
            {
                #pragma omp atomic
                c_ticketsDropped += (total - consumed);
                if (numCon >= MAX_CONTRIBUTIONS)
                {
                    // The sun ticket was among the dropped ones. The old code
                    // traced the sun ray here and then wrote contributions[1024]
                    // (stack overflow, ToDo W4) — this skips both, counted.
                    #pragma omp atomic
                    c_gridCapSkips++;
                }
            }
            batch.count = 0;
        }
        TicketBatch_Free(&batch);
    }

    if (totalAddSize > 0.00001f)
    {
        float confidence = maxAddSize / totalAddSize;
        VectorNormalize(averageDir, averageDir);
        
        for (i = 0; i < 3; i++)
        {
            summedDir[i] = averageDir[i] * (1.0f - confidence) + dominantDir[i] * confidence;
        }
    }

    VectorNormalize(summedDir, summedDir);
    VectorSet(color, 0.000001f, 0.000001f, 0.000001f);
    VectorSet(directedColor, 0.000001f, 0.000001f, 0.000001f);

    for (i = 0; i < numCon; i++)
    {
        float d;
        vec3_t tempColor;
        VectorScale(contributions[i].irradiance, contributions[i].angle, tempColor);
        
        d = CalculateShadingModel(DotProduct(contributions[i].dir, summedDir));

        vec3_t scaledDirect;
        VectorScale(tempColor, contributions[i].gridDirectScale, scaledDirect);

        if (contributions[i].directAbsMax > 0.0f)
        {
            vec3_t dContrib;
            VectorScale(scaledDirect, d, dContrib);
            float dLuma = dContrib[0] * 0.299f + dContrib[1] * 0.587f + dContrib[2] * 0.114f;
            if (dLuma > contributions[i].directAbsMax)
            {
                VectorScale(scaledDirect, contributions[i].directAbsMax / dLuma, scaledDirect);
            }
        }

        VectorMA(directedColor, d, scaledDirect, directedColor);

        if (contributions[i].gridAmbientScale > 0.0001f)
        {
            float distanceScale = 1.0f;
            if (contributions[i].light != NULL && contributions[i].light->reach > 0.001f)
            {
                vec3_t delta;
                VectorSubtract(contributions[i].light->origin, origin, delta);
                float dist = VectorLength(delta);

                // Distance ratio clamped to 1.0 (defensive guard against edge precision)
                float t = dist / contributions[i].light->reach;
                if (t > 1.0f)
                {
                    t = 1.0f;
                }

                // Goldilocks curve (sigmoid knee at 0.5)
                float knee = 0.5f;
                float r = t / knee;
                distanceScale = 1.0f / sqrtf(1.0f + r * r);
            }

            vec3_t ambContrib;
            float finalAmbientFraction = game->lightgridAmbientTransferFraction * contributions[i].gridAmbientScale * distanceScale;
            VectorScale(tempColor, finalAmbientFraction, ambContrib);

            float clampLuma;
            if (contributions[i].ambientAbsMax > 0.0f)
            {
                clampLuma = contributions[i].ambientAbsMax;
            }
            else
            {
                clampLuma = lightgridMaxDisplayIntensity * LIGHTGRID_AMBIENT_MAX_LUMA * contributions[i].ambientClampScale;
            }
            float luma = ambContrib[0] * 0.299f + ambContrib[1] * 0.587f + ambContrib[2] * 0.114f;
            
            if (luma > clampLuma)
            {
                float scale = clampLuma / luma;
                VectorScale(ambContrib, scale, ambContrib);
            }
            
            VectorAdd(color, ambContrib, color);
        }
    }

    if (gridData32)
    {
        VectorAdd(color, gridData32[num].ambient[0], gridData32[num].ambient[0]);
        VectorAdd(directedColor, gridData32[num].directed[0], gridData32[num].directed[0]);
        VectorNormalize(summedDir, summedDir);
        
        gridData32[num].styles[0] = 0;
        gridData32[num].styles[1] = 0xff;
        gridData32[num].styles[2] = 0xff;
        gridData32[num].styles[3] = 0xff;

        if (maoAmbient)
        {
            float dirRatio = 1.5f;
            float ambRatio = 1.5f;
            vec3_t moveDir;
            vec3_t moveAmb;
            
            VectorCopy(&maoAmbient[num * 3], moveAmb);
            VectorClear(moveDir);

            // Optimization: only attempt gather if this cell itself is lit (not solid/black).
            float selfLum = moveAmb[0] * 0.299f + moveAmb[1] * 0.587f + moveAmb[2] * 0.114f;
            
            extern float ambient_gatheradius;
            if (ambient_gatheradius > 0.001f && selfLum > 0.0001f)
            {
                vec3_t envAmb;
                if (GatherGridAmbientBleed(origin, envAmb, tw))
                {
                    // Blend local and gathered using our macro
                    float gatherMix = LIGHTGRID_MAO_GATHER_FRACTION;
                    float localMix = 1.0f - gatherMix;
                    
                    moveAmb[0] = moveAmb[0] * localMix + envAmb[0] * gatherMix;
                    moveAmb[1] = moveAmb[1] * localMix + envAmb[1] * gatherMix;
                    moveAmb[2] = moveAmb[2] * localMix + envAmb[2] * gatherMix;
                }
            }

            // Saturation cap (chroma/luma ratio clamp): saturation is a ratio, so the
            // ambient/directional split and ambientGridScale (all uniform
            // multiplies of this one color) can never change it. A very saturated
            // worldspawn ambient enters with a huge relative chroma (pure blue ~14),
            // so a fixed multiplier could not bound it. Clamping the ratio caps the
            // color regardless of input while preserving luma, leaving the calibrated
            // brightness untouched. Mild ambient colors pass through unmodified.
            {
                float lum = moveAmb[0] * 0.2126f + moveAmb[1] * 0.7152f + moveAmb[2] * 0.0722f;
                if (lum > 0.0001f)
                {
                    float mx = moveAmb[0], mn = moveAmb[0];
                    if (moveAmb[1] > mx) mx = moveAmb[1];
                    if (moveAmb[2] > mx) mx = moveAmb[2];
                    if (moveAmb[1] < mn) mn = moveAmb[1];
                    if (moveAmb[2] < mn) mn = moveAmb[2];
                    float ratio = (mx - mn) / lum;
                    if (ratio > LIGHTGRID_MAO_MAX_SATURATION)
                    {
                        float t = LIGHTGRID_MAO_MAX_SATURATION / ratio;
                        for (int i = 0; i < 3; i++)
                            moveAmb[i] = lum + t * (moveAmb[i] - lum);
                    }
                }
            }

            VectorScale(moveAmb, LIGHTGRID_MAO_CALIBRATION * game->ambientGridScale, moveAmb);

            VectorCopy(moveAmb, moveDir);
            VectorScale(moveAmb, ambRatio, moveAmb);
            VectorScale(moveDir, dirRatio, moveDir);

            // Absolute per-component luma cap (applied after scaling): prevents
            // wide-open, well-lit cells from contributing disproportionately to
            // the grid ambient/directed terms. Open, fully sky-lit cells
            // otherwise scale to MAO_CALIBRATION * ratio * (sky+ground) and
            // flood the grid. 0 disables the cap.
            if (game->lightgridMaoMaxLuma > 0.0f)
            {
                float ambLum = moveAmb[0] * 0.299f + moveAmb[1] * 0.587f + moveAmb[2] * 0.114f;
                if (ambLum > game->lightgridMaoMaxLuma)
                    VectorScale(moveAmb, game->lightgridMaoMaxLuma / ambLum, moveAmb);

                float dirLum = moveDir[0] * 0.299f + moveDir[1] * 0.587f + moveDir[2] * 0.114f;
                if (dirLum > game->lightgridMaoMaxLuma)
                    VectorScale(moveDir, game->lightgridMaoMaxLuma / dirLum, moveDir);
            }

            gridData32[num].ambient[0][0] += moveAmb[0];
            gridData32[num].ambient[0][1] += moveAmb[1];
            gridData32[num].ambient[0][2] += moveAmb[2];
            
            gridData32[num].directed[0][0] += moveDir[0];
            gridData32[num].directed[0][1] += moveDir[1];
            gridData32[num].directed[0][2] += moveDir[2];

            if (maoDir)
            {
                float moveMagnitude = VectorLength(moveDir);
                float totalWeight = totalAddSize + moveMagnitude;
                
                if (totalWeight > 0.0001f)
                {
                    vec3_t blendedDir;
                    blendedDir[0] = (summedDir[0] * totalAddSize + maoDir[num * 3 + 0] * moveMagnitude) / totalWeight;
                    blendedDir[1] = (summedDir[1] * totalAddSize + maoDir[num * 3 + 1] * moveMagnitude) / totalWeight;
                    blendedDir[2] = (summedDir[2] * totalAddSize + maoDir[num * 3 + 2] * moveMagnitude) / totalWeight;
                    
                    if (VectorNormalize(blendedDir, summedDir) == 0.0f)
                    {
                        // Fallback if vectors perfectly cancel each other out
                        VectorCopy(&maoDir[num * 3], summedDir);
                    }
                }
            }
        }
        
        VectorCopy(summedDir, gridData32[num].dir);
    }
    free(tw);
}

void LightWorld(void)
{
    double start, end;
    int i;

    // Reset ticket instrumentation for this run (Phase 0: counters stay zero
    // until the ticket-wavefront conversion fills them in a later phase).
    c_ticketsGenerated = c_ticketsSubmitted = c_ticketsBlocked = 0;
    c_ticketsContributed = c_ticketsRejected = c_ticketGroups = 0;
    c_ticketFlushes = c_groupOverflowGrow = 0;
    c_pointInSolidCalls = c_boxInSolidCalls = c_boxInOpaqueDetailCalls = 0;
    c_traceSeconds = 0.0;
    c_texelDoubleFoldWarnings = 0;
    c_packetUnmappedLanes = 0;
    c_ssCacheHits = 0;
    c_ssCacheInvalid = 0;
    c_ssCacheFallbacks = 0;
    c_ssCacheMetadataWarnings = 0;

    surfaceWorkOrder = Q_Alloc(numDrawSurfaces * sizeof(int));
    for (i = 0; i < numDrawSurfaces; i++)
    {
        surfaceWorkOrder[i] = i;
    }
    qsort(surfaceWorkOrder, numDrawSurfaces, sizeof(int), CompareSurfaces);

    if (!nogridlighting)
    {
        if (!directonly)
        {
            RunMAOPass();
        }

        _printf("--- TraceGrid ---\n");
        
            lightgridMaxDisplayIntensity = 255.0f * game->hdr8BitScale;

        start = I_FloatTime();
        RunThreadsOnIndividual(numGridPoints, qtrue, TraceGrid);
        end = I_FloatTime();
        _printf("%i x %i x %i = %i grid\n", gridBounds[0], gridBounds[1],
                gridBounds[2], numGridPoints);
        _printf("%5.0f seconds elapsed in TraceGrid\n", end - start);

    }

    _printf("--- TraceLights ---\n");
    start = I_FloatTime();
    RunThreadsOnWeighted(numDrawSurfaces, numTotalLuxels, qtrue, TraceLights);
    end = I_FloatTime();
    _printf("\n");
    _printf("%5.0f seconds elapsed in TraceLights\n", end - start);

    // Phase 0 instrumentation: ticket counters summary (print-only), with
    // the invariant checks (exact global atomic totals, so the comparison
    // is valid after all worker threads have completed). `dropped` covers
    // the Phase 4 grid-cap tickets that were generated but never traced.
    // Phase 5: extracted into PrintTicketSummary() so the post-radiosity
    // stage can print the same format.
    PrintTicketSummary("TraceLights");

    // Phase 11: report optional supersample-cache usage, then release it
    // before radiosity/ambient allocate their large buffers.
    qprintf("Supersample cache: hits=%lld invalid=%lld fallbacks=%lld metadataWarnings=%lld\n",
            c_ssCacheHits, c_ssCacheInvalid, c_ssCacheFallbacks,
            c_ssCacheMetadataWarnings);
    FreeSupersampleGeometryCache();
}

void DilateDeluxeDirections(void)
{
    if (!deluxeFloats || !lightFloats)
        return;

    _printf("--- DilateDeluxeDirections ---\n");

    // Perform 2 passes of dilation to ensure directions spread deep into shadows
    for (int pass = 0; pass < 2; pass++)
    {
        #pragma omp parallel for schedule(dynamic)
        for (int s = 0; s < numDrawSurfaces; s++)
        {
            dsurface_t *ds = &drawSurfaces[s];
            if (ds->lightmapNum[0] < 0)
                continue;

            for (int i = 0; i < ds->lightmapWidth; i++)
            {
                for (int j = 0; j < ds->lightmapHeight; j++)
                {
                    int k = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + j) * LIGHTMAP_WIDTH +
                            ds->lightmapOffset[0][0] + i;
                    
                float intensity = 0.0f;
                if (energyFloats) {
                    intensity = energyFloats[k * 3 + 0] + energyFloats[k * 3 + 1] + energyFloats[k * 3 + 2];
                } else {
                    intensity = lightFloats[k * 3 + 0] + lightFloats[k * 3 + 1] + lightFloats[k * 3 + 2];
                }

                // Treat as black/target for dilation if intensity is practically zero
                if (intensity > 0.0001f)
                    continue;

                float bestIntensity = 0.0f;
                int bestK = -1;

                for (int di = -1; di <= 1; di++)
                {
                    for (int dj = -1; dj <= 1; dj++)
                    {
                        if (di == 0 && dj == 0) continue;
                        int ni = i + di;
                        int nj = j + dj;
                        if (ni < 0 || ni >= ds->lightmapWidth || nj < 0 || nj >= ds->lightmapHeight)
                            continue;

                        int nk = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + nj) * LIGHTMAP_WIDTH +
                                 ds->lightmapOffset[0][0] + ni;
                        
                        float nIntensity = 0.0f;
                        if (energyFloats) {
                            nIntensity = energyFloats[nk * 3 + 0] + energyFloats[nk * 3 + 1] + energyFloats[nk * 3 + 2];
                        } else {
                            nIntensity = lightFloats[nk * 3 + 0] + lightFloats[nk * 3 + 1] + lightFloats[nk * 3 + 2];
                        }

                        if (nIntensity > bestIntensity)
                        {
                            bestIntensity = nIntensity;
                            bestK = nk;
                        }
                    }
                }

                // Borrow if we found a neighbor with any energy
                if (bestK >= 0 && bestIntensity > 0.0001f)
                {
                    VectorCopy(&deluxeFloats[bestK * 3], &deluxeFloats[k * 3]);
                    if (normalFloats)
                        VectorCopy(&normalFloats[bestK * 3], &normalFloats[k * 3]);
                }
                }
            }
        }
    }
}
