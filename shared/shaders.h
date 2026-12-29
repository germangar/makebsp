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
#include "../common/mathlib.h"
#include "../common/qfiles.h"
#include "../common/qtypes.h"

#define MAX_SURFACE_INFO 65536
#define MAX_SHADER_FILES 8192

#define MAKEBSP_VERSION "v0.5"
#define BUILD_INFO __DATE__ " " __TIME__

typedef struct shaderInfo_s
{
    char shader[MAX_QPATH];
    int surfaceFlags;
    int contents;
    int value;

    char backShader[MAX_QPATH];  // for surfaces that generate different front and
                                 // back passes
    char flareShader[MAX_QPATH]; // for light flares

    float subdivisions;       // from a "tesssize xxx"
    float backsplashFraction; // floating point value, usually 0.05
    float backsplashDistance; // default 16
    float lightSubdivide;     // default 120
    float cutoff;
    float energyCutoff;
    float fadeout;
    qboolean hasAttenuationOverride; // entity override
    int attenuationModel;     // entity override
    int lightmapSampleSize;   // lightmap sample size
    float maxSampleSize;      // maximum lightmap sample size
    float minSmoothRadius;    // minimum smoothing radius

    float bevelConvexWidth; // from "q3map_bevel_convexwidth"
    float bevelConcaveWidth; // from "q3map_bevel_concavewidth"

    qboolean hasPasses; // false if the shader doesn't define any rendering passes
    qboolean fromScript; // true if this entry was parsed from an actual .shader script,
                         // false for on-demand registrations (e.g. misc_model fallbacks)
    qboolean hasImage; // true only if an image was actually loaded for this shader
                       // (placeholder fallbacks allocate a 64x64 buffer but never set this)

    qboolean globalTexture; // don't normalize texture repeats

    qboolean twoSided;        // cull none
    qboolean doubleSidedLit;  // q3map_doubleside: emit an opposite lit copy
    qboolean autosprite;      // autosprite shaders will become point lights
                              // instead of area lights
    qboolean lightFilter;     // light rays that cross surfaces of this type
                              // should test against the filter image
    qboolean forceTraceLight; // always use -light for this surface
    qboolean forceVLight;     // always use -vlight for this surface
    qboolean vertexShadows;   // shadows will be casted at this surface even when
                              // vertex lit
    qboolean noVertexShadows; // no shadows will be casted at this surface in
                              // vertex lighting
    qboolean forceSunLight;   // force sun light at this surface even tho we might
                              // not calculate shadows in vertex lighting
    qboolean notjunc;         // don't use this surface for tjunction fixing
    float vertexScale;        // vertex light scale

    char editorimage[MAX_QPATH];   // use this image to generate texture coordinates
    char lightimage[MAX_QPATH];    // use this image to generate color / averageColor
    char materialImage[MAX_QPATH]; // use this image to generate color if none of the
                                   // above exist
    vec3_t color;                  // colorNormalized
    vec3_t averageColor;
    float averageAlpha;
    qboolean colorOverride;        // true if color was manually specified in shader
    vec3_t vertexColor;
    qboolean overrideVertexColor;
    float vertexAlpha;
    qboolean overrideVertexAlpha;

    int width, height;
    byte *pixels;

    vec3_t sunLight;
    float sunLightIntensity;
    vec3_t sunDirection;

    float surfaceLightGlow; // backface glow fraction (default depends on contents)
    qboolean noDeluxeInfluence;
    qboolean noDeluxeInfluenceBacksplash;
    float gridAmbientScale;
    float gridDirectScale;
    float gridMaxAmbient;
    float gridMaxDirect;
    float deluxeMinAngle;
} shaderInfo_t;

extern shaderInfo_t shaderInfo[MAX_SURFACE_INFO];
extern int numShaderInfo;

void LoadShaderInfo(void);
shaderInfo_t *ShaderInfoForShader(const char *shader);
shaderInfo_t *CollisionShaderInfoForSource(const shaderInfo_t *src);
qboolean ShaderExists(const char *shaderName);
extern long g_ShaderExistsCalls;
extern long g_ShaderExistsImageProbes;
extern long g_LoadImageFileCalls;
