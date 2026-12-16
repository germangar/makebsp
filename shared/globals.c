#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "globals.h"
#include "json_parser.h"
#include "../common/cmdlib.h"
#include "../common/surfaceflags.h"
#include "../libs/pakstuff.h"

char source[1024];
char name[1024];

int numGames = 2;
float lightgridAmbientBias = 1.0f;
float lightgridDirectBias = 1.0f;
float lightgridSmoothAmbient = 0.0f;
int lightgridSmoothAmbientPasses = 1;
float lightgridSmoothDirect = 0.0f;
int lightgridSmoothDirectPasses = 1;
float lightgridClampMinAmbient = 0.0f;
float lightgridClampMaxAmbient = 0.0f;
float lightgridClampMaxDirect = 0.0f;

vec3_t blockSize = {1024, 1024, 1024};
qboolean g_lowmem = qfalse;
qboolean g_debugExportLightmaps = qfalse;
qboolean g_debugMagentaTrisoups = qfalse;
qboolean g_debugCyanPatches = qfalse;
qboolean g_debugGreenPlanar = qfalse;
qboolean nodecimateplanar = qfalse;

game_t gameTemplates[MAX_GAMES] = {
	{
		"qfusion",
		".",        // rootDir
        "",         // userDir
        // gameDir: intentionally identical in both build flavors. This profile
        // is re-exported to makebspdata/qfusion.json on every run (by design),
        // and branching the value on RELEASE_BUILD made the tracked file
        // oscillate with whichever flavor compiled last. Game-specific dirs
        // live in their own profiles (e.g. warfork.json gameDir "basewf").
        "",         // gameDir
		"FBSP",
		1,
		18,
		65535,      // maxLMSurfaceVerts
		65535,      // maxSurfaceVerts
		393210,     // maxSurfaceIndexes
		0x100000,   // maxMapDrawVerts
		0x100000,   // maxMapDrawIndexes
		0x40000,    // maxMapDrawSurfs
		0x100000,   // maxMapPlanes
		0x100000,   // maxMapNodes
		0x100000,   // maxMapLeafs
		0x100000,   // maxMapBrushSides
		0x100000,   // maxMapLeafSurfaces
		0x100000,   // maxMapLeafBrushes
		512,
		qfalse,     // externalLightmaps: if true, lightmaps are stored as external .tga files instead of inside the BSP
		qtrue,      // keepLights

		4,          // defaultSampleSize
		{ 64, 64, 64 }, // defaultGridSize
		qtrue,      // bevelEdges
		1.5f,      // bevelConvexWidth
		0.0f,       // bevelConcaveWidth
		0.0f,       // decalExtrusion
		6.0f,       // defaultTrisoupSubdivisions
		qfalse,     // patchtris
        qtrue,      // enforceSampleSize
        qtrue,      // forceUVGen
        HDR_8BIT,   // hdr
		2.5f,       // hdr8BitScale
		qtrue,      // lightmapsRGB
		qfalse,     // lightgridsRGB
		256.0f,     // lightgridSmoothAmbient
		4,          // lightgridSmoothAmbientPasses
		128.0f,     // lightgridSmoothDirect
		3,          // lightgridSmoothDirectPasses
		0.2f,       // lightgridAmbientTransferFraction: fraction of direct light energy transferred into the grid ambient
		1.0f,       // lightgridAmbientScale: default per-light multiplier on the grid ambient contribution
		1.75f,      // lightgridDirectScale: default per-light multiplier on the grid direct contribution
		qtrue,      // lightgridDilation: fill buried boundary cells with neighbor light (legacy-engine compat)
		qtrue,      // texturesRGB
		qtrue,      // colorsRGB
		4,          // radiosityPasses
		1.0f,       // radiosityIntensity
		1.0f,       // radiosityColorRatio
        4,          // radiosityInterval
        0.5f,       // rad_ao_intensity
        0.0f,       // rad_ao_min
        32.0f,      // rad_ao_max
        1.5f,       // rad_gridscale: multiplier on radiosity bounced light added to grid ambient
        512.0f,     // ambientTestRadius
        256.0f,     // ambientGatherRadius
        1.0f,       // ambientGridScale: relative multiplier on the macro-ambient (MAO) contribution to the light grid (1.0 = calibrated default)
        90.0f,      // lightgridMaoMaxLuma: absolute luma ceiling on the MAO grid contribution (0 = uncapped)
		SHADING_MODEL_LAMBERT, // shading
		SHADING_MODEL_LAMBERT, // sunShading
		SHADING_MODEL_LAMBERT_SOFTBIAS, // shadingSoftBias
		SHADING_MODEL_LAMBERT_SOFTBIAS, // sunSoftBias
		ATTENUATION_INVERSE_SQUARE, // attenuationModel
        TONEMAP_REINHARD, // exposureFilter
        1.5f,      // saturation
        SATRAMP_HALF_POWER, // saturationRamp
        0.1f,       // minLightAdd (absolute energy floor)
        1.0f,       // cutoffAnchor (auto cutoff budget for a reference light 300)
        0.0f,       // energyCutoff (absolute energy override, 0 = auto mode)
        0.05f,      // fadeout
        0.1f,       // backSplashSpot
        0.0f,       // backSplashSurface
		qtrue,      // deluxeMap
		15.0f,      // deluxeMinAngle


		0.0f,       // superSampleRadius
		0,          // antialiasingPasses
		4,          // defaultSmoothPasses
		0.35f,      // defaultSmoothRadius
		"",         // flareShader
		"halo",     // haloShader
		{
			{ "nowalljump", 0, SURF_NOWALLJUMP, 0 }
		},
		1           // numCustomSurfaceParms
	},
	{
		"quake3",
		".",        // rootDir
        "",         // userDir
        "baseq3",   // gameDir
		"IBSP",
		46,
		17,
		64,
		999,
		6000,
		0x100000,   // maxMapDrawVerts
		0x100000,   // maxMapDrawIndexes
		0x40000,    // maxMapDrawSurfs
		0x100000,   // maxMapPlanes
		0x100000,   // maxMapNodes
		0x100000,   // maxMapLeafs
		0x100000,   // maxMapBrushSides
		0x100000,   // maxMapLeafSurfaces
		0x100000,   // maxMapLeafBrushes
		128,
		qfalse,     // exportLightmaps
		qfalse,     // keepLights

		8,          // defaultSampleSize
		{ 64, 64, 64 }, // defaultGridSize
		qtrue,      // bevelEdges
		1.25f,      // bevelConvexWidth
		0.0f,       // bevelConcaveWidth
		0.0f,       // decalExtrusion
		6.0f,       // defaultTrisoupSubdivisions
		qfalse,     // patchtris
        qtrue,       // enforceSampleSize
        qtrue,       // forceUVGen
        HDR_OFF,    // hdr
		1.0f,       // hdr8BitScale
		qfalse,     // lightmapsRGB
		qfalse,     // lightgridsRGB
		128.0f,     // lightgridSmoothAmbient
		1,          // lightgridSmoothAmbientPasses
		0.0f,       // lightgridSmoothDirect
		1,          // lightgridSmoothDirectPasses
		0.20f,      // lightgridAmbientTransferFraction: fraction of direct light energy transferred into the grid ambient
		1.0f,       // lightgridAmbientScale: default per-light multiplier on the grid ambient contribution
		0.2f,       // lightgridDirectScale: default per-light multiplier on the grid direct contribution
		qtrue,      // lightgridDilation: fill buried boundary cells with neighbor light (legacy-engine compat)
		qfalse,     // texturesRGB
		qfalse,     // colorsRGB
		4,          // radiosityPasses
		1.0f,       // radiosityIntensity
		0.75f,      // radiosityColorRatio
        4,          // radiosityInterval
        0.5f,       // rad_ao_intensity
        0.0f,       // rad_ao_min
        32.0f,      // rad_ao_max
        1.5f,       // rad_gridscale: multiplier on radiosity bounced light added to grid ambient
        512.0f,     // ambientTestRadius
        256.0f,     // ambientGatherRadius
        1.0f,       // ambientGridScale: relative multiplier on the macro-ambient (MAO) contribution to the light grid (1.0 = calibrated default)
        72.0f,      // lightgridMaoMaxLuma: absolute luma ceiling on the MAO grid contribution (0 = uncapped)
		SHADING_MODEL_LAMBERT, // shading
		SHADING_MODEL_LAMBERT, // sunShading
		SHADING_MODEL_LAMBERT_SOFTBIAS, // shadingSoftBias
		SHADING_MODEL_LAMBERT_SOFTBIAS, // sunSoftBias
		ATTENUATION_INVERSE_SQUARE, // attenuationModel
        TONEMAP_LINEAR, // exposureFilter
        1.0f,       // saturation
        SATRAMP_OFF, // saturationRamp
        0.1f,       // minLightAdd (absolute energy floor)
        1.0f,       // cutoffAnchor (auto cutoff budget for a reference light 300)
        0.0f,       // energyCutoff (absolute energy override, 0 = auto mode)
        0.05f,      // fadeout
        0.1f,       // backSplashSpot
        0.0f,       // backSplashSurface
		qfalse,     // deluxeMap
		40.0f,      // deluxeMinAngle


		0.0f,       // superSampleRadius
		0,          // antialiasingPasses
		4,          // defaultSmoothPasses
		0.35f,      // defaultSmoothRadius
		"",         // flareShader
		""          // haloShader
	}
};


game_t *game = &gameTemplates[0];
static game_t activeGame;

char activeGamedirs[MAX_ACTIVE_GAMEDIRS][MAX_QPATH];
int numActiveGamedirs = 0;

void AddActiveGamedir(const char *dir) {
    if (!dir || !dir[0]) return;
    for (int i = 0; i < numActiveGamedirs; i++) {
        if (!Q_stricmp(activeGamedirs[i], dir)) return;
    }
    if (numActiveGamedirs < MAX_ACTIVE_GAMEDIRS) {
        strncpy(activeGamedirs[numActiveGamedirs], dir, MAX_QPATH - 1);
        activeGamedirs[numActiveGamedirs][MAX_QPATH - 1] = '\0';
        numActiveGamedirs++;
    }
}

/*
============
InitGame

Unified game profile initialization logic for both q3map and light tools.
============
*/
game_t *InitGame(int argc, char **argv) {
    char gamesDir[1024];
    if (!Q_ComposePath(gamesDir, sizeof(gamesDir), executablePath, "makebspdata"))
        Error("Game data path is too long");

    // 1. Export standard profiles if missing (ensures [exeDir]/makebspdata/qfusion.json exists)
    JSON_ExportStandardPackages(gamesDir);

    // 2. Initialize the local 'activeGame' struct by copying the default game_t into it.
    memcpy(&activeGame, &gameTemplates[0], sizeof(game_t));

    // 3. Pre-scan CLI for -game switch
    const char *gameName = NULL;
    for (int j = 1; j < argc; j++) {
        if (!strcmp(argv[j], "-game") && j + 1 < argc) {
            gameName = argv[j + 1];
        }
    }

    // 4. Load the specific game JSON to override defaults in the local struct (if requested)
    if (gameName != NULL) {
        char gameJsonPath[1024];
        char leaf[256];
        snprintf(leaf, sizeof(leaf), "%s.json", gameName);
        if (!Q_ComposePath(gameJsonPath, sizeof(gameJsonPath), gamesDir, leaf))
            Error("Game profile path is too long");
        if (FileExists(gameJsonPath)) {
            _printf("Loading game profile: %s\n", gameJsonPath);
            JSON_LoadGame(gameJsonPath, &activeGame);
        } else {
            _printf("WARNING: Game profile '%s' not found at '%s'. Using defaults.\n", gameName, gameJsonPath);
        }
    }

    // 5. Point the global game to our local struct
    game = &activeGame;

    // 5.5 Normalize the package extension: default .pk3, ensure leading dot, lowercase.
    // (JSON override happens in step 4, so a template/profile that never mentions
    // pakExtension still gets the .pk3 default.)
    if (game->pakExtension[0] == '\0')
        strncpy(game->pakExtension, ".pk3", sizeof(game->pakExtension) - 1);
    else if (game->pakExtension[0] != '.')
    {
        char tmp[24];
        snprintf(tmp, sizeof(tmp), ".%s", game->pakExtension);
        strncpy(game->pakExtension, tmp, sizeof(game->pakExtension) - 1);
        game->pakExtension[sizeof(game->pakExtension) - 1] = '\0';
    }
    strlower(game->pakExtension);

    // 5.6 Push the profile's pk3dir support into the VFS before any tool
    // registers search paths (AddVFSPath consults it; both tools call
    // InitGame before their InitPaths section).
    SetPk3DirSupport(game->pakdirSupport);

    // 6. Register default game gamedir as active
    AddActiveGamedir(game->gameDir);

    return game;
}

void GetMapOutputDir(const char *source, char *out) {
    char baseName[256];
    // Extract the map name regardless of extension or leading path
    ExtractFileBase(source, baseName);

    char mapDir[1024];

    /*
    pk3dir support (Phase D): when the map physically lives inside a
    "*.pk3dir" tree, the pk3dir is the output root - all byproducts
    (.srf sidecar, radiosity cache, exported lightmaps, debug dumps)
    must land inside it so the directory can be zipped into a real pk3
    as-is. Detection is off the source path itself (case-insensitive
    ".pk3dir" path component), NOT off the VFS registration, so it also
    works for pk3dirs that were never mounted.
    Maps outside any pk3dir keep the writedir behavior byte-for-byte.
    */
    qboolean inPk3Dir = qfalse;
    char pk3Root[1024];
    {
        char pk3DirExt[32];
        GetPakDirExtension(pk3DirExt, sizeof(pk3DirExt));
        size_t extLen = strlen(pk3DirExt);
        size_t srcLen = strlen(source);

        for (size_t i = 0; i < srcLen; i++)
        {
            // candidate component boundary
            if (i == 0 || source[i - 1] == '/' || source[i - 1] == '\\')
            {
                size_t j = i;
                while (j < srcLen && source[j] != '/' && source[j] != '\\')
                    j++;
                size_t compLen = j - i;
                /* Q_stricmp would fail here: it returns nonzero when the
                first string is longer than the second (it does not stop at
                the end of the pattern), and this suffix points into the
                middle of the path. Bound the compare instead. */
                if (compLen > extLen &&
                    Q_strncasecmp(source + i + compLen - extLen, pk3DirExt, (int)extLen) == 0)
                {
                    // component ends with the pak-dir extension; root is
                    // everything up to and including it (plus separator)
                    size_t rootLen = j;
                    if (rootLen >= sizeof(pk3Root))
                        Error("Map output path is too long");
                    strncpy(pk3Root, source, rootLen);
                    pk3Root[rootLen] = '\0';
                    NormalizePath(pk3Root);
                    inPk3Dir = qtrue;
                    break;
                }
            }
        }
    }

    if (inPk3Dir)
    {
        if (!Q_ComposePath(mapDir, sizeof(mapDir), pk3Root, "maps"))
            Error("Map output path is too long");
    }
    else
    {
        // User wants: writedir/maps/<mapname>/
        if (!Q_ComposePath(mapDir, sizeof(mapDir), writedir, "maps"))
            Error("Map output path is too long");
    }

    char leaf[258];
    snprintf(leaf, sizeof(leaf), "%s/", baseName);
    if (!Q_ComposePath(out, MAX_OS_PATH, mapDir, leaf))
        Error("Map output path is too long");

    // Final normalization to ensure consistent slashes
    NormalizePath(out);
}

void ClearCacheDirectory(void) {
    char baseDir[1024];
    char cachePath[1024];
    GetMapOutputDir(source, baseDir);
    if (!Q_ComposePath(cachePath, sizeof(cachePath), baseDir, "cache"))
        Error("Cache path is too long");
    _printf("Clearing cache directory: %s\n", cachePath);
#ifdef _WIN32
    size_t cmdSize = strlen(cachePath) * 2 + 256;
    char *cmd = malloc(cmdSize);
    snprintf(cmd, cmdSize, "powershell -NoProfile -Command \"if (Test-Path '%s') { Get-ChildItem '%s' | Remove-Item -Force -Recurse }\"", cachePath, cachePath);
    system(cmd);
    free(cmd);
#else
    size_t cmdSize = strlen(cachePath) + 64;
    char *cmd = malloc(cmdSize);
    snprintf(cmd, cmdSize, "rm -rf %s/*", cachePath);
    system(cmd);
    free(cmd);
#endif
}
