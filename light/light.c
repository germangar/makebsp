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
// light.c

#include "light.h"
#include "radiosity.h"
#include "../common/imagelib.h"
#include <string.h>
#include "../libs/pakstuff.h"

#define DEFAULT_SPOTLIGHT_TARGET_DISTANCE 64.0f

#define POINTSCALE 7500.0f
#define POINTSCALE_SOFT 10.0f
#define POINTSCALE_SMOOTHSTEP 50.0f
#define POINTSCALE_AREA 0.375f
float   ambient_color_scale = 1.0f;

qboolean nodirect;
qboolean noambient;
qboolean patchshadows = qtrue;
qboolean lightmapBorder = qfalse;

qboolean debugLightmaps;
qboolean debugLightmapsAlpha;

int novertexlighting = 0;
int nogridlighting = 0;
long long numTotalLuxels = 0;

// for run time tweaking of all area sources in the level
float areaScale = 1.0f;
float directScale = 1.0f;

int CompareSurfaces(const void *a, const void *b)
{
    int i1 = *(int *)a;
    int i2 = *(int *)b;
    dsurface_t *ds1 = &drawSurfaces[i1];
    dsurface_t *ds2 = &drawSurfaces[i2];
    int w1 = ds1->lightmapWidth * ds1->lightmapHeight;
    int w2 = ds2->lightmapWidth * ds2->lightmapHeight;

    // Bonus weight for patches and triangle soups as they take more CPU cycles per luxel
    if (ds1->surfaceType == MST_PATCH || ds1->surfaceType == MST_TRIANGLE_SOUP)
        w1 *= 2;
    if (ds2->surfaceType == MST_PATCH || ds2->surfaceType == MST_TRIANGLE_SOUP)
        w2 *= 2;

    if (w1 > w2)
        return -1;
    if (w1 < w2)
        return 1;
    return 0;
}



float linearScale = 1.0 / 8000;

light_t *lights;
int numPointLights;
int numAreaLights;
int numLights;

vec3_t gridMins;
vec3_t gridSize = {64, 64, 128};
int gridBounds[3];
// numGridPoints is defined in bspfile.c

// int			defaultLightSubdivide = 128;		// vary by
// surface size?
int defaultLightSubdivide = 999; // vary by surface size?

vec3_t ambientColor = {1.0f, 1.0f, 1.0f};

// Macro Ambient Occlusion (MAO) — hemisphere sky/ground ambient
vec3_t    skyColor;
vec3_t    groundColor;
float    *maoAmbient        = NULL;
float    *maoDir            = NULL;
int       ambient_samples = 32;
float     ambient_testradius         = 512.0f;
float     ambient_gatheradius  = 256.0f;
qboolean  ambient_enabled        = qfalse;

localSurface_t *localSurfaces;
qboolean *brushCastsShadow;

// 7,9,11 normalized to avoid being nearly coplanar with common faces
// vec3_t		sunDirection = { 0.441835, 0.56807, 0.694313 };
// vec3_t		sunDirection = { 0, 0, 1 };

// these are usually overrided by shader values
vec3_t sunDirection = {0.45, 0.3, 0.9};
vec3_t sunLight = {0, 0, 0};
qboolean hasSun = qfalse;
float sunGridAmbientScale = 1.0f;
float sunGridDirectScale = 1.0f;
float sunGridMaxAmbient = LIGHTGRID_SUN_AMBIENT_MAX_LUMA;
float sunGridMaxDirect = 0.0f;
qboolean hasSunEntitySoftBias = qfalse;
float sunEntitySoftBias = 0.0f;

int numSkyBrushes;

/*
=================================================================

  LIGHT SETUP

=================================================================
*/

/*
================
FindSkyBrushes
================
*/
void FindSkyBrushes(void)
{
    int i, j;
    dbrush_t *b;
    dbrushside_t *s;

    // find the brushes
    for (i = 0; i < numbrushes; i++)
    {
        b = &dbrushes[i];
        for (j = 0; j < b->numSides; j++)
        {
            s = &dbrushsides[b->firstSide + j];
            if (dshaders[s->shaderNum].surfaceFlags & SURF_SKY)
            {
                numSkyBrushes++;
                break;
            }
        }
    }

    // default
    VectorNormalize(sunDirection, sunDirection);

    // find the sky shader
    // (NOTE: This is now handled by InjectSunEntity in the BSP stage
    // and CreateEntityLights in the Light stage via the entity system)
}

/*
====================
SurfaceLightAttenScale

Resolves a surface light's attenuation model (shader override or game default)
and the photons scale factor that goes with it. Shared by CreateSurfaceLights
(family reach) and SubdivideAreaLight (per-piece photons) so the two can never
diverge.
====================
*/
static float SurfaceLightAttenScale(const shaderInfo_t *ls, attenuationModel_t *modelOut)
{
    attenuationModel_t model;
    if (ls->hasAttenuationOverride)
        model = ls->attenuationModel;
    else
        model = game->attenuationModel;

    float attenScale = 1.0f;
    if (model == ATTENUATION_SMOOTHSTEP)
    {
        attenScale = POINTSCALE_SMOOTHSTEP / POINTSCALE;
    }
    else if (model == ATTENUATION_INVERSE)
    {
        attenScale = POINTSCALE_SOFT / POINTSCALE;
    }

    if (modelOut)
        *modelOut = model;
    return attenScale;
}

/*
====================
SurfaceLightEmissionScale

Converts a surface light's per-unit-area intensity into the falloff
coefficient the receiver actually sees, so the reach formula models the REAL
emission:

  Lambertian:  irradiance ~= emitColor * (A*cos) / (2*pi*d^2)
               emitColor   = value * POINTSCALE_AREA * areaScale * attenScale
  Volumetric:  irradiance ~= emitColor * A / (d^2 + A)   (liquids: no 2*pi,
               emitColor carries an extra 0.25 volumetric scale)

Without this factor the reach formula overestimates the falloff by 16.75x
(1/0.0597): the per-piece threshold test then fires at ~24% of the nominal
reach, the fade band never engages, and the cutoff produces an invisible step
instead of the intended smooth rim to zero.
====================
*/
static float SurfaceLightEmissionScale(const shaderInfo_t *ls)
{
    // Lambertian: projected solid angle over the hemisphere (2*pi), as PointToPolygonFormFactor.
    float factor = POINTSCALE_AREA / (2.0f * 3.141592657f);

    if (ls->contents & (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER | CONTENTS_FOG))
    {
        // Volumetric (liquids): no 2*pi, and emitColor carries a 0.25 volumetric scale.
        factor = POINTSCALE_AREA * 0.25f;
    }
    return factor;
}

/*
===============
SubdivideAreaLight

Subdivide area lights that are very large
A light that is subdivided will never backsplash, avoiding weird pools of light
near edges

totalArea and familyReach describe the WHOLE emitting surface (the family):
totalArea drives the per-piece cutoff distribution and familyReach is the
shared broad-phase reach, both computed once per surface in CreateSurfaceLights
so subdivision cannot shrink the light's reach or bias its cutoff.
===============
*/
void SubdivideAreaLight(shaderInfo_t *ls, winding_t *w, vec3_t normal,
                        float areaSubdivide, qboolean backsplash, float familyCutoff,
                        float totalArea, float familyReach)
{
    float area, value, intensity;
    light_t *dl, *dl2;
    vec3_t mins, maxs;
    int axis;
    winding_t *front, *back;
    vec3_t planeNormal;
    float planeDist;

    if (!w)
    {
        return;
    }

    WindingBounds(w, mins, maxs);

    // check for subdivision
    for (axis = 0; axis < 3; axis++)
    {
        if (maxs[axis] - mins[axis] > areaSubdivide)
        {
            VectorClear(planeNormal);
            planeNormal[axis] = 1;
            planeDist = (maxs[axis] + mins[axis]) * 0.5;
            ClipWindingEpsilon(w, planeNormal, planeDist, ON_EPSILON, &front, &back);
            SubdivideAreaLight(ls, front, normal, areaSubdivide, qfalse, familyCutoff, totalArea, familyReach);
            SubdivideAreaLight(ls, back, normal, areaSubdivide, qfalse, familyCutoff, totalArea, familyReach);
            FreeWinding(w);
            return;
        }
    }

    // create a light from this
    area = WindingArea(w);
    if (area <= 0 || area > 20000000)
    {
        return;
    }

    numAreaLights++;
    dl = malloc(sizeof(*dl));
    memset(dl, 0, sizeof(*dl));
    dl->next = lights;
    lights = dl;
    dl->type = emit_area;

    WindingCenter(w, dl->origin);
    dl->w = w;
    dl->area = area;
    VectorCopy(normal, dl->normal);
    dl->dist = DotProduct(dl->origin, normal);

    value = ls->value;
    intensity = value * area * areaScale;
    VectorMA(dl->origin, 0.1f, dl->normal, dl->origin);

    VectorCopy(ls->color, dl->color);

    dl->photons = intensity;

    // emitColor is irrespective of the area
    float volumetricScale = 1.0f;
    if (ls->contents & (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER | CONTENTS_FOG))
    {
        volumetricScale = 0.25f;
    }

    VectorScale(ls->color, value * POINTSCALE_AREA * areaScale * volumetricScale,
                dl->emitColor);

    dl->si = ls;
    dl->noDeluxeInfluence = ls->noDeluxeInfluence;
    // negative means "unset": inherit the map-wide default; explicit shader/sidecar values win
    dl->gridAmbientScale = (ls->gridAmbientScale >= 0.0f) ? ls->gridAmbientScale : game->lightgridAmbientScale;
    dl->gridDirectScale = (ls->gridDirectScale >= 0.0f) ? ls->gridDirectScale : game->lightgridDirectScale;
    // negative means "unset": 0 = no absolute ceiling (derived budget for ambient, uncapped for direct)
    dl->gridMaxAmbient = (ls->gridMaxAmbient >= 0.0f) ? ls->gridMaxAmbient : 0.0f;
    dl->gridMaxDirect = (ls->gridMaxDirect >= 0.0f) ? ls->gridMaxDirect : 0.0f;

    if (ls->contents & (CONTENTS_FOG | CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER))
    {
        dl->twosided = qtrue;
    }

    // optionally create a point backsplash light
    if (backsplash && ls->backsplashFraction > 0)
    {
        dl2 = malloc(sizeof(*dl));
        memset(dl2, 0, sizeof(*dl2));
        dl2->next = lights;
        lights = dl2;
        dl2->type = emit_point;

        VectorMA(dl->origin, ls->backsplashDistance, normal, dl2->origin);

        VectorCopy(ls->color, dl2->color);

        dl2->photons = dl->photons * ls->backsplashFraction;
        dl2->si = ls;
        dl2->noDeluxeInfluence = ls->noDeluxeInfluenceBacksplash;

        // Configure specific cutoff and fadeout for backsplash
        dl2->min_light_add = 0.5f;
        dl2->fadeout = 0.3f;
        dl2->prestep = 0.0f;
        
        float scaled_cutoff = sqrt(dl2->photons) * 0.1f; // Reach = sqrt(intensity) * 10
        if (scaled_cutoff > dl2->min_light_add)
            dl2->min_light_add = scaled_cutoff;
#if 1
        dl2->attenuationModel = ATTENUATION_INVERSE;
        dl2->photons *= (POINTSCALE_SOFT / POINTSCALE);

        dl2->reach = CalculateLightReach(0, dl2->photons, dl2->min_light_add, dl2->prestep, dl2->attenuationModel);
        dl2->attnSoftnessRange = dl2->reach * dl2->fadeout;
#else
        if (ls->hasAttenuationOverride)
            dl2->attenuationModel = ls->attenuationModel;
        else
            dl2->attenuationModel = game->attenuationModel;

        if (dl2->attenuationModel == ATTENUATION_SMOOTHSTEP)
            dl2->photons *= (POINTSCALE_SMOOTHSTEP / POINTSCALE);
        else if (dl2->attenuationModel == ATTENUATION_INVERSE)
            dl2->photons *= (POINTSCALE_SOFT / POINTSCALE);

        dl2->reach = CalculateLightReach(0, dl2->photons, dl2->min_light_add, dl2->prestep, dl2->attenuationModel);
        dl2->attnSoftnessRange = dl2->reach * dl2->fadeout;
#endif
    }

    dl->min_light_add = familyCutoff;

    if (ls->fadeout > 0.0f)
        dl->fadeout = ls->fadeout;
    else
        dl->fadeout = game->fadeout;

    float attenScale = SurfaceLightAttenScale(ls, &dl->attenuationModel);

    dl->photons *= attenScale;
    VectorScale(dl->emitColor, attenScale, dl->emitColor);

    // Family reach, computed once per surface from the total area: reach scales with sqrt(area), so computing it per subdivided piece would collapse it by sqrt(N).
    dl->reach = familyReach;
    dl->attnSoftnessRange = dl->reach * dl->fadeout;

    // Distribute the family cutoff across pieces proportionally to their area: keep the family edge at familyCutoff — the piece thresholds reconstitute it: Sum(piece thresholds) == familyCutoff.
    if (totalArea > 0.0f)
        dl->min_light_add = familyCutoff * (area / totalArea);
    else
        dl->min_light_add = familyCutoff;
}

/*
===============
CreateSurfaceLights

This creates area lights
===============
*/
void CreateSurfaceLights(void)
{
    int i, j, side;
    dsurface_t *ds;
    shaderInfo_t *ls;
    winding_t *w;
    int c_lightSurfaces;
    float lightSubdivide;
    vec3_t normal;

    qprintf("--- CreateSurfaceLights ---\n");
    c_lightSurfaces = 0;

    for (i = 0; i < numDrawSurfaces; i++)
    {
        // see if this surface is light emiting
        ds = &drawSurfaces[i];
        localSurface_t *localSurface = &localSurfaces[i];

        if (localSurface->si_override) {
            ls = localSurface->si_override;
        } else {
            ls = localSurface->si; // cached base shader
        }

        if (ls->value == 0)
        {
            continue;
        }

        // determine how much we need to chop up the surface
        if (ls->lightSubdivide)
        {
            lightSubdivide = ls->lightSubdivide;
        }
        else
        {
            lightSubdivide = defaultLightSubdivide;
        }

        c_lightSurfaces++;

        // an autosprite shader will not create any lights
        if (ls->autosprite)
        {
            continue;
        }

        // total emitting area of this surface, needed for the cutoff formula and the family reach
        float totalArea = 0.0f;
        if (ds->surfaceType == MST_PATCH)
        {
            // approximate family area from the patch control mesh
            for (int px = 0; px < ds->patchWidth - 1; px++)
            {
                for (int py = 0; py < ds->patchHeight - 1; py++)
                {
                    vec3_t e1, e2, cross;
                    drawVert_t *vA = &drawVerts[ds->firstVert + py * ds->patchWidth + px];
                    drawVert_t *vB = vA + 1;
                    drawVert_t *vC = &drawVerts[ds->firstVert + (py + 1) * ds->patchWidth + px];
                    drawVert_t *vD = vC + 1;

                    VectorSubtract(vB->xyz, vA->xyz, e1);
                    VectorSubtract(vC->xyz, vA->xyz, e2);
                    CrossProduct(e1, e2, cross);
                    totalArea += 0.5f * VectorLength(cross);

                    VectorSubtract(vD->xyz, vB->xyz, e1);
                    VectorSubtract(vD->xyz, vC->xyz, e2);
                    CrossProduct(e1, e2, cross);
                    totalArea += 0.5f * VectorLength(cross);
                }
            }
        }
        else
        {
            for (j = 0; j + 2 < ds->numIndexes; j += 3)
            {
                vec3_t e1, e2, cross;
                drawVert_t *vA = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j]];
                drawVert_t *vB = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 1]];
                drawVert_t *vC = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 2]];

                VectorSubtract(vB->xyz, vA->xyz, e1);
                VectorSubtract(vC->xyz, vA->xyz, e2);
                CrossProduct(e1, e2, cross);
                totalArea += 0.5f * VectorLength(cross);
            }
        }

        // resolve the cutoff once per surface family so all subdivided pieces share a uniform edge
        float familyCutoff;
        if (ls->energyCutoff > 0.0f)
        {
            familyCutoff = ls->energyCutoff;
        }
        else if (game->energyCutoff > 0.0f)
        {
            familyCutoff = game->energyCutoff;
        }
        else
        {
            float cutoffAnchor = (ls->cutoff > 0.0f) ? ls->cutoff : game->cutoffAnchor;

            // family emission referenced against a point light 300 (300 * POINTSCALE)
            float familyPhotons = ls->value * totalArea * areaScale;
            familyCutoff = cutoffAnchor * (float)sqrt(familyPhotons / (300.0f * POINTSCALE));
            if (familyCutoff < game->minLightAdd)
                familyCutoff = game->minLightAdd;
        }

        // Family reach from the total area with the real emission scale: the cutoff and fade land exactly at the reach (no point-light prestep).
        attenuationModel_t familyModel;
        float familyAttenScale = SurfaceLightAttenScale(ls, &familyModel);
        float familyEmissionScale = SurfaceLightEmissionScale(ls);
        float familyReach = CalculateLightReach(totalArea, (ls->value * areaScale) * familyAttenScale * familyEmissionScale,
                                                familyCutoff, 0.0f, familyModel);

        light_t *startList = lights;

        // possibly create for both sides of the polygon
        int maxSide = ls->twoSided;
        // Liquids are volumetric and emit omnidirectionally from a single plane
        if (ls->contents & (CONTENTS_LAVA | CONTENTS_SLIME | CONTENTS_WATER | CONTENTS_FOG))
        {
            maxSide = 0;
        }

        for (side = 0; side <= maxSide; side++)
        {
            if (ds->surfaceType == MST_PATCH)
            {
                // curves
                mesh_t srcMesh, *mesh, *subdivided;
                srcMesh.width = ds->patchWidth;
                srcMesh.height = ds->patchHeight;
                srcMesh.verts = &drawVerts[ds->firstVert];

                mesh = SubdivideMesh(srcMesh, 8, 999);
                PutMeshOnCurve(*mesh);
                MakeMeshNormals(*mesh);
                subdivided = RemoveLinearMeshColumnsRows(mesh);
                FreeMesh(mesh);

                for (int x = 0; x < subdivided->width - 1; x++)
                {
                    for (int y = 0; y < subdivided->height - 1; y++)
                    {
                        drawVert_t *v[4];
                        v[0] = subdivided->verts + y * subdivided->width + x;
                        v[1] = v[0] + 1;
                        v[2] = v[0] + subdivided->width + 1;
                        v[3] = v[0] + subdivided->width;

                        // try to make a quad, otherwise two triangles
                        vec4_t plane;
                        PlaneFromPoints(plane, v[0]->xyz, v[3]->xyz, v[2]->xyz);
                        float dist = DotProduct(v[1]->xyz, plane) - plane[3];

                        if (fabs(dist) < 0.1f)
                        {
                            // quad
                            w = AllocWinding(4);
                            w->numpoints = 4;
                            VectorCopy(v[0]->xyz, w->points[0]);
                            VectorCopy(v[3]->xyz, w->points[1]);
                            VectorCopy(v[2]->xyz, w->points[2]);
                            VectorCopy(v[1]->xyz, w->points[3]);
                            VectorCopy(plane, normal);
                            if (side)
                            {
                                winding_t *t = w;
                                w = ReverseWinding(t);
                                FreeWinding(t);
                                VectorSubtract(vec3_origin, normal, normal);
                            }
                            SubdivideAreaLight(ls, w, normal, lightSubdivide, qtrue, familyCutoff, totalArea, familyReach);
                        }
                        else
                        {
                            // two triangles
                            // tri 1
                            w = AllocWinding(3);
                            w->numpoints = 3;
                            VectorCopy(v[0]->xyz, w->points[0]);
                            VectorCopy(v[3]->xyz, w->points[1]);
                            VectorCopy(v[2]->xyz, w->points[2]);
                            VectorCopy(plane, normal);
                            if (side)
                            {
                                winding_t *t = w;
                                w = ReverseWinding(t);
                                FreeWinding(t);
                                VectorSubtract(vec3_origin, normal, normal);
                            }
                            SubdivideAreaLight(ls, w, normal, lightSubdivide, qtrue, familyCutoff, totalArea, familyReach);

                            // tri 2
                            w = AllocWinding(3);
                            w->numpoints = 3;
                            VectorCopy(v[0]->xyz, w->points[0]);
                            VectorCopy(v[2]->xyz, w->points[1]);
                            VectorCopy(v[1]->xyz, w->points[2]);
                            PlaneFromPoints(plane, v[0]->xyz, v[2]->xyz, v[1]->xyz);
                            VectorCopy(plane, normal);
                            if (side)
                            {
                                winding_t *t = w;
                                w = ReverseWinding(t);
                                FreeWinding(t);
                                VectorSubtract(vec3_origin, normal, normal);
                            }
                            SubdivideAreaLight(ls, w, normal, lightSubdivide, qtrue, familyCutoff, totalArea, familyReach);
                        }
                    }
                }
                FreeMesh(subdivided);
            }
            else if (ds->surfaceType == MST_TRIANGLE_SOUP || ds->surfaceType == MST_PLANAR)
            {
                // polygons or misc_models
                for (j = 0; j < ds->numIndexes; j += 3)
                {
                    int i0 = drawIndexes[ds->firstIndex + j];
                    int i1 = drawIndexes[ds->firstIndex + j + 1];
                    int i2 = drawIndexes[ds->firstIndex + j + 2];

                    w = AllocWinding(3);
                    w->numpoints = 3;
                    VectorCopy(drawVerts[ds->firstVert + i0].xyz, w->points[0]);
                    VectorCopy(drawVerts[ds->firstVert + i1].xyz, w->points[1]);
                    VectorCopy(drawVerts[ds->firstVert + i2].xyz, w->points[2]);

                    if (ds->surfaceType == MST_PLANAR)
                    {
                        VectorCopy(ds->lightmapVecs[2], normal);
                    }
                    else
                    {
                        vec4_t plane;
                        PlaneFromPoints(plane, w->points[0], w->points[1], w->points[2]);
                        VectorCopy(plane, normal);
                    }

                    if (side)
                    {
                        winding_t *t = w;
                        w = ReverseWinding(t);
                        FreeWinding(t);
                        VectorSubtract(vec3_origin, normal, normal);
                    }
                    SubdivideAreaLight(ls, w, normal, lightSubdivide, qtrue, familyCutoff, totalArea, familyReach);
                }
            }
        }

        int familyCount = 0;
        light_t *l;
        for (l = lights; l && l != startList; l = l->next) {
            familyCount++;
        }
        if (familyCount > 0) {
            for (l = lights; l && l != startList; l = l->next) {
                l->familyCount = familyCount;
            }
        }

        qprintf("  Surface light family %s: area %.1f, photons %.1f, cutoff %.4f, reach %.1f, pieces %i\n",
                ls->shader, totalArea, ls->value * totalArea * areaScale * familyAttenScale,
                familyCutoff, familyReach, familyCount);
    }

    _printf("%5i point lights\n", numPointLights);
    _printf("%5i light emitting surfaces\n", c_lightSurfaces);
}

/*
==================
FindTargetEntity
==================
*/
entity_t *FindTargetEntity(const char *target)
{
    int i;
    const char *n;

    for (i = 0; i < num_entities; i++)
    {
        n = ValueForKey(&entities[i], "targetname");
        if (!strcmp(n, target))
        {
            return &entities[i];
        }
    }

    return NULL;
}

/*
=============
CreateEntityLights
=============
*/
void CreateEntityLights(void)
{
    int i;
    light_t *dl;
    entity_t *e, *e2;
    const char *name;
    const char *target;
    vec3_t dest;
    const char *_color;
    float intensity;
    int spawnflags;

    //
    // entities
    //
    for (i = 0; i < num_entities; i++)
    {
        e = &entities[i];
        name = ValueForKey(e, "classname");
        if (strncmp(name, "light", 5))
            continue;

        // Check if this is a sun entity (injected or manual)
        if (ValueForKey(e, "sun")[0])
        {
            float intensity;
            const char *t;
            entity_t *tEnt;

            // 1. Direction Calculation (Targeting > Vector Fallback)
            t = ValueForKey(e, "target");
            if (t && t[0] && (tEnt = FindTargetEntity(t)))
            {
                vec3_t sunOrigin, targetOrigin;
                GetVectorForKey(e, "origin", sunOrigin);
                GetVectorForKey(tEnt, "origin", targetOrigin);
                VectorSubtract(sunOrigin, targetOrigin, sunDirection);
            }
            else
            {
                // Fallback to high-precision dir from injector, then angles, then default
                const char *sunDirKey = ValueForKey(e, "sun_dir");
                const char *anglesStr = ValueForKey(e, "angles");

                if (sunDirKey && sunDirKey[0])
                {
                    GetVectorForKey(e, "sun_dir", sunDirection);
                }
                else if (anglesStr && anglesStr[0])
                {
                    vec3_t angles;
                    GetVectorForKey(e, "angles", angles);
                    float pitch = angles[0] * (Q_PI / 180.0f);
                    float yaw   = angles[1] * (Q_PI / 180.0f);
                    
                    // Note: sunDirection points TOWARDS the sun (upwards)
                    sunDirection[0] = cos(pitch) * cos(yaw);
                    sunDirection[1] = cos(pitch) * sin(yaw);
                    sunDirection[2] = -sin(pitch);
                }
                else
                {
                    VectorSet(sunDirection, -0.45, -0.3, 0.9); // Q3 default-ish (UP)
                }
            }
            VectorNormalize(sunDirection, sunDirection);

            // 2. Intensity and Color
            intensity = FloatForKey(e, "light");

            _color = ValueForKey(e, "color");
            if (_color && _color[0])
            {
                ParseColor(_color, sunLight);

                // If the mapper provided a separate 'light' key, we treat sunLight as a normalized multiplier
                if (intensity > 0)
                {
                    VectorScale(sunLight, intensity, sunLight);
                }
            }
            else
            {
                // Default white sun if no color provided
                if (intensity <= 0)
                    intensity = 300.0f;
                VectorSet(sunLight, intensity, intensity, intensity);
            }

            VectorScale(sunLight, directScale, sunLight);
            hasSun = qtrue;

            // inherit the map-wide default, then let the sun entity keys override
            sunGridAmbientScale = game->lightgridAmbientScale;
            const char *sunGridAmbientScaleStr = ValueForKey(e, "grid_ambientscale");
            if (sunGridAmbientScaleStr[0])
                sunGridAmbientScale = atof(sunGridAmbientScaleStr);

            sunGridDirectScale = game->lightgridDirectScale;
            const char *sunGridDirectScaleStr = ValueForKey(e, "grid_directscale");
            if (sunGridDirectScaleStr[0])
                sunGridDirectScale = atof(sunGridDirectScaleStr);

            const char *sunGridMaxAmbientStr = ValueForKey(e, "grid_maxambient");
            if (sunGridMaxAmbientStr[0])
                sunGridMaxAmbient = atof(sunGridMaxAmbientStr);

            const char *sunGridMaxDirectStr = ValueForKey(e, "grid_maxdirect");
            if (sunGridMaxDirectStr[0])
                sunGridMaxDirect = atof(sunGridMaxDirectStr);

            // Sun softbias is entity-owned, but stored separately from
            // game->sunSoftBias so a sun key cannot leak back into the global
            // profile/worldspawn/CLI configuration.
            hasSunEntitySoftBias = qfalse;
            sunEntitySoftBias = 0.0f;
            const char *sunSoftBiasStr = ValueForKey(e, "softbias");
            if (sunSoftBiasStr[0])
            {
                sunEntitySoftBias = (float)atof(sunSoftBiasStr);
                if (sunEntitySoftBias < 0.0f)
                    sunEntitySoftBias = 0.0f;
                else if (sunEntitySoftBias > 1.0f)
                    sunEntitySoftBias = 1.0f;
                hasSunEntitySoftBias = qtrue;
            }

            continue;
        }

        numPointLights++;
        dl = malloc(sizeof(*dl));
        memset(dl, 0, sizeof(*dl));
        dl->next = lights;
        lights = dl;
        dl->gridAmbientScale = game->lightgridAmbientScale;
        dl->gridDirectScale = game->lightgridDirectScale;
        dl->coneSoftness = 1.0f;

        dl->attenuationModel = game->attenuationModel;
        spawnflags = FloatForKey(e, "spawnflags");
        if (spawnflags & 1)
        {
            dl->attenuationModel = ATTENUATION_LINEAR;
        }

        const char *attStr = ValueForKey(e, "attenuation");
        if (attStr[0])
        {
            if (!Q_stricmp(attStr, "soft"))
                dl->attenuationModel = ATTENUATION_INVERSE;
            else if (!Q_stricmp(attStr, "linear"))
                dl->attenuationModel = ATTENUATION_LINEAR;
            else if (!Q_stricmp(attStr, "standard"))
                dl->attenuationModel = ATTENUATION_INVERSE_SQUARE;
            else if (!Q_stricmp(attStr, "unreal"))
                dl->attenuationModel = ATTENUATION_UNREAL;
            else if (!Q_stricmp(attStr, "smoothstep"))
                dl->attenuationModel = ATTENUATION_SMOOTHSTEP;
            else
                _printf("WARNING: Unknown attenuation mode '%s' on light entity\n", attStr);
        }

        GetVectorForKey(e, "origin", dl->origin);
        dl->style = FloatForKey(e, "style");
        if (dl->style < 0)
            dl->style = 0;

        intensity = FloatForKey(e, "light");
        if (!intensity)
            intensity = 300;

        float rawIntensity = intensity;

        _color = ValueForKey(e, "color");
        if (_color && _color[0])
        {
            ParseColor(_color, dl->color);
        }
        else
        {
            // If no color key, check for lightimage
            const char *lightimage = ValueForKey(e, "lightimage");
            if (lightimage[0])
            {
                shaderInfo_t *si = ShaderInfoForShader(lightimage);
                if (si)
                {
                    VectorScale(si->averageColor, 1.0f / 255.0f, dl->color);
                }
                else
                {
                    dl->color[0] = dl->color[1] = dl->color[2] = 1.0;
                }
            }
            else
            {
                dl->color[0] = dl->color[1] = dl->color[2] = 1.0;
            }
        }

        if (dl->attenuationModel == ATTENUATION_SMOOTHSTEP)
        {
            intensity = intensity * POINTSCALE_SMOOTHSTEP;
        }
        else if (dl->attenuationModel == ATTENUATION_INVERSE)
        {
            intensity = intensity * POINTSCALE_SOFT;
        }
        else
        {
            intensity = intensity * POINTSCALE;
        }
        
        intensity = intensity * directScale;
        dl->photons = intensity;

        dl->coneSoftness = FloatForKey(e, "softness");
        if (dl->coneSoftness < 0)
            dl->coneSoftness = 0;
        else if (!ValueForKey(e, "softness")[0])
            dl->coneSoftness = 1.0f; // Default if key missing

        const char *softBiasStr = ValueForKey(e, "softbias");
        if (softBiasStr[0])
        {
            dl->softBias = (float)atof(softBiasStr);
            if (dl->softBias < 0.0f)
                dl->softBias = 0.0f;
            else if (dl->softBias > 1.0f)
                dl->softBias = 1.0f;
            dl->hasSoftBias = qtrue;
        }

        const char *cutoffStr = ValueForKey(e, "cutoff");
        const char *energyCutoffStr = ValueForKey(e, "energycutoff");
        float entityCutoffAnchor = 0.0f;
        float entityEnergyCutoff = 0.0f;
        if (cutoffStr[0])
        {
            entityCutoffAnchor = (float)atof(cutoffStr);
            if (entityCutoffAnchor < 0.001f)
                entityCutoffAnchor = 0.001f;
        }
        if (energyCutoffStr[0])
        {
            entityEnergyCutoff = (float)atof(energyCutoffStr);
            if (entityEnergyCutoff > 0.0f && entityEnergyCutoff < 0.001f)
                entityEnergyCutoff = 0.001f;
        }

        const char *fadeoutStr = ValueForKey(e, "fadeout");
        if (fadeoutStr[0])
        {
            dl->fadeout = atof(fadeoutStr);
            if (dl->fadeout < 0.0f)
                dl->fadeout = 0.0f;
            else if (dl->fadeout > 1.0f)
                dl->fadeout = 1.0f;
        }
        else
            dl->fadeout = game->fadeout;

        const char *nodeluxeStr = ValueForKey(e, "nodeluxe");
        if (nodeluxeStr[0] && atoi(nodeluxeStr))
            dl->noDeluxeInfluence = qtrue;

        const char *gridAmbientScaleStr = ValueForKey(e, "grid_ambientscale");
        if (gridAmbientScaleStr[0])
            dl->gridAmbientScale = atof(gridAmbientScaleStr);

        const char *gridDirectScaleStr = ValueForKey(e, "grid_directscale");
        if (gridDirectScaleStr[0])
            dl->gridDirectScale = atof(gridDirectScaleStr);

        const char *gridMaxAmbientStr = ValueForKey(e, "grid_maxambient");
        if (gridMaxAmbientStr[0])
            dl->gridMaxAmbient = atof(gridMaxAmbientStr);

        const char *gridMaxDirectStr = ValueForKey(e, "grid_maxdirect");
        if (gridMaxDirectStr[0])
            dl->gridMaxDirect = atof(gridMaxDirectStr);

        dl->type = emit_point;

        // spotlights
        target = ValueForKey(e, "target");
        const char *dirStr = ValueForKey(e, "dir");
        const char *anglesStr = ValueForKey(e, "angles");
        qboolean isSpotlight = qfalse;

        if (target[0])
        {
            e2 = FindTargetEntity(target);
            if (!e2)
            {
                _printf("WARNING: light at (%i %i %i) has missing target with name: %s.\n",
                        (int)dl->origin[0], (int)dl->origin[1], (int)dl->origin[2], target);
            }
            else
            {
                GetVectorForKey(e2, "origin", dest);
                VectorSubtract(dest, dl->origin, dl->normal);
                if (VectorNormalize(dl->normal, dl->normal) > 0)
                {
                    isSpotlight = qtrue;
                }
            }
        }
        else if (dirStr[0])
        {
            GetVectorForKey(e, "dir", dl->normal);
            if (VectorNormalize(dl->normal, dl->normal) > 0)
            {
                isSpotlight = qtrue;
            }
        }
        else if (anglesStr[0])
        {
            vec3_t angles;
            GetVectorForKey(e, "angles", angles);
            float yaw = angles[1] * (Q_PI / 180.0f);
            float pitch = angles[0] * (Q_PI / 180.0f);
            dl->normal[0] = cos(yaw) * cos(pitch);
            dl->normal[1] = sin(yaw) * cos(pitch);
            dl->normal[2] = -sin(pitch);
            VectorNormalize(dl->normal, dl->normal);
            isSpotlight = qtrue;
        }

        if (isSpotlight)
        {
            float radius = FloatForKey(e, "radius");
            if (!radius)
                radius = 64;

            dl->radiusByDist = (radius + ((SPOTLIGHT_SOFTNESS_RANGE * 0.5f) * dl->coneSoftness)) / DEFAULT_SPOTLIGHT_TARGET_DISTANCE;
            dl->type = emit_spotlight;

            // Backlight / Backsplash implementation
            float bsFraction = game->backSplashSpot;

            const char *bsStr = ValueForKey(e, "backsplash");
            
            if (bsStr[0])
            {
                bsFraction = atof(bsStr);
                if (bsFraction < 0.0f) bsFraction = 0.0f;
                if (bsFraction > 1.0f) bsFraction = 1.0f;
            }

            if (bsFraction > 0.0f)
            {
                light_t *bl = malloc(sizeof(*bl));
                memcpy(bl, dl, sizeof(*bl)); // Inherit color, style, flags, etc.
                bl->softBias = 0.0f;
                bl->hasSoftBias = qfalse;
                bl->next = lights;
                lights = bl;

                const char *bsNodeluxeStr = ValueForKey(e, "backsplash_nodeluxe");
                if (bsNodeluxeStr[0] && atoi(bsNodeluxeStr))
                    bl->noDeluxeInfluence = qtrue;
                else
                    bl->noDeluxeInfluence = qfalse; // Reset inherited flag from primary light

                VectorMA(dl->origin, 4.0f, dl->normal, bl->origin);
                bl->type = emit_point;
                bl->attenuationModel = ATTENUATION_INVERSE; // backsplash lights are always soft
                bl->prestep = 0.0f;
                bl->photons = rawIntensity * bsFraction * POINTSCALE_SOFT;
                
                // Configure specific cutoff and fadeout for backsplash
                bl->min_light_add = 0.3f;
                bl->fadeout = 0.3f;

                float scaled_cutoff = sqrt(bl->photons) * 0.1f; // Reach = sqrt(intensity) * 10
                if (scaled_cutoff > bl->min_light_add)
                    bl->min_light_add = scaled_cutoff;
                
                bl->reach = CalculateLightReach(0, bl->photons, bl->min_light_add, bl->prestep, bl->attenuationModel);
                bl->attnSoftnessRange = bl->reach * bl->fadeout;
            }
        }
        const char *prestepStr = ValueForKey(e, "prestep");
        if (!prestepStr[0])
            prestepStr = ValueForKey(e, "rampoffset");
        if (!prestepStr[0])
            prestepStr = ValueForKey(e, "extradist");
        
        if (prestepStr[0])
            dl->prestep = atof(prestepStr);
        else
            dl->prestep = DEFAULT_ATTN_OFFSET;

        if (dl->prestep < 0.0f)
            dl->prestep = 0.0f;

        // resolve the cutoff mode: explicit energy > explicit anchor > global energy > global anchor
        if (entityEnergyCutoff > 0.0f)
        {
            dl->min_light_add = entityEnergyCutoff;
        }
        else if (game->energyCutoff > 0.0f)
        {
            dl->min_light_add = game->energyCutoff;
        }
        else
        {
            float cutoffAnchor = (entityCutoffAnchor > 0.0f) ? entityCutoffAnchor : game->cutoffAnchor;
            dl->min_light_add = cutoffAnchor * (float)sqrt(rawIntensity / 300.0f);
            if (dl->min_light_add < game->minLightAdd)
                dl->min_light_add = game->minLightAdd;
        }

        dl->reach = CalculateLightReach(0, dl->photons, dl->min_light_add, dl->prestep, dl->attenuationModel);
        dl->attnSoftnessRange = dl->reach * dl->fadeout;

        // warn when the resolved cutoff deletes the light entirely
        if (dl->photons > 0 && dl->reach <= 0.0f &&
            CalculateLightReach(0, dl->photons, game->minLightAdd, dl->prestep, dl->attenuationModel) > 0.0f)
        {
            _printf("WARNING: light at (%i %i %i) contributes nothing: cutoff %.3f exceeds its peak energy\n",
                    (int)dl->origin[0], (int)dl->origin[1], (int)dl->origin[2], dl->min_light_add);
        }
    }
}

/*
================
SetEntityOrigins

Find the offset values for inline models
================
*/
void SetEntityOrigins(void)
{
    int i, j;
    entity_t *e;
    vec3_t origin;
    const char *key;
    int modelnum;
    dmodel_t *dm;

    for (i = 0; i < num_entities; i++)
    {
        e = &entities[i];
        key = ValueForKey(e, "model");
        if (key[0] != '*')
        {
            continue;
        }
        modelnum = atoi(key + 1);
        dm = &dmodels[modelnum];

        // set entity surface to true for all surfaces for this model
        for (j = 0; j < dm->numSurfaces; j++)
        {
            localSurfaces[dm->firstSurface + j].isEntity = qtrue;
        }

        key = ValueForKey(e, "origin");
        if (!key[0])
        {
            continue;
        }
        GetVectorForKey(e, "origin", origin);

        // set origin for all surfaces for this model
        for (j = 0; j < dm->numSurfaces; j++)
        {
            int surfIdx = dm->firstSurface + j;
            VectorCopy(origin, localSurfaces[surfIdx].entityOrigin);
            localSurfaces[surfIdx].isEntity = qtrue;
        }
    }
}

/*
================
LoadSurfaceExtraFile

Loads per-surface metadata from a binary .srf sidecar file.
================
*/
static extraSurface_t *LoadSurfaceExtraFile(const char *path, int *numSurfaces)
{
    char srfPath[1024];
    char cacheDir[1024];
    char fileName[260];
    char baseDir[1024];
    char baseName[256];
    FILE *f;
    int count;
    extraSurface_t *extra;

    ExtractFileBase(path, baseName);
    GetMapOutputDir(path, baseDir);
    if (!Q_ComposePath(cacheDir, sizeof(cacheDir), baseDir, "cache"))
        Error("Surface extra path is too long");
    snprintf(fileName, sizeof(fileName), "%s.srf", baseName);
    if (!Q_ComposePath(srfPath, sizeof(srfPath), cacheDir, fileName))
        Error("Surface extra path is too long");

    f = fopen(srfPath, "rb");
    if (!f)
    {
        _printf("WARNING: Could not load surface extra file %s\n", srfPath);
        return NULL;
    }

    if (fread(&count, sizeof(int), 1, f) != 1)
    {
        fclose(f);
        return NULL;
    }

    extra = malloc(sizeof(extraSurface_t) * count);
    if (fread(extra, sizeof(extraSurface_t), count, f) != (size_t)count)
    {
        free(extra);
        fclose(f);
        return NULL;
    }

    fclose(f);
    if (numSurfaces)
        *numSurfaces = count;
    return extra;
}

/*
================
BuildLocalSurfaces

Consolidates geometric bounds, entity offsets, and sidecar data
================
*/
void BuildLocalSurfaces(void)
{
    int i, j;
    vec3_t mins, maxs;
    char mapName[1024];
    int numPatchesSubdivided = 0;

    brushCastsShadow = malloc(numbrushes * sizeof(qboolean));

    _printf("--- BuildLocalSurfaces ---\n");

    localSurfaces = calloc(numDrawSurfaces, sizeof(localSurface_t));

    for (i = 0; i < numDrawSurfaces; i++)
    {
        dsurface_t *ds = &drawSurfaces[i];
        localSurfaces[i].smoothingRadius = -1.0f;

        // Cache the base shader lookup once. ShaderInfoForShader() is a linear
        // scan over every shader, and the alpha filter used to call it per ray
        // hit (profile: ~20% of ambient CPU in Q_stricmp alone).
        localSurfaces[i].si = ShaderInfoForShader(dshaders[ds->shaderNum].shader);

        // 1. Compute geometric bounds
        ClearBounds(mins, maxs);
        if (ds->numVerts > 0)
        {
            for (j = 0; j < ds->numVerts; j++)
            {
                AddPointToBounds(drawVerts[ds->firstVert + j].xyz, mins, maxs);
            }
            SphereFromBounds(mins, maxs, localSurfaces[i].origin, &localSurfaces[i].radius);
        }
        else
        {
            VectorClear(localSurfaces[i].origin);
            localSurfaces[i].radius = 0;
        }

        // 1.5 Cache patch geometry
        if (ds->surfaceType == MST_PATCH &&
            !(localSurfaces[i].si && (localSurfaces[i].si->contents & CONTENTS_TRISOUP)))
        {
            shaderInfo_t *si = localSurfaces[i].si; // cached base shader
            int ssize = game->defaultSampleSize;
            if (si && si->lightmapSampleSize)
                ssize = si->lightmapSampleSize;
            localSurfaces[i].patchMesh = SubdividePatchForLighting(ds, (float)ssize);
            numPatchesSubdivided++;
        }
        else
        {
            localSurfaces[i].patchMesh = NULL;
        }
    }

    if (numPatchesSubdivided > 0)
    {
        _printf("    %d patch meshes subdivided and cached.\n", numPatchesSubdivided);
    }

    // 2. Process entity origins (writes to localSurfaces[i].entityOrigin / isEntity)
    SetEntityOrigins();

    // 3. Load sidecar metadata and initialize defaults
    // mapName logic from main.c
    extern char source[];
    strcpy(mapName, source);
    StripExtension(mapName);
    
    int numExtra = 0;
    extraSurface_t *extra = LoadSurfaceExtraFile(mapName, &numExtra);
    qboolean hasDoublesideMeta = (extra && numExtra == numDrawSurfaces) ? qtrue : qfalse;
    
    // Remember each surface's sidecar castShadows value (-1 = unset) so the
    // Map Shadow Groups pass can preserve per-surface overrides (func_group /
    // func_trisoup geometry merged into worldspawn) while still applying the
    // dmodel-level default for everything else.
    int *sidecarCastShadows = malloc(numDrawSurfaces * sizeof(int));
    if (!sidecarCastShadows)
        Error("BuildLocalSurfaces: malloc failed for sidecarCastShadows");
    
    // rad_interval is now game->radiosityInterval
    for (i = 0; i < numDrawSurfaces; i++)
    {
        dsurface_t *ds = &drawSurfaces[i];
        if (g_fast) {
            int ri = 32 / game->defaultSampleSize;
            if (ri < 8) {
                ri = 8;
            }

            localSurfaces[i].radInterval = ri;
        } else {
            localSurfaces[i].radInterval = game->radiosityInterval;
        }
        
        // Ensure trisoups have enough quality for radiosity unless -fast is active
        if (ds->surfaceType == MST_TRIANGLE_SOUP && !g_fast)
        {
            shaderInfo_t *si = localSurfaces[i].si; // cached base shader
            int ssize = game->defaultSampleSize;
            if (si && si->lightmapSampleSize)
                ssize = si->lightmapSampleSize;

            int oldInterval = localSurfaces[i].radInterval;
            while (localSurfaces[i].radInterval > 1 && localSurfaces[i].radInterval * ssize > 16) {
                localSurfaces[i].radInterval /= 2;
            }
            if (verbose && localSurfaces[i].radInterval != oldInterval) {
                qprintf("  Surface %d (Trisoup): rad_interval reduced from %d to %d (ssize: %d)\n", i, oldInterval, localSurfaces[i].radInterval, ssize);
            }
        }

        localSurfaces[i].smoothingRadius = game->defaultSmoothRadius;
        localSurfaces[i].si_override = NULL;

        // Apply sidecar if present
        if (extra && i < numExtra)
        {
            qboolean shaderOverride = qfalse;

            if (extra[i].smoothingRadius >= 0.0f) {
                localSurfaces[i].smoothingRadius = extra[i].smoothingRadius;
            }
            if (extra[i].lightValue >= 0.0f || extra[i].backsplashFraction >= 0.0f || extra[i].lightSubdivide >= 0.0f || extra[i].cutoff > 0.0f || extra[i].fadeout > 0.0f) {
                shaderOverride = qtrue;
            }
            if (extra[i].lightColor[0] >= 0.0f && extra[i].lightColor[1] >= 0.0f && extra[i].lightColor[2] >= 0.0f ) {
                shaderOverride = qtrue;
            }
            if (extra[i].noDeluxeInfluence != -1 || extra[i].noDeluxeInfluenceBacksplash != -1 || extra[i].gridAmbientScale >= 0.0f || extra[i].gridDirectScale >= 0.0f || extra[i].gridMaxAmbient >= 0.0f || extra[i].gridMaxDirect >= 0.0f) {
                shaderOverride = qtrue;
            }

            if (shaderOverride)
            {
                localSurfaces[i].si_override = malloc(sizeof(shaderInfo_t));
                memcpy(localSurfaces[i].si_override, localSurfaces[i].si, sizeof(shaderInfo_t));

                if (extra[i].lightValue >= 0.0f) {
                    localSurfaces[i].si_override->value = extra[i].lightValue;
                }
                if (extra[i].backsplashFraction >= 0.0f) {
                    localSurfaces[i].si_override->backsplashFraction = extra[i].backsplashFraction;
                }
                if (extra[i].lightSubdivide >= 0.0f) {
                    localSurfaces[i].si_override->lightSubdivide = extra[i].lightSubdivide;
                }
                if (extra[i].lightColor[0] >= 0.0f && extra[i].lightColor[1] >= 0.0f && extra[i].lightColor[2] >= 0.0f) {
                    VectorCopy(extra[i].lightColor, localSurfaces[i].si_override->color);
                }
                if (extra[i].cutoff > 0.0f) {
                    localSurfaces[i].si_override->cutoff = extra[i].cutoff;
                }
                if (extra[i].fadeout > 0.0f) {
                    localSurfaces[i].si_override->fadeout = extra[i].fadeout;
                }
                if (extra[i].hasAttenuationOverride) {
                    localSurfaces[i].si_override->hasAttenuationOverride = qtrue;
                    localSurfaces[i].si_override->attenuationModel = extra[i].attenuationModel;
                }
                if (extra[i].noDeluxeInfluence != -1) {
                    localSurfaces[i].si_override->noDeluxeInfluence = extra[i].noDeluxeInfluence ? qtrue : qfalse;
                }
                if (extra[i].noDeluxeInfluenceBacksplash != -1) {
                    localSurfaces[i].si_override->noDeluxeInfluenceBacksplash = extra[i].noDeluxeInfluenceBacksplash ? qtrue : qfalse;
                }
                if (extra[i].gridAmbientScale >= 0.0f) {
                    localSurfaces[i].si_override->gridAmbientScale = extra[i].gridAmbientScale;
                }
                if (extra[i].gridDirectScale >= 0.0f) {
                    localSurfaces[i].si_override->gridDirectScale = extra[i].gridDirectScale;
                }
                if (extra[i].gridMaxAmbient >= 0.0f) {
                    localSurfaces[i].si_override->gridMaxAmbient = extra[i].gridMaxAmbient;
                }
                if (extra[i].gridMaxDirect >= 0.0f) {
                    localSurfaces[i].si_override->gridMaxDirect = extra[i].gridMaxDirect;
                }
            }
        }

        // Resolve vertex color override: shader is the base, entity key wins.
        {
            shaderInfo_t *si = localSurfaces[i].si_override ? localSurfaces[i].si_override : localSurfaces[i].si;
            if (si && si->overrideVertexColor)
            {
                if (verbose) _printf("  Surface %d resolved shader %s (VertexColor: YES)\n", i, si->shader);
                localSurfaces[i].overrideVertexColor = qtrue;
                VectorCopy(si->vertexColor, localSurfaces[i].vertexColor);
            }
            else
            {
                if (verbose && ds->surfaceType == MST_TRIANGLE_SOUP) _printf("  Surface %d resolved shader %s (VertexColor: NO)\n", i, si->shader);
                localSurfaces[i].overrideVertexColor = qfalse;
                VectorClear(localSurfaces[i].vertexColor);
            }

            // Entity-level 'vertexcolor' key (func_group / misc_model) overrides the shader.
            if (extra && i < numExtra && extra[i].overrideVertexColor)
            {
                localSurfaces[i].overrideVertexColor = qtrue;
                VectorCopy(extra[i].vertexColor, localSurfaces[i].vertexColor);
            }

            // Resolve vertex alpha override: shader is the base, entity key wins.
            if (si && si->overrideVertexAlpha)
            {
                localSurfaces[i].overrideVertexAlpha = qtrue;
                localSurfaces[i].vertexAlpha = si->vertexAlpha;
            }
            else
            {
                localSurfaces[i].overrideVertexAlpha = qfalse;
                localSurfaces[i].vertexAlpha = 1.0f;
            }

            // Entity-level 'vertexalpha' key (func_group / misc_model) overrides the shader.
            if (extra && i < numExtra && extra[i].overrideVertexAlpha)
            {
                localSurfaces[i].overrideVertexAlpha = qtrue;
                localSurfaces[i].vertexAlpha = extra[i].vertexAlpha;
            }
        }

        // Apply supersampling override
        localSurfaces[i].superSampleRadius = -1.0f; // Default
        if (extra && i < numExtra) {
            localSurfaces[i].superSampleRadius = extra[i].superSampleRadius;
        }

        // Incorporate global switch if not set in entity
        if (localSurfaces[i].superSampleRadius < 0.0f) {
            localSurfaces[i].superSampleRadius = game->superSampleRadius;
        }

        localSurfaces[i].upscale = 0;
        if (extra && i < numExtra) {
            localSurfaces[i].upscale = extra[i].upscale;
        }
        if (localSurfaces[i].upscale == 0) {
            localSurfaces[i].upscale = upscale ? 2 : 1;
        }

        // Pass sidecar castShadows (initially defaulting to qtrue before dmodel overrides)
        localSurfaces[i].castShadows = qtrue; 
        sidecarCastShadows[i] = -1;
        localSurfaces[i].doublesideBack = qfalse;
        localSurfaces[i].doublesideSource = -1;
        if (hasDoublesideMeta) {
            localSurfaces[i].doublesideBack = extra[i].doublesideBack ? qtrue : qfalse;
            localSurfaces[i].doublesideSource = extra[i].doublesideSource;
            if (localSurfaces[i].doublesideSource < 0 ||
                localSurfaces[i].doublesideSource >= numDrawSurfaces)
                localSurfaces[i].doublesideSource = -1;
        }
        if (extra && i < numExtra && extra[i].castShadows != -1) {
            sidecarCastShadows[i] = extra[i].castShadows;
            localSurfaces[i].castShadows = extra[i].castShadows ? qtrue : qfalse;
        }

        if (extra && i < numExtra) {
            localSurfaces[i].isPlanarDerived = extra[i].isPlanarDerived;
            localSurfaces[i].sampleSize = extra[i].sampleSize;
            strncpy(localSurfaces[i].smoothgroup, extra[i].smoothgroup, sizeof(localSurfaces[i].smoothgroup) - 1);
        } else {
            localSurfaces[i].sampleSize = (float)game->defaultSampleSize;
            localSurfaces[i].smoothgroup[0] = '\0';
        }
    }
    if (extra)
        free(extra);

    // 4. Map Shadow Groups
    {
        qboolean *modelCastsShadow = malloc(nummodels * sizeof(qboolean));
        int m, b, s;
        entity_t *e;
        const char *modelKey, *csKey;

        // Initialize worldspawn to cast shadows, others to false
        modelCastsShadow[0] = qtrue;
        if (num_entities > 0) {
            csKey = ValueForKey(&entities[0], "castshadows");
            if (!csKey[0]) csKey = ValueForKey(&entities[0], "cs");
            if (csKey[0] && atoi(csKey) == 0) {
                modelCastsShadow[0] = qfalse;
            }
        }

        for (m = 1; m < nummodels; m++) {
            modelCastsShadow[m] = qfalse;
        }

        // Parse entities to find bmodel overrides
        for (m = 1; m < num_entities; m++) {
            e = &entities[m];
            modelKey = ValueForKey(e, "model");
            if (modelKey[0] == '*') {
                int modelNum = atoi(modelKey + 1);
                if (modelNum > 0 && modelNum < nummodels) {
                    csKey = ValueForKey(e, "castshadows");
                    if (!csKey[0]) csKey = ValueForKey(e, "cs"); // alias

                    if (csKey[0] && atoi(csKey) == 1) {
                        modelCastsShadow[modelNum] = qtrue;
                    }
                }
            }
        }

        // Propagate to brushes and surfaces
        for (m = 0; m < nummodels; m++) {
            qboolean casts = modelCastsShadow[m];
            
            for (b = 0; b < dmodels[m].numBrushes; b++) {
                brushCastsShadow[dmodels[m].firstBrush + b] = casts;
            }
            
            for (s = 0; s < dmodels[m].numSurfaces; s++) {
                // A per-surface sidecar override (func_group / func_trisoup /
                // misc_model castshadows key) takes precedence over the
                // dmodel-level default.
                int surf = dmodels[m].firstSurface + s;
                if (sidecarCastShadows[surf] != -1)
                    continue;
                localSurfaces[surf].castShadows = casts;
            }
        }
    }

    free(sidecarCastShadows);
}

/*
==========================
VisualizeLightmapAllocation
==========================
*/
#define RASTERIZE_PLANAR_UVS 0

static void RasterizeTriangleToMask(dsurface_t *ds, float st0[2], float st1[2], float st2[2])
{
    float minX = st0[0];
    if (st1[0] < minX)
        minX = st1[0];
    if (st2[0] < minX)
        minX = st2[0];
    float maxX = st0[0];
    if (st1[0] > maxX)
        maxX = st1[0];
    if (st2[0] > maxX)
        maxX = st2[0];
    float minY = st0[1];
    if (st1[1] < minY)
        minY = st1[1];
    if (st2[1] < minY)
        minY = st2[1];
    float maxY = st0[1];
    if (st1[1] > maxY)
        maxY = st1[1];
    if (st2[1] > maxY)
        maxY = st2[1];

    int startX = (int)floor(minX) - ds->lightmapOffset[0][0];
    int endX = (int)ceil(maxX) - ds->lightmapOffset[0][0];
    int startY = (int)floor(minY) - ds->lightmapOffset[0][1];
    int endY = (int)ceil(maxY) - ds->lightmapOffset[0][1];

    if (startX < 0)
        startX = 0;
    if (endX >= ds->lightmapWidth)
        endX = ds->lightmapWidth - 1;
    if (startY < 0)
        startY = 0;
    if (endY >= ds->lightmapHeight)
        endY = ds->lightmapHeight - 1;

    if (startX > endX || startY > endY)
        return;

    // Edge functions for fast incremental rasterization
    float dx01 = st0[0] - st1[0];
    float dy01 = st0[1] - st1[1];
    float dx12 = st1[0] - st2[0];
    float dy12 = st1[1] - st2[1];
    float dx20 = st2[0] - st0[0];
    float dy20 = st2[1] - st0[1];

    // Determine winding order
    float area = dx01 * dy20 - dy01 * dx20;
    if (area == 0.0f)
        return; // Degenerate triangle

    // Flip edges if winding is negative so "inside" is always positive
    if (area < 0.0f)
    {
        dx01 = -dx01;
        dy01 = -dy01;
        dx12 = -dx12;
        dy12 = -dy12;
        dx20 = -dx20;
        dy20 = -dy20;
    }

    // Starting point (pixel center)
    float px0 = (float)ds->lightmapOffset[0][0] + (float)startX + 0.5f;
    float py0 = (float)ds->lightmapOffset[0][1] + (float)startY + 0.5f;

    // Initial edge values at (startX, startY)
    float e0_row = (px0 - st0[0]) * dy01 - (py0 - st0[1]) * dx01;
    float e1_row = (px0 - st1[0]) * dy12 - (py0 - st1[1]) * dx12;
    float e2_row = (px0 - st2[0]) * dy20 - (py0 - st2[1]) * dx20;

    for (int y = startY; y <= endY; y++)
    {
        float e0 = e0_row;
        float e1 = e1_row;
        float e2 = e2_row;

        int p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + y) * LIGHTMAP_WIDTH + ds->lightmapOffset[0][0] + startX;

        for (int x = startX; x <= endX; x++)
        {
            // Epsilon tolerance for edge coverage
            if (e0 >= -0.001f && e1 >= -0.001f && e2 >= -0.001f)
            {
                lightAlphaMask[p] = ds->surfaceType;
            }
            // Step X
            e0 += dy01;
            e1 += dy12;
            e2 += dy20;
            p++;
        }

        // Step Y
        e0_row -= dx01;
        e1_row -= dx12;
        e2_row -= dx20;
    }
}

void GenerateLightmapAlphaMask(void)
{
    int i, x, y, p;
    dsurface_t *ds;

    if (!lightAlphaMask)
        return;

    _printf("--- GenerateLightmapAlphaMask ---\n");

    for (i = 0; i < numDrawSurfaces; i++)
    {
        ds = &drawSurfaces[i];
        if (ds->lightmapNum[0] < 0)
            continue;

        if (ds->surfaceType == MST_PATCH)
        {
            mesh_t *mesh = localSurfaces[i].patchMesh;
            if (!mesh)
                continue;

            for (int my = 0; my < mesh->height - 1; my++)
            {
                for (int mx = 0; mx < mesh->width - 1; mx++)
                {
                    drawVert_t *v00 = &mesh->verts[my * mesh->width + mx];
                    drawVert_t *v10 = &mesh->verts[my * mesh->width + mx + 1];
                    drawVert_t *v01 = &mesh->verts[(my + 1) * mesh->width + mx];
                    drawVert_t *v11 = &mesh->verts[(my + 1) * mesh->width + mx + 1];
                    float st00[2] = {v00->lightmap[0][0] * LIGHTMAP_WIDTH, v00->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st10[2] = {v10->lightmap[0][0] * LIGHTMAP_WIDTH, v10->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st01[2] = {v01->lightmap[0][0] * LIGHTMAP_WIDTH, v01->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st11[2] = {v11->lightmap[0][0] * LIGHTMAP_WIDTH, v11->lightmap[0][1] * LIGHTMAP_HEIGHT};

                    RasterizeTriangleToMask(ds, st00, st10, st11);
                    RasterizeTriangleToMask(ds, st00, st11, st01);
                }
            }
        }
        else if (ds->surfaceType == MST_TRIANGLE_SOUP || (ds->surfaceType == MST_PLANAR && RASTERIZE_PLANAR_UVS))
        {
            for (int j = 0; j < ds->numIndexes; j += 3)
            {
                drawVert_t *v0 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j]];
                drawVert_t *v1 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 1]];
                drawVert_t *v2 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 2]];
                float st0[2] = {v0->lightmap[0][0] * LIGHTMAP_WIDTH, v0->lightmap[0][1] * LIGHTMAP_HEIGHT};
                float st1[2] = {v1->lightmap[0][0] * LIGHTMAP_WIDTH, v1->lightmap[0][1] * LIGHTMAP_HEIGHT};
                float st2[2] = {v2->lightmap[0][0] * LIGHTMAP_WIDTH, v2->lightmap[0][1] * LIGHTMAP_HEIGHT};
                RasterizeTriangleToMask(ds, st0, st1, st2);
            }
        }
        else
        {
            // Planar faces (with RASTERIZE_PLANAR_UVS == 0) and others: fill the bounding box
            for (y = 0; y < ds->lightmapHeight; y++)
            {
                for (x = 0; x < ds->lightmapWidth; x++)
                {
                    p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + y) * LIGHTMAP_WIDTH +
                        (ds->lightmapOffset[0][0] + x);
                    lightAlphaMask[p] = ds->surfaceType;
                }
            }
        }
    }

    _printf("done.\n");
}

/*
==========================
ExportAlphaMask
==========================
*/
void ExportAlphaMask(const char *filenamePrefix)
{
    int i, x, y, p, numPages;
    char filename[1024];
    dsurface_t *ds;
    int k;
    byte color[3];

    if (!lightAlphaMask)
        return;

    _printf("--- ExportAlphaMask (%s) ---\n", filenamePrefix);
    
    byte *debugBytes = malloc(numLightBytes);
    if (!debugBytes)
    {
        _printf("WARNING: Failed to allocate memory for ExportAlphaMask\n");
        return;
    }
    memset(debugBytes, 24, numLightBytes);

    for (i = 0; i < numDrawSurfaces; i++)
    {
        ds = &drawSurfaces[i];
        if (ds->lightmapNum[0] < 0)
            continue;

        color[0] = (i * 123) % 200 + 55;
        color[1] = (i * 456) % 200 + 55;
        color[2] = (i * 789) % 200 + 55;

        int scale = upscale ? 2 : 1;
        int currentGutter = upscale ? (GUTTER * 2) : 0;
        int extW = ds->lightmapWidth * scale + currentGutter * 2;
        int extH = ds->lightmapHeight * scale + currentGutter * 2;

        for (y = 0; y < extH; y++)
        {
            for (x = 0; x < extW; x++)
            {
                int px = ds->lightmapOffset[0][0] + (x - currentGutter) / scale;
                int py = ds->lightmapOffset[0][1] + (y - currentGutter) / scale;

                if (px >= 0 && px < LIGHTMAP_WIDTH && py >= 0 && py < LIGHTMAP_HEIGHT)
                {
                    p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + py) * LIGHTMAP_WIDTH + px;
                    if (lightAlphaMask[p])
                    {
                        k = p * 3;
                        debugBytes[k] = color[0];
                        debugBytes[k + 1] = color[1];
                        debugBytes[k + 2] = color[2];
                    }
                }
            }
        }
    }

    numPages = 0;
    for (i = 0; i < numDrawSurfaces; i++)
    {
        if (drawSurfaces[i].lightmapNum[0] > numPages)
            numPages = drawSurfaces[i].lightmapNum[0];
    }
    numPages++;

    char baseDir[1024];
    char outDir[1024];
    GetMapOutputDir(source, baseDir);
    if (!Q_ComposePath(outDir, sizeof(outDir), baseDir, "lightmaps/"))
        Error("Lightmap output path is too long");
    CreatePath(outDir);

    for (i = 0; i < numPages; i++)
    {
        size_t leafSize = strlen(filenamePrefix) + 32;
        char *leaf = malloc(leafSize);
        snprintf(leaf, leafSize, "%s%d.bmp", filenamePrefix, i);
        if (!Q_ComposePath(filename, sizeof(filename), outDir, leaf))
            Error("Lightmap filename is too long");
        free(leaf);
        _printf("    Writing %s...\n", filename);
        SaveBMP(filename, &debugBytes[i * LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3], LIGHTMAP_WIDTH, LIGHTMAP_HEIGHT, 3);
    }

    free(debugBytes);
}

static void RasterizeTriangleToRGB(dsurface_t *ds, float st0[2], float st1[2], float st2[2], byte *debugBytes, byte color[3])
{
    float minX = st0[0];
    if (st1[0] < minX) minX = st1[0];
    if (st2[0] < minX) minX = st2[0];
    float maxX = st0[0];
    if (st1[0] > maxX) maxX = st1[0];
    if (st2[0] > maxX) maxX = st2[0];
    float minY = st0[1];
    if (st1[1] < minY) minY = st1[1];
    if (st2[1] < minY) minY = st2[1];
    float maxY = st0[1];
    if (st1[1] > maxY) maxY = st1[1];
    if (st2[1] > maxY) maxY = st2[1];

    int startX = (int)floor(minX) - ds->lightmapOffset[0][0];
    int endX = (int)ceil(maxX) - ds->lightmapOffset[0][0];
    int startY = (int)floor(minY) - ds->lightmapOffset[0][1];
    int endY = (int)ceil(maxY) - ds->lightmapOffset[0][1];

    if (startX < 0) startX = 0;
    if (endX >= ds->lightmapWidth) endX = ds->lightmapWidth - 1;
    if (startY < 0) startY = 0;
    if (endY >= ds->lightmapHeight) endY = ds->lightmapHeight - 1;

    if (startX > endX || startY > endY) return;

    float dx01 = st0[0] - st1[0];
    float dy01 = st0[1] - st1[1];
    float dx12 = st1[0] - st2[0];
    float dy12 = st1[1] - st2[1];
    float dx20 = st2[0] - st0[0];
    float dy20 = st2[1] - st0[1];

    float area = dx01 * dy20 - dy01 * dx20;
    if (area == 0.0f) return;

    if (area < 0.0f) {
        dx01 = -dx01; dy01 = -dy01;
        dx12 = -dx12; dy12 = -dy12;
        dx20 = -dx20; dy20 = -dy20;
    }

    float px0 = (float)ds->lightmapOffset[0][0] + (float)startX + 0.5f;
    float py0 = (float)ds->lightmapOffset[0][1] + (float)startY + 0.5f;

    float e0_row = (px0 - st0[0]) * dy01 - (py0 - st0[1]) * dx01;
    float e1_row = (px0 - st1[0]) * dy12 - (py0 - st1[1]) * dx12;
    float e2_row = (px0 - st2[0]) * dy20 - (py0 - st2[1]) * dx20;

    for (int y = startY; y <= endY; y++) {
        float e0 = e0_row;
        float e1 = e1_row;
        float e2 = e2_row;

        int p = (ds->lightmapNum[0] * LIGHTMAP_HEIGHT + ds->lightmapOffset[0][1] + y) * LIGHTMAP_WIDTH + ds->lightmapOffset[0][0] + startX;

        for (int x = startX; x <= endX; x++) {
            if (e0 <= 0.001f && e1 <= 0.001f && e2 <= 0.001f) {
                int k = p * 3;
                debugBytes[k] = color[0];
                debugBytes[k + 1] = color[1];
                debugBytes[k + 2] = color[2];
            }
            e0 += dy01;
            e1 += dy12;
            e2 += dy20;
            p++;
        }

        e0_row -= dx01;
        e1_row -= dx12;
        e2_row -= dx20;
    }
}

/*
==========================
ExportUVmaps

==========================
*/
void ExportUVmaps(const char *filenamePrefix)
{
    int i, numPages;
    char filename[1024];
    dsurface_t *ds;
    byte color[3];

    _printf("--- ExportUVmaps (%s) ---\n", filenamePrefix);
    
    byte *debugBytes = malloc(numLightBytes);
    if (!debugBytes)
    {
        _printf("WARNING: Failed to allocate memory for ExportUVmaps\n");
        return;
    }
    memset(debugBytes, 24, numLightBytes);

    int total_tris = 0;
    for (i = 0; i < numDrawSurfaces; i++)
    {
        ds = &drawSurfaces[i];
        if (ds->lightmapNum[0] < 0)
            continue;

        color[0] = (i * 123) % 200 + 55;
        color[1] = (i * 456) % 200 + 55;
        color[2] = (i * 789) % 200 + 55;

        if (ds->surfaceType == MST_PATCH)
        {
            mesh_t *mesh = localSurfaces[i].patchMesh;
            if (!mesh)
                continue;

            for (int my = 0; my < mesh->height - 1; my++)
            {
                for (int mx = 0; mx < mesh->width - 1; mx++)
                {
                    drawVert_t *v00 = &mesh->verts[my * mesh->width + mx];
                    drawVert_t *v10 = &mesh->verts[my * mesh->width + mx + 1];
                    drawVert_t *v01 = &mesh->verts[(my + 1) * mesh->width + mx];
                    drawVert_t *v11 = &mesh->verts[(my + 1) * mesh->width + mx + 1];
                    float st00[2] = {v00->lightmap[0][0] * LIGHTMAP_WIDTH, v00->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st10[2] = {v10->lightmap[0][0] * LIGHTMAP_WIDTH, v10->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st01[2] = {v01->lightmap[0][0] * LIGHTMAP_WIDTH, v01->lightmap[0][1] * LIGHTMAP_HEIGHT};
                    float st11[2] = {v11->lightmap[0][0] * LIGHTMAP_WIDTH, v11->lightmap[0][1] * LIGHTMAP_HEIGHT};

                    RasterizeTriangleToRGB(ds, st00, st10, st11, debugBytes, color);
                    total_tris++;

                    RasterizeTriangleToRGB(ds, st00, st11, st01, debugBytes, color);
                    total_tris++;
                }
            }
        }
        else if (ds->surfaceType == MST_TRIANGLE_SOUP || ds->surfaceType == MST_PLANAR)
        {
            int max_indexes = (ds->surfaceType == MST_TRIANGLE_SOUP) ? ds->numIndexes : ((ds->numVerts - 2) * 3);
            for (int j = 0; j < max_indexes; j += 3)
            {
                drawVert_t *v0, *v1, *v2;
                if (ds->surfaceType == MST_TRIANGLE_SOUP) {
                    v0 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j]];
                    v1 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 1]];
                    v2 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + 2]];
                } else {
                    v0 = &drawVerts[ds->firstVert];
                    v1 = &drawVerts[ds->firstVert + (j/3) + 1];
                    v2 = &drawVerts[ds->firstVert + (j/3) + 2];
                }
                
                float st0[2] = {v0->lightmap[0][0] * LIGHTMAP_WIDTH, v0->lightmap[0][1] * LIGHTMAP_HEIGHT};
                float st1[2] = {v1->lightmap[0][0] * LIGHTMAP_WIDTH, v1->lightmap[0][1] * LIGHTMAP_HEIGHT};
                float st2[2] = {v2->lightmap[0][0] * LIGHTMAP_WIDTH, v2->lightmap[0][1] * LIGHTMAP_HEIGHT};

                RasterizeTriangleToRGB(ds, st0, st1, st2, debugBytes, color);
                total_tris++;
            }
        }
    }

    _printf("    Total triangles rasterized: %d\n", total_tris);

    numPages = 0;
    for (i = 0; i < numDrawSurfaces; i++)
    {
        if (drawSurfaces[i].lightmapNum[0] > numPages)
            numPages = drawSurfaces[i].lightmapNum[0];
    }
    numPages++;

    char baseDir[1024];
    char outDir[1024];
    GetMapOutputDir(source, baseDir);
    if (!Q_ComposePath(outDir, sizeof(outDir), baseDir, "lightmaps/"))
        Error("Lightmap output path is too long");
    CreatePath(outDir);

    for (i = 0; i < numPages; i++)
    {
        size_t leafSize = strlen(filenamePrefix) + 32;
        char *leaf = malloc(leafSize);
        snprintf(leaf, leafSize, "%s%d.bmp", filenamePrefix, i);
        if (!Q_ComposePath(filename, sizeof(filename), outDir, leaf))
            Error("Lightmap filename is too long");
        free(leaf);
        _printf("    Writing %s...\n", filename);
        SaveBMP(filename, &debugBytes[i * LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3], LIGHTMAP_WIDTH, LIGHTMAP_HEIGHT, 3);
    }

    free(debugBytes);
}

/*
========
LightMain

========
*/
// ---------------------------------------------------------------------------
// Phase 0 instrumentation (print-only): digest of the direct-lighting output,
// captured immediately after LightWorld() and before LightRadiosity() /
// LightAmbient() / DownConvert mutate the buffers. See
// studies/wavefront_ticket_embree_plan.md §5.3.
// ---------------------------------------------------------------------------

static unsigned int LightDigestAddFNV1a(unsigned int h, const void *data, size_t bytes)
{
    const unsigned char *b = (const unsigned char *)data;
    size_t i;

    for (i = 0; i < bytes; i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static void PrintLightDigest(const char *stageTag)
{
    unsigned int digest = 2166136261u; // FNV-1a offset basis
    unsigned int maskDigest = 2166136261u;
    unsigned int unreachDigest = 2166136261u;
    int numTex = numLightBytes / 3;
    size_t texBytes = (size_t)numTex * sizeof(vec3_t);

    if (numTex > 0 && lightFloats)
        digest = LightDigestAddFNV1a(digest, lightFloats, texBytes);
    // deluxe/energy/normal are allocated together (deluxeMap only) and have
    // the same texel layout as lightFloats.
    if (numTex > 0 && deluxeFloats)
        digest = LightDigestAddFNV1a(digest, deluxeFloats, texBytes);
    if (numTex > 0 && energyFloats)
        digest = LightDigestAddFNV1a(digest, energyFloats, texBytes);
    if (numTex > 0 && normalFloats)
        digest = LightDigestAddFNV1a(digest, normalFloats, texBytes);

    // Phase 0 addendum: the per-texel masks are also part of the state the
    // radiosity/ambient passes consume, and they are mutated concurrently
    // during the direct pass. Digest them separately so run-to-run mask
    // drift is visible even when the float digest is stable.
    if (numTex > 0 && lightAlphaMask)
        maskDigest = LightDigestAddFNV1a(maskDigest, lightAlphaMask, (size_t)numTex);
    if (unreachableMask)
        unreachDigest = LightDigestAddFNV1a(unreachDigest, unreachableMask,
                                            (size_t)((numTex + 7) / 8));

    // Phase 4 step 4.0: the lightgrid (gridData32) is part of the direct
    // state TraceGrid produces (MAO ambient + radiosity add to it LATER, so
    // this digest point captures exactly the direct-grid state). The array
    // is zeroed at alloc and fully written before here.
    if (gridData32 && numGridPoints > 0)
        digest = LightDigestAddFNV1a(digest, gridData32,
                                     (size_t)numGridPoints * sizeof(*gridData32));

    qprintf("light digest=%08x%s traces=%lld masks: alpha=%08x unreach=%08x grid=%08x [%s]\n",
            digest,
            deluxeFloats ? "" : " (no deluxe buffers)",
            c_totalTrace,
            lightAlphaMask ? maskDigest : 0,
            unreachableMask ? unreachDigest : 0,
            (gridData32 && numGridPoints > 0)
                ? LightDigestAddFNV1a(2166136261u, gridData32,
                                      (size_t)numGridPoints * sizeof(*gridData32))
                : 0,
            stageTag);
}

void LightMain(void)
{
    float f;

    _printf("--- LightMain ---\n");

    // find the optional world ambient
    const char *color = ValueForKey(&entities[0], "color");
    if (color[0]) {
        ParseColor(color, ambientColor);
    }
    
    // Always apply the 76% scale heuristic for ambient light
    ambient_color_scale = 0.76f;

    const char *ambientStr = ValueForKey(&entities[0], "ambient");
    f = ambientStr[0] ? (float)atof(ambientStr) : 0.0f;

    // Parse hemisphere sky/ground ambient colors.
    // Fall back to ambientColor (flat) when not explicitly set.
    {
        const char *skyVal = ValueForKey(&entities[0], "ambient_sky");

        // If the mapper didn't provide an ambient scalar, default to 1.0 
        // for the explicitly parsed sky color so it doesn't turn black.
        float explicitScale = ambientStr[0] ? (float)atof(ambientStr) : 1.0f;

        if (skyVal[0])
        {
            ParseColor(skyVal, skyColor);
            VectorScale(skyColor, explicitScale, skyColor);
        }
        else
        {
            VectorCopy(ambientColor, skyColor);
            VectorScale(skyColor, f, skyColor);
        }

        // The ground color is always derived from the global ambient color
        VectorCopy(ambientColor, groundColor);
        VectorScale(groundColor, f, groundColor);



        float skyLum    = skyColor[0]    * 0.299f + skyColor[1]    * 0.587f + skyColor[2]    * 0.114f;
        float groundLum = groundColor[0] * 0.299f + groundColor[1] * 0.587f + groundColor[2] * 0.114f;
        if (!noambient && (skyLum > 0.001f || groundLum > 0.001f))
        {
            ambient_enabled = qtrue;
        }
    }

    FindSkyBrushes();
    SetEntityOrigins();

    // Validate the lightmaps
    {
        int count, numSamples;
        int i, j;
        dsurface_t *ds;

        _printf("--- CountLightmaps ---\n");
        count = -1;
        numSamples = 0;
        for (i = 0; i < numDrawSurfaces; i++)
        {
            ds = &drawSurfaces[i];
            for (j = 0; j < 4; j++)
            {
                if (ds->lightmapNum[j] > count)
                {
                    count = ds->lightmapNum[j];
                }
            }
            if (ds->lightmapNum[0] >= 0)
            {
                numSamples += ds->lightmapWidth * ds->lightmapHeight;
            }
        }

        count++;
        numLightBytes = count * LIGHTMAP_WIDTH * LIGHTMAP_HEIGHT * 3;

        _printf("   %i drawSurfaces\n", numDrawSurfaces);
        _printf("   %i lightmaps\n", count);
        _printf("   %i lightmap samples\n", numSamples);
    }


    // Generate the base geometric mask
    GenerateLightmapAlphaMask();

    // Precache all native and upscaled texel geometries centrally
    PrecacheTexelGeometry();

    if (debugLightmaps)
    {
        ExportUVmaps("vis_lm_");
    }

    // Initialize the grid
    {
        int i;
        vec3_t maxs;

        VectorCopy(game->defaultGridSize, gridSize);

        const char *value = ValueForKey(&entities[0], "gridsize");
        if (strlen(value))
        {
            int s = sscanf(value, "%f %f %f", &gridSize[0], &gridSize[1], &gridSize[2]);
            if (s == 1)
            {
                gridSize[1] = gridSize[2] = gridSize[0];
            }
            _printf("grid size = {%1.1f, %1.1f, %1.1f}\n", gridSize[0], gridSize[1],
                    gridSize[2]);
        }

        if (gridSize[0] <= 0.0f || gridSize[1] <= 0.0f || gridSize[2] <= 0.0f)
        {
            numGridPoints = 0;
            _printf("Grid size 0 detected: Disabling lightgrid generation.\n");
        }
        else
        {
            if (g_fast)
            {
                gridSize[0] *= 2.0f;
                gridSize[1] *= 2.0f;
                if (gridSize[0] < 128.0f) gridSize[0] = 128.0f;
                if (gridSize[1] < 128.0f) gridSize[1] = 128.0f;
                _printf("Fast mode enabled: scaled horizontal grid size to {%1.1f, %1.1f, %1.1f}\n", gridSize[0], gridSize[1], gridSize[2]);
            }

            // Force gridsize into worldspawn so the engine uses the exact same size bounds
            {
                char gridsizeStr[32];
                snprintf(gridsizeStr, sizeof(gridsizeStr), "%.0f %.0f %.0f", gridSize[0], gridSize[1], gridSize[2]);
                SetKeyValue(&entities[0], "gridsize", gridsizeStr);
            }

            for (i = 0; i < 3; i++)
            {
                gridMins[i] = gridSize[i] * ceil(dmodels[0].mins[i] / gridSize[i]);
                maxs[i] = gridSize[i] * floor(dmodels[0].maxs[i] / gridSize[i]);
                gridBounds[i] = (maxs[i] - gridMins[i]) / gridSize[i] + 1;
            }

            numGridPoints = gridBounds[0] * gridBounds[1] * gridBounds[2];
        }
        CheckGridData32();
        BuildGridSolidMask();
        qprintf("%5i gridPoints\n", numGridPoints);

        // Allocate per-grid-point MAO ambient array now that numGridPoints is known
        if (ambient_enabled)
        {
            maoAmbient = calloc(numGridPoints * 3, sizeof(float));
            maoDir = calloc(numGridPoints * 3, sizeof(float));
            if (!maoAmbient || !maoDir)
                Error("Failed to allocate MAO arrays (%i grid points)", numGridPoints);
        }
    }

    // create lights out of patches and lights
    _printf("--- CreateLights ---\n");
    CreateEntityLights();
    CreateSurfaceLights();
    
    _printf("--- Sun Status ---\n");
    _printf("hasSun: %s\n", hasSun ? "true" : "false");
    _printf("numSkyBrushes: %i\n", numSkyBrushes);
    if (hasSun)
    {
        qprintf("sunLight: {%f, %f, %f}\n", sunLight[0], sunLight[1], sunLight[2]);
        qprintf("sunDirection: {%f, %f, %f}\n", sunDirection[0], sunDirection[1], sunDirection[2]);
    }

    // count total lights
    numLights = 0;
    for (light_t *l = lights; l; l = l->next)
    {
        numLights++;
    }
    _printf("%5i area lights\n", numAreaLights);

    InitTrace();
    
    if (!ambientonly) {
        LightWorld();
    }

    // Phase 0 instrumentation: per-stage digest of the direct-lighting state.
    // Captured here (before LightRadiosity/LightAmbient change anything) so it
    // gates exactly on the TraceLights/TraceGrid conversion work.
    if (!ambientonly) {
        PrintLightDigest("post-LightWorld");
    }

    if (!ambientonly && !directonly) {
        // Call radiosity passes
        LightRadiosity();
    }

    // Phase 5 step 5.0: per-stage digest + ticket summary AFTER the radiosity
    // passes (before LightAmbient mutates lightFloats). This is the baseline
    // the radiosity ticket conversion gates on — previously the radiosity
    // output was invisible to the digests.
    if (!ambientonly && !directonly) {
        PrintLightDigest("post-radiosity");
        PrintTicketSummary("post-radiosity");
    }

    if (!directonly && !radiosityonly) {
        LightAmbient();
    }

    // Phase 6 step 6.0: per-stage digest + ticket summary AFTER LightAmbient.
    // The ambient pass's lightFloats addition was previously invisible to the
    // digests (the post-radiosity point is before it, and
    // DilateDeluxeDirections mutates the buffers after). This is the baseline
    // the ambient ticket conversion gates on.
    if (!directonly && !radiosityonly) {
        PrintLightDigest("post-ambient");
        PrintTicketSummary("post-ambient");
    }

    free(surfaceWorkOrder);

    if (debugLightmapsAlpha)
    {
        ExportAlphaMask("vis_alpha_");
    }

    DilateDeluxeDirections();

    PostProcessLightmaps();

    // Phase 7 step 7.0: per-stage digest + ticket summary AFTER
    // PostProcessLightmaps(). The post-process output (lightmap AA/smooth,
    // grid bias/clamps/smoothing/dilation, saturation) was previously
    // invisible to the digests — this is the baseline the grid-smoothing
    // ticket conversion (7.1) gates on, and captures the final float state
    // before the BSP write.
    PrintLightDigest("post-postprocess");
    PrintTicketSummary("post-postprocess");

    for (int i = 0; i < numDrawSurfaces; i++)
    {
        if (localSurfaces[i].patchMesh)
            FreeMesh(localSurfaces[i].patchMesh);
        if (localSurfaces[i].si_override)
            free(localSurfaces[i].si_override);
    }

    if (maoAmbient)
    {
        free(maoAmbient);
        maoAmbient = NULL;
    }
    if (maoDir)
    {
        free(maoDir);
        maoDir = NULL;
    }
}
