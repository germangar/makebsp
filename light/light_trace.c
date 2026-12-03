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
#include "light.h"
#include "rr2.h"
#include <stddef.h>
#include <embree4/rtcore.h>

RTCDevice g_device = NULL;
RTCScene g_scene = NULL;

/* Run 4 diagnostics: Embree triangle totals for parity comparison against
 * the RR2 unified mesh face counts. */
static int g_embreeDrawTriangles = 0;
static int g_embreeBrushTriangles = 0;

static void AddBrushesToEmbree(RTCScene scene);
void AlphaFilter(const struct RTCFilterFunctionNArguments *args);

/* Phase 12 forward declarations (definitions below the packet path). */
static void TraceLineBatchRR2Verify(lightTicket_t *tickets, int first, int count, traceWork_t *tw);
#if RR2_ENABLE_DISPATCH
static void TraceLineBatchRR2(lightTicket_t *tickets, int first, int count, traceWork_t *tw);
#endif
static qboolean s_rr2PacketWidthWarned = qfalse;
static qboolean s_rr2VerifyUnavailableWarned = qfalse;
static int s_rr2SubNearDumpCount = 0;
static int s_rr2SolidDumpCount = 0;
static int s_rr2FilterDumpCount = 0;

/* Gate C diagnostics: worst-case divergence magnitude between the RR2 and
 * Embree results on mismatched tickets. Updated only when a mismatch fires
 * (rare), so the critical section cost is negligible. */
static float s_rr2MaxFracDelta = 0.0f;
static float s_rr2MaxHitDelta = 0.0f; /* world units between the two hit points */

#define TRACE_EPSILON 0.001

long long c_totalTrace;

/*
 * Phase 12 — RR2/OpenCL ticket dispatcher counters
 * (studies/phase12_rr2_dispatcher_plan.md §4.11). Integer event counts;
 * worker threads update with #pragma omp atomic, so totals are exact
 * regardless of order. No float sums ever use these.
 */
long long c_rr2UnifiedVertices;
long long c_rr2UnifiedFaces;
long long c_rr2Primitives;
long long c_rr2EmptySceneSkips;
long long c_rr2TicketsDispatched;
long long c_rr2Passes;
long long c_rr2Continuations;
long long c_rr2MaxDepthReached;
long long c_rr2OverflowFallbacks;
long long c_rr2ThrashFallbacks;
long long c_rr2InvalidShapeIds;
long long c_rr2InvalidPrimIds;
long long c_rr2MismatchesPassSolid;
long long c_rr2MismatchesFilter;
long long c_rr2MismatchesHitFraction;
long long c_rr2MismatchesHit;
long long c_rr2QueryFailures;
long long c_rr2SubNearFallbacks;

/*
 * Gate C dump switch: the sub-near and solid-mismatch dumps served their
 * purpose (mechanisms identified in §0.5–0.8 of
 * studies/phase12_rr2_dispatcher_plan.md — near band, watertight edge leaks,
 * grazing disagreements). They are compiled out to keep long verification
 * runs clean; the counters, per-stage summaries and maxDelta remain. Flip to
 * 1 to re-enable. The FILTER dump stays live unconditionally: alpha-surface
 * UV/texel-boundary divergence is the open question that only an
 * alpha-bearing map can answer.
 */
#ifndef RR2_VERIFY_DUMP
#define RR2_VERIFY_DUMP 0
#endif

// Runtime packet width (makelight CLI: -embree_packet <1|4|8|16>). The default is
// the compile-time pin TRACE_PACKET_WIDTH (light.h; 1 = gated scalar digests).
int g_embreePacketWidth = TRACE_PACKET_WIDTH;

/*
====================
InitTracingGeometry

Builds the Embree scene for ray tracing against surfaces and brushes
====================
*/
void InitTracingGeometry(void)
{
    int i, j;
    dsurface_t *dsurf;

    // Embree 4 initialization
    g_device = rtcNewDevice(NULL);
    if (!g_device)
    {
        Error("Embree: Failed to create device\n");
    }

    // Phase 10 diagnostics: native packet support determines whether the
    // scene-level packet APIs run true packet kernels or scalar emulation
    // (the CHANGELOG's EMBREE_RAY_PACKETS question). Recorded for the gate.
    _printf("Embree: native ray packets 4/8/16 = %d/%d/%d\n",
            rtcGetDeviceProperty(g_device, RTC_DEVICE_PROPERTY_NATIVE_RAY4_SUPPORTED),
            rtcGetDeviceProperty(g_device, RTC_DEVICE_PROPERTY_NATIVE_RAY8_SUPPORTED),
            rtcGetDeviceProperty(g_device, RTC_DEVICE_PROPERTY_NATIVE_RAY16_SUPPORTED));

    g_scene = rtcNewScene(g_device);
    rtcSetSceneFlags(g_scene, RTC_SCENE_FLAG_ROBUST);

    _printf("--- InitTracingGeometry: Embree 4.x ---\n");

    // Add brushes to Embree for solid occlusion
    AddBrushesToEmbree(g_scene);

    int count = 0;
    for (i = 0; i < numDrawSurfaces; i++)
    {
        dsurf = &drawSurfaces[i];

        // don't make surfaces for transparent objects
        // because we want light to pass through them
        shaderInfo_t *si = localSurfaces[i].si; // cached base shader
        if ((si->contents & CONTENTS_TRANSLUCENT) &&
            !(si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER)))
        {
            continue;
        }
        
        // do not add sky patches/triangles to Embree, sky never occludes!
        if (si->surfaceFlags & SURF_SKY)
        {
            continue;
        }

        if (dsurf->numIndexes > 0 &&
            (dsurf->surfaceType == MST_TRIANGLE_SOUP ||
             dsurf->surfaceType == MST_PLANAR))
        {
            g_embreeDrawTriangles += dsurf->numIndexes / 3;
            RTCGeometry geom = rtcNewGeometry(g_device, RTC_GEOMETRY_TYPE_TRIANGLE);
            rtcSetGeometryBuildQuality(geom, RTC_BUILD_QUALITY_HIGH);

            rtcSetSharedGeometryBuffer(geom, RTC_BUFFER_TYPE_VERTEX, 0,
                                       RTC_FORMAT_FLOAT3, drawVerts, 0,
                                       sizeof(drawVert_t), numDrawVerts);

            unsigned int *indices = rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3,
                3 * sizeof(unsigned int), dsurf->numIndexes / 3);
            for (j = 0; j < dsurf->numIndexes; j++)
            {
                indices[j] = (unsigned int)(drawIndexes[dsurf->firstIndex + j] +
                                            dsurf->firstVert);
            }

            qboolean needsFilter = qfalse;
            if (si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER)) needsFilter = qtrue;
            if (!localSurfaces[i].castShadows) needsFilter = qtrue;

            if (needsFilter) {
                rtcSetGeometryIntersectFilterFunction(geom, AlphaFilter);
                rtcSetGeometryOccludedFilterFunction(geom, AlphaFilter);
            }
            rtcCommitGeometry(geom);
            rtcAttachGeometryByID(g_scene, geom, i);
            rtcReleaseGeometry(geom);
            count++;
        }
        else if (dsurf->surfaceType == MST_PATCH)
        {
            float ssize = game->defaultSampleSize;
            if (si->lightmapSampleSize)
                ssize = si->lightmapSampleSize;
            mesh_t *subdivided = SubdividePatchForLighting(dsurf, ssize);

            RTCGeometry geom = rtcNewGeometry(g_device, RTC_GEOMETRY_TYPE_TRIANGLE);
            rtcSetGeometryBuildQuality(geom, RTC_BUILD_QUALITY_HIGH);

            int numVerts = subdivided->width * subdivided->height;
            void *verts = rtcSetNewGeometryBuffer(geom, RTC_BUFFER_TYPE_VERTEX, 0,
                                                  RTC_FORMAT_FLOAT3,
                                                  sizeof(drawVert_t), numVerts);
            memcpy(verts, subdivided->verts, sizeof(drawVert_t) * numVerts);

            int numTris = (subdivided->width - 1) * (subdivided->height - 1) * 2;
            g_embreeDrawTriangles += numTris;
            unsigned int *indices = rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3,
                3 * sizeof(unsigned int), numTris);

            int triCount = 0;
            for (int x = 0; x < subdivided->width - 1; x++)
            {
                for (int y = 0; y < subdivided->height - 1; y++)
                {
                    int v1 = y * subdivided->width + x;
                    int v2 = v1 + 1;
                    int v3 = v1 + subdivided->width + 1;
                    int v4 = v1 + subdivided->width;

                    indices[triCount * 3 + 0] = v1;
                    indices[triCount * 3 + 1] = v4;
                    indices[triCount * 3 + 2] = v3;
                    triCount++;

                    indices[triCount * 3 + 0] = v1;
                    indices[triCount * 3 + 1] = v3;
                    indices[triCount * 3 + 2] = v2;
                    triCount++;
                }
            }

            FreeMesh(subdivided);

            qboolean needsFilter = qfalse;
            if (si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER)) needsFilter = qtrue;
            if (!localSurfaces[i].castShadows) needsFilter = qtrue;

            if (needsFilter) {
                rtcSetGeometryIntersectFilterFunction(geom, AlphaFilter);
                rtcSetGeometryOccludedFilterFunction(geom, AlphaFilter);
            }
            rtcCommitGeometry(geom);
            rtcAttachGeometryByID(g_scene, geom, i);
            rtcReleaseGeometry(geom);
            count++;
        }
    }

    rtcCommitScene(g_scene);
    _printf("%d surfaces added to Embree scene\n", count);
    _printf("Embree scene triangles: draw+patch=%d brush=%d total=%d\n",
            g_embreeDrawTriangles, g_embreeBrushTriangles,
            g_embreeDrawTriangles + g_embreeBrushTriangles);
}

/*
================
Trace_SampleFilter

Returns qtrue if the ray is fully blocked (absolute opacity).
Returns qfalse if the ray passes through (transparent or tinted).
Multiplies 'filter' by the sampled texture color.
================
*/
qboolean Trace_SampleFilter(shaderInfo_t *si, float s, float t, vec3_t filter, qboolean isLightFilter)
{
    int x, y;
    byte *pixel;
    byte alpha;

    if (!si || !si->pixels)
    {
        VectorClear(filter);
        return qtrue; // Solid
    }

    // 1. Wrap UVs
    s = s - floor(s);
    t = 1.0f - (t - floor(t)); // Flip T for standard texture orientation

    x = s * si->width;
    y = t * si->height;
    if (x < 0)
        x = 0;
    else if (x >= si->width)
        x = si->width - 1;
    if (y < 0)
        y = 0;
    else if (y >= si->height)
        y = si->height - 1;

    pixel = si->pixels + 4 * (y * si->width + x);
    alpha = pixel[3];

    // 2. Apply Alpha Threshold (Proposed 80% transparency rule)
    // If it's more than 80% transparent (alpha < 51), it's a hole.
    if (alpha < 51)
    {
        return qfalse; // Ray passes through unfiltered
    }

    // 3. Apply Tinting
    // Multiply cumulative filter by normalized texture RGB
    if (isLightFilter)
    {
        filter[0] *= (float)pixel[0] / 255.0f;
        filter[1] *= (float)pixel[1] / 255.0f;
        filter[2] *= (float)pixel[2] / 255.0f;
    }

    // 4. Determine if it blocks entirely
    // If alpha is high (> 250), we consider it fully opaque for occlusion.
    if (alpha > 250)
    {
        return qtrue; // Blocks ray
    }

    return qfalse; // Continues ray (tinted if lightfilter)
}

/*
=============
AlphaFilter

Embree intersection filter for handling ignoreSurface and alpha shadows
=============
*/
extern qboolean patchshadows;

/*
Phase 10: SOA accessors for the filter packet layout. Embree's
rtcore_ray.h defines these as C++-only reference helpers; C needs the raw
offsets. Pin: Embree 4 rtcore_ray.h:193-221 — ray words: org(0-2), tnear(3),
dir(4-6), time(7), tfar(8), mask(9), id(10), flags(11); hit words: Ng(0-2),
u(3), v(4), primID(5), geomID(6), instID(7+). The old AlphaFilter's AOS cast
of args->hit only worked because scalar queries run N=1 (SOA degenerates to
AOS); these macros are the packet-safe replacement.
*/
#define RTCRAYN_TNEAR(ray, N, i)   (((float *)(ray))[3 * (N) + (i)])
#define RTCRAYN_TFAR(ray, N, i)    (((float *)(ray))[8 * (N) + (i)])
#define RTCRAYN_ID(ray, N, i)      (((unsigned int *)(ray))[10 * (N) + (i)])
#define RTCHITN_U(hit, N, i)       (((float *)(hit))[3 * (N) + (i)])
#define RTCHITN_V(hit, N, i)       (((float *)(hit))[4 * (N) + (i)])
#define RTCHITN_PRIMID(hit, N, i)  (((unsigned int *)(hit))[5 * (N) + (i)])
#define RTCHITN_GEOMID(hit, N, i)  (((unsigned int *)(hit))[6 * (N) + (i)])

/*
================
AlphaDecision

Phase 10: the portable per-lane alpha DECISION core (the RR2-era classify
kernel is a port of this function — it takes no Embree types; the Embree
adapter resolves geomID/primID/u/v/surface data and the filter target, and
the core is invoked ONLY for draw-surface lanes; brush lanes pass through
untouched so the hit stands and blocks).

Returns qtrue when the hit must be REJECTED (ray continues), qfalse when
it stands (blocks). Tints accumulate into filterOut (never NULL: the
adapter passes the lane's ticket filter or a per-lane dummy).

Every branch is the exact line-for-line translation of the scalar
AlphaFilter body (including the W6 self-ignore quirk and the W7-class
tint branches); the old `if (tw->trace)` guards translate to `if
(filterOut)` — filterOut is always non-NULL from the adapter, matching
every reachable old state.
================
*/
static qboolean AlphaDecision(unsigned int geomID, dsurface_t *ds, shaderInfo_t *si,
                              unsigned int primID, float u, float v,
                              traceWork_t *tw, int patchshadowsFlag, float *filterOut)
{
    // Respect patchshadows setting
    if (!patchshadowsFlag && ds->surfaceType == MST_PATCH)
        return qtrue;

    // Only ignore the surface if it's truly planar (can't shadow itself).
    // For patches and triangle soups (models), we want them to cast shadows on themselves.
    if (tw && tw->ignoreSurface != -1 && geomID == (unsigned int)tw->ignoreSurface)
    {
        if (ds->surfaceType == MST_PLANAR)
            return qtrue;
    }

    // If the surface has castShadows disabled, it ONLY casts shadows on itself.
    if (!localSurfaces[geomID].castShadows)
    {
        if (!tw || tw->ignoreSurface == -1 || geomID != (unsigned int)tw->ignoreSurface)
            return qtrue;
    }

    if (si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER))
    {
        if (tw && tw->isLightgrid)
        {
            if (si->surfaceFlags & SURF_ALPHASHADOW)
            {
                float trans = 1.0f - si->averageAlpha;
                filterOut[0] *= trans;
                filterOut[1] *= trans;
                filterOut[2] *= trans;
            }
            else if (si->surfaceFlags & SURF_LIGHTFILTER)
            {
                filterOut[0] *= (si->averageColor[0] / 255.0f);
                filterOut[1] *= (si->averageColor[1] / 255.0f);
                filterOut[2] *= (si->averageColor[2] / 255.0f);
            }
            return qtrue; // ignore the hit, continue
        }

        float s, t;

        if (ds->surfaceType == MST_TRIANGLE_SOUP || ds->surfaceType == MST_PLANAR)
        {
            // Standard draw surface vertices
            drawVert_t *v0 = &drawVerts[drawIndexes[ds->firstIndex + primID * 3 + 0] + ds->firstVert];
            drawVert_t *v1 = &drawVerts[drawIndexes[ds->firstIndex + primID * 3 + 1] + ds->firstVert];
            drawVert_t *v2 = &drawVerts[drawIndexes[ds->firstIndex + primID * 3 + 2] + ds->firstVert];

            s = (1.0f - u - v) * v0->st[0] + u * v1->st[0] + v * v2->st[0];
            t = (1.0f - u - v) * v0->st[1] + u * v1->st[1] + v * v2->st[1];
        }
        else if (ds->surfaceType == MST_PATCH)
        {
            // Patches have their vertices copied into the Embree buffer during InitTracingGeometry.
            RTCGeometry geom = rtcGetGeometry(g_scene, geomID);
            drawVert_t *verts = (drawVert_t *)rtcGetGeometryBufferData(geom, RTC_BUFFER_TYPE_VERTEX, 0);
            unsigned int *indices = (unsigned int *)rtcGetGeometryBufferData(geom, RTC_BUFFER_TYPE_INDEX, 0);

            drawVert_t *v0 = &verts[indices[primID * 3 + 0]];
            drawVert_t *v1 = &verts[indices[primID * 3 + 1]];
            drawVert_t *v2 = &verts[indices[primID * 3 + 2]];

            s = (1.0f - u - v) * v0->st[0] + u * v1->st[0] + v * v2->st[0];
            t = (1.0f - u - v) * v0->st[1] + u * v1->st[1] + v * v2->st[1];
        }
        else
        {
            return qfalse; // Unknown surface type: hit stands (old early return)
        }

        // Sample the filter
        if (Trace_SampleFilter(si, s, t, filterOut, (si->surfaceFlags & SURF_LIGHTFILTER) != 0))
        {
            // Opaque hit - keep the valid flag (blocks)
            return qfalse;
        }
        // Transparent/Tinted hit - tell Embree to ignore and continue
        return qtrue;
    }

    return qfalse; // no alpha flags: hit stands
}

void AlphaFilter(const struct RTCFilterFunctionNArguments *args)
{
    if (!args->context)
        return; // No context provided, skip advanced filtering
    struct MyRayQueryContext *mcontext = (struct MyRayQueryContext *)args->context;
    traceWork_t *tw = mcontext->tw;
    unsigned int laneCount = args->N;

    for (unsigned int lane = 0; lane < laneCount; lane++)
    {
        // Inactive / no-candidate lanes: hit data is undefined, never read.
        if (args->valid[lane] != -1)
            continue;

        // Phase 10: per-lane ticket identity via ray.id (robust to packet
        // emulation, lane compaction, and N mismatch — the callback lane
        // index is NOT a safe ticket key). NULL table = scalar caller.
        float *filterTarget;
#if RR2_VERIFY_DUMP
        lightTicket_t *capTicket = NULL;   /* Phase 12 debug: chain capture */
#endif
        if (mcontext->ticketLanes)
        {
            unsigned int id = RTCRAYN_ID(args->ray, laneCount, lane);
            if (id >= (unsigned int)mcontext->laneCapacity)
                Error("AlphaFilter: packet ray id %u out of range (capacity %d)", id, mcontext->laneCapacity);
            lightTicket_t *ticket = mcontext->ticketLanes[id];
            if (!ticket)
            {
                // Defensive partial-packet/compaction guard: a candidate lane
                // without a mapped ticket cannot own a filter target. Ignore
                // it and count it rather than dereferencing NULL.
                args->valid[lane] = 0;
                #pragma omp atomic
                c_packetUnmappedLanes++;
                continue;
            }
#if RR2_VERIFY_DUMP
            capTicket = ticket;
#endif
            filterTarget = ticket->trace.filter;
        }
        else
        {
            // Scalar caller: the flush sets tw->trace per ticket; queries
            // with tw == NULL (PointInTrisoup) fall back to the per-lane
            // dummy, exactly like the old AOS path. tw->trace ALWAYS points
            // at a ticket-embedded trace in every tw != NULL scalar caller
            // (the fallback re-trace writes into the ticket's own trace for
            // this reason), so the member-offset recovery below is valid.
#if RR2_VERIFY_DUMP
            if (tw && tw->trace)
                capTicket = (lightTicket_t *)((char *)tw->trace - offsetof(lightTicket_t, trace));
#endif
            filterTarget = (tw && tw->trace) ? tw->trace->filter : NULL;
        }

        unsigned int geomID = RTCHITN_GEOMID(args->hit, laneCount, lane);
        unsigned int primID = RTCHITN_PRIMID(args->hit, laneCount, lane);
        float u = RTCHITN_U(args->hit, laneCount, lane);
        float v = RTCHITN_V(args->hit, laneCount, lane);

        // Only perform additional checks for draw surfaces; brush lanes
        // (geomID >= numDrawSurfaces) pass through untouched — the hit
        // stands and blocks (load-bearing: see §10.7.4).
        if (geomID < (unsigned int)numDrawSurfaces)
        {
            dsurface_t *ds = &drawSurfaces[geomID];
            shaderInfo_t *si = localSurfaces[geomID].si; // cached base shader
            qboolean reject;

            if (filterTarget)
                reject = AlphaDecision(geomID, ds, si, primID, u, v, tw, mcontext->patchshadows, filterTarget);
            else
            {
                vec3_t dummyFilter = {1.0f, 1.0f, 1.0f}; // per-lane: never share across lanes
                reject = AlphaDecision(geomID, ds, si, primID, u, v, tw, mcontext->patchshadows, dummyFilter);
            }

#if RR2_VERIFY_DUMP
            /* Gate C debug: record the filter decision into the ticket's
             * chain so the verify dump can compare the Embree and RR2
             * decision chains crossing-for-crossing. */
            if (capTicket && capTicket->dbgFilterCount < 4)
            {
                int dslot = capTicket->dbgFilterCount++;
                capTicket->dbgFilterGeom[dslot] = (int)geomID;
                capTicket->dbgFilterPrim[dslot] = (int)primID;
                capTicket->dbgFilterU[dslot] = u;
                capTicket->dbgFilterV[dslot] = v;
                capTicket->dbgFilterAfter[dslot][0] = filterTarget ? filterTarget[0] : 1.0f;
                capTicket->dbgFilterAfter[dslot][1] = filterTarget ? filterTarget[1] : 1.0f;
                capTicket->dbgFilterAfter[dslot][2] = filterTarget ? filterTarget[2] : 1.0f;
            }
#endif

            if (reject)
                args->valid[lane] = 0;
        }
    }
}

/*
=============
AddBrushesToEmbree

Experimental: Converts all brushes to triangles and adds them to the Embree scene.
=============
*/
static void AddBrushesToEmbree(RTCScene scene)
{
    int i, j, k;
    dbrush_t *b;
    dbrushside_t *s;
    dplane_t *p, *p2;
    winding_t *w;
    int brushTriangles = 0;

    _printf("--- AddBrushesToEmbree: Converting brushes to triangles ---\n");

    for (i = 0; i < numbrushes; i++)
    {
        if (!brushCastsShadow[i]) {
            continue;
        }

        b = &dbrushes[i];

        qboolean skipBrush = qfalse;
        for (j = 0; j < b->numSides; j++)
        {
            s = &dbrushsides[b->firstSide + j];
            if ((dshaders[s->shaderNum].contentFlags &
                 (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER |
                  CONTENTS_TRANSLUCENT | CONTENTS_FOG |
                  CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP | CONTENTS_BOTCLIP)) ||
                (dshaders[s->shaderNum].surfaceFlags & SURF_SKY))
            {
                skipBrush = qtrue;
                break;
            }
        }
        if (skipBrush)
        {
            continue;
        }

        for (j = 0; j < b->numSides; j++)
        {
            s = &dbrushsides[b->firstSide + j];
            p = &dplanes[s->planeNum];

            w = BaseWindingForPlane(p->normal, p->dist);
            for (k = 0; k < b->numSides && w; k++)
            {
                if (k == j)
                {
                    continue;
                }
                p2 = &dplanes[dbrushsides[b->firstSide + k].planeNum ^ 1];
                ChopWindingInPlace(&w, p2->normal, p2->dist, 0.0f);
            }

            if (!w)
            {
                continue;
            }

            if (w->numpoints < 3)
            {
                FreeWinding(w);
                continue;
            }

            g_embreeBrushTriangles += w->numpoints - 2;

            RTCGeometry geom = rtcNewGeometry(g_device, RTC_GEOMETRY_TYPE_TRIANGLE);
            rtcSetGeometryBuildQuality(geom, RTC_BUILD_QUALITY_HIGH);

            vec3_t *verts = (vec3_t *)rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3, sizeof(vec3_t),
                w->numpoints);
            int *indices = (int *)rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3, sizeof(int) * 3,
                w->numpoints - 2);

            for (k = 0; k < w->numpoints; k++)
            {
                VectorCopy(w->points[k], verts[k]);
            }

            for (k = 0; k < w->numpoints - 2; k++)
            {
                indices[k * 3 + 0] = 0;
                indices[k * 3 + 1] = k + 1;
                indices[k * 3 + 2] = k + 2;
            }

            rtcCommitGeometry(geom);
            rtcAttachGeometryByID(scene, geom, numDrawSurfaces + brushTriangles);
            rtcReleaseGeometry(geom);

            brushTriangles++;
            FreeWinding(w);
        }
    }
    _printf("Added %i brush sides as geometry to Embree\n", brushTriangles);
}

static qboolean BuildRR2Geometry(void);
static qboolean Rr2SkipSurface(dsurface_t *dsurf);

/*
==============
InitTrace

Loads the tracing geometry structure
=============
*/
void InitTrace(void)
{
    InitTracingGeometry();

    /*
     * Phase 12: unified RR2 geometry (validation / future production only).
     * Failure disables RR2 and lighting continues on Embree.
     * See studies/phase12_rr2_dispatcher_plan.md §4.3.
     */
    if (rr2Enabled && rr2ContextReady && !rr2SceneReady)
    {
        double rr2BuildStart = I_FloatTime();

        if (!BuildRR2Geometry())
        {
            _printf("RadeonRays 2.0 geometry build failed; RR2 disabled.\n");
            rr2Enabled = qfalse;
        }
        else
        {
            _printf("RR2 geometry build+commit: %.1f s\n",
                    I_FloatTime() - rr2BuildStart);
        }
    }
}

int BoxInOpaqueDetail(vec3_t start, float margin);
static qboolean BuildRR2Geometry(void);

/*
====================
RR2 unified geometry (Phase 12, plan §4.3)

Separate deterministic second pass beside the Embree scene. Re-derives the
same triangle geometry (same skip rules, same patch subdivision, same brush
windings) and appends everything into ONE unified RR2 mesh, with a primitive
descriptor table mapping RR2 primid -> Embree semantic geomId/primId.
====================
*/

typedef struct
{
    int geomId; /* Embree semantic geom id: draw surface or brush-side id */
    int primId; /* Embree-local primitive id for that geometry           */
} rr2PrimDesc_t;

static float *rr2Verts = NULL;                 /* packed xyz triples          */
static int *rr2Faces = NULL;                   /* packed index triples        */
static rr2PrimDesc_t *rr2Prims = NULL;         /* one per face                */
static unsigned char *rr2GeomNeedsFilter = NULL; /* one per draw surface     */
static int rr2VertexCount = 0;
static int rr2FaceCount = 0;

static const int RR2_UNIFIED_SHAPE_ID = 0;

#if RR2_VERIFY_DUMP
/*
 * Run 4 diagnostic: re-trace a solid-mismatch ray through Embree's closest-hit
 * path WITHOUT the ticket context (tw = NULL, per-lane dummy filter) and
 * identify the triangle Embree's traversal finds. The bounded solid dump then
 * checks whether that triangle exists in the RR2 unified mesh — separating a
 * geometry-parity bug (MISSING) from a knife-edge traversal disagreement
 * (PRESENT). The re-trace ignores self-ignore rules, so the identified
 * blocker is the nearest geometric hit, which is what the parity question
 * needs.
 */
static void Rr2DebugIdentifyEmbreeBlocker(const vec3_t start, const vec3_t stop,
                                          float nearOverride, float farOverride)
{
    struct RTCRayHit rayhit;
    struct RTCIntersectArguments iargs;
    struct MyRayQueryContext context;
    vec3_t dir;
    float length, tnear, tfar;
    int i;
    int found = -1;
    unsigned int geomID, primID;

    VectorSubtract(stop, start, dir);
    length = VectorLength(dir);
    if (length < 0.0001f)
    {
        _printf("  embree blocker re-trace: degenerate\n");
        return;
    }

    VectorScale(dir, 1.0f / length, dir);
    tnear = nearOverride > 0.0f ? nearOverride : 0.0001f;
    tfar = farOverride > 0.0f ? farOverride : length;

    memset(&rayhit, 0, sizeof(rayhit));
    rayhit.ray.org_x = start[0];
    rayhit.ray.org_y = start[1];
    rayhit.ray.org_z = start[2];
    rayhit.ray.dir_x = dir[0];
    rayhit.ray.dir_y = dir[1];
    rayhit.ray.dir_z = dir[2];
    rayhit.ray.tnear = tnear;
    rayhit.ray.tfar = tfar;
    rayhit.ray.mask = 0xFFFFFFFF;
    rayhit.ray.flags = 0;
    rayhit.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rayhit.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;

    memset(&context, 0, sizeof(context));
    rtcInitRayQueryContext(&context.context);
    context.tw = NULL;                    /* dummy-filter path: never touches ticket state */
    context.patchshadows = patchshadows;

    rtcInitIntersectArguments(&iargs);
    iargs.context = &context.context;
    rtcIntersect1(g_scene, &rayhit, &iargs);

    if (rayhit.hit.geomID == RTC_INVALID_GEOMETRY_ID)
    {
        _printf("  embree blocker re-trace: no closest hit\n");
        return;
    }

    geomID = rayhit.hit.geomID;
    primID = rayhit.hit.primID;

    if (geomID < (unsigned int)numDrawSurfaces)
    {
        dsurface_t *ds = &drawSurfaces[geomID];
        shaderInfo_t *si = ShaderInfoForShader(dshaders[ds->shaderNum].shader);
        _printf("  embree blocker: geomID=%u primID=%u drawSurf type=%d "
                "shaderFlags=%d contents=%d castShadows=%d rr2Skip=%d\n",
                geomID, primID, ds->surfaceType,
                (int)si->surfaceFlags, (int)si->contents,
                localSurfaces[geomID].castShadows,
                Rr2SkipSurface(ds));
    }
    else
    {
        _printf("  embree blocker: geomID=%u primID=%u brushSide=%d\n",
                geomID, primID, (int)(geomID - numDrawSurfaces));
    }

    {
        /*
         * Run 5 fix: the vertex print previously cast the geometry buffer to
         * packed vec3_t, but draw/patch geometries use an 80-byte
         * drawVert_t-stride shared buffer — the earlier "nan/degenerate
         * triangle" dump lines were this printer artifact, NOT mesh data.
         * Read with the correct base+stride per geometry class.
         */
        RTCGeometry geom = rtcGetGeometry(g_scene, geomID);
        const unsigned char *vbase = NULL;
        int vstride = 0;

        if (geomID < (unsigned int)numDrawSurfaces &&
            drawSurfaces[geomID].surfaceType != MST_PATCH)
        {
            vbase = (const unsigned char *)drawVerts; /* shared BSP verts */
            vstride = (int)sizeof(drawVert_t);
        }
        else
        {
            vbase = (const unsigned char *)rtcGetGeometryBufferData(geom, RTC_BUFFER_TYPE_VERTEX, 0);
            vstride = (geomID < (unsigned int)numDrawSurfaces)
                          ? (int)sizeof(drawVert_t)   /* patch: subdivided verts */
                          : (int)sizeof(vec3_t);      /* brush: packed winding */
        }

        if (geom && vbase)
        {
            unsigned int *idx = (unsigned int *)rtcGetGeometryBufferData(geom, RTC_BUFFER_TYPE_INDEX, 0);
            if (idx)
            {
                int v;
                for (v = 0; v < 3; v++)
                {
                    const float *p = (const float *)(vbase + (size_t)idx[primID * 3 + v] * (size_t)vstride);
                    _printf("  tri v%d=(%.3f %.3f %.3f)%s", v, p[0], p[1], p[2], v < 2 ? " " : "\n");
                }
            }
        }
    }

    if (rr2Prims)
    {
        for (i = 0; i < rr2FaceCount; i++)
        {
            if (rr2Prims[i].geomId == (int)geomID && rr2Prims[i].primId == (int)primID)
            {
                found = i;
                break;
            }
        }
    }
    _printf("  rr2 unified mesh: %s (face %d of %d)\n",
            found >= 0 ? "PRESENT" : "MISSING", found, rr2FaceCount);
}
#endif /* RR2_VERIFY_DUMP */

/*
====================
Rr2SurfaceNeedsFilter

Mirrors the Embree filter-install predicate exactly
(audit finding 2/0.1.2): a hit on a non-filtered geometry must STAND,
so the RR2 classifier must not run AlphaDecision() for it.
====================
*/
static unsigned char Rr2SurfaceNeedsFilter(int geomId)
{
    shaderInfo_t *si = localSurfaces[geomId].si; // cached base shader

    if (si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER))
        return 1;
    if (!localSurfaces[geomId].castShadows)
        return 1;
    return 0;
}

/*
====================
Rr2SkipSurface

The skip checks InitTracingGeometry() applies BEFORE the surface-type
dispatch. Reused verbatim so the RR2 scene contains exactly the same
geometry as the Embree scene.
====================
*/
static qboolean Rr2SkipSurface(dsurface_t *dsurf)
{
    shaderInfo_t *si = ShaderInfoForShader(dshaders[dsurf->shaderNum].shader);

    if ((si->contents & CONTENTS_TRANSLUCENT) &&
        !(si->surfaceFlags & (SURF_ALPHASHADOW | SURF_LIGHTFILTER)))
        return qtrue;

    if (si->surfaceFlags & SURF_SKY)
        return qtrue;

    return qfalse;
}

/*
====================
BuildRR2Geometry

Audit finding 20: separate deterministic second pass — do NOT refactor
InitTracingGeometry(). Patch subdivision and brush windings are
recomputed with the same deterministic functions.
====================
*/
static qboolean BuildRR2Geometry(void)
{
    int i, j, k;
    dsurface_t *dsurf;
    int totalVerts = 0;
    int totalFaces = 0;
    int vertBase = 0;
    int faceBase = 0;
    int brushTriIdx = 0;
    int rr2DrawFaces = 0;
    int rr2BrushFaces = 0;

    /* ---- count pass ---- */

    totalVerts = numDrawVerts;

    for (i = 0; i < numDrawSurfaces; i++)
    {
        dsurf = &drawSurfaces[i];

        if (Rr2SkipSurface(dsurf))
            continue;

        if (dsurf->numIndexes > 0 &&
            (dsurf->surfaceType == MST_TRIANGLE_SOUP ||
             dsurf->surfaceType == MST_PLANAR))
        {
            totalFaces += dsurf->numIndexes / 3;
        }
        else if (dsurf->surfaceType == MST_PATCH)
        {
            float ssize = game->defaultSampleSize;
            shaderInfo_t *si = ShaderInfoForShader(dshaders[dsurf->shaderNum].shader);
            mesh_t *subdivided;

            if (si->lightmapSampleSize)
                ssize = si->lightmapSampleSize;

            subdivided = SubdividePatchForLighting(dsurf, ssize);
            totalVerts += subdivided->width * subdivided->height;
            totalFaces += (subdivided->width - 1) * (subdivided->height - 1) * 2;
            FreeMesh(subdivided);
        }
    }

    /* Brush sides: replicate AddBrushesToEmbree()'s iteration and skip logic. */
    for (i = 0; i < numbrushes; i++)
    {
        dbrush_t *b;

        if (!brushCastsShadow[i])
            continue;

        b = &dbrushes[i];

        qboolean skipBrush = qfalse;
        for (j = 0; j < b->numSides; j++)
        {
            dbrushside_t *s = &dbrushsides[b->firstSide + j];
            if ((dshaders[s->shaderNum].contentFlags &
                 (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER |
                  CONTENTS_TRANSLUCENT | CONTENTS_FOG |
                  CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP | CONTENTS_BOTCLIP)) ||
                (dshaders[s->shaderNum].surfaceFlags & SURF_SKY))
            {
                skipBrush = qtrue;
                break;
            }
        }
        if (skipBrush)
            continue;

        for (j = 0; j < b->numSides; j++)
        {
            dbrushside_t *s = &dbrushsides[b->firstSide + j];
            dplane_t *p = &dplanes[s->planeNum];
            winding_t *w = BaseWindingForPlane(p->normal, p->dist);

            for (k = 0; k < b->numSides && w; k++)
            {
                dplane_t *p2;
                if (k == j)
                    continue;
                p2 = &dplanes[dbrushsides[b->firstSide + k].planeNum ^ 1];
                ChopWindingInPlace(&w, p2->normal, p2->dist, 0.0f);
            }

            if (!w)
                continue;
            if (w->numpoints < 3)
            {
                FreeWinding(w);
                continue;
            }

            totalVerts += w->numpoints;
            totalFaces += w->numpoints - 2;
            FreeWinding(w);
        }
    }

    if (totalFaces == 0)
    {
        #pragma omp atomic
        c_rr2EmptySceneSkips++;
        _printf("RR2: no shadow-casting geometry; RR2 disabled.\n");
        return qfalse;
    }

    /* ---- allocate ---- */

    rr2Verts = (float *)malloc((size_t)totalVerts * 3 * sizeof(float));
    rr2Faces = (int *)malloc((size_t)totalFaces * 3 * sizeof(int));
    rr2Prims = (rr2PrimDesc_t *)malloc((size_t)totalFaces * sizeof(rr2PrimDesc_t));
    rr2GeomNeedsFilter = (unsigned char *)malloc((size_t)numDrawSurfaces);

    if (!rr2Verts || !rr2Faces || !rr2Prims || !rr2GeomNeedsFilter)
    {
        free(rr2Verts);   rr2Verts = NULL;
        free(rr2Faces);   rr2Faces = NULL;
        free(rr2Prims);   rr2Prims = NULL;
        free(rr2GeomNeedsFilter); rr2GeomNeedsFilter = NULL;
        Error("RR2: failed to allocate unified geometry "
              "(verts %d, faces %d)", totalVerts, totalFaces);
    }

    memset(rr2GeomNeedsFilter, 0, (size_t)numDrawSurfaces);

    /* ---- fill pass: draw verts occupy [0, numDrawVerts) ---- */

    for (i = 0; i < numDrawVerts; i++)
    {
        rr2Verts[i * 3 + 0] = drawVerts[i].xyz[0];
        rr2Verts[i * 3 + 1] = drawVerts[i].xyz[1];
        rr2Verts[i * 3 + 2] = drawVerts[i].xyz[2];
    }
    vertBase = numDrawVerts;
    rr2VertexCount = numDrawVerts;

    /* ---- fill pass: draw surfaces (trisoup/planar, then patches) ---- */

    for (i = 0; i < numDrawSurfaces; i++)
    {
        dsurf = &drawSurfaces[i];

        if (Rr2SkipSurface(dsurf))
            continue;

        if (dsurf->numIndexes > 0 &&
            (dsurf->surfaceType == MST_TRIANGLE_SOUP ||
             dsurf->surfaceType == MST_PLANAR))
        {
            int triCount = dsurf->numIndexes / 3;

            rr2GeomNeedsFilter[i] = Rr2SurfaceNeedsFilter(i);

            for (j = 0; j < triCount; j++)
            {
                rr2Faces[faceBase * 3 + 0] =
                    drawIndexes[dsurf->firstIndex + j * 3 + 0] + dsurf->firstVert;
                rr2Faces[faceBase * 3 + 1] =
                    drawIndexes[dsurf->firstIndex + j * 3 + 1] + dsurf->firstVert;
                rr2Faces[faceBase * 3 + 2] =
                    drawIndexes[dsurf->firstIndex + j * 3 + 2] + dsurf->firstVert;

                rr2Prims[faceBase].geomId = i;
                rr2Prims[faceBase].primId = j;
                faceBase++;
                rr2DrawFaces++;
            }
        }
        else if (dsurf->surfaceType == MST_PATCH)
        {
            float ssize = game->defaultSampleSize;
            shaderInfo_t *si = ShaderInfoForShader(dshaders[dsurf->shaderNum].shader);
            mesh_t *subdivided;
            int pv, base, x, y, tri;

            if (si->lightmapSampleSize)
                ssize = si->lightmapSampleSize;

            subdivided = SubdividePatchForLighting(dsurf, ssize);
            pv = subdivided->width * subdivided->height;
            base = vertBase;

            rr2GeomNeedsFilter[i] = Rr2SurfaceNeedsFilter(i);

            for (k = 0; k < pv; k++)
            {
                rr2Verts[(base + k) * 3 + 0] = subdivided->verts[k].xyz[0];
                rr2Verts[(base + k) * 3 + 1] = subdivided->verts[k].xyz[1];
                rr2Verts[(base + k) * 3 + 2] = subdivided->verts[k].xyz[2];
            }

            tri = 0;
            for (x = 0; x < subdivided->width - 1; x++)
            {
                for (y = 0; y < subdivided->height - 1; y++)
                {
                    int v1 = y * subdivided->width + x;
                    int v2 = v1 + 1;
                    int v3 = v1 + subdivided->width + 1;
                    int v4 = v1 + subdivided->width;

                    /* Same triangle order as InitTracingGeometry(): */
                    rr2Faces[faceBase * 3 + 0] = v1 + base;
                    rr2Faces[faceBase * 3 + 1] = v4 + base;
                    rr2Faces[faceBase * 3 + 2] = v3 + base;
                    rr2Prims[faceBase].geomId = i;
                    rr2Prims[faceBase].primId = tri;
                    faceBase++;
                    tri++;
                    rr2DrawFaces++;

                    rr2Faces[faceBase * 3 + 0] = v1 + base;
                    rr2Faces[faceBase * 3 + 1] = v3 + base;
                    rr2Faces[faceBase * 3 + 2] = v2 + base;
                    rr2Prims[faceBase].geomId = i;
                    rr2Prims[faceBase].primId = tri;
                    faceBase++;
                    tri++;
                    rr2DrawFaces++;
                }
            }

            vertBase += pv;
            rr2VertexCount += pv;
            FreeMesh(subdivided);
        }
    }

    /* ---- fill pass: brush sides ---- */

    for (i = 0; i < numbrushes; i++)
    {
        dbrush_t *b;

        if (!brushCastsShadow[i])
            continue;

        b = &dbrushes[i];

        qboolean skipBrush = qfalse;
        for (j = 0; j < b->numSides; j++)
        {
            dbrushside_t *s = &dbrushsides[b->firstSide + j];
            if ((dshaders[s->shaderNum].contentFlags &
                 (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER |
                  CONTENTS_TRANSLUCENT | CONTENTS_FOG |
                  CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP | CONTENTS_BOTCLIP)) ||
                (dshaders[s->shaderNum].surfaceFlags & SURF_SKY))
            {
                skipBrush = qtrue;
                break;
            }
        }
        if (skipBrush)
            continue;

        for (j = 0; j < b->numSides; j++)
        {
            dbrushside_t *s = &dbrushsides[b->firstSide + j];
            dplane_t *p = &dplanes[s->planeNum];
            winding_t *w = BaseWindingForPlane(p->normal, p->dist);

            for (k = 0; k < b->numSides && w; k++)
            {
                dplane_t *p2;
                if (k == j)
                    continue;
                p2 = &dplanes[dbrushsides[b->firstSide + k].planeNum ^ 1];
                ChopWindingInPlace(&w, p2->normal, p2->dist, 0.0f);
            }

            if (!w)
                continue;
            if (w->numpoints < 3)
            {
                FreeWinding(w);
                continue;
            }

            {
                int base = vertBase;

                for (k = 0; k < w->numpoints; k++)
                {
                    rr2Verts[(base + k) * 3 + 0] = w->points[k][0];
                    rr2Verts[(base + k) * 3 + 1] = w->points[k][1];
                    rr2Verts[(base + k) * 3 + 2] = w->points[k][2];
                }

                for (k = 0; k < w->numpoints - 2; k++)
                {
                    rr2Faces[faceBase * 3 + 0] = 0 + base;
                    rr2Faces[faceBase * 3 + 1] = (k + 1) + base;
                    rr2Faces[faceBase * 3 + 2] = (k + 2) + base;
                    rr2Prims[faceBase].geomId = numDrawSurfaces + brushTriIdx;
                    rr2Prims[faceBase].primId = k;
                    faceBase++;
                    rr2BrushFaces++;
                }

                vertBase += w->numpoints;
                rr2VertexCount += w->numpoints;
                brushTriIdx++;
            }

            FreeWinding(w);
        }
    }

    /* ---- finalize counts ---- */

    rr2FaceCount = faceBase;

    /* ---- bounds assertion (audit finding 22) ---- */

    for (i = 0; i < rr2FaceCount; i++)
    {
        for (k = 0; k < 3; k++)
        {
            int idx = rr2Faces[i * 3 + k];
            if (idx < 0 || idx >= rr2VertexCount)
                Error("RR2: unified face %d index %d out of vertex range [0,%d)",
                      i, idx, rr2VertexCount);
        }
    }

    /* ---- commit through the bridge ---- */

    if (!RR2_CommitUnifiedMesh(rr2Verts, rr2VertexCount, rr2Faces, rr2FaceCount))
    {
        _printf("RR2: unified mesh commit failed; RR2 disabled.\n");
        return qfalse;
    }

    #pragma omp atomic
    c_rr2UnifiedVertices += rr2VertexCount;
    #pragma omp atomic
    c_rr2UnifiedFaces += rr2FaceCount;
    #pragma omp atomic
    c_rr2Primitives += rr2FaceCount;

    _printf("RR2: unified mesh committed: vertices %d, faces %d "
            "(draw=%d brush=%d, brush sides=%d), shape id %d\n",
            rr2VertexCount, rr2FaceCount, rr2DrawFaces, rr2BrushFaces,
            brushTriIdx, RR2_UNIFIED_SHAPE_ID);

    return qtrue;
}

/*
===================
BoxOnPlaneSide
===================
*/
int BoxOnPlaneSide(vec3_t emins, vec3_t emaxs, dplane_t *p)
{
    float dist1, dist2;
    float bpts[3], wpts[3];
    int i;

    for (i = 0; i < 3; i++)
    {
        if (p->normal[i] >= 0)
        {
            bpts[i] = emaxs[i];
            wpts[i] = emins[i];
        }
        else
        {
            bpts[i] = emins[i];
            wpts[i] = emaxs[i];
        }
    }

    dist1 = DotProduct(bpts, p->normal) - p->dist;
    dist2 = DotProduct(wpts, p->normal) - p->dist;

    int sides = 0;
    if (dist1 >= 0) sides = 1;
    if (dist2 < 0) sides |= 2;

    return sides;
}

/*
===================
BoxInSolid_r
===================
*/
qboolean BoxInSolid_r(vec3_t mins, vec3_t maxs, int node)
{
    c_boxInSolidCalls++; /* profiling: approximate count, benign races */

    while (node >= 0)
    {
        dnode_t *dnode = &dnodes[node];
        dplane_t *dplane = &dplanes[dnode->planeNum];
        int sides = BoxOnPlaneSide(mins, maxs, dplane);

        if (sides == 3)
        {
            // Box crosses plane, must be engulfed in BOTH children to be completely solid
            return BoxInSolid_r(mins, maxs, dnode->children[0]) &&
                   BoxInSolid_r(mins, maxs, dnode->children[1]);
        }
        if (sides == 1)
            node = dnode->children[0];
        else
            node = dnode->children[1];
    }

    int leafNum = -node - 1;
    if (dleafs[leafNum].cluster == -1)
    {
        return qtrue; // Solid leaf (including the void)
    }
    return qfalse; // Playable leaf
}

/*
===================
BoxInSolid
===================
*/
qboolean BoxInSolid(vec3_t origin, float margin, qboolean structuralonly)
{
    vec3_t mins, maxs;
    mins[0] = origin[0] - margin;
    mins[1] = origin[1] - margin;
    mins[2] = origin[2] - margin;
    maxs[0] = origin[0] + margin;
    maxs[1] = origin[1] + margin;
    maxs[2] = origin[2] + margin;

    // Check structural BSP bounds
    if (BoxInSolid_r(mins, maxs, 0))
    {
        return qtrue;
    }

    if (structuralonly)
    {
        return qfalse;
    }

    // Check detail brushes volumetrically
    int detailContents = BoxInOpaqueDetail(origin, margin);

    if (detailContents == CONTENTS_SOLID)
        return qtrue;

    if (detailContents == CONTENTS_TRISOUP)
    {
        vec3_t dirs[3] = { {0, 0, 1}, {1, 0, 0}, {0, 1, 0} };
        int i;
        qboolean is_solid = qtrue;
        for (i = 0; i < 3; i++)
        {
            if (!PointInTrisoup(origin, dirs[i]))
            {
                is_solid = qfalse;
                break;
            }
        }
        
        if (is_solid)
        {
            return qtrue;
        }
    }

    return qfalse;
}

/*
===================
PointInSolid
===================
*/
qboolean PointInSolid_r(vec3_t start, int node)
{
    dnode_t *dnode;
    dplane_t *dplane;
    double front;

    c_pointInSolidCalls++; /* profiling: approximate count, benign races */

    while (node >= 0)
    {
        dnode = &dnodes[node];
        dplane = &dplanes[dnode->planeNum];

        int type = PlaneTypeForNormal(dplane->normal);
        if (type <= PLANE_Z)
        {
            front = (double)start[type] - dplane->dist;
        }
        else
        {
            front = ((double)start[0] * dplane->normal[0] +
                     (double)start[1] * dplane->normal[1] +
                     (double)start[2] * dplane->normal[2]) -
                    dplane->dist;
        }

        if (front > -TRACE_EPSILON && front < TRACE_EPSILON)
        {
            // exactly on node, must check both sides
            return (qboolean)(PointInSolid_r(start, dnode->children[0]) |
                              PointInSolid_r(start, dnode->children[1]));
        }

        if (front >= TRACE_EPSILON)
        {
            node = dnode->children[0];
        }
        else
        {
            node = dnode->children[1];
        }
    }

    // Handle leaf
    int leafNum = -node - 1;
    if (dleafs[leafNum].cluster == -1)
    {
        return qtrue; // Opaque cluster is solid
    }
    return qfalse;
}

/*
===================
PointInLeafNum
===================
*/
int PointInLeafNum(vec3_t start)
{
    int node = 0;
    while (node >= 0)
    {
        dnode_t *dnode = &dnodes[node];
        dplane_t *dplane = &dplanes[dnode->planeNum];
        double front;

        int type = PlaneTypeForNormal(dplane->normal);
        if (type <= PLANE_Z)
        {
            front = (double)start[type] - dplane->dist;
        }
        else
        {
            front = ((double)start[0] * dplane->normal[0] +
                     (double)start[1] * dplane->normal[1] +
                     (double)start[2] * dplane->normal[2]) -
                    dplane->dist;
        }

        if (front >= 0)
        {
            node = dnode->children[0];
        }
        else
        {
            node = dnode->children[1];
        }
    }

    return -node - 1;
}

/*
===================
BoxInOpaqueDetail
===================
*/
int BoxInOpaqueDetail(vec3_t start, float margin)
{
    int leafNum = PointInLeafNum(start);
    int i, j;
    qboolean hitTrisoup = qfalse;

    c_boxInOpaqueDetailCalls++; /* profiling: approximate count, benign races */

    // Check all brushes in this leaf
    for (i = 0; i < dleafs[leafNum].numLeafBrushes; i++)
    {
        int brushNum = dleafbrushes[dleafs[leafNum].firstLeafBrush + i];
        
        // Only cull if it's an opaque brush
        if (!brushCastsShadow[brushNum])
            continue;
            
        dbrush_t *b = &dbrushes[brushNum];
        dshader_t *ds = &dshaders[b->shaderNum];
        
        if (b->numSides == 0)
            continue;
            
        qboolean isTrisoupBrush = (ds->contentFlags & CONTENTS_TRISOUP) ? qtrue : qfalse;

        // Ignore brushes that don't block light (translucent, liquids, clips, fog, sky)
        // Note: We deliberately do NOT ignore SURF_NODRAW (caulk), because caulk is solid and blocks light.
        if (!isTrisoupBrush && ((ds->contentFlags & (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER |
                                 CONTENTS_TRANSLUCENT | CONTENTS_FOG |
                                 CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP | CONTENTS_BOTCLIP)) ||
            (ds->surfaceFlags & SURF_SKY)))
        {
            continue;
        }
            
        qboolean inBrush = qtrue;
        
        for (j = 0; j < b->numSides; j++)
        {
            dbrushside_t *s = &dbrushsides[b->firstSide + j];
            dplane_t *plane = &dplanes[s->planeNum];
            float d = DotProduct(start, plane->normal) - plane->dist;
            
            // Allow coplanarity with a small epsilon smaller than 0.1f (light extrusion)
            if (d > -margin)
            {
                inBrush = qfalse;
                break;
            }
        }
        
        if (inBrush)
        {
            if (isTrisoupBrush) {
                hitTrisoup = qtrue;
            } else {
                return CONTENTS_SOLID; // Hard detail solid takes absolute precedence
            }
        }
    }
    
    if (hitTrisoup) {
        return CONTENTS_TRISOUP;
    }
    
    return 0;
}

/*
=============
PointInBrush
=============
*/
qboolean PointInBrush(vec3_t start) 
{ 
    return PointInSolid_r(start, 0) || BoxInOpaqueDetail(start, 0.05f); 
}

/*
===================
PointInTrisoup
===================
*/
qboolean PointInTrisoup(vec3_t origin, vec3_t normal)
{
    if (g_scene == NULL)
        return qfalse;

    struct RTCRayHit rayhit;
    memset(&rayhit, 0, sizeof(rayhit));
    struct RTCIntersectArguments iargs;
    struct MyRayQueryContext context;
    memset(&context, 0, sizeof(context)); // §10.5.1: every field, every site (Phase 10)
    rtcInitRayQueryContext(&context.context);
    context.tw = NULL;
    context.patchshadows = patchshadows;

    rayhit.ray.org_x = origin[0];
    rayhit.ray.org_y = origin[1];
    rayhit.ray.org_z = origin[2];
    rayhit.ray.dir_x = normal[0];
    rayhit.ray.dir_y = normal[1];
    rayhit.ray.dir_z = normal[2];
    rayhit.ray.tnear = 0.0001f;
    rayhit.ray.tfar = 10000.0f; // Cast far enough to hit the enclosing hull
    rayhit.ray.mask = 0xFFFFFFFF;
    rayhit.ray.flags = 0;
    rayhit.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rayhit.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;

    rtcInitIntersectArguments(&iargs);
    iargs.context = &context.context;
    rtcIntersect1(g_scene, &rayhit, &iargs);

    if (rayhit.hit.geomID != RTC_INVALID_GEOMETRY_ID && rayhit.hit.geomID < (unsigned int)numDrawSurfaces)
    {
        dsurface_t *ds = &drawSurfaces[rayhit.hit.geomID];
        if (ds->surfaceType == MST_TRIANGLE_SOUP)
        {
            if (localSurfaces && localSurfaces[rayhit.hit.geomID].isPlanarDerived)
            {
                return qfalse;
            }

            shaderInfo_t *si = localSurfaces[rayhit.hit.geomID].si; // cached base shader
            if (si)
            {
                if ((si->surfaceFlags & (SURF_NODRAW | SURF_SKY | SURF_NONSOLID)) ||
                    (si->contents & (CONTENTS_TRANSLUCENT | CONTENTS_FOG | CONTENTS_WATER | CONTENTS_SLIME | CONTENTS_LAVA)))
                {
                    return qfalse; // Skip positive returns for transparent, liquid, or non-solid materials
                }
            }

            // Check if we hit the backface (inside of the Trisoup looking out)
            float dot = rayhit.ray.dir_x * rayhit.hit.Ng_x + rayhit.ray.dir_y * rayhit.hit.Ng_y + rayhit.ray.dir_z * rayhit.hit.Ng_z;
            if (dot > 0.0f)
            {
                return qtrue; // We are inside a closed Trisoup
            }
        }
    }

    return qfalse;
}

/*
=============
PointInSolid
=============
*/
qboolean PointInSolid(vec3_t start)
{
    if (PointInBrush(start))
        return qtrue;

    int detailContents = BoxInOpaqueDetail(start, 0.0f);
    if (detailContents == CONTENTS_TRISOUP)
    {
        vec3_t dirs[3] = { {0, 0, 1}, {1, 0, 0}, {0, 1, 0} };
        int i;
        qboolean is_solid = qtrue;
        for (i = 0; i < 3; i++)
        {
            if (!PointInTrisoup(start, dirs[i]))
            {
                is_solid = qfalse;
                break;
            }
        }

        if (is_solid)
        {
            return qtrue;
        }
    }

    return qfalse;
}

/*
=============
TraceLine_Embree_Ranged / TraceLine_Embree

High-performance Embree tracing path.

Phase 5: the body is parameterized by an optional ray range so radiosity's
RadVisCheck rays (tnear = RAD_ORIGIN_NUDGE * 0.5, tfar = len - nudge) can
flow through the same ticket flush as every other family. Overrides <= 0
mean "standard" (tnear = 0.0001f, tfar = length) — bit-identical for all
existing callers, which pass (0, 0).
=============
*/
static void TraceLine_Embree_Ranged(const vec3_t start, const vec3_t stop,
                                    trace_t *trace, qboolean testAll, traceWork_t *tw,
                                    float nearOverride, float farOverride,
                                    qboolean countTrace)
{
    int i;

    // Phase 0 instrumentation: golden total ray count. Incremented from many
    // worker threads, hence the atomic; integer event count, so the total is
    // exact regardless of order. The ticket-wavefront phases gate on this
    // number staying identical (see studies/wavefront_ticket_embree_plan.md).
    // countTrace = qfalse is the RR2 overflow-fallback variant: the RR2
    // dispatcher has already counted the ticket (plan §4.5, audit finding 27).
    if (countTrace)
    {
        #pragma omp atomic
        c_totalTrace++;
    }

    struct RTCRayHit rayhit;
    memset(&rayhit, 0, sizeof(rayhit));
    struct MyRayQueryContext context;
    memset(&context, 0, sizeof(context)); // §10.5.1: every field, every site (Phase 10)
    rtcInitRayQueryContext(&context.context);
    context.tw = tw;
    context.patchshadows = tw ? tw->patchshadows : patchshadows;

    if (tw) {
        tw->trace = trace;
    }

    trace->filter[0] = 1.0f;
    trace->filter[1] = 1.0f;
    trace->filter[2] = 1.0f;

    vec3_t dir;
    float length;

    VectorSubtract(stop, start, dir);
    length = VectorLength(dir);
    if (length < 0.0001f)
    {
        trace->hitFraction = 1.0f;
        VectorCopy(start, trace->hit);
        return;
    }
    VectorScale(dir, 1.0f / length, dir);

    float tnear = nearOverride > 0.0f ? nearOverride : 0.0001f;
    float tfar = farOverride > 0.0f ? farOverride : length;

    rayhit.ray.org_x = start[0];
    rayhit.ray.org_y = start[1];
    rayhit.ray.org_z = start[2];
    rayhit.ray.dir_x = dir[0];
    rayhit.ray.dir_y = dir[1];
    rayhit.ray.dir_z = dir[2];
    rayhit.ray.tnear = tnear;
    rayhit.ray.tfar = tfar;
    rayhit.ray.mask = 0xFFFFFFFF;
    rayhit.ray.flags = 0;
    rayhit.hit.geomID = RTC_INVALID_GEOMETRY_ID;
    rayhit.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;

    if (testAll)
    {
        struct RTCIntersectArguments iargs;
        rtcInitIntersectArguments(&iargs);
        iargs.context = &context.context;
        rtcIntersect1(g_scene, &rayhit, &iargs);
    }
    else
    {
        // Optimization for simple occlusion checks
        struct RTCOccludedArguments oargs;
        rtcInitOccludedArguments(&oargs);
        oargs.context = &context.context;
        rtcOccluded1(g_scene, &rayhit.ray, &oargs);

        // If occluded, tfar becomes -infinity in Embree 4
        if (rayhit.ray.tfar < 0)
        {
            rayhit.hit.geomID = 0; // Mark as hit
            rayhit.ray.tfar = 0.0f;
        }
    }

    trace->passSolid = (rayhit.hit.geomID != RTC_INVALID_GEOMETRY_ID);
    trace->hitFraction = rayhit.ray.tfar / tfar;

    for (i = 0; i < 3; i++)
    {
        trace->hit[i] = start[i] + (stop[i] - start[i]) * trace->hitFraction;
    }
}

static void TraceLine_Embree(const vec3_t start, const vec3_t stop,
                             trace_t *trace, qboolean testAll, traceWork_t *tw)
{
    TraceLine_Embree_Ranged(start, stop, trace, testAll, tw, 0.0f, 0.0f, qtrue);
}

/*
=============
TraceLine
=============
*/
void TraceLine(const vec3_t start, const vec3_t stop, trace_t *trace,
               qboolean testAll, traceWork_t *tw)
{
    TraceLine_Embree(start, stop, trace, testAll, tw);
}

/*
=============
TraceLineRanged

Phase 5: radiosity's visibility rays use a clipped range
(tnear = RAD_ORIGIN_NUDGE * 0.5, tfar = len - nudge). Overrides <= 0 select
the standard values, so this is bit-identical to TraceLine for every
existing caller.
=============
*/
void TraceLineRanged(const vec3_t start, const vec3_t stop, trace_t *trace,
                     qboolean testAll, traceWork_t *tw, float nearClip, float farClip)
{
    TraceLine_Embree_Ranged(start, stop, trace, testAll, tw, nearClip, farClip, qtrue);
}

/*
=============
TraceLineBatchEmbree

Ticket wavefront (Phase 10): packetized Stage 2. Traces
tickets[first .. first+count) — both flush sites route here.

TRACE_PACKET_WIDTH = 1: the scalar path verbatim (Gate A / shipped
default until Gate B proves otherwise).

WIDTH > 1: partitions by testAll (tracing order is free — per-ticket
results; the consume reads tickets in place), fills explicitly aligned
raw SOA storage through float/unsigned field tables, maps lanes to
tickets via ray.id, and issues rtcOccluded4/8/16 or rtcIntersect4/8/16.
Per-lane scratch is explicit: filter init to (1,1,1), a private active
mask (never reuse Embree's mutable valid[]), the ORIGINAL tfar per lane
(hitFraction's denominator), degenerate lanes handled outside the
packet (scalar semantics, counted).
TRACE_PACKET_FAKE=1 issues each lane through the scalar queries extracted
from the packet (Gate A2 — plumbing test: fill + extraction + lane
mapping + epilogue with no kernel variable).
=============
*/

static void TraceLineBatchEmbreePacket(lightTicket_t *tickets, int first, int count, traceWork_t *tw, int packetWidth);

void TraceLineBatchEmbree(lightTicket_t *tickets, int first, int count, traceWork_t *tw)
{
    double traceStart;

    if (count <= 0)
        return;

    traceStart = I_FloatTime();

#if RR2_ENABLE_DISPATCH
    /* Phase 12 12.4 (plan §4.5): production dispatch replaces the Embree
     * path entirely. Compile-time disabled until Gate D passes. */
    if (rr2Enabled && rr2SceneReady)
    {
        TraceLineBatchRR2(tickets, first, count, tw);
        return;
    }
#endif

    // Runtime width selection (-embree_packet <n>). The scalar branch is the
    // shipped default and is bit-identical to the Phase 9 path (Gate A).
    // Width > 1 uses one runtime-width packet function with raw SOA field
    // tables and width-specific Embree calls (no duplicated bodies).
    switch (g_embreePacketWidth)
    {
    case 1:
        for (int i = first; i < first + count; i++)
        {
            lightTicket_t *t = &tickets[i];
            TraceLineRanged(t->origin, t->end, &t->trace, t->testAll, tw,
                            t->nearClip, t->farClip);
        }
        break;
    case 4:
        TraceLineBatchEmbreePacket(tickets, first, count, tw, 4);
        break;
    case 8:
        TraceLineBatchEmbreePacket(tickets, first, count, tw, 8);
        break;
    case 16:
        TraceLineBatchEmbreePacket(tickets, first, count, tw, 16);
        break;
    default:
        Error("TraceLineBatchEmbree: unknown -embree_packet width %d", g_embreePacketWidth);
    }

    /*
     * Phase 12 Gate C (plan §4.5/12.3): mirror the just-traced batch through
     * RR2 and compare against the Embree results in place. Never writes
     * ticket->trace. Production dispatch (RR2_ENABLE_DISPATCH) is a separate
     * branch that replaces the Embree path entirely; it is compile-time off
     * until Gate D.
     */
    if (rr2VerifyActive)
    {
        if (g_embreePacketWidth != 1 && !s_rr2PacketWidthWarned)
        {
            s_rr2PacketWidthWarned = qtrue;
            _printf("WARNING: -rr2verify compared against the -embree_packet %d "
                    "path, not the scalar width-1 baseline.\n", g_embreePacketWidth);
        }

        if (!rr2SceneReady || !rr2Enabled)
        {
            if (!s_rr2VerifyUnavailableWarned)
            {
                s_rr2VerifyUnavailableWarned = qtrue;
                _printf("RR2 verification unavailable: RR2 scene not ready; "
                        "continuing with Embree only.\n");
                rr2VerifyActive = qfalse;
            }
        }
        else
        {
            TraceLineBatchRR2Verify(tickets, first, count, tw);
        }
    }

    c_traceSeconds += I_FloatTime() - traceStart; /* profiling: wall time inside the tracing call */
}

static void TraceLineBatchEmbreePacket(lightTicket_t *tickets, int first, int count, traceWork_t *tw, int packetWidth)
{
    // Raw SOA storage, explicitly aligned for the widest packet. Ray fields
    // are 12 contiguous width-sized arrays; hit fields follow at the
    // width-specific RTCRayHitN::hit offset. Access through float/unsigned
    // pointer tables (never through a different RTCRayHitN member type), so
    // GCC cannot apply the Phase-10 TBAA miscompile to these stores.
    RTC_ALIGN(64) unsigned char packetStorage[sizeof(struct RTCRayHit16)];
    size_t hitOffset;
    switch (packetWidth)
    {
    case 4:  hitOffset = offsetof(struct RTCRayHit4, hit); break;
    case 8:  hitOffset = offsetof(struct RTCRayHit8, hit); break;
    case 16: hitOffset = offsetof(struct RTCRayHit16, hit); break;
    default: Error("TraceLineBatchEmbree: unsupported packet width %d", packetWidth);
    }

    float *rayFloat[12];
    unsigned int *rayUInt[12];
    unsigned int *hitUInt[8];
    for (int f = 0; f < 12; f++)
    {
        rayFloat[f] = (float *)packetStorage + (size_t)f * packetWidth;
        rayUInt[f] = (unsigned int *)packetStorage + (size_t)f * packetWidth;
    }
    for (int f = 0; f < 8; f++)
        hitUInt[f] = (unsigned int *)(packetStorage + hitOffset) + (size_t)f * packetWidth;

    int queryValid[16];    // Embree's mask — may be mutated, never reused
    float origTfar[16];    // hitFraction denominator
    byte laneActive[16];   // our private epilogue mask
    lightTicket_t *laneTickets[16];
    struct MyRayQueryContext context;

    memset(&context, 0, sizeof(context)); // explicit: every field, every site (§10.5.1)
    rtcInitRayQueryContext(&context.context);
    context.tw = tw;
    context.patchshadows = tw ? tw->patchshadows : patchshadows;
    context.ticketLanes = laneTickets;
    context.laneCapacity = packetWidth;

    // Two partitions: occluded (testAll qfalse, the majority) then
    // intersect (testAll qtrue — sun/grid-bounce rays).
    for (int pass = 0; pass < 2; pass++)
    {
        qboolean wantTestAll = (pass == 1);
        int i = first;
        while (i < first + count)
        {
            // Fill up to WIDTH lanes from tickets matching this partition,
            // scanning forward past the other partition's tickets (they are
            // handled by the other pass; each ticket fills exactly once).
            int lanesFilled = 0;
            int scan = i;
            while (lanesFilled < packetWidth && scan < first + count)
            {
                lightTicket_t *t = &tickets[scan];
                if (t->testAll == wantTestAll)
                {
                    vec3_t dir;
                    VectorSubtract(t->end, t->origin, dir);
                    float length = VectorLength(dir);

                    if (length < 0.0001f)
                    {
                        // Degenerate lane: scalar semantics, outside the packet.
                        t->trace.filter[0] = 1.0f;
                        t->trace.filter[1] = 1.0f;
                        t->trace.filter[2] = 1.0f;
                        t->trace.hitFraction = 1.0f;
                        VectorCopy(t->origin, t->trace.hit);
                        #pragma omp atomic
                        c_totalTrace++;
                    }
                    else
                    {
                        VectorScale(dir, 1.0f / length, dir);

                        rayFloat[0][lanesFilled] = t->origin[0];
                        rayFloat[1][lanesFilled] = t->origin[1];
                        rayFloat[2][lanesFilled] = t->origin[2];
                        rayFloat[4][lanesFilled] = dir[0];
                        rayFloat[5][lanesFilled] = dir[1];
                        rayFloat[6][lanesFilled] = dir[2];
                        rayFloat[3][lanesFilled] = t->nearClip > 0.0f ? t->nearClip : 0.0001f;
                        rayFloat[8][lanesFilled] = t->farClip > 0.0f ? t->farClip : length;
                        rayFloat[7][lanesFilled] = 0.0f;
                        rayUInt[9][lanesFilled] = 0xFFFFFFFF;
                        rayUInt[10][lanesFilled] = (unsigned int)lanesFilled;
                        rayUInt[11][lanesFilled] = 0;
                        hitUInt[6][lanesFilled] = RTC_INVALID_GEOMETRY_ID;
                        hitUInt[7][lanesFilled] = RTC_INVALID_GEOMETRY_ID;

                        t->trace.filter[0] = 1.0f;
                        t->trace.filter[1] = 1.0f;
                        t->trace.filter[2] = 1.0f;

                        laneTickets[lanesFilled] = t;
                        origTfar[lanesFilled] = rayFloat[8][lanesFilled];
                        laneActive[lanesFilled] = 1;
                        queryValid[lanesFilled] = -1;

                        #pragma omp atomic
                        c_totalTrace++;
                        lanesFilled++;
                    }
                }
                scan++;
            }
            i = scan;

            if (lanesFilled == 0)
                continue; // everything up to scan belonged to the other pass

            // Zero-init the inactive remainder lanes defensively (§10.6.6):
            // traversal may touch them; never leave NaN/garbage in a packet.
            // The remainder lanes' ray.id is an OUT-OF-RANGE sentinel so the
            // id-scan epilogue (§10.7) can never map them to a ticket.
            for (int l = lanesFilled; l < packetWidth; l++)
            {
                rayFloat[0][l] = 0.0f;
                rayFloat[1][l] = 0.0f;
                rayFloat[2][l] = 0.0f;
                rayFloat[3][l] = 0.0f;
                rayFloat[4][l] = 0.0f;
                rayFloat[5][l] = 0.0f;
                rayFloat[6][l] = 0.0f;
                rayFloat[7][l] = 0.0f;
                rayFloat[8][l] = 0.0f;
                rayUInt[9][l] = 0;
                rayUInt[10][l] = 0xFFFFFFFF; // id: invalid sentinel
                rayUInt[11][l] = 0;
                laneTickets[l] = NULL;
                laneActive[l] = 0;
                queryValid[l] = 0;
            }

            if (wantTestAll)
            {
                struct RTCIntersectArguments iargs;
                rtcInitIntersectArguments(&iargs);
                iargs.context = &context.context;
#if TRACE_PACKET_FAKE
                // Gate A2: scalar issue of the packet's extracted lanes.
                for (int l = 0; l < lanesFilled; l++)
                {
                    struct RTCRayHit rh;
                    memset(&rh, 0, sizeof(rh));
                    rh.ray.org_x = rayFloat[0][l];
                    rh.ray.org_y = rayFloat[1][l];
                    rh.ray.org_z = rayFloat[2][l];
                    rh.ray.dir_x = rayFloat[4][l];
                    rh.ray.dir_y = rayFloat[5][l];
                    rh.ray.dir_z = rayFloat[6][l];
                    rh.ray.tnear = rayFloat[3][l];
                    rh.ray.tfar = rayFloat[8][l];
                    rh.ray.mask = rayUInt[9][l];
                    rh.ray.id = rayUInt[10][l];
                    rh.ray.flags = rayUInt[11][l];
                    rh.hit.geomID = RTC_INVALID_GEOMETRY_ID;
                    rh.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;
                    rtcIntersect1(g_scene, &rh, &iargs);
                    rayFloat[8][l] = rh.ray.tfar;
                    hitUInt[6][l] = rh.hit.geomID;
                    hitUInt[7][l] = rh.hit.instID[0];
                }
#else
                switch (packetWidth)
                {
                case 4:
                    rtcIntersect4(queryValid, g_scene, (struct RTCRayHit4 *)packetStorage, &iargs);
                    break;
                case 8:
                    rtcIntersect8(queryValid, g_scene, (struct RTCRayHit8 *)packetStorage, &iargs);
                    break;
                case 16:
                    rtcIntersect16(queryValid, g_scene, (struct RTCRayHit16 *)packetStorage, &iargs);
                    break;
                default:
                    Error("TraceLineBatchEmbree: unsupported packet width %d", packetWidth);
                }
#endif
            }
            else
            {
                struct RTCOccludedArguments oargs;
                rtcInitOccludedArguments(&oargs);
                oargs.context = &context.context;
#if TRACE_PACKET_FAKE
                for (int l = 0; l < lanesFilled; l++)
                {
                    struct RTCRay rh;
                    memset(&rh, 0, sizeof(rh));
                    rh.org_x = rayFloat[0][l];
                    rh.org_y = rayFloat[1][l];
                    rh.org_z = rayFloat[2][l];
                    rh.dir_x = rayFloat[4][l];
                    rh.dir_y = rayFloat[5][l];
                    rh.dir_z = rayFloat[6][l];
                    rh.tnear = rayFloat[3][l];
                    rh.tfar = rayFloat[8][l];
                    rh.mask = rayUInt[9][l];
                    rh.id = rayUInt[10][l];
                    rh.flags = rayUInt[11][l];
                    rtcOccluded1(g_scene, &rh, &oargs);
                    rayFloat[8][l] = rh.tfar;
                }
#else
                switch (packetWidth)
                {
                case 4:
                    rtcOccluded4(queryValid, g_scene, (struct RTCRay4 *)packetStorage, &oargs);
                    break;
                case 8:
                    rtcOccluded8(queryValid, g_scene, (struct RTCRay8 *)packetStorage, &oargs);
                    break;
                case 16:
                    rtcOccluded16(queryValid, g_scene, (struct RTCRay16 *)packetStorage, &oargs);
                    break;
                default:
                    Error("TraceLineBatchEmbree: unsupported packet width %d", packetWidth);
                }
#endif
            }

            // Per-lane epilogue. Phase 10 §10.7: the packet may be REORDERED
            // or COMPACTED by filter callbacks (rtcOccluded4 docs: "may
            // change the ray packet size and ray order"), so results are
            // mapped back by ray.id — the id travels with the ray — never
            // by callback/position index. Each original lane is consumed
            // at most once; a lane with no surviving position is counted
            // in the unmapped canary (its ticket keeps generation-time
            // trace state; if this ever fires, width 1 is the answer).
            {
                byte written[16];
                memset(written, 0, sizeof(written));

                for (int l = 0; l < packetWidth; l++)
                {
                    unsigned int id = rayUInt[10][l];
                    if (id >= (unsigned int)packetWidth)
                        continue; // inactive remainder slot or Embree scratch
                    if (!laneActive[id] || written[id])
                        continue;
                    written[id] = 1;

                    lightTicket_t *t = laneTickets[id];
                    qboolean passSolid;
                    float fraction;
                    if (wantTestAll)
                    {
                        passSolid = (hitUInt[6][l] != RTC_INVALID_GEOMETRY_ID);
                        fraction = rayFloat[8][l] / origTfar[id];
                    }
                    else
                    {
                        // Embree 4 occlusion semantics: tfar becomes -inf on hit.
                        if (rayFloat[8][l] < 0.0f)
                        {
                            passSolid = qtrue;
                            fraction = 0.0f;
                        }
                        else
                        {
                            passSolid = qfalse;
                            fraction = rayFloat[8][l] / origTfar[id];
                        }
                    }

                    t->trace.passSolid = passSolid;
                    t->trace.hitFraction = fraction;
                    for (int c = 0; c < 3; c++)
                        t->trace.hit[c] = t->origin[c] + (t->end[c] - t->origin[c]) * fraction;
                }

                for (int id = 0; id < packetWidth; id++)
                {
                    if (laneActive[id] && !written[id])
                    {
                        #pragma omp atomic
                        c_packetUnmappedLanes++;
                    }
                }
            }
        }
    }
}


/*
====================
RR2 ticket dispatcher core (Phase 12, plan §4.5–4.8)

Common implementation for:
  - production dispatch  (TraceLineBatchRR2,      writeResults = qtrue)
  - validation mirror    (TraceLineBatchRR2Verify, writeResults = qfalse)

Results always accumulate into per-call temporary storage; production copies
them into the tickets at the end, validation compares them against the
Embree-written ticket->trace and counts mismatches. Nothing else reads
ticket->trace mid-flight, so the uniform temp-result model is equivalent.

c_totalTrace: exactly one increment per ticket in production mode, at the
conversion step BEFORE the degenerate check (cross-audit finding #3).
Validation does not increment c_totalTrace.
====================
*/

#define RR2_MAX_CONTINUATION_PASSES 4096
#define RR2_CONTINUATION_EPSILON 0.0001f

typedef struct
{
    qboolean passSolid;
    float    filter[3];
    float    hitFraction;
    vec3_t   hit;
#if RR2_VERIFY_DUMP
    /* Gate C wfdm3/grate: the full RR2 filter decision chain for the
     * verify dump (crossing-for-crossing comparison vs the Embree chain
     * captured in lightTicket_t). */
    int      filterChainCount;
    int      filterChainGeom[4];
    int      filterChainPrim[4];
    float    filterChainU[4];
    float    filterChainV[4];
    float    filterChainAfter[4][3];
#endif
} rr2Result_t;

static qboolean Rr2FloatBitsEqual(float a, float b)
{
    return memcmp(&a, &b, sizeof(float)) == 0;
}

static void Rr2RunTicketBatchCore(lightTicket_t *tickets, int first, int count,
                                  traceWork_t *tw, qboolean writeResults)
{
    int i;
    int localCount = count;
    rr2Result_t *res = NULL;
    vec3_t *dirArr = NULL;
    float *farArr = NULL;
    vec3_t *curOrigin = NULL;
    float *curMaxT = NULL;
    float *traveled = NULL;
    float *hitDist = NULL;
    qboolean *resolvedArr = NULL;
    qboolean *blockedArr = NULL;
    qboolean *degenerateArr = NULL;
    qboolean *fallbackArr = NULL;
    qboolean *subNearArr = NULL;
    int *activeList = NULL;
    rr2_ray_t *rayBuf = NULL;
    rr2_hit_t *hitBuf = NULL;
    int activeCount = 0;
    qboolean queryFailed = qfalse;
    int passIdx;
    int *lastGeomArr;

    /* Per-call transient storage. malloc/free is deliberately used (not
     * Q_Alloc) so the allocation/free pair is unconditionally correct
     * regardless of -lowmem. */
    res         = (rr2Result_t *)malloc((size_t)localCount * sizeof(rr2Result_t));
    dirArr      = (vec3_t *)malloc((size_t)localCount * sizeof(vec3_t));
    farArr      = (float *)malloc((size_t)localCount * sizeof(float));
    curOrigin   = (vec3_t *)malloc((size_t)localCount * sizeof(vec3_t));
    curMaxT     = (float *)malloc((size_t)localCount * sizeof(float));
    traveled    = (float *)malloc((size_t)localCount * sizeof(float));
    hitDist     = (float *)malloc((size_t)localCount * sizeof(float));
    resolvedArr = (qboolean *)malloc((size_t)localCount * sizeof(qboolean));
    blockedArr  = (qboolean *)malloc((size_t)localCount * sizeof(qboolean));
    degenerateArr = (qboolean *)malloc((size_t)localCount * sizeof(qboolean));
    fallbackArr = (qboolean *)malloc((size_t)localCount * sizeof(qboolean));
    subNearArr = (qboolean *)malloc((size_t)localCount * sizeof(qboolean));
    lastGeomArr = (int *)malloc((size_t)localCount * sizeof(int));
    activeList  = (int *)malloc((size_t)localCount * sizeof(int));
    rayBuf      = (rr2_ray_t *)malloc((size_t)localCount * sizeof(rr2_ray_t));
    hitBuf      = (rr2_hit_t *)malloc((size_t)localCount * sizeof(rr2_hit_t));

    if (!res || !dirArr || !farArr || !curOrigin || !curMaxT ||
        !traveled || !hitDist || !resolvedArr || !blockedArr ||
        !degenerateArr || !fallbackArr || !subNearArr || !lastGeomArr ||
        !activeList || !rayBuf || !hitBuf)
    {
        Error("RR2 dispatcher: failed to allocate per-batch storage "
              "(%d tickets)", localCount);
    }

    memset(res, 0, (size_t)localCount * sizeof(rr2Result_t));
    memset(resolvedArr, 0, (size_t)localCount * sizeof(qboolean));
    memset(blockedArr, 0, (size_t)localCount * sizeof(qboolean));
    memset(degenerateArr, 0, (size_t)localCount * sizeof(qboolean));
    memset(fallbackArr, 0, (size_t)localCount * sizeof(qboolean));
    memset(subNearArr, 0, (size_t)localCount * sizeof(qboolean));

    /* ---- conversion step ---- */

    for (i = 0; i < localCount; i++)
    {
        lightTicket_t *t = &tickets[first + i];
        vec3_t d;
        float length;

        if (writeResults)
        {
            #pragma omp atomic
            c_totalTrace++;
        }

        #pragma omp atomic
        c_rr2TicketsDispatched++;

        res[i].filter[0] = 1.0f;
        res[i].filter[1] = 1.0f;
        res[i].filter[2] = 1.0f;
        res[i].hitFraction = 1.0f;
        lastGeomArr[i] = -1; /* no previous-pass geometry yet */
#if RR2_VERIFY_DUMP
        res[i].filterChainCount = 0;
#endif
        VectorCopy(t->origin, res[i].hit);
        traveled[i] = 0.0f;
        hitDist[i] = 0.0f;

        VectorSubtract(t->end, t->origin, d);
        length = VectorLength(d);

        if (length < 0.0001f)
        {
            /* Degenerate ray: matches the scalar path exactly. passSolid is
             * NOT written (stays qfalse from memset; generation-time memset
             * makes this deterministic on both sides, audit finding 9).
             * The epilogue must NOT re-run the unblocked formula here:
             * origin + (end-origin)*1.0f is not bitwise equal to the
             * VectorCopy(origin) the scalar path writes. */
            degenerateArr[i] = qtrue;
            resolvedArr[i] = qtrue;
            blockedArr[i] = qfalse;
            continue;
        }

        VectorScale(d, 1.0f / length, dirArr[i]);
        farArr[i] = t->farClip > 0.0f ? t->farClip : length;

        if (farArr[i] <= 0.0f)
        {
            /* No positive ray interval: unblocked without dispatch. */
            resolvedArr[i] = qtrue;
            blockedArr[i] = qfalse;
            res[i].hit[0] = t->origin[0] + (t->end[0] - t->origin[0]) * 1.0f;
            res[i].hit[1] = t->origin[1] + (t->end[1] - t->origin[1]) * 1.0f;
            res[i].hit[2] = t->origin[2] + (t->end[2] - t->origin[2]) * 1.0f;
            continue;
        }

        /*
         * Gate C finding (2026-11-30 modeltest): the draft moved the origin by
         * tnear to emulate Embree's near clip. At world coordinates the
         * addition rounds at ulp(origin) (0.000122 .. 0.0156), putting the RR2
         * ray origin up to half an ulp OFF the Embree ray line and wobbling
         * the effective interval by more than the whole tnear. That produced
         * the passSolid flips (radiosity emitter plane sits only 0.001 beyond
         * the ray end) and the closest-hit distance mismatches.
         *
         * Corrected conversion: keep the Embree origin bitwise and use the
         * full Embree tfar as maxT. With the origin unmoved, dirArr is
         * bit-identical to the Embree ray direction (same VectorScale
         * expression) and maxT is bit-identical to Embree's tfar, so both
         * boundaries are exact. RR2 then tests (0, far] where Embree tests
         * [tnear, far]; the band (0, tnear) is assumed EMPTY: every ticket
         * origin is nudged >= SAMPLE_NUDGE (0.0625) off the geometry that
         * produced it, so no triangle lies within tnear of the origin. Gate C
         * verifies this assumption empirically via the passSolid mismatch
         * counter. Continuations still advance the origin (RR2 has no
         * tnear); each advance is >= the hit distance, so it is not subject
         * to the sub-ulp rounding that destroyed the tnear move.
         */
        VectorCopy(t->origin, curOrigin[i]);
        curMaxT[i] = farArr[i];
        traveled[i] = 0.0f;
        hitDist[i] = 0.0f;
        activeList[activeCount++] = i;
    }

    /* ---- continuation loop ---- */

    for (passIdx = 0;
         passIdx < RR2_MAX_CONTINUATION_PASSES && activeCount > 0 && !queryFailed;
         passIdx++)
    {
        int a;
        int nextCount = 0;

        for (a = 0; a < activeCount; a++)
        {
            int li = activeList[a];

            rayBuf[a].o[0] = curOrigin[li][0];
            rayBuf[a].o[1] = curOrigin[li][1];
            rayBuf[a].o[2] = curOrigin[li][2];
            rayBuf[a].o[3] = curMaxT[li];
            rayBuf[a].d[0] = dirArr[li][0];
            rayBuf[a].d[1] = dirArr[li][1];
            rayBuf[a].d[2] = dirArr[li][2];
            rayBuf[a].d[3] = 0.0f; /* time field; RR2 has no tnear */
            rayBuf[a].extra[0] = -1;
            rayBuf[a].extra[1] = 1;
            rayBuf[a].doBackfaceCulling = 0;
            rayBuf[a].padding = 0;
        }

        #pragma omp atomic
        c_rr2Passes++;

        if (!RR2_QueryIntersectionBatch(rayBuf, activeCount, hitBuf))
        {
            #pragma omp atomic
            c_rr2QueryFailures++;
            queryFailed = qtrue;
            break;
        }

        /* In-place compaction: we read activeList[a] before writing
         * activeList[nextCount] and nextCount <= a, so survivors move toward
         * the front of the array without clobbering unread entries. */
        for (a = 0; a < activeCount; a++)
        {
            int li = activeList[a];
            rr2_hit_t *h = &hitBuf[a];
            qboolean reject = qfalse;

            /*
             * Gate C run 2 finding: with the unmoved origin, RR2 accepts hits
             * in (0, tnear) that Embree REJECTS by near clip. Other geometry
             * (adjacent walls, single-sided trisoup) can pass arbitrarily
             * close to a nudged origin, so the band is NOT empty. RR2 cannot
             * skip-and-continue past a sub-tnear hit the way Embree's
             * traversal does, so such tickets fall back to the uncounted
             * scalar path, which reproduces Embree's semantics exactly.
             *
             * Gate C grate-map finding (chains): the check must apply to
             * EVERY pass, not just pass 0. The continuation advance
             * (hitDist + eps) can be ROUNDING-LOST at large world
             * coordinates — the per-component move is below an ulp, the
             * origin stays on the surface, and the next query re-hits the
             * SAME triangle at grazing incidence (re-hit distance =
             * eps/sin(theta), which can exceed the near clip). The chains
             * showed the same prim hit twice with u/v ~4 ulps apart and the
             * filter = tint^2.
             *
             * wfdm3 Gate D finding (perf): the BAND differs by pass. Pass 0
             * uses the ticket near clip (semantics: Embree near-clips those
             * hits, scalar is required). For pass >= 1 the full near-clip
             * band is over-conservative — the re-hit signature is a hit at
             * ~ZERO distance (the origin never actually moved; dumps showed
             * temp=0 / temp=-0), NOT a hit merely below tnear. A hit beyond
             * the advance epsilon after a real advance is a legitimate RR2
             * decision (the floor-graze class), not a clip-semantics case.
             * Radiosity emitter tickets live right on geometry, so the wide
             * band tripped on 4.5% of 1.09B tickets = 48.8M double-cost
             * scalar re-traces. Narrowing the pass >= 1 band to the advance
             * epsilon keeps the stuck-advance protection (temp ~ 0 always
             * falls back) while eliminating the false positives.
             */
            if (h->shapeid >= 0 && h->primid >= 0 &&
                h->primid < rr2FaceCount)
            {
                lightTicket_t *tn = &tickets[first + li];
                float band = (passIdx == 0)
                                 ? (tn->nearClip > 0.0f ? tn->nearClip : 0.0001f)
                                 : RR2_CONTINUATION_EPSILON;

                if (h->uvwt[3] < band)
                {
                    #pragma omp atomic
                    c_rr2SubNearFallbacks++;

#if RR2_VERIFY_DUMP
                    if (s_rr2SubNearDumpCount < 16)
                    {
                        s_rr2SubNearDumpCount++;
                        _printf("RR2 sub-near fallback: pass=%d testAll=%d band=%.9g "
                                "far=%.6f temp=%.9g origin=(%.3f %.3f %.3f) "
                                "end=(%.3f %.3f %.3f)\n",
                                passIdx,
                                tn->testAll, band, tn->farClip,
                                h->uvwt[3],
                                tn->origin[0], tn->origin[1], tn->origin[2],
                                tn->end[0], tn->end[1], tn->end[2]);
                    }
#endif
                    resolvedArr[li] = qtrue;
                    blockedArr[li] = qfalse;
                    subNearArr[li] = qtrue;
                    continue; /* resolved via scalar fallback after the loop */
                }
            }

            if (h->shapeid < 0)
            {
                /* MISS_MARKER: resolve as unblocked. Do NOT read uvwt. */
                resolvedArr[li] = qtrue;
                blockedArr[li] = qfalse;
            }
            else if (h->shapeid != RR2_UNIFIED_SHAPE_ID)
            {
                #pragma omp atomic
                c_rr2InvalidShapeIds++;
                resolvedArr[li] = qtrue;
                blockedArr[li] = qfalse;
            }
            else if (h->primid < 0 || h->primid >= rr2FaceCount)
            {
                #pragma omp atomic
                c_rr2InvalidPrimIds++;
                resolvedArr[li] = qtrue;
                blockedArr[li] = qfalse;
            }
            else
            {
                rr2PrimDesc_t *desc = &rr2Prims[h->primid];

                if (desc->geomId >= numDrawSurfaces)
                {
                    /* Brush-side geometry: Embree installs no filter there;
                     * the hit stands and blocks. */
                    reject = qfalse;
                }
                else
                {
                    /* Load-bearing check order (cross-audit finding #8):
                     * this lookup is only safe because the brush branch
                     * above already rejected geomId >= numDrawSurfaces. */
                    if (desc->geomId < 0 || desc->geomId >= numDrawSurfaces)
                        Error("RR2 classifier: geomId %d out of draw-surface "
                              "range [0,%d)", desc->geomId, numDrawSurfaces);

                    if (!rr2GeomNeedsFilter[desc->geomId])
                    {
                        /* Embree installed no filter on this geometry:
                         * the hit stands. */
                        reject = qfalse;
                    }
                    else
                    {
                        dsurface_t *ds = &drawSurfaces[desc->geomId];
                        shaderInfo_t *si =
                            localSurfaces[desc->geomId].si; // cached base shader
                        int patchshadowsFlag = tw ? tw->patchshadows : patchshadows;

                        reject = AlphaDecision(
                            desc->geomId,
                            ds,
                            si,
                            desc->primId,
                            h->uvwt[0],
                            h->uvwt[1],
                            tw,
                            patchshadowsFlag,
                            res[li].filter);

#if RR2_VERIFY_DUMP
                        /* Gate C debug: record the RR2 filter decision into
                         * the result chain (crossing-for-crossing comparison
                         * vs the Embree chain). */
                        if (res[li].filterChainCount < 4)
                        {
                            int cslot = res[li].filterChainCount++;
                            res[li].filterChainGeom[cslot] = (int)desc->geomId;
                            res[li].filterChainPrim[cslot] = (int)desc->primId;
                            res[li].filterChainU[cslot] = h->uvwt[0];
                            res[li].filterChainV[cslot] = h->uvwt[1];
                            res[li].filterChainAfter[cslot][0] = res[li].filter[0];
                            res[li].filterChainAfter[cslot][1] = res[li].filter[1];
                            res[li].filterChainAfter[cslot][2] = res[li].filter[2];
                        }
#endif
                    }
                }

                if (reject)
                {
                    float adv;

                    /*
                     * wfdm3 Gate D finding (perf): a continuation that re-hits
                     * the SAME geometry it just advanced past is a ray
                     * SKIMMING the surface (or ping-ponging between the two
                     * triangles of a quad) — per-pass progress is ~epsilon
                     * and the run measured maxDepth=3038 with ambient at
                     * 12,554 s vs 495 s on the scalar path. A ray legitimately
                     * crossing two separate filtered surfaces of the same
                     * drawsurf also lands here, which is SAFE: the scalar
                     * re-trace is bit-identical to Embree, only slower — the
                     * same trade as the sub-near band. Two passes is the
                     * cheapest unambiguous signature; anything deeper is
                     * thrash.
                     */
                    if (lastGeomArr[li] == (int)desc->geomId)
                    {
                        #pragma omp atomic
                        c_rr2ThrashFallbacks++;

                        resolvedArr[li] = qtrue;
                        blockedArr[li] = qfalse;
                        subNearArr[li] = qtrue; /* scalar re-trace below */
                        continue;
                    }
                    lastGeomArr[li] = (int)desc->geomId;

                    hitDist[li] = h->uvwt[3];
                    adv = hitDist[li] + RR2_CONTINUATION_EPSILON;

                    traveled[li] += adv;
                    curOrigin[li][0] += dirArr[li][0] * adv;
                    curOrigin[li][1] += dirArr[li][1] * adv;
                    curOrigin[li][2] += dirArr[li][2] * adv;
                    curMaxT[li] -= adv;

                    #pragma omp atomic
                    c_rr2Continuations++;

                    if (curMaxT[li] <= 0.0f)
                    {
                        /* Ray budget exhausted past a transparent hit:
                         * resolve as unblocked. */
                        resolvedArr[li] = qtrue;
                        blockedArr[li] = qfalse;
                    }
                    else
                    {
                        activeList[nextCount++] = li;
                    }
                }
                else
                {
                    /* Hit stands: blocked. Store the RR2 hit distance for the
                     * final epilogue. */
                    resolvedArr[li] = qtrue;
                    blockedArr[li] = qtrue;
                    hitDist[li] = h->uvwt[3];
                }
            }
        }

        activeCount = nextCount;
    }

    /* ---- overflow fallback (uncounted scalar variant, finding 27) ---- */

    if (activeCount > 0)
    {
        int a;

        for (a = 0; a < activeCount; a++)
        {
            int li = activeList[a];
            lightTicket_t *t = &tickets[first + li];

            /*
             * Gate C fix: the overflow fallback re-trace writes into the
             * ticket's OWN trace instead of a stack temporary. The re-trace
             * is bit-identical to the main Embree trace (same function,
             * inputs, and state), so this is a value-neutral overwrite —
             * and it keeps tw->trace ticket-embedded, which the
             * RR2_VERIFY_DUMP chain capture relies on.
             */
            memset(&t->trace, 0, sizeof(trace_t));
            TraceLine_Embree_Ranged(t->origin, t->end, &t->trace, t->testAll, tw,
                                    t->nearClip, t->farClip, qfalse /*countTrace*/);

            res[li].passSolid = t->trace.passSolid;
            res[li].filter[0] = t->trace.filter[0];
            res[li].filter[1] = t->trace.filter[1];
            res[li].filter[2] = t->trace.filter[2];
            res[li].hitFraction = t->trace.hitFraction;
            VectorCopy(t->trace.hit, res[li].hit);
            fallbackArr[li] = qtrue;

            #pragma omp atomic
            c_rr2MaxDepthReached++;
            #pragma omp atomic
            c_rr2OverflowFallbacks++;
        }
    }

    /* ---- sub-near fallback (Gate C run 2): scalar resolution for tickets
     * whose nearest RR2 hit sits inside Embree's rejected (0, tnear) band.
     * The scalar path reproduces Embree's skip-and-continue semantics
     * exactly, so these tickets get bitwise Embree results. ---- */

    for (i = 0; i < localCount; i++)
    {
        lightTicket_t *t;

        if (!subNearArr[i])
            continue;

        t = &tickets[first + i];

        /* Gate C fix: same ticket-embedded re-trace as the overflow fallback
         * above — the re-trace is bit-identical to the main Embree trace. */
        memset(&t->trace, 0, sizeof(trace_t));
        TraceLine_Embree_Ranged(t->origin, t->end, &t->trace, t->testAll, tw,
                                t->nearClip, t->farClip, qfalse /*countTrace*/);

        res[i].passSolid = t->trace.passSolid;
        res[i].filter[0] = t->trace.filter[0];
        res[i].filter[1] = t->trace.filter[1];
        res[i].filter[2] = t->trace.filter[2];
        res[i].hitFraction = t->trace.hitFraction;
        VectorCopy(t->trace.hit, res[i].hit);
        fallbackArr[i] = qtrue;
    }

    /* ---- epilogue + write/compare ---- */

    for (i = 0; i < localCount; i++)
    {
        lightTicket_t *t = &tickets[first + i];

        if (!resolvedArr[i])
        {
            /* Defensive: the continuation loop and the overflow fallback
             * together resolve every non-degenerate ticket. */
            resolvedArr[i] = qtrue;
            blockedArr[i] = qfalse;
        }

        /*
         * The epilogue formula runs only for tickets the RR2 path resolved.
         * Degenerate tickets keep the conversion-time values (VectorCopy
         * origin, matching the scalar path); overflow-fallback tickets keep
         * the scalar results copied above — recomputing either would destroy
         * bitwise parity.
         */
        if (!degenerateArr[i] && !fallbackArr[i])
        {
            if (!blockedArr[i])
            {
                res[i].passSolid = qfalse;
                res[i].hitFraction = 1.0f;
                res[i].hit[0] = t->origin[0] + (t->end[0] - t->origin[0]) * 1.0f;
                res[i].hit[1] = t->origin[1] + (t->end[1] - t->origin[1]) * 1.0f;
                res[i].hit[2] = t->origin[2] + (t->end[2] - t->origin[2]) * 1.0f;
            }
            else if (t->testAll)
            {
                /*
                 * Closest-hit lane. With the unmoved-origin conversion,
                 * traveled is the distance already consumed by continuations
                 * and hitDist is measured from the CURRENT origin, so
                 * originalDistance = traveled + hitDist is the distance from
                 * the ORIGINAL origin — the same reference point Embree's
                 * tfar uses. (Gate C fix: the draft added nearArr[i]; the
                 * tnear term is gone because the origin is no longer moved.)
                 */
                float originalDistance = traveled[i] + hitDist[i];

                res[i].passSolid = qtrue;
                res[i].hitFraction = originalDistance / farArr[i];
                res[i].hit[0] = t->origin[0] + (t->end[0] - t->origin[0]) * res[i].hitFraction;
                res[i].hit[1] = t->origin[1] + (t->end[1] - t->origin[1]) * res[i].hitFraction;
                res[i].hit[2] = t->origin[2] + (t->end[2] - t->origin[2]) * res[i].hitFraction;
            }
            else
            {
                /* Occlusion lane: current Embree semantics discard the hit
                 * distance (finding 11). */
                res[i].passSolid = qtrue;
                res[i].hitFraction = 0.0f;
                res[i].hit[0] = t->origin[0] + (t->end[0] - t->origin[0]) * 0.0f;
                res[i].hit[1] = t->origin[1] + (t->end[1] - t->origin[1]) * 0.0f;
                res[i].hit[2] = t->origin[2] + (t->end[2] - t->origin[2]) * 0.0f;
            }
        }

        if (writeResults)
        {
            t->trace.passSolid = res[i].passSolid;
            t->trace.filter[0] = res[i].filter[0];
            t->trace.filter[1] = res[i].filter[1];
            t->trace.filter[2] = res[i].filter[2];
            t->trace.hitFraction = res[i].hitFraction;
            VectorCopy(res[i].hit, t->trace.hit);
        }
        else
        {
            /* Validation: strict bitwise compare against the Embree result. */
            if (res[i].passSolid != t->trace.passSolid)
            {
                #pragma omp atomic
                c_rr2MismatchesPassSolid++;

#if RR2_VERIFY_DUMP
                if (s_rr2SolidDumpCount < 16)
                {
                    vec3_t dumpDir;
                    s_rr2SolidDumpCount++;
                    VectorSubtract(t->end, t->origin, dumpDir);
                    _printf("RR2 solid mismatch: testAll=%d near=%.6f "
                            "far=%.6f len=%.3f "
                            "embree(solid=%d frac=%.9g) "
                            "rr2(solid=%d frac=%.9g) "
                            "origin=(%.3f %.3f %.3f) end=(%.3f %.3f %.3f)\n",
                            t->testAll, t->nearClip, t->farClip,
                            (double)VectorLength(dumpDir),
                            t->trace.passSolid, t->trace.hitFraction,
                            res[i].passSolid, res[i].hitFraction,
                            t->origin[0], t->origin[1], t->origin[2],
                            t->end[0], t->end[1], t->end[2]);
                    Rr2DebugIdentifyEmbreeBlocker(t->origin, t->end,
                                                  t->nearClip, t->farClip);
                }
#endif
            }

            if (!Rr2FloatBitsEqual(res[i].filter[0], t->trace.filter[0]) ||
                !Rr2FloatBitsEqual(res[i].filter[1], t->trace.filter[1]) ||
                !Rr2FloatBitsEqual(res[i].filter[2], t->trace.filter[2]))
            {
                #pragma omp atomic
                c_rr2MismatchesFilter++;

#if RR2_VERIFY_DUMP
                /*
                 * Gate C: filter mismatches were ZERO on modeltest (no alpha
                 * geometry). The first alpha-bearing map exercises the
                 * continuation path AND RR2's recomputed barycentrics, which
                 * can sample a different texture texel at UV boundaries than
                 * Embree's in-intersection barycentrics. Dump the first few
                 * so the divergence class is identifiable.
                 */
                if (s_rr2FilterDumpCount < 16)
                {
                    int cc;
                    s_rr2FilterDumpCount++;
                    _printf("RR2 filter mismatch: testAll=%d "
                            "embree(solid=%d filter=%.9g %.9g %.9g) "
                            "rr2(solid=%d filter=%.9g %.9g %.9g) "
                            "origin=(%.3f %.3f %.3f) end=(%.3f %.3f %.3f)\n",
                            t->testAll,
                            t->trace.passSolid,
                            t->trace.filter[0], t->trace.filter[1], t->trace.filter[2],
                            res[i].passSolid,
                            res[i].filter[0], res[i].filter[1], res[i].filter[2],
                            t->origin[0], t->origin[1], t->origin[2],
                            t->end[0], t->end[1], t->end[2]);

                    _printf("  embree chain n=%d:", t->dbgFilterCount);
                    for (cc = 0; cc < t->dbgFilterCount; cc++)
                    {
                        _printf(" (g%d p%d u%.9g v%.9g -> %.9g %.9g %.9g)",
                                t->dbgFilterGeom[cc], t->dbgFilterPrim[cc],
                                t->dbgFilterU[cc], t->dbgFilterV[cc],
                                t->dbgFilterAfter[cc][0], t->dbgFilterAfter[cc][1],
                                t->dbgFilterAfter[cc][2]);
                    }
                    _printf("\n");

                    _printf("  rr2 chain    n=%d:", res[i].filterChainCount);
                    for (cc = 0; cc < res[i].filterChainCount; cc++)
                    {
                        _printf(" (g%d p%d u%.9g v%.9g -> %.9g %.9g %.9g)",
                                res[i].filterChainGeom[cc], res[i].filterChainPrim[cc],
                                res[i].filterChainU[cc], res[i].filterChainV[cc],
                                res[i].filterChainAfter[cc][0], res[i].filterChainAfter[cc][1],
                                res[i].filterChainAfter[cc][2]);
                    }
                    _printf("\n");

                    /*
                     * Grate-map forensics: replicate AlphaDecision's exact
                     * s/t computation from the LAST captured u/v and the
                     * triangle's vertex st, then report the sampled texel,
                     * its alpha, and the alpha of the 4-neighbourhood — so
                     * the hole/tint boundary proximity is visible directly
                     * in the dump.
                     */
                    if (res[i].filterChainCount > 0)
                    {
                        int lastGeom = res[i].filterChainGeom[res[i].filterChainCount - 1];
                        int lastPrim = res[i].filterChainPrim[res[i].filterChainCount - 1];
                        float lastU = res[i].filterChainU[res[i].filterChainCount - 1];
                        float lastV = res[i].filterChainV[res[i].filterChainCount - 1];

                        if (lastGeom >= 0 && lastGeom < numDrawSurfaces)
                        {
                            dsurface_t *fds = &drawSurfaces[lastGeom];
                            shaderInfo_t *fsi =
                                localSurfaces[lastGeom].si; // cached base shader
                            float st0[2], st1[2], st2[2];
                            qboolean stOk = qfalse;

                            if (fds->surfaceType != MST_PATCH)
                            {
                                int vi0 = drawIndexes[fds->firstIndex + lastPrim * 3 + 0] + fds->firstVert;
                                int vi1 = drawIndexes[fds->firstIndex + lastPrim * 3 + 1] + fds->firstVert;
                                int vi2 = drawIndexes[fds->firstIndex + lastPrim * 3 + 2] + fds->firstVert;
                                st0[0] = drawVerts[vi0].st[0]; st0[1] = drawVerts[vi0].st[1];
                                st1[0] = drawVerts[vi1].st[0]; st1[1] = drawVerts[vi1].st[1];
                                st2[0] = drawVerts[vi2].st[0]; st2[1] = drawVerts[vi2].st[1];
                                stOk = qtrue;
                            }
                            else
                            {
                                RTCGeometry pgeom = rtcGetGeometry(g_scene, lastGeom);
                                if (pgeom)
                                {
                                    const unsigned char *pvbase =
                                        (const unsigned char *)rtcGetGeometryBufferData(pgeom, RTC_BUFFER_TYPE_VERTEX, 0);
                                    unsigned int *pidx =
                                        (unsigned int *)rtcGetGeometryBufferData(pgeom, RTC_BUFFER_TYPE_INDEX, 0);
                                    if (pvbase && pidx)
                                    {
                                        int pv;
                                        size_t pvstride = sizeof(drawVert_t);
                                        for (pv = 0; pv < 3; pv++)
                                        {
                                            const drawVert_t *pdv =
                                                (const drawVert_t *)(pvbase + (size_t)pidx[lastPrim * 3 + pv] * pvstride);
                                            if (pv == 0) { st0[0] = pdv->st[0]; st0[1] = pdv->st[1]; }
                                            else if (pv == 1) { st1[0] = pdv->st[0]; st1[1] = pdv->st[1]; }
                                            else { st2[0] = pdv->st[0]; st2[1] = pdv->st[1]; }
                                        }
                                        stOk = qtrue;
                                    }
                                }
                            }

                            if (stOk && fsi->pixels && fsi->width > 0 && fsi->height > 0)
                            {
                                float fs = (1.0f - lastU - lastV) * st0[0] + lastU * st1[0] + lastV * st2[0];
                                float ft = (1.0f - lastU - lastV) * st0[1] + lastU * st1[1] + lastV * st2[1];
                                int gx, gy;

                                fs = fs - floor(fs);
                                ft = 1.0f - (ft - floor(ft));
                                gx = (int)(fs * fsi->width);
                                gy = (int)(ft * fsi->height);
                                if (gx < 0) gx = 0; else if (gx >= fsi->width) gx = fsi->width - 1;
                                if (gy < 0) gy = 0; else if (gy >= fsi->height) gy = fsi->height - 1;

                                _printf("  grate texel: surf=%d shader w=%d h=%d "
                                        "s=%.9g t=%.9g texel=(%d,%d) "
                                        "rgba=(%d %d %d %d) "
                                        "alphaN(x±1)=%d,%d alphaN(y±1)=%d,%d\n",
                                        lastGeom, fsi->width, fsi->height,
                                        fs, ft, gx, gy,
                                        fsi->pixels[4 * (gy * fsi->width + gx) + 0],
                                        fsi->pixels[4 * (gy * fsi->width + gx) + 1],
                                        fsi->pixels[4 * (gy * fsi->width + gx) + 2],
                                        fsi->pixels[4 * (gy * fsi->width + gx) + 3],
                                        fsi->pixels[4 * (gy * fsi->width + (gx > 0 ? gx - 1 : 0)) + 3],
                                        fsi->pixels[4 * (gy * fsi->width + (gx < fsi->width - 1 ? gx + 1 : fsi->width - 1)) + 3],
                                        fsi->pixels[4 * ((gy > 0 ? gy - 1 : 0) * fsi->width + gx) + 3],
                                        fsi->pixels[4 * ((gy < fsi->height - 1 ? gy + 1 : fsi->height - 1) * fsi->width + gx) + 3]);
                            }
                        }
                    }
                }
#endif
            }

            if (!Rr2FloatBitsEqual(res[i].hitFraction, t->trace.hitFraction))
            {
                #pragma omp atomic
                c_rr2MismatchesHitFraction++;

                /*
                 * Run 4 finding: the maxDelta must measure the PURE distance
                 * class. Solid-flip rays trivially produce the maximum
                 * possible delta (blocked frac=0 vs miss frac=1, hit=origin
                 * vs hit=end — up to the ray length), which masked the ulp
                 * measurement. Only solid-agreeing tickets update the max.
                 */
                if (res[i].passSolid == t->trace.passSolid)
                {
                    float d = (float)fabs(res[i].hitFraction - t->trace.hitFraction);

                    #pragma omp critical
                    {
                        if (d > s_rr2MaxFracDelta)
                            s_rr2MaxFracDelta = d;
                    }
                }
            }

            if (!Rr2FloatBitsEqual(res[i].hit[0], t->trace.hit[0]) ||
                !Rr2FloatBitsEqual(res[i].hit[1], t->trace.hit[1]) ||
                !Rr2FloatBitsEqual(res[i].hit[2], t->trace.hit[2]))
            {
                vec3_t hd;
                float d;

                #pragma omp atomic
                c_rr2MismatchesHit++;

                if (res[i].passSolid == t->trace.passSolid)
                {
                    VectorSubtract(res[i].hit, t->trace.hit, hd);
                    d = VectorLength(hd);

                    #pragma omp critical
                    {
                        if (d > s_rr2MaxHitDelta)
                            s_rr2MaxHitDelta = d;
                    }
                }
            }
        }
    }

    /* ---- validation failure policy (plan §4.9) ---- */

    if (queryFailed && !writeResults)
    {
        _printf("RR2 verification: query failure detected; "
                "disabling RR2 verification for this run.\n");
        rr2VerifyActive = qfalse;
    }

    /* ---- free ---- */

    free(res);         res = NULL;
    free(dirArr);      dirArr = NULL;
    free(farArr);      farArr = NULL;
    free(curOrigin);   curOrigin = NULL;
    free(curMaxT);     curMaxT = NULL;
    free(traveled);    traveled = NULL;
    free(hitDist);     hitDist = NULL;
    free(resolvedArr); resolvedArr = NULL;
    free(blockedArr);  blockedArr = NULL;
    free(degenerateArr); degenerateArr = NULL;
    free(fallbackArr); fallbackArr = NULL;
    free(subNearArr);  subNearArr = NULL;
    free(lastGeomArr); lastGeomArr = NULL;
    free(activeList);  activeList = NULL;
    free(rayBuf);      rayBuf = NULL;
    free(hitBuf);      hitBuf = NULL;
}

/*
====================
TraceLineBatchRR2 / TraceLineBatchRR2Verify

Production dispatch writes results into the tickets (RR2_ENABLE_DISPATCH).
Validation mirrors the batch and compares against the Embree results.
====================
*/

#if RR2_ENABLE_DISPATCH
/* Production dispatch writes results into the tickets. Compiled out until
 * Gate D (plan §12.4) so the default build carries no dead code. */
static void TraceLineBatchRR2(lightTicket_t *tickets, int first, int count, traceWork_t *tw)
{
    Rr2RunTicketBatchCore(tickets, first, count, tw, qtrue);
}
#endif

static void TraceLineBatchRR2Verify(lightTicket_t *tickets, int first, int count, traceWork_t *tw)
{
    Rr2RunTicketBatchCore(tickets, first, count, tw, qfalse);
}

/*
====================
PrintRR2VerificationSummary

Called once after LightMain() completes (all ticket stages done).
====================
*/
void PrintRR2StageSummary(const char *stageTag)
{
    /* Silent unless RR2 is actually in play: a default Embree run would
     * otherwise print four all-zero lines per stage. Verify mode
     * (-rr2verify) and production dispatch (c_rr2TicketsDispatched > 0)
     * always print — the per-stage lines are the Gate C evidence, so they
     * are deliberately NOT gated behind -v. */
    if (!rr2VerifyActive && c_rr2TicketsDispatched == 0)
        return;

    _printf("RR2 verify %s: dispatched=%lld passes=%lld subNearFallbacks=%lld "
            "solid=%lld filter=%lld frac=%lld hit=%lld "
            "maxDelta(frac=%.3g hitUnits=%.3g)\n",
            stageTag, c_rr2TicketsDispatched, c_rr2Passes,
            c_rr2SubNearFallbacks,
            c_rr2MismatchesPassSolid, c_rr2MismatchesFilter,
            c_rr2MismatchesHitFraction, c_rr2MismatchesHit,
            s_rr2MaxFracDelta, s_rr2MaxHitDelta);

    /*
     * Per-stage dump budgets: without this, TraceGrid's flips consume the
     * global 16-slot caps and later stages (TraceLights has the largest
     * solid-flip population) never dump. Each stage gets fresh slots.
     */
    s_rr2SolidDumpCount = 0;
    s_rr2SubNearDumpCount = 0;
    s_rr2FilterDumpCount = 0;
}

void PrintRR2VerificationSummary(void)
{
    _printf("RR2 verify: dispatched=%lld passes=%lld continuations=%lld "
            "maxDepth=%lld overflow=%lld invalidShape=%lld invalidPrim=%lld "
            "queryFail=%lld subNearFallbacks=%lld thrashFallbacks=%lld "
            "mismatches(solid=%lld filter=%lld frac=%lld hit=%lld)\n",
            c_rr2TicketsDispatched, c_rr2Passes, c_rr2Continuations,
            c_rr2MaxDepthReached, c_rr2OverflowFallbacks,
            c_rr2InvalidShapeIds, c_rr2InvalidPrimIds, c_rr2QueryFailures,
            c_rr2SubNearFallbacks, c_rr2ThrashFallbacks,
            c_rr2MismatchesPassSolid, c_rr2MismatchesFilter,
            c_rr2MismatchesHitFraction, c_rr2MismatchesHit);

    if (c_rr2MismatchesPassSolid || c_rr2MismatchesFilter ||
        c_rr2MismatchesHitFraction || c_rr2MismatchesHit ||
        c_rr2InvalidShapeIds || c_rr2InvalidPrimIds ||
        c_rr2OverflowFallbacks || c_rr2QueryFailures)
    {
        _printf("RR2 verify: GATE C NOT CLEAN — production dispatch stays disabled.\n");
    }
    else if (c_rr2TicketsDispatched > 0)
    {
        _printf("RR2 verify: GATE C CLEAN (per-ticket bit comparison passed).\n");
    }
}


/*
=============
CleanupTrace

Releases Embree resources
=============
*/
void CleanupTrace(void)
{
    if (g_scene)
    {
        rtcReleaseScene(g_scene);
        g_scene = NULL;
    }
    if (g_device)
    {
        rtcReleaseDevice(g_device);
        g_device = NULL;
    }
}
