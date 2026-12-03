#ifndef LIGHT_RR2_H
#define LIGHT_RR2_H

#include "../common/cmdlib.h"
#include <CL/cl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Phase 12 state flags (see studies/phase12_rr2_dispatcher_plan.md §4.1). */
extern qboolean rr2Enabled;      /* user toggle (-rr2), default qfalse; 1 = opt-in production dispatch */
extern qboolean rr2VerifyActive; /* -rr2verify requested (validation)   */
extern qboolean rr2ContextReady; /* shared RR2 API object created       */
extern qboolean rr2SceneReady;   /* unified RR2 mesh committed          */

/*
 * C mirror of RadeonRays::ray (48 bytes). Layout-locked by static_assert
 * in rr2.cpp. o[3] = maxT, d[3] = time (no motion blur; RR2 has no tnear
 * field — the origin offset is the tnear substitute).
 */
typedef struct
{
    float o[4];
    float d[4];
    int   extra[2];        /* [0] = mask (ignored), [1] = active */
    int   doBackfaceCulling;
    int   padding;
} rr2_ray_t;

/*
 * C mirror of RadeonRays::Intersection (32 bytes). shapeid = -1 on miss.
 */
typedef struct
{
    int   shapeid;
    int   primid;
    int   padding0;
    int   padding1;
    float uvwt[4];         /* x/y = barycentrics, w = hit distance */
} rr2_hit_t;

/* Existing standalone initialization diagnostic (temporary API). */
qboolean RR2_Init(void);

/* Phase 12: shared-context lifecycle. */
qboolean RR2_CreateSharedContext(cl_context context, cl_device_id device,
                                 cl_command_queue queue);
void RR2_DestroyContext(void);

/* Phase 12: unified mesh. verts are packed xyz triples; faces are packed
 * index triples. CreateMesh copies the data. */
qboolean RR2_CommitUnifiedMesh(const float *verts, int vertCount,
                               const int *faces, int faceCount);

/* Blocking batched closest-hit query. Internal mutex serializes RR2 access. */
qboolean RR2_QueryIntersectionBatch(const rr2_ray_t *rays, int rayCount,
                                    rr2_hit_t *hits);

#ifdef __cplusplus
}
#endif

#endif
