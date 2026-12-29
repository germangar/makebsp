#ifndef GLOBALS_H
#define GLOBALS_H

#include "../common/mathlib.h"
#include "../common/qtypes.h"
#include "../common/qfiles.h"

typedef enum {
    ATTENUATION_INVERSE_SQUARE,
    ATTENUATION_INVERSE_SQUARE_PI,
    ATTENUATION_INVERSE,
    ATTENUATION_LINEAR,
    ATTENUATION_UNREAL,
    ATTENUATION_SMOOTHSTEP
} attenuationModel_t;

typedef struct {
    float smoothingRadius;
    float lightValue;
    vec3_t lightColor;
    float backsplashFraction;
    float lightSubdivide;
    int overrideVertexColor;
    vec3_t vertexColor;
    int overrideVertexAlpha;
    float vertexAlpha;
    float superSampleRadius;
    qboolean isHalo;
    int upscale;
    float cutoff;
    float fadeout;
    qboolean hasAttenuationOverride;
    attenuationModel_t attenuationModel;
    int noDeluxeInfluence;
    int noDeluxeInfluenceBacksplash;
    float gridAmbientScale;
    float gridDirectScale;
    int castShadows;
    qboolean isPlanarDerived;
    float sampleSize;
    float gridMaxAmbient;
    float gridMaxDirect;
    char smoothgroup[32];
    int doublesideSource;    // emitted index of the original face for reverse copies (-1 if none)
    qboolean doublesideBack; // compiler-generated reverse copy (receiver-only, absent from Embree)
} extraSurface_t;

typedef enum { SHADING_MODEL_LAMBERT, SHADING_MODEL_HALFLAMBERT, SHADING_MODEL_QUADRATIC, SHADING_MODEL_DOUBLEQUADRATIC, SHADING_MODEL_UNREAL } shadingModel_t;

#define SHADING_MODEL_LAMBERT_SOFTBIAS 0.15f
#define SHADING_MODEL_HALFLAMBERT_SOFTBIAS 0.25f
#define SHADING_MODEL_QUADRATIC_SOFTBIAS 0.15f
#define SHADING_MODEL_DOUBLEQUADRATIC_SOFTBIAS 0.15f
#define SHADING_MODEL_UNREAL_SOFTBIAS 0.15f

typedef enum {
    HDR_OFF = 0,
    HDR_8BIT = 1,
    HDR_16BIT = 2,
    HDR_32BIT = 3
} hdrFormat_t;

/*
HdrUsesByteLayout

HDR_OFF stores lightmaps exactly like HDR_8BIT (3 bytes/texel, PNG
external export) but WITHOUT the intensity normalization/scaling that
HDR_8BIT applies. Every layout-format decision (byte count, external
extension, byte write branches) must therefore accept both values; only
the scaling logic distinguishes them.
*/
static inline qboolean HdrUsesByteLayout(hdrFormat_t hdr)
{
    return (hdr == HDR_8BIT || hdr == HDR_OFF) ? qtrue : qfalse;
}


typedef enum { TONEMAP_LINEAR, TONEMAP_SOFTKNEE, TONEMAP_REINHARD, TONEMAP_FILMIC } tonemap_t;
typedef enum {
	SATRAMP_OFF = 0,
	SATRAMP_FILMIC,
	SATRAMP_POWER,
	SATRAMP_HALF_POWER,
	SATRAMP_MIDTONE
} satRamp_t;

extern char source[1024];
extern char name[1024];

#define MAX_CUSTOM_SURFACEPARMS 64

typedef struct {
    char name[64];
    int clearSolid;
    int surfaceFlags;
    int contents;
} customSurfaceParm_t;

typedef struct {
	const char	*arg;			/* -game x */
	const char	*rootDir;		/* default root directory */
	const char	*userDir;		/* default user directory (overrides rootDir for loading) */
	const char	*gameDir;		/* default base game data dir */
	const char	*bspIdent;		/* bsp file ident (e.g. IBSP, RBSP, FBSP) */
	int			bspVersion;		/* bsp file version (e.g. 46, 47, 1) */
	int			lumpCount;		/* number of lumps in bsp file */

	// Limits
	int         maxLMSurfaceVerts;
	int         maxSurfaceVerts;
	int         maxSurfaceIndexes;
	
	int         maxMapDrawVerts;
	int         maxMapDrawIndexes;
	int         maxMapDrawSurfs;
	int         maxMapPlanes;
	int         maxMapNodes;
	int         maxMapLeafs;
	int         maxMapBrushSides;
	int         maxMapLeafSurfaces;
	int         maxMapLeafBrushes;
	
	int         lightmapSize;
	qboolean    externalLightmaps;
	qboolean    keepLights;

	// Lighting flags
	int         defaultSampleSize;
	vec3_t      defaultGridSize;
	qboolean    bevelEdges;
	float       bevelConvexWidth;
	float       bevelConcaveWidth;
	float       decalExtrusion;
	float       defaultTrisoupSubdivisions;
	qboolean	patchtris;
    qboolean    enforceSampleSize;
    qboolean    forceUVGen;
    hdrFormat_t hdr;
    float       hdr8BitScale;
	qboolean	lightmapsRGB;
	qboolean	lightgridsRGB;
	float       lightgridSmoothAmbient;
	int         lightgridSmoothAmbientPasses;
	float       lightgridSmoothDirect;
	int         lightgridSmoothDirectPasses;
	float       lightgridAmbientTransferFraction;
	float       lightgridAmbientScale;
	float       lightgridDirectScale;
	qboolean	lightgridDilation;
	qboolean	texturesRGB;
	qboolean	colorsRGB;
	int         radiosityPasses;
	float       radiosityIntensity;
	float       radiosityColorRatio;
    int         radiosityInterval;
    float       rad_ao_intensity;
    float       rad_ao_min;
    float       rad_ao_max;
    float       rad_gridscale;
    float       ambientTestRadius;
    float       ambientGatherRadius;
    float       ambientGridScale;
    float       lightgridMaoMaxLuma;
	shadingModel_t   shadingModel;
	shadingModel_t   sunShadingModel;
	float       shadingSoftBias;
	float       sunSoftBias;
	attenuationModel_t attenuationModel;
    tonemap_t   exposureFilter;
    float       saturation;
    satRamp_t   saturationRamp;
    float       minLightAdd;
    float       cutoffAnchor;
    float       energyCutoff;
    float       fadeout;
    float       backSplashSpot;
    float       backSplashSurface;
	qboolean    deluxeMap;
	float       deluxeMinAngle;

	float       superSampleRadius;
	int         antialiasingPasses;
	int         defaultSmoothPasses;
	float       defaultSmoothRadius;

	const char	*flareShader;
	const char	*haloShader;

	customSurfaceParm_t customSurfaceParms[MAX_CUSTOM_SURFACEPARMS];
	int                 numCustomSurfaceParms;

	/* VFS: primary package extension (with dot, lowercase). ".pk3" is always
	   scanned as a fallback regardless of this value. Zero-initialized in the
	   templates; InitGame normalizes empty to ".pk3". */
	char		pakExtension[16];

	/* VFS: whether the ENGINE can mount "<pakExt>dir" directories (pk3dir).
	   When false, the compiler never registers pk3dir entries as VFS search
	   paths (they remain part of the plain filesystem: a map inside one
	   still compiles by absolute path and its outputs follow the map).
	   Default false; profiles whose engines support pk3dirs set true. */
	qboolean	pakdirSupport;
} game_t;

extern float lightgridAmbientBias;
extern float lightgridDirectBias;
extern float lightgridSmoothAmbient;
extern int lightgridSmoothAmbientPasses;
extern float lightgridSmoothDirect;
extern int lightgridSmoothDirectPasses;
extern float lightgridClampMinAmbient;
extern float lightgridClampMaxAmbient;
extern float lightgridClampMaxDirect;
extern vec3_t blockSize;
extern qboolean g_lowmem;
extern qboolean g_debugExportLightmaps;
extern qboolean g_debugMagentaTrisoups;
extern qboolean g_debugCyanPatches;
extern qboolean g_debugGreenPlanar;
extern qboolean nodecimateplanar;

#define MAX_GAMES 128
extern int numGames;
extern game_t *game;
extern game_t gameTemplates[MAX_GAMES];

#define MAX_ACTIVE_GAMEDIRS 32
extern char activeGamedirs[MAX_ACTIVE_GAMEDIRS][MAX_QPATH];
extern int numActiveGamedirs;
void AddActiveGamedir(const char *dir);

game_t *InitGame(int argc, char **argv);
void ClearCacheDirectory(void);
void GetMapOutputDir(const char *source, char *out);

#define LIGHTMAP_WIDTH  (game->lightmapSize)
#define LIGHTMAP_HEIGHT (game->lightmapSize)

#endif
