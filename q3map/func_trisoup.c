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
#include "model_collision.h"

// Per-run tallies for the grouped func_trisoup summary print
static int gTrisoupEntities;
static int gTrisoupCooked;
static int gTrisoupSkipped;

/*
==================
CookPatchIntoTrisoup

Shared per-patch cook: tessellates a patch drawsurf into a
MST_TRIANGLE_SOUP surface and resolves the original patch's
collision/visibility role. Used by the per-entity func_trisoup
pass and by the global -patchtris pass. Returns qtrue when a soup
was emitted, qfalse when the patch was skipped or degenerate.
==================
*/
static qboolean CookPatchIntoTrisoup(mapDrawSurface_t *ds, float subdivide,
                                     qboolean nonsolid)
{
    shaderInfo_t *si = ds->shaderInfo;
    if (!si) return qfalse;

    // Invisible or engine-special shaders stay native patches (nodraw =
    // invisible collision-only, sky = must remain sky). Visible geometry
    // is always cooked, even without lightmaps (e.g. env-mapped chrome).
    if (si->surfaceFlags & (SURF_NODRAW | SURF_SKY))
    {
        qprintf("cook skip: %s flags=%x\n", si->shader, si->surfaceFlags);
        return qfalse;
    }

    // 1. Build source mesh from the patch drawsurf's control points
    mesh_t srcMesh;
    srcMesh.width  = ds->patchWidth;
    srcMesh.height = ds->patchHeight;
    srcMesh.verts  = ds->verts;

    // 2. Exact 3-stage Bezier tessellation with 2-pass normal generation (mirrors DrawSurfaceForMesh)
    mesh_t *subMesh = SubdivideMesh(srcMesh, subdivide, 999.0f);

    // Pass 1: compute normals on the raw subdivided grid (exact at non-degenerate edges)
    MakeMeshNormals(*subMesh);

    // Snap vertices to curve
    PutMeshOnCurve(*subMesh);

    // Pass 2: recompute normals on the curve-fitted mesh (handles degenerate/collapsed edges)
    mesh_t *tempForNormals = CopyMesh(subMesh);
    MakeMeshNormals(*tempForNormals);

    // Blend: only override pass 1 normals if pass 2 diverges by more than ~41 degrees
    int numMeshVerts = subMesh->width * subMesh->height;
    for (int n = 0; n < numMeshVerts; n++) {
        if (DotProduct(tempForNormals->verts[n].normal, subMesh->verts[n].normal) < 0.75f) {
            VectorCopy(tempForNormals->verts[n].normal, subMesh->verts[n].normal);
        }
    }
    FreeMesh(tempForNormals);

    mesh_t *tess = RemoveLinearMeshColumnsRows(subMesh);
    FreeMesh(subMesh);

    // 3. Degenerate guard
    if (tess->width < 2 || tess->height < 2) {
        FreeMesh(tess);
        ds->numVerts = 0; // suppress original too
        return qfalse;
    }

    int W = tess->width;
    int H = tess->height;
    int numVerts = W * H;
    int numQuads = (W - 1) * (H - 1);
    int numIndexes = numQuads * 6;

    // Wrap-seam closure: cylinders made from wrapped patches carry a hard
    // shading seam where the first and last grid column/row meet (the
    // classic patch artifact). Only a true wrap qualifies - every point of
    // one end must coincide with the other (within the patch-adjacency
    // epsilon used by PatchMapDrawSurfs). Seam pairs are position-snapped
    // to their midpoint and their normals averaged, so the tube shades
    // smoothly around. Texture UVs stay untouched (a wrapped surface
    // inherently requires a texture seam) and misc_model geometry never
    // reaches this code - only patch cooks call it.
    {
        int seamPairs = 0;

        if (W >= 3)
        {
            qboolean wrapX = qtrue;
            for (int y = 0; y < H; y++)
            {
                vec3_t delta;
                VectorSubtract(tess->verts[y * W + 0].xyz,
                               tess->verts[y * W + W - 1].xyz, delta);
                if (VectorLength(delta) > 1.0f)
                {
                    wrapX = qfalse;
                    break;
                }
            }
            if (wrapX)
            {
                for (int y = 0; y < H; y++)
                {
                    drawVert_t *a = &tess->verts[y * W + 0];
                    drawVert_t *b = &tess->verts[y * W + W - 1];
                    vec3_t mid, n, nn;

                    VectorAdd(a->xyz, b->xyz, mid);
                    VectorScale(mid, 0.5f, mid);
                    VectorCopy(mid, a->xyz);
                    VectorCopy(mid, b->xyz);

                    VectorAdd(a->normal, b->normal, n);
                    if (VectorNormalize(n, nn) > 0.0f)
                    {
                        VectorCopy(nn, a->normal);
                        VectorCopy(nn, b->normal);
                    }
                    seamPairs++;
                }
            }
        }

        if (H >= 3)
        {
            qboolean wrapY = qtrue;
            for (int x = 0; x < W; x++)
            {
                vec3_t delta;
                VectorSubtract(tess->verts[0 * W + x].xyz,
                               tess->verts[(H - 1) * W + x].xyz, delta);
                if (VectorLength(delta) > 1.0f)
                {
                    wrapY = qfalse;
                    break;
                }
            }
            if (wrapY)
            {
                for (int x = 0; x < W; x++)
                {
                    drawVert_t *a = &tess->verts[0 * W + x];
                    drawVert_t *b = &tess->verts[(H - 1) * W + x];
                    vec3_t mid, n, nn;

                    VectorAdd(a->xyz, b->xyz, mid);
                    VectorScale(mid, 0.5f, mid);
                    VectorCopy(mid, a->xyz);
                    VectorCopy(mid, b->xyz);

                    VectorAdd(a->normal, b->normal, n);
                    if (VectorNormalize(n, nn) > 0.0f)
                    {
                        VectorCopy(nn, a->normal);
                        VectorCopy(nn, b->normal);
                    }
                    seamPairs++;
                }
            }
        }

        if (seamPairs > 0)
            qprintf("  %s: closed wrap seam (%d pairs smoothed)\n",
                    si->shader, seamPairs);
    }

    // 4. Allocate new Trisoup drawsurf
    mapDrawSurface_t *newDs = AllocDrawSurf();

    newDs->shaderInfo   = si;
    newDs->miscModel    = qtrue;
    newDs->patch        = qfalse;
    newDs->patchDerived = qtrue;
    newDs->planarDerived = qfalse;
    newDs->isPlanar      = qfalse;
    newDs->mapBrush      = NULL;
    newDs->side          = NULL;
    newDs->fogNum        = -1;
    newDs->lightmapNum   = -1;

    // Inherit lighting sidecar metadata. This used to be a hand-copied field
    // list that missed enforceSampleSize/bevel widths; the shared helper is
    // the single complete list.
    InheritSurfaceProperties(newDs, ds);
    newDs->isHalo = ds->isHalo;
    newDs->nolightmapTrisoup = qtrue;

    // 5. Copy tessellated vertex data
    newDs->numVerts = numVerts;
    newDs->verts = malloc(numVerts * sizeof(drawVert_t));
    memcpy(newDs->verts, tess->verts, numVerts * sizeof(drawVert_t));

    // 6. Compute cumulative physical arc lengths along the tessellated grid rows and columns
    float *arcS = calloc(W, sizeof(float));
    float *arcT = calloc(H, sizeof(float));

    for (int x = 1; x < W; x++) {
        float sumLen = 0.0f;
        for (int y = 0; y < H; y++) {
            vec3_t delta;
            VectorSubtract(tess->verts[y * W + x].xyz, tess->verts[y * W + (x - 1)].xyz, delta);
            sumLen += VectorLength(delta);
        }
        arcS[x] = arcS[x - 1] + (sumLen / (float)H);
    }

    for (int y = 1; y < H; y++) {
        float sumLen = 0.0f;
        for (int x = 0; x < W; x++) {
            vec3_t delta;
            VectorSubtract(tess->verts[y * W + x].xyz, tess->verts[(y - 1) * W + x].xyz, delta);
            sumLen += VectorLength(delta);
        }
        arcT[y] = arcT[y - 1] + (sumLen / (float)W);
    }

    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            qboolean isBoundary = (x == 0 || x == W - 1 || y == 0 || y == H - 1);
            newDs->verts[y * W + x].lightmap[0][0] = arcS[x];
            newDs->verts[y * W + x].lightmap[0][1] = arcT[y];
            // Initialize RGB to white so we don't multiply lighting by black
            newDs->verts[y * W + x].color[0][0] = 255;
            newDs->verts[y * W + x].color[0][1] = 255;
            newDs->verts[y * W + x].color[0][2] = 255;
            // Use vertex color alpha channel as the smoothing boundary sentinel instead
            newDs->verts[y * W + x].color[0][3] = isBoundary ? 0 : 255;
        }
    }

    free(arcS);
    free(arcT);

    // Diagnostic: Print the normal of the first vertex to verify it's not zero
    if (H >= 1 && W >= 1) {
        vec3_t *midNormal = &newDs->verts[0].normal;
        vec3_t *midXyz = &newDs->verts[0].xyz;
        qprintf("    [DEBUG] Patch Vert 0 XYZ(%f, %f, %f) Normal: %f, %f, %f\n",
            (*midXyz)[0], (*midXyz)[1], (*midXyz)[2],
            (*midNormal)[0], (*midNormal)[1], (*midNormal)[2]);
    }

    // 7. Generate triangle indices with the exact Clockwise grid winding
    // that the Q3 engine uses in tr_curve.c for MST_PATCH tristrips.
    newDs->numIndexes = numIndexes;
    newDs->indexes = malloc(numIndexes * sizeof(int));
    int idx = 0;
    for (int y = 0; y < H - 1; y++) {
        for (int x = 0; x < W - 1; x++) {
            int v0 = y * W + x;
            int v1 = y * W + (x + 1);
            int v2 = (y + 1) * W + (x + 1);
            int v3 = (y + 1) * W + x;

            // Tri 1
            newDs->indexes[idx++] = v0;
            newDs->indexes[idx++] = v3;
            newDs->indexes[idx++] = v2;
            // Tri 2
            newDs->indexes[idx++] = v0;
            newDs->indexes[idx++] = v2;
            newDs->indexes[idx++] = v1;
        }
    }

    FreeMesh(tess);

    // 8. Handle the original patch's collision/visibility role
    qboolean isSolid = (si->contents & CONTENTS_SOLID) != 0;
    if (nonsolid || !isSolid) {
        // Render-only: no invisible collision twin at all
        ds->numVerts = 0;
    } else {
        ds->shaderInfo = GetCollisionShaderInfo(si);
        // Prevent the collision twin from double-emitting light
        ds->lightValue            = -1.0f;
        VectorSet(ds->lightColor, -1.0f, -1.0f, -1.0f);
        ds->backsplashFraction    = -1.0f;
        ds->lightSubdivide         = -1.0f;
        ds->cutoff                 = 0.0f;
        ds->fadeout                = 0.0f;
        ds->hasAttenuationOverride = qfalse;
    }

    qprintf("  patch -> trisoup: %s (%dx%d ctrl -> %dx%d tess, %d tris)\n",
            si->shader, ds->patchWidth, ds->patchHeight, W, H, numQuads * 2);
    return qtrue;
}

/*
==================
EntityIndexNonsolid

Membership test against the nosolid entity indices snapshotted in
ProcessMapEntities. The entities themselves are freed there, so this is the
uniform way to recover the flag from a surface that still carries the
originating entityNum.
==================
*/
static qboolean EntityIndexNonsolid(int entNum)
{
    int i;

    if (entNum < 0)
        return qfalse;
    for (i = 0; i < numNonsolidGroupEntities; i++)
    {
        if (nonsolidGroupEntities[i] == entNum)
            return qtrue;
    }
    return qfalse;
}

/*
==================
IsTrisoupEntityNum

True when entNum is one of the func_trisoup entities snapshotted in
ProcessMapEntities. The entity slot itself is empty by then, so the classname
can no longer be used to identify it.
==================
*/
qboolean IsTrisoupEntityNum(int entNum)
{
    int i;

    for (i = 0; i < numTrisoupEntities; i++)
    {
        if (trisoupEntities[i] == entNum)
            return qtrue;
    }
    return qfalse;
}

/*
==================
ResolveTrisoupSubdivide

Resolve the patch tessellation tolerance from the surface's own epair copy,
then worldspawn, then the game profile.
==================
*/
static float ResolveTrisoupSubdivide(const epair_t *epairs)
{
    float subdivide = FloatForEpair((epair_t *)epairs, "subdivide");
    if (subdivide <= 0.0f) subdivide = FloatForEpair((epair_t *)epairs, "subdivisions");
    if (subdivide <= 0.0f) subdivide = FloatForKey(&entities[0], "trisoup_subdivide");
    if (subdivide <= 0.0f) subdivide = FloatForKey(&entities[0], "trisoup_subdivisions");
    if (subdivide <= 0.0f) subdivide = game->defaultTrisoupSubdivisions;
    if (subdivide <= 0.0f) subdivide = 6.0f; // Failsafe
    return subdivide;
}

/*
==================
PromotePatchesToTrisoups
==================
*/
static void PromotePatchesToTrisoups(int entNum)
{
    int cooked = 0, skipped = 0;
    int printed = 0;

    gTrisoupEntities++;

    // Only scan surfaces that existed before this function was called.
    int origCount = numMapDrawSurfs;

    for (int i = 0; i < origCount; i++)
    {
        mapDrawSurface_t *ds = &mapDrawSurfs[i];

        // Only process patches belonging to this func_trisoup entity
        if (!ds->patch || ds->numVerts <= 0) continue;
        if (ds->entityNum != entNum) continue;

        // Keys come from the patch's own epair copy, not the (freed) entity.
        float subdivide = ResolveTrisoupSubdivide(ds->epairs);

        // One line per entity, as before (value comes from the first patch).
        if (verbose && !printed)
        {
            _printf("  func_trisoup: patch cooking (error tolerance %f wu)\n", subdivide);
            printed = 1;
        }

        if (CookPatchIntoTrisoup(ds, subdivide, EntityIndexNonsolid(entNum)))
            cooked++;
        else
            skipped++;
    }

    if (verbose && !printed)
        _printf("  func_trisoup: patch cooking (error tolerance %f wu)\n",
                ResolveTrisoupSubdivide(NULL));

    gTrisoupCooked += cooked;
    gTrisoupSkipped += skipped;

    if (verbose)
        _printf("  %i patches cooked into triangle soup (%i skipped)\n", cooked, skipped);
}

/*
==================
PromoteBrushesToAtomicTrisoups
==================
*/
static void PromoteBrushesToAtomicTrisoups(int entNum)
{
    int i;
    for (i = 0; i < numMapDrawSurfs; i++)
    {
        mapDrawSurface_t *ds = &mapDrawSurfs[i];
        if (ds->mapBrush == NULL || ds->mapBrush->entitynum != entNum) continue;
        if (!IsTrisoupEdgeCandidate(ds)) continue;

        // Triangulate flat N-gon into a CCW triangle fan
        int numTris = ds->numVerts - 2;
        ds->numIndexes = numTris * 3;
        ds->indexes = malloc(ds->numIndexes * sizeof(int));
        
        int idx = 0;
        for (int k = 1; k <= ds->numVerts - 2; k++)
        {
            ds->indexes[idx++] = 0;
            ds->indexes[idx++] = k;
            ds->indexes[idx++] = k + 1;
        }

        ds->miscModel = qtrue;
        ds->planarDerived = qtrue;
        ds->nolightmapTrisoup = qtrue;
    }
}

/*
==================
SmoothTrisoupNormalsByShadeAngle
==================
*/
static void SmoothTrisoupNormalsByShadeAngle(int entNum)
{
    float shadeAngleFallback = 46.0f;
    vec3_t *faceNormals = calloc(numMapDrawSurfs, sizeof(vec3_t));
    for (int i = 0; i < numMapDrawSurfs; i++) {
        mapDrawSurface_t *ds = &mapDrawSurfs[i];
        if (ds->mapBrush != NULL && ds->mapBrush->entitynum == entNum && IsTrisoupEdgeCandidate(ds))
            VectorCopy(mapplanes[ds->side->planenum].normal, faceNormals[i]);
    }
 
    for (int i = 0; i < numMapDrawSurfs; i++)
    {
        mapDrawSurface_t *dsA = &mapDrawSurfs[i];
        
        qboolean isBrushFace  = (dsA->mapBrush && dsA->mapBrush->entitynum == entNum && IsTrisoupEdgeCandidate(dsA));
        qboolean isPatchTri   = (dsA->patchDerived && dsA->entityNum == entNum);
        if (!isBrushFace && !isPatchTri) continue;

        // Keys come from the surface's epair copy, not the (freed) entity.
        float shadeAngle = FloatForEpair(dsA->epairs, "shadeangle");
        if (shadeAngle <= 0.0f) shadeAngle = shadeAngleFallback;
        float thresholdDot = cos(shadeAngle * Q_PI / 180.0f);
 
        for (int v = 0; v < dsA->numVerts; v++)
        {
            if (isPatchTri && dsA->verts[v].color[0][3] > 128) continue;

            vec3_t targetXYZ;
            VectorCopy(dsA->verts[v].xyz, targetXYZ);
 
            // Collect all faces sharing this exact vertex coordinate
            vec3_t contactNormals[MAX_SHARED_FACES];
            int sharedSurfs[MAX_SHARED_FACES];
            int contactCount = 0;

            for (int j = 0; j < numMapDrawSurfs && contactCount < MAX_SHARED_FACES; j++)
            {
                mapDrawSurface_t *dsB = &mapDrawSurfs[j];
                qboolean bIsBrush = (dsB->mapBrush && dsB->mapBrush->entitynum == entNum && IsTrisoupEdgeCandidate(dsB));
                qboolean bIsPatch = (dsB->patchDerived && dsB->entityNum == entNum);
                if (!bIsBrush && !bIsPatch) continue;

                for (int w = 0; w < dsB->numVerts; w++) {
                    if (VectorsNearEqual(targetXYZ, dsB->verts[w].xyz, 0.1f)) {
                        vec3_t n;
                        if (bIsBrush) {
                            VectorCopy(faceNormals[j], n);
                        } else {
                            VectorCopy(dsB->verts[w].normal, n);
                        }
                        VectorCopy(n, contactNormals[contactCount]);
                        sharedSurfs[contactCount] = j;
                        contactCount++;
                        break; 
                    }
                }
            }

            if (contactCount >= MAX_SHARED_FACES) {
                _printf("WARNING: SmoothTrisoupNormals hit MAX_SHARED_FACES limit at vertex!\n");
            }

            // Build adjacency matrix based on shadeangle threshold
            qboolean adjacent[MAX_SHARED_FACES][MAX_SHARED_FACES] = {0};
            for (int a = 0; a < contactCount; a++) {
                for (int b = 0; b < contactCount; b++) {
                    if (DotProduct(contactNormals[a], contactNormals[b]) >= thresholdDot) {
                        adjacent[a][b] = qtrue;
                    }
                }
            }

            // Find connected component containing face 'i'
            qboolean visited[MAX_SHARED_FACES] = {0};
            int queue[MAX_SHARED_FACES];
            int qhead = 0, qtail = 0;

            int rootIdx = 0;
            for (int a = 0; a < contactCount; a++) {
                if (sharedSurfs[a] == i) { rootIdx = a; break; }
            }

            queue[qtail++] = rootIdx;
            visited[rootIdx] = qtrue;

            while (qhead < qtail) {
                int curr = queue[qhead++];
                for (int a = 0; a < contactCount; a++) {
                    if (adjacent[curr][a] && !visited[a]) {
                        visited[a] = qtrue;
                        queue[qtail++] = a;
                    }
                }
            }

            // Sum and normalize face normals in connected component
            vec3_t blendedNormal = {0};
            for (int a = 0; a < contactCount; a++) {
                if (visited[a]) {
                    VectorAdd(blendedNormal, contactNormals[a], blendedNormal);
                }
            }

            if (VectorLength(blendedNormal) > 1e-4f) {
                VectorNormalize(blendedNormal, dsA->verts[v].normal);
            }
        }
    }

    free(faceNormals);
}

/*
==================
ProcessFuncTrisoup
==================
*/
void ProcessFuncTrisoup(int entNum)
{
    if (verbose)
        _printf("----- ProcessFuncTrisoup -----\n");

    // 1. Tessellate Bezier patches into trisoups FIRST
    PromotePatchesToTrisoups(entNum);

    // 2. Sew up collinear vertices across all angles (-1.0 to 1.0) along original brush edges
    InsertCollinearVertices(&entities[0], -1.0f, 1.0f, entNum, qtrue);

    // 3. Smooth normals using Transitive Closure sets
    SmoothTrisoupNormalsByShadeAngle(entNum);

    // 4. Promote standard brush faces to atomic trisoups (triangulate N-gon to CCW fan)
    PromoteBrushesToAtomicTrisoups(entNum);
}

/*
==================
PrintFuncTrisoupSummary

Prints a single grouped line summarizing all func_trisoup entities
processed this run (instead of one banner per entity).
==================
*/
void PrintFuncTrisoupSummary(void)
{
    if (gTrisoupEntities > 0)
        _printf("func_trisoup: %i entities processed, %i patches cooked into triangle soup (%i skipped)\n",
                gTrisoupEntities, gTrisoupCooked, gTrisoupSkipped);
}

/*
==================
PromoteAllPatchesToTrisoups

Global -patchtris pass: cooks every remaining world patch into
triangle soup. Patches owned by explicitly wrapped func_trisoup
entities are skipped (their indices were snapshotted in
ProcessMapEntities before the entity epairs were freed, so their
per-entity settings keep winning). Patches originating from nosolid
func_group entities (indices snapshotted in ProcessMapEntities,
before those entities die) cook without the invisible collision twin.
==================
*/
void PromoteAllPatchesToTrisoups(const int *ftEntities, int ftEntCount,
                                  const int *nsEntities, int nsEntCount)
{
    // Density chain: CLI > worldspawn > game profile > 6.0
    float subdivide = patchtrisSubdivide;
    if (subdivide <= 0.0f)
        subdivide = FloatForKey(&entities[0], "trisoup_subdivide");
    if (subdivide <= 0.0f)
        subdivide = FloatForKey(&entities[0], "trisoup_subdivisions");
    if (subdivide <= 0.0f)
        subdivide = game->defaultTrisoupSubdivisions;
    if (subdivide <= 0.0f)
        subdivide = 6.0f;

    _printf("  error tolerance: %f wu\n", subdivide);

    int origCount = numMapDrawSurfs;
    int cooked = 0, skipped = 0;

    for (int i = 0; i < origCount; i++)
    {
        mapDrawSurface_t *ds = &mapDrawSurfs[i];
        if (!ds->patch || ds->numVerts <= 0) continue;

        // Skip patches owned by any func_trisoup entity
        qboolean isFuncTrisoupOwned = qfalse;
        for (int k = 0; k < ftEntCount; k++) {
            if (ds->entityNum == ftEntities[k]) {
                isFuncTrisoupOwned = qtrue;
                break;
            }
        }
        if (isFuncTrisoupOwned) continue;

        // Patches from nosolid func_group entities: render-only, so the
        // cook must not emit the invisible collision twin. Patch
        // drawsurfs keep their originating entity number, so the
        // snapshot identifies them even after the entity is gone.
        qboolean nonsolid = qfalse;
        for (int k = 0; k < nsEntCount; k++) {
            if (ds->entityNum == nsEntities[k]) {
                nonsolid = qtrue;
                break;
            }
        }

        // Shader skips (nodraw/sky) are applied inside the cook helper
        if (CookPatchIntoTrisoup(ds, subdivide, nonsolid))
            cooked++;
        else
            skipped++;
    }

    _printf("  %i patches cooked into triangle soup (%i skipped)\n", cooked, skipped);
}
