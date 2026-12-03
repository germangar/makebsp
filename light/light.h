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

#include "../common/bspfile.h"
#include "lightdata.h"
#include "../common/cmdlib.h"
#include "../common/mathlib.h"
#include "../common/polylib.h"
#include "../common/scriplib.h"
#include "../common/threads.h"
#include "../shared/globals.h"
#include "../shared/mesh.h"
#include "../shared/shaders.h"
#include <embree4/rtcore.h>
#include <CL/cl.h>

extern RTCDevice g_device;
extern RTCScene g_scene;

extern cl_platform_id g_clPlatform;
extern cl_device_id g_clDevice;
extern cl_context g_clContext;
extern cl_command_queue g_clQueue;

extern qboolean useOpenCL;
extern qboolean openclEnabled;
extern qboolean g_fast;
extern float   ambient_color_scale;

extern qboolean    directonly;
extern qboolean    radiosityonly;
extern qboolean    ambientonly;
extern qboolean    upscale;
extern float       deluxeAmbientExaggerate;
extern float       deluxeRadiosityExaggerate;

/*
 * GpuPlanarSurface — CPU-side mirror of the struct in lm_common.cl.
 * Must stay layout-identical (64 bytes, all float/int).
 */
typedef struct
{
	float originX, originY, originZ;
	float vecs0X, vecs0Y, vecs0Z;
	float vecs1X, vecs1Y, vecs1Z;
	float invMagSq0, invMagSq1;
	int width, height;
	int lmNum;
	int lmOffX, lmOffY;
} GpuPlanarSurface_t;

/*
 * GpuLightmapState — persistent GPU buffers shared by all post-processing
 * filter kernels (AA, Smooth, and any future filters).
 * Lifetime: BuildPlanarSurfaceIndex() → GpuLightmapState_Upload() →
 *           [kernel dispatches] → GpuLightmapState_Download() →
 *           GpuLightmapState_Free() → FreePlanarSurfaceIndex()
 */
typedef struct
{
	/* Ping-pong atlas buffers (float RGB).                        */
	/* Input for each pass is atlasA when pingIsA==1, atlasB when 0 */
	cl_mem atlasA;
	cl_mem atlasB;

	/* Ping-pong deluxe direction buffers (float RGB, same layout) */
	cl_mem deluxeA;
	cl_mem deluxeB;

	/* Ping-pong surface normal buffers (float RGB, same layout)   */
	cl_mem normalA;
	cl_mem normalB;

	/* Alpha validity mask (uchar, 0 = invalid texel)              */
	cl_mem maskBuf;

	/* Planar surface metadata (GpuPlanarSurface[])                */
	cl_mem surfacesBuf;

	/* Partner adjacency in CSR layout                             */
	cl_mem partnerData;	   /* int[] flat partner indices          */
	cl_mem partnerOffsets; /* int[numPlanarSurfaces+1]            */

	/* Per-texel lookup tables (all indexed by flat atlas pixel)   */
	cl_mem validList;	   /* int[numValid] — valid texel indices */
	cl_mem radiiBuf;	   /* float[numPlanarSurfaces] */
	cl_mem pixelToSurface; /* int[totalPixels] -> surface index  */
	cl_mem pixelToX;	   /* int[totalPixels] -> local x        */
	cl_mem pixelToY;	   /* int[totalPixels] -> local y        */

	int numPlanarSurfaces;
	int numValid;
	int totalAtlasPixels;
	int pingIsA; /* 1 = atlasA is current output       */
	int upscale; /* 1 = native, 2 = 2x resolution, etc. */
} GpuLightmapState;

extern GpuLightmapState g_gpuLM;

void InitOpenCL(void);
void ShutdownOpenCL(void);
extern cl_device_type g_clDeviceType;
cl_program BuildOpenCLProgram(const char *filename, const char *options);
cl_program BuildOpenCLProgramWithCommon(const char *filename, const char *options);
void GpuLightmapState_Upload(void);
void GpuLightmapState_Download(void);
void GpuLightmapState_Free(void);

/*
 * Phase 12 — RR2/OpenCL ticket dispatcher (studies/phase12_rr2_dispatcher_plan.md).
 * Production dispatch stays compile-time disabled until Gate D.
 */
#ifndef RR2_ENABLE_DISPATCH
#define RR2_ENABLE_DISPATCH 1
#endif

extern long long c_rr2UnifiedVertices;
extern long long c_rr2UnifiedFaces;
extern long long c_rr2Primitives;
extern long long c_rr2EmptySceneSkips;
extern long long c_rr2TicketsDispatched;
extern long long c_rr2Passes;
extern long long c_rr2Continuations;
extern long long c_rr2MaxDepthReached;
extern long long c_rr2OverflowFallbacks;
extern long long c_rr2ThrashFallbacks;
extern long long c_rr2InvalidShapeIds;
extern long long c_rr2InvalidPrimIds;
extern long long c_rr2MismatchesPassSolid;
extern long long c_rr2MismatchesFilter;
extern long long c_rr2MismatchesHitFraction;
extern long long c_rr2MismatchesHit;
extern long long c_rr2QueryFailures;
extern long long c_rr2SubNearFallbacks;
void PrintRR2VerificationSummary(void);
void PrintRR2StageSummary(const char *stageTag);

#define SAMPLE_NUDGE 0.0625f
#define SPOTLIGHT_SOFTNESS_RANGE 128.0f

/* These values have been manually calibrated.
If the distance falloff calculation changes they would need to be recalibrated */
#define MIN_LIGHT_ADD game->minLightAdd
#define MIN_RADIOSITY_EMITTER_ADD 0.0002f
#define MIN_RADIOSITY_EMITTER_GROUP_ADD MIN_RADIOSITY_EMITTER_ADD
#define MIN_DELUXE_ENERGY 0.001f

#define UPSCALE_FACTOR 2
#define GUTTER 1
typedef enum
{
	emit_point,
	emit_area,
	emit_spotlight,
	emit_sun
} emittype_t;

#define DEFAULT_ATTN_OFFSET 16.0f



/*
================
CalculateLightReach

Calculates the distance at which a light's contribution falls below threshold.
If area > 0, it uses the area-light formula (Lambertian).
If area <= 0, it uses the point-light formula.
================
*/
static inline float CalculateLightReach(float area, float intensity, float threshold, float offset, attenuationModel_t model)
{
	if (intensity <= 0 || threshold <= 0)
	{
		return 0.0f;
	}
	
    float reach = 0.0f;
    switch (model)
    {
        case ATTENUATION_UNREAL:
        case ATTENUATION_SMOOTHSTEP:
        case ATTENUATION_INVERSE_SQUARE:
        case ATTENUATION_INVERSE_SQUARE_PI:
            if (area > 0)
                reach = (float)sqrt((area * intensity) / threshold);
            else
                reach = (float)sqrt(intensity / threshold);
            break;
        case ATTENUATION_INVERSE:
            // reach is where energy falls to min_light_add: I/d = threshold -> d = I/threshold
            if (area > 0)
                reach = (area * intensity) / threshold;
            else
                reach = intensity / threshold;
            break;
        case ATTENUATION_LINEAR:
            // reach is where formula hits zero: I*0.000125 - d = 0 -> d = I*0.000125
            // subtract threshold as a small guard
            if (area > 0)
                reach = (area * intensity * 0.000125f) - threshold;
            else
                reach = (intensity * 0.000125f) - threshold;
            break;
    }
    
    reach -= offset;
    return (reach > 0.0f) ? reach : 0.0f;
}

/*
================
CalculateRadiosityLightReach

Specialized version for Radiosity emitters that accounts for the 1/PI factor
in the physical form factor formula used in radiosity.c.
================
*/
static inline float CalculateRadiosityLightReach(float area, float intensity, float threshold)
{
	if (intensity <= 0 || threshold <= 0)
	{
		return 0.0f;
	}
	if (area > 0)
	{
		return (float)sqrt((area * intensity) / (M_PI * threshold));
	}
	else
	{
		return (float)sqrt(intensity / (M_PI * threshold));
	}
}

typedef struct light_s
{
	struct light_s *next;
	emittype_t type;
	struct shaderInfo_s *si;

	vec3_t origin;
	vec3_t normal; // for surfaces, spotlights, and suns
	float dist;	   // plane location along normal

	attenuationModel_t attenuationModel;
	int photons;
	int style;
	vec3_t color;
	float radiusByDist; // for spotlights
	float coneSoftness; // scalar for edge transition
	float attnSoftnessRange; // distance-based fade range for attenuation
	float min_light_add; // specific cutoff energy limit for this light
	float fadeout; // percentage of reach to fade (0.0 to 1.0)
	float prestep; // singularity offset (distance)
	int familyCount; // Number of subdivided lights in this light's family

	qboolean twosided; // fog lights both sides
	qboolean noDeluxeInfluence;
	float gridAmbientScale; // scales light contribution to grid ambient component
	float gridDirectScale; // scales light contribution to grid direct component
	float gridMaxAmbient; // absolute luma ceiling on grid ambient contribution (0 = derived family budget)
	float gridMaxDirect; // absolute luma ceiling on grid direct contribution (0 = uncapped)

	winding_t *w;
	float area;		  // pre-calculated winding area (for seam fix)
	vec3_t emitColor; // full out-of-gamut value
	float reach;	  // pre-calculated max distance
} light_t;

/*
================
CalculateAttenuation

Calculates distance-based energy decay.
================
*/
static inline float CalculateAttenuation(const light_t *light, float dist, attenuationModel_t model, float offset)
{
    float energy = 0.0f;
    float d = dist + offset;
    
    switch (model) {
        case ATTENUATION_INVERSE_SQUARE:
            energy = light->photons / (d * d);

            // The cut happens unconditionally by energy (fast & precise)
            if (energy <= light->min_light_add)
            {
                return 0.0f;
            }

            if (light->attnSoftnessRange > 0.0f)
            {
                // Then from the energy limit, we soften backwards purely by physical distance
                float fadeStartDist = light->reach - light->attnSoftnessRange;
                if (dist > fadeStartDist)
                {
                    float fadeScale = (light->reach - dist) / light->attnSoftnessRange;
                    energy *= fadeScale;
                }
            }
            break;
        case ATTENUATION_UNREAL:
        {
            float distRatio = dist / light->reach;
            if (distRatio >= 1.0f) return 0.0f;
            float distRatio4 = distRatio * distRatio * distRatio * distRatio;
            float window = 1.0f - distRatio4;
            if (window < 0.0f) window = 0.0f;
            window = window * window;
            energy = (light->photons / (d * d)) * window;
            break;
        }
        case ATTENUATION_SMOOTHSTEP:
        {
            float distRatio = dist / light->reach;
            if (distRatio >= 1.0f) return 0.0f;
            float window = 1.0f - (distRatio * distRatio);
            float norm = (offset * offset);
            if (norm <= 0.0f) norm = 1.0f;
            energy = light->photons * (window * window) / norm;
            break;
        }
        case ATTENUATION_INVERSE_SQUARE_PI:
            energy = light->photons / (M_PI * d * d);
            break;
        case ATTENUATION_INVERSE:
            energy = light->photons / d;

            if (energy <= light->min_light_add)
            {
                return 0.0f;
            }

            if (light->attnSoftnessRange > 0.0f)
            {
                float fadeStartDist = light->reach - light->attnSoftnessRange;
                if (dist > fadeStartDist)
                {
                    float fadeScale = (light->reach - dist) / light->attnSoftnessRange;
                    energy *= fadeScale;
                }
            }
            break;
        case ATTENUATION_LINEAR:
            energy = (light->photons * 0.000125f) - d;
            // no cutoff check needed: formula naturally reaches zero at finite distance
            break;
    }
    
    return (energy > 0.0f) ? energy : 0.0f;
}

#define LIGHTGRID_SUN_AMBIENT_MAX_LUMA 40.0f
extern vec3_t sunDirection, sunLight, ambientColor;
extern qboolean hasSun;
extern float sunGridAmbientScale, sunGridDirectScale;
extern float sunGridMaxAmbient, sunGridMaxDirect;
extern vec3_t skyColor, groundColor;    // hemisphere ambient colors
extern float  *maoAmbient;             // [numGridPoints*3] pre-baked ambient RGB
extern float  *maoDir;                 // [numGridPoints*3] pre-baked ambient direction
extern float  *gridResolvedOrigins;    // [numGridPoints*3] per-cell sampling origin (lattice point, or the relocated open point for solid cells)
extern int     ambient_samples;         // hemisphere rays per grid point in the MAO probe pass (default 32)
extern float   ambient_testradius;      // max ray length in world units (default 512)
extern float   ambient_gatheradius;   // radius for gathering from irradiance probes (default 256)
extern qboolean ambient_enabled;         // true if sky/ground color is non-zero
extern int numSkyBrushes;
extern int *surfaceWorkOrder;
extern int numLights;
extern vec3_t gridMins, gridSize;
extern int gridBounds[3], numGridPoints;

float CalculateShadingModel(float dot);

extern float *lightFloats;
extern float *deluxeFloats;
extern int *lightSurfaceIndex;
extern byte *lightAlphaMask;
extern byte *unreachableMask;

extern qboolean debugLightmaps;
extern qboolean debugLightmapsAlpha;

extern vec3_t *texelOrigins;
extern vec3_t *texelNormals;

// Phase 11: per-surface direct supersample geometry cache. Only ss > 0
// samples are stored; the center cache above remains untouched.
typedef struct
{
	vec3_t origin;
	vec3_t normal;
	byte valid; // 0 = invalid/unused; 1 = valid even if normal is zero
} supersampleRecord_t;

typedef struct
{
	int width;
	int height;
	int samples; // actualSamples: 8 or 16; record stride is samples - 1
	int scale;
	int gutter;
	float jitterRadius;
	float cullSampleSize;
	size_t records;
	supersampleRecord_t *data;
} supersampleCache_t;

void FreeSupersampleGeometryCache(void);

//===============================================================

// light.c
typedef struct
{
	// local data
	vec3_t origin;	  // Bounding sphere center
	float radius;	  // Bounding sphere radius
	float maxReach;	  // Radiosity culling reach
	int emitterStart; // Radiosity emitter indexing
	int emitterCount;
	vec3_t entityOrigin; // Offset for inline models
	qboolean isEntity;	 // Entity membership flag
	qboolean isPlanarDerived;
	mesh_t *patchMesh; // Cached geometry for MST_PATCH
    int radInterval;

	// sidecar data
	float smoothingRadius;
    shaderInfo_t *si_override;
    shaderInfo_t *si; // cached base shader for dshaders[shaderNum] (no override)

    // vertex color & alpha override
    qboolean overrideVertexColor;
    vec3_t vertexColor;
    qboolean overrideVertexAlpha;
    float vertexAlpha;
    float superSampleRadius;
    int upscale;
    qboolean castShadows;
    float sampleSize;
    char smoothgroup[32];
} localSurface_t;
extern localSurface_t *localSurfaces;
extern qboolean *brushCastsShadow;
void BuildLocalSurfaces(void);

typedef struct
{
	qboolean passSolid;
	vec3_t filter; // starts out 1.0, 1.0, 1.0, may be reduced if
				   // transparent surfaces are crossed

	vec3_t hit;		   // the impact point of a completely opaque surface
	float hitFraction; // 0 = at start, 1.0 = at end
} trace_t;

typedef struct
{
	vec3_t start, end;
	int numOpenLeafs;

	trace_t *trace;
	int patchshadows;
	qboolean forceFrontOnly;
	qboolean isLightgrid;
	int ignoreSurface;
} traceWork_t;

// ---------------------------------------------------------------------------
// Ticket wavefront (Phase 1): ray-request record and per-worker batch.
// See studies/wavefront_ticket_embree_plan.md §3.2/§3.3 and §6 Phase 1.
// A ticket is one ray request = (texel, ss, sun/light). The batch helpers
// are declared non-static so uncalled code cannot trigger -Wunused-function;
// they are unused until the Phase 3 conversion of TraceLights().
// ---------------------------------------------------------------------------

/*
 * Compile-time Gate C dump switch. The dump code lives in light_trace.c; the
 * per-ticket storage below is only needed when the dump is enabled. Move the
 * default here so every translation unit agrees on sizeof(lightTicket_t).
 * Builds may override with -DRR2_VERIFY_DUMP=1, but only GLOBALLY: the flag
 * changes the ticket layout, so a per-file define would corrupt the batch.
 */
#ifndef RR2_VERIFY_DUMP
#define RR2_VERIFY_DUMP 0
#endif

typedef struct lightTicket_s {
	const light_t *light;          // NULL => sun ticket
	int            texelIdx;       // (i,j) in the surface sample grid (fold target)
	int            ssIdx;          // supersample index within the texel

	// trace request
	vec3_t         origin;         // the sample's nudged base position
	vec3_t         normal;         // the sample's normal (area dot, deluxe sub-dir init)
	vec3_t         end;            // light->origin, or the sun far point
	float          dist;           // origin->light (area fade, point attenuation)

	// prepared, trace-independent contribution inputs (Phase 2 split)
	vec3_t         dir;            // normalized origin->light (area/point); sun uses sunDirection
	float          add;            // point/spot only: attenuation * coneScale
	float          angle;          // sun: SunToPlane falloff; point/spot: surfaceAngle
	qboolean       applyColorFilter; // sun only (direct path: always qtrue)
	qboolean       testAll;        // sun traces with qtrue (SunToPoint); lights qfalse
	qboolean       normalValid;    // qfalse when the receiver had no normal (grid path)

	// outputs
	trace_t        trace;          // filled by the flush stage
	contribution_t cont;           // completed by the finish stage
	float          nearClip;       // Phase 5: custom ray range (<= 0 = standard)
	float          farClip;        // Phase 5: custom ray range (<= 0 = standard)

#if RR2_VERIFY_DUMP
	/*
	 * Phase 12 Gate C debug: per-ticket filter decision chain, written by the
	 * Embree AlphaFilter and read by the RR2 verify dump. Behavior-neutral:
	 * pure bookkeeping, never affects tracing or accumulation. Compiled out
	 * by default (RR2_VERIFY_DUMP 0): the dump is disabled, and the ~120
	 * bytes per ticket matter across the billions of tickets a map emits.
	 */
	int            dbgFilterCount;
	int            dbgFilterGeom[4];
	int            dbgFilterPrim[4];
	float          dbgFilterU[4];
	float          dbgFilterV[4];
	float          dbgFilterAfter[4][3];
#endif
} lightTicket_t;

#define TICKET_BATCH 4096

typedef struct lightTicketBatch_s {
	lightTicket_t *tickets;   // Q_Alloc'd by Init, freed by Free
	int            count;     // tickets currently buffered
	int            capacity;  // fixed by Init (no growth in this phase)
	long long      generated; // appends since the last FlushTraces (counter batching)
} lightTicketBatch_t;

void            TicketBatch_Init(lightTicketBatch_t *batch, int capacity);
lightTicket_t  *TicketBatch_Append(lightTicketBatch_t *batch); // NULL when full
lightTicket_t  *TicketBatch_AppendZeroed(lightTicketBatch_t *batch); // NULL when full; slot is zeroed
int             TicketBatch_FlushTraces(lightTicketBatch_t *batch, traceWork_t *tw); // returns count traced
int             TicketBatch_FlushTracesRange(lightTicketBatch_t *batch, int first, int count, traceWork_t *tw); // no count reset
void            TicketBatch_Free(lightTicketBatch_t *batch);
void            PrintTicketSummary(const char *stageTag); // Phase 5: shared ticket summary

// Ticket wavefront counters (defined in light_direct.c; incremented from
// light_ambient.c too since Phase 4). Integer event counts — atomics only.
extern long long c_ticketsGenerated, c_ticketsSubmitted, c_ticketsBlocked;
extern long long c_ticketsContributed, c_ticketsRejected, c_ticketGroups;
extern long long c_ticketFlushes, c_groupOverflowGrow, c_ticketsDropped;
extern long long c_pointInSolidCalls, c_boxInSolidCalls;
extern long long c_boxInOpaqueDetailCalls;
extern double c_traceSeconds;
extern long long c_gridCapSkips, c_ticketStrandWarnings, c_ticketAppendWarnings;
extern long long c_texelDoubleFoldWarnings;
extern long long c_packetUnmappedLanes;

void InitTrace(void);
void InitTracingGeometry(void);
qboolean Trace_SampleFilter(struct shaderInfo_s *si, float s, float t, vec3_t filter, qboolean isLightFilter);
qboolean PointInTrisoup(vec3_t origin, vec3_t normal);
qboolean BoxInSolid(vec3_t origin, float margin, qboolean structuralonly);

void TraceLine(const vec3_t start, const vec3_t stop, trace_t *trace,
			   qboolean testAll, traceWork_t *tw);
void TraceLineRanged(const vec3_t start, const vec3_t stop, trace_t *trace,
					 qboolean testAll, traceWork_t *tw, float nearClip, float farClip); // Phase 5: overrides <= 0 = standard
void TraceLineBatchEmbree(lightTicket_t *tickets, int first, int count, traceWork_t *tw); // Phase 10: packetized Stage 2
extern long long c_totalTrace; // light_trace.c: golden total of TraceLine_Embree calls (Phase 0 instrumentation)
qboolean GatherGridAmbientBleed(vec3_t origin, vec3_t envColor, traceWork_t *tw);
qboolean PointInSolid(vec3_t start);
qboolean TriSoupSamplePoint(dsurface_t *ds, float st[2], vec3_t origin, vec3_t normal, vec3_t outCentroid);
qboolean PatchSamplePoint(mesh_t *mesh, float st[2], vec3_t origin, vec3_t normal, vec3_t outCentroid);
mesh_t *SubdividePatchForLighting(dsurface_t *ds, float ssize);
struct MyRayQueryContext
{
	struct RTCRayQueryContext context;
	traceWork_t *tw;
	int patchshadows;
	// Phase 10 (packetized tracing): lane->ticket mapping for packet queries.
	// NULL for scalar queries — the filter then targets tw->trace. Packet
	// callers fill ticketLanes[0..laneCapacity) and set each lane's
	// ray.id = laneSlot; the filter resolves tickets[lane] via ray.id (NOT
	// the callback lane index — robust to emulation/compaction/N mismatch).
	lightTicket_t **ticketLanes;
	int laneCapacity;
};

// Phase 10 gate knobs (compile-time):
//   TRACE_PACKET_WIDTH  1 = scalar path verbatim (SHIPPED DEFAULT — the
//                       width > 1 packet path is selectable at RUNTIME via
//                       makelight -embree_packet <4|8|16>; Gate B found an Embree
//                       packet-vs-scalar sub-quantization shift in wfdm1's
//                       post-ambient digest, 2026-11-26 — final exported
//                       output verified byte-identical on all gate maps)
//   TRACE_PACKET_FAKE   1 = fill packets + lane mapping + epilogue, but
//                       issue each lane through the scalar rtcOccluded1/
//                       rtcIntersect1 (Gate A2 — plumbing test)
// See §10.3/§10.5-10.7 of the wavefront plan.
#define TRACE_PACKET_WIDTH 1
#define TRACE_PACKET_FAKE 0

// Runtime packet width (makelight CLI: -embree_packet <1|4|8|16>). Initialized to
// the compile-time pin above; 1 keeps every gated digest.
extern int g_embreePacketWidth;
#ifndef TRACE_PACKET_WIDTH
#define TRACE_PACKET_WIDTH 1
#endif
#ifndef TRACE_PACKET_FAKE
#define TRACE_PACKET_FAKE 0
#endif

//===============================================================

//===============================================================

typedef struct
{
	int textureNum;
	int x, y, width, height;

	// for patches
	qboolean patch;
	mesh32_t mesh;

	// for faces
	vec3_t origin;
	vec3_t vecs[3];
} lightmap_t;

extern float areaScale;
extern float directScale;
extern qboolean nodirect;
extern qboolean noambient;
extern qboolean deluxeSort;

extern qboolean lightmapBorder;
extern int novertexlighting;
extern int nogridlighting;


void SmoothLightmaps(float radius);
void PostProcessLightmaps(void);

// Program flow
void LightMain(void);
extern light_t *lights;
extern qboolean patchshadows;

int CompareSurfaces(const void *a, const void *b);
extern long long numTotalLuxels;
extern float lightgridMaxDisplayIntensity;
void LightWorld(void);
void RunMAOPass(void);
void LightAmbient(void);
void DilateDeluxeDirections(void);
void PrecacheTexelGeometry(void);
void TraceLights(int num);
void TraceGrid(int num);
void LightingAtSample(const vec3_t origin, const vec3_t normal, vec3_t color,
                      vec3_t dir, vec3_t energy,
                      qboolean testOcclusion, qboolean forceSunLight,
                      qboolean applyColorFilter, light_t **lightList,
                      int numLights, traceWork_t *tw, float deluxeMinAngle);
void VertexLighting(dsurface_t *ds, qboolean testOcclusion,
					qboolean forceSunLight, float scale, light_t **lightList,
					int numLights, traceWork_t *tw);
void CountLightmaps(void);
qboolean TriSoupSamplePoint(dsurface_t *ds, float st[2], vec3_t origin, vec3_t normal, vec3_t outCentroid);
