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

#include "../common/cmdlib.h"
#include "../common/imagelib.h"
#include "../common/mathlib.h"
#include "../common/scriplib.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../common/qfiles.h"
#include "../common/surfaceflags.h"

#include "shaders.h"
#include "globals.h"
#include "../libs/pakstuff.h"

// Default backsplash is disabled unless explicitly requested
#define DEFAULT_BACKSPLASH_DISTANCE 24

shaderInfo_t defaultInfo;
shaderInfo_t shaderInfo[MAX_SURFACE_INFO];
int numShaderInfo;
long g_ShaderExistsCalls = 0;
long g_ShaderExistsImageProbes = 0;
long g_LoadImageFileCalls = 0;

typedef struct
{
    char name[64];
    int clearSolid, surfaceFlags, contents;
} infoParm_t;

infoParm_t infoParms[256];
int numInfoParms = 0;

void RegisterInfoParm(const char *name, int clearSolid, int surfaceFlags, int contents)
{
    int i;
    for (i = 0; i < numInfoParms; i++)
    {
        if (!Q_stricmp(infoParms[i].name, name))
        {
            infoParms[i].clearSolid = clearSolid;
            infoParms[i].surfaceFlags = surfaceFlags;
            infoParms[i].contents = contents;
            return;
        }
    }
    
    if (numInfoParms < 256)
    {
        strncpy(infoParms[numInfoParms].name, name, sizeof(infoParms[0].name) - 1);
        infoParms[numInfoParms].name[sizeof(infoParms[0].name) - 1] = '\0';
        infoParms[numInfoParms].clearSolid = clearSolid;
        infoParms[numInfoParms].surfaceFlags = surfaceFlags;
        infoParms[numInfoParms].contents = contents;
        numInfoParms++;
    }
}

void InitSurfaceParms(void)
{
    int i;
    numInfoParms = 0;
    memset(infoParms, 0, sizeof(infoParms));
    
    RegisterInfoParm("water", 1, 0, CONTENTS_WATER);
    RegisterInfoParm("slime", 1, 0, CONTENTS_SLIME);
    RegisterInfoParm("lava", 1, 0, CONTENTS_LAVA);
    RegisterInfoParm("playerclip", 1, 0, CONTENTS_PLAYERCLIP);
    RegisterInfoParm("monsterclip", 1, 0, CONTENTS_MONSTERCLIP);
    RegisterInfoParm("nodrop", 1, 0, CONTENTS_NODROP);
    RegisterInfoParm("nonsolid", 1, SURF_NONSOLID, 0);
    RegisterInfoParm("nosolid", 1, SURF_NONSOLID, 0);
    RegisterInfoParm("origin", 1, 0, CONTENTS_ORIGIN);
    RegisterInfoParm("trans", 0, 0, CONTENTS_TRANSLUCENT);
    RegisterInfoParm("detail", 0, 0, CONTENTS_DETAIL);
    RegisterInfoParm("structural", 0, 0, CONTENTS_STRUCTURAL);
    RegisterInfoParm("areaportal", 1, 0, CONTENTS_AREAPORTAL);
    RegisterInfoParm("clusterportal", 1, 0, CONTENTS_CLUSTERPORTAL);
    RegisterInfoParm("donotenter", 1, 0, CONTENTS_DONOTENTER);
    RegisterInfoParm("botclip", 1, 0, CONTENTS_BOTCLIP);
    RegisterInfoParm("nobotclip", 0, 0, CONTENTS_NOBOTCLIP);
    RegisterInfoParm("fog", 1, 0, CONTENTS_FOG);
    RegisterInfoParm("sky", 0, SURF_SKY, 0);
    RegisterInfoParm("lightfilter", 0, SURF_LIGHTFILTER, CONTENTS_TRANSLUCENT);
    RegisterInfoParm("alphashadow", 0, SURF_ALPHASHADOW, CONTENTS_TRANSLUCENT);
    RegisterInfoParm("hint", 0, SURF_HINT, 0);
    RegisterInfoParm("slick", 0, SURF_SLICK, 0);
    RegisterInfoParm("noimpact", 0, SURF_NOIMPACT, 0);
    RegisterInfoParm("nomarks", 0, SURF_NOMARKS, 0);
    RegisterInfoParm("ladder", 0, SURF_LADDER, 0);
    RegisterInfoParm("nodamage", 0, SURF_NODAMAGE, 0);
    RegisterInfoParm("metalsteps", 0, SURF_METALSTEPS, 0);
    RegisterInfoParm("flesh", 0, SURF_FLESH, 0);
    RegisterInfoParm("nosteps", 0, SURF_NOSTEPS, 0);
    RegisterInfoParm("nodraw", 0, SURF_NODRAW, 0);
    RegisterInfoParm("pointlight", 0, SURF_POINTLIGHT, 0);
    RegisterInfoParm("nolightmap", 0, SURF_NOLIGHTMAP, 0);
    RegisterInfoParm("nodlight", 0, SURF_NODLIGHT, 0);
    RegisterInfoParm("dust", 0, SURF_DUST, 0);
    RegisterInfoParm("skip", 0, SURF_SKIP, 0);

    for (i = 0; i < game->numCustomSurfaceParms; i++)
    {
        RegisterInfoParm(game->customSurfaceParms[i].name,
                         game->customSurfaceParms[i].clearSolid,
                         game->customSurfaceParms[i].surfaceFlags,
                         game->customSurfaceParms[i].contents);
    }
}

/*
===============
LoadShaderImage
===============
*/

static void CanonicalizeRelativePath(const char *baseDir, const char *relPath, char *out, size_t outSize)
{
    char combined[1024];
    if (relPath[0] == '/' || relPath[0] == '\\')
    {
        combined[0] = '\0';
        if (!Q_AppendString(combined, sizeof(combined), relPath + 1))
        {
            out[0] = '\0';
            return;
        }
    }
    else if (baseDir && baseDir[0])
    {
        if (!Q_ComposePath(combined, sizeof(combined), baseDir, relPath))
        {
            out[0] = '\0';
            return;
        }
    }
    else
    {
        combined[0] = '\0';
        if (!Q_AppendString(combined, sizeof(combined), relPath))
        {
            out[0] = '\0';
            return;
        }
    }

    for (int i = 0; combined[i]; i++)
    {
        if (combined[i] == '\\') combined[i] = '/';
    }

    char *tokens[64];
    int tokenCount = 0;
    char *p = combined;
    while (*p)
    {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        if (!strcmp(start, "."))
        {
            continue;
        }
        else if (!strcmp(start, ".."))
        {
            if (tokenCount > 0) tokenCount--;
        }
        else
        {
            if (tokenCount < 64) tokens[tokenCount++] = start;
        }
    }

    out[0] = '\0';
    for (int i = 0; i < tokenCount; i++)
    {
        if (i > 0) strncat(out, "/", outSize - strlen(out) - 1);
        strncat(out, tokens[i], outSize - strlen(out) - 1);
    }
}

static qboolean IsPossibleSymlinkBuffer(const byte *buffer, int buflen, char *outPath, size_t outSize)
{
    if (buflen <= 0 || buflen >= 1024)
        return qfalse;

    // Reject known binary image magic headers
    if (buflen >= 2 && buffer[0] == 0xFF && buffer[1] == 0xD8) // JPEG
        return qfalse;
    if (buflen >= 4 && buffer[0] == 0x89 && buffer[1] == 0x50 && buffer[2] == 0x4E && buffer[3] == 0x47) // PNG
        return qfalse;
    if (buflen >= 4 && buffer[0] == 0xAB && buffer[1] == 0x4B && buffer[2] == 0x54 && buffer[3] == 0x58) // KTX
        return qfalse;
    if (buflen >= 2 && buffer[0] == 'B' && buffer[1] == 'M') // BMP
        return qfalse;

    // Check if buffer contains only printable ASCII characters and trailing whitespace/newlines
    int end = buflen;
    while (end > 0 && ((unsigned char)buffer[end - 1] <= 32 || buffer[end - 1] == '\0'))
        end--;

    if (end <= 0 || end >= (int)outSize)
        return qfalse;

    for (int i = 0; i < end; i++)
    {
        unsigned char c = buffer[i];
        if (c < 32 || c > 126) // non-printable ASCII
            return qfalse;
    }

    memcpy(outPath, buffer, end);
    outPath[end] = '\0';

    if (strchr(outPath, '/') == NULL && strchr(outPath, '.') == NULL)
        return qfalse;

    return qtrue;
}

// Returns the length of the file, sets *bTGA to qtrue if the matched extension is .tga,
// and if resolvedPath is non-NULL stores the actual image file that was loaded there.
int LoadImageFile(char *filename, byte **bufferptr, qboolean *bTGA, char *resolvedPath)
{
    byte *buffer = NULL;
    int nLen = 0;

    g_LoadImageFileCalls++;

    // Extensions to check exactly in this order
    const char *exts[] = {".tga", ".TGA", ".jpg", ".JPG", ".png", ".PNG", ".bmp", ".BMP", ".ktx", ".KTX", ".crn", ".CRN", NULL};

    char base[1024];
    base[0] = '\0';
    if (!Q_AppendString(base, sizeof(base), filename))
        return 0;
    StripExtension(base);

    for (int i = 0; exts[i] != NULL; i++)
    {
        char testPath[1024];
        testPath[0] = '\0';
        if (!Q_AppendString(testPath, sizeof(testPath), base) ||
            !Q_AppendString(testPath, sizeof(testPath), exts[i]))
            continue;

        nLen = vfsLoadFile(testPath, (void **)&buffer);
        if (nLen >= 0)
        {
            // Follow Unix symlinks inside PK3s/archives if the loaded buffer is an ASCII alias path
            char targetRel[1024];
            int hops = 0;
            char currentPath[1024];
            strcpy(currentPath, testPath);

            while (hops < 4 && IsPossibleSymlinkBuffer(buffer, nLen, targetRel, sizeof(targetRel)))
            {
                char baseDir[1024];
                char symlinkTarget[1024];
                ExtractFilePath(currentPath, baseDir);
                CanonicalizeRelativePath(baseDir, targetRel, symlinkTarget, sizeof(symlinkTarget));

                void *newBuf = NULL;
                int newLen = vfsLoadFile(symlinkTarget, &newBuf);
                if (newLen >= 0 && newBuf != NULL)
                {
                    qprintf("Resolved image alias: '%s' -> '%s' (%d bytes)\n", currentPath, symlinkTarget, newLen);
                    free(buffer);
                    buffer = (byte *)newBuf;
                    nLen = newLen;
                    strcpy(currentPath, symlinkTarget);
                    hops++;
                }
                else
                {
                    break;
                }
            }

            if (bTGA)
            {
                char ext[128];
                ExtractFileExtension(currentPath, ext);
                *bTGA = (!Q_stricmp(ext, "tga"));
            }
            if (resolvedPath)
            {
                strcpy(resolvedPath, currentPath);
            }
            *bufferptr = buffer;
            return nLen;
        }
    }

    *bufferptr = NULL;
    return 0;
}

static void LoadShaderImage(shaderInfo_t *si)
{
    int i, count, nLen;
    float color[4];
    byte *buffer;
    char loadedImage[1024];
    qboolean bTGA = qtrue;
    loadedImage[0] = '\0';

    // look for the lightimage if it is specified
    if (si->lightimage[0])
    {
        nLen = LoadImageFile(si->lightimage, &buffer, &bTGA, loadedImage);
        if (buffer != NULL)
        {
            goto loadTga;
        }
    }

    // look for the editorimage if it is specified
    if (si->editorimage[0])
    {
        nLen = LoadImageFile(si->editorimage, &buffer, &bTGA, loadedImage);
        if (buffer != NULL)
        {
            goto loadTga;
        }
    }

    // look for the materialImage if it is specified
    if (si->materialImage[0])
    {
        nLen = LoadImageFile(si->materialImage, &buffer, &bTGA, loadedImage);
        if (buffer != NULL)
        {
            goto loadTga;
        }
    }

    // try the shader name
    nLen = LoadImageFile(si->shader, &buffer, &bTGA, loadedImage);
    if (buffer != NULL)
    {
        goto loadTga;
    }

    // couldn't load anything
    // tag_light is a special misc_model marker (light entity source), never a
    // real texture: only report it in verbose mode. Genuinely missing images
    // still warn normally.
    {
        qboolean isTagLight = !Q_stricmp(si->shader, "tag_light") ||
                              !Q_stricmp(si->shader, "textures/tag_light");
        void (*printFn)(const char *, ...) = isTagLight ? qprintf : _printf;

        printFn("WARNING: Missing image for material: %s\n", si->shader);
        if (si->materialImage[0] && strcmp(si->materialImage, si->shader) != 0) {
            printFn("  -> Looked for texture images: '%s' and '%s'\n", si->materialImage, si->shader);
        } else {
            printFn("  -> Looked for texture image: '%s'\n", si->shader);
        }
    }

    si->color[0] = 0.5f;
    si->color[1] = 0.5f;
    si->color[2] = 0.5f;
    si->averageColor[0] = 127;
    si->averageColor[1] = 127;
    si->averageColor[2] = 127;
    si->averageAlpha = 1.0f;
    si->width = 64;
    si->height = 64;
    si->pixels = malloc(si->width * si->height * 4);
    memset(si->pixels, 127, si->width * si->height * 4);
    return;

// load the image to get dimensions and color
loadTga:
    if (nLen >= 12 && buffer[0] == 0xAB && buffer[1] == 0x4B && buffer[2] == 0x54 && buffer[3] == 0x58)
    {
        LoadKTXFromMemory(loadedImage[0] ? loadedImage : si->shader, buffer, nLen, &si->pixels, &si->width, &si->height);
    }
    else if (nLen >= 4 && buffer[0] == 'H' && buffer[1] == 'x')
    {
        // CRN (crunch) file: 16-bit "Hx" signature (full header validated
        // by the transcoder). Decode to RGBA via crn_decomp.h + bcdec
        // (see common/imagelib.c).
        LoadCRNFromMemory(loadedImage[0] ? loadedImage : si->shader, buffer, nLen, &si->pixels, &si->width, &si->height);
    }
    else if (bTGA)
    {
        LoadImageFromBuffer(buffer, nLen, &si->pixels, &si->width, &si->height);
    }
    else
    {
        LoadImageFromBuffer(buffer, nLen, &si->pixels, &si->width, &si->height);
    }

    free(buffer);

    si->hasImage = qtrue;

    count = si->width * si->height;

    VectorClear(color);
    color[3] = 0;
    for (i = 0; i < count; i++)
    {
        color[0] += si->pixels[i * 4 + 0];
        color[1] += si->pixels[i * 4 + 1];
        color[2] += si->pixels[i * 4 + 2];
        color[3] += si->pixels[i * 4 + 3];
    }
    VectorScale(color, 1.0 / count, si->averageColor);
    si->averageAlpha = (float)color[3] / (count * 255.0f);
    if (!si->colorOverride)
    {
        for (i = 0; i < 3; i++)
        {
            si->color[i] = si->averageColor[i] / 255.0f;
        }
    }
}

/*
===============
ShaderExists
===============
*/
qboolean ShaderExists(const char *shaderName)
{
    int i;
    char shader[MAX_QPATH];
    byte *buffer = NULL;

    g_ShaderExistsCalls++;

    // strip off extension
    strncpy(shader, shaderName, MAX_QPATH - 1);
    shader[MAX_QPATH - 1] = '\0';
    StripExtension(shader);

    // 1. search in scripts
    for (i = 0; i < numShaderInfo; i++)
    {
        if (!Q_stricmp(shader, shaderInfo[i].shader))
        {
            // Only count entries backed by a real asset: parsed from an actual
            // .shader script, or carrying a loaded image. On-demand placeholder
            // registrations (e.g. misc_model material fallbacks that failed to
            // load any image) must not make ShaderExists return true, or they
            // would shadow valid relative-path lookups for other models.
            if (shaderInfo[i].fromScript || shaderInfo[i].hasImage)
            {
                return qtrue;
            }
        }
    }

    // 2. check for image files in VFS
    g_ShaderExistsImageProbes++;
    if (LoadImageFile(shader, &buffer, NULL, NULL) > 0)
    {
        free(buffer);
        return qtrue;
    }

    return qfalse;
}

/*
===============
AllocShaderInfo
===============
*/
static shaderInfo_t *AllocShaderInfo(void)
{
    shaderInfo_t *si;

    if (numShaderInfo >= MAX_SURFACE_INFO)
    {
        _printf("ERROR: MAX_SURFACE_INFO exceeded (%d). Increase the limit in shaders.c.\n", MAX_SURFACE_INFO);
        Error("MAX_SURFACE_INFO");
    }

    si = &shaderInfo[numShaderInfo];
    numShaderInfo++;

    // clear the structure
    memset(si, 0, sizeof(shaderInfo_t));

    // set defaults
    si->contents = CONTENTS_SOLID;

    si->backsplashFraction = game->backSplashSurface;
    si->backsplashDistance = DEFAULT_BACKSPLASH_DISTANCE;
    si->surfaceLightGlow = -1.0f;

    si->lightmapSampleSize = 0;
    si->maxSampleSize = 0.0f;
    si->minSmoothRadius = -1.0f;
    si->bevelConvexWidth = -1.0f;
    si->bevelConcaveWidth = -1.0f;
    si->forceTraceLight = qfalse;
    si->forceVLight = qfalse;
    si->vertexShadows = qfalse;
    si->noVertexShadows = qfalse;
    si->forceSunLight = qfalse;
    si->noDeluxeInfluence = qfalse;
    si->noDeluxeInfluenceBacksplash = qfalse;
    si->gridAmbientScale = -1.0f; // negative = unset; surface lights then inherit the map-wide default
    si->gridDirectScale = -1.0f;
    si->gridMaxAmbient = -1.0f;
    si->gridMaxDirect = -1.0f;
    si->deluxeMinAngle = -1.0f;
    si->vertexScale = 1.0;
    si->notjunc = qfalse;
    si->materialImage[0] = 0;
    si->colorOverride = qfalse;
    si->overrideVertexColor = qfalse;
    VectorClear(si->vertexColor);
    si->overrideVertexAlpha = qfalse;
    si->vertexAlpha = 1.0f;

    return si;
}

#define COLLISION_SHADER_PREFIX "textures/common/_collisionclip_"
#define COLLISION_SHADER_PREFIX_SIZE (sizeof(COLLISION_SHADER_PREFIX) - 1)

static void BuildCollisionShaderFlags(const shaderInfo_t *src,
                                      unsigned int *surfaceFlags,
                                      unsigned int *contents)
{
    unsigned int surface;
    unsigned int content;
    const unsigned int stripSurface =
        SURF_SKY | SURF_NODRAW | SURF_HINT | SURF_SKIP |
        SURF_NOLIGHTMAP | SURF_POINTLIGHT | SURF_LIGHTFILTER |
        SURF_ALPHASHADOW | SURF_NODLIGHT | SURF_NONSOLID;
    const unsigned int forceSurface =
        SURF_NODRAW | SURF_NOLIGHTMAP | SURF_NODLIGHT;
    const unsigned int stripContent =
        CONTENTS_TRANSLUCENT | CONTENTS_DETAIL | CONTENTS_STRUCTURAL |
        CONTENTS_ORIGIN | CONTENTS_BODY | CONTENTS_CORPSE |
        CONTENTS_TRIGGER | CONTENTS_AREAPORTAL | CONTENTS_CLUSTERPORTAL |
        CONTENTS_MOVER | CONTENTS_TRISOUP;
    const unsigned int recognizedContent =
        CONTENTS_SOLID | CONTENTS_PLAYERCLIP | CONTENTS_MONSTERCLIP |
        CONTENTS_BOTCLIP | CONTENTS_TELEPORTER | CONTENTS_JUMPPAD |
        CONTENTS_DONOTENTER | CONTENTS_WATER | CONTENTS_SLIME |
        CONTENTS_LAVA | CONTENTS_FOG;

    if (src)
    {
        surface = (unsigned int)src->surfaceFlags;
        content = (unsigned int)src->contents;
    }
    else
    {
        surface = SURF_NOMARKS;
        content = CONTENTS_SOLID;
    }

    surface = (surface & ~stripSurface) | forceSurface;
    content = (content & ~stripContent) | CONTENTS_DETAIL | CONTENTS_TRISOUP;

    if (!(content & recognizedContent))
        content |= CONTENTS_SOLID;

    *surfaceFlags = surface;
    *contents = content;
}

static qboolean CollisionPrefixMatches(const char *name, const char *prefix, size_t length)
{
    size_t i;
    for (i = 0; i < length; i++)
    {
        char a = name[i];
        char b = prefix[i];
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return qfalse;
    }
    return qtrue;
}

static qboolean ParseCollisionShaderName(const char *name,
                                         unsigned int *surfaceFlags,
                                         unsigned int *contents)
{
    const char *fields;
    char *end;
    unsigned long surface;
    unsigned long content;

    if (!CollisionPrefixMatches(name, COLLISION_SHADER_PREFIX, COLLISION_SHADER_PREFIX_SIZE))
        return qfalse;

    fields = name + COLLISION_SHADER_PREFIX_SIZE;
    if (strlen(fields) != 17 || fields[8] != '_')
        return qfalse;

    surface = strtoul(fields, &end, 16);
    if (end != fields + 8)
        return qfalse;

    content = strtoul(fields + 9, &end, 16);
    if (end != fields + 17 || *end != '\0')
        return qfalse;

    *surfaceFlags = (unsigned int)surface;
    *contents = (unsigned int)content;
    return qtrue;
}

static shaderInfo_t *AllocCollisionShaderInfo(unsigned int surfaceFlags,
                                              unsigned int contents)
{
    shaderInfo_t *si = AllocShaderInfo();

    snprintf(si->shader, sizeof(si->shader), "%s%08x_%08x",
             COLLISION_SHADER_PREFIX, surfaceFlags, contents);
    si->surfaceFlags = (int)surfaceFlags;
    si->contents = (int)contents;
    si->doubleSidedLit = qfalse;
    si->width = 64;
    si->height = 64;
    si->averageColor[0] = 255.0f;
    si->averageColor[1] = 255.0f;
    si->averageColor[2] = 255.0f;
    si->averageAlpha = 1.0f;

    return si;
}

/*
====================
CollisionShaderInfoForSource

Returns a deterministic, non-drawing shaderInfo_t derived from a visual
material. Collision-only geometry keeps movement/impact surfaceparms and
the source's collision contents, while rendering/lighting state is replaced
by the compiler's collision sentinel flags.
====================
*/
shaderInfo_t *CollisionShaderInfoForSource(const shaderInfo_t *src)
{
    unsigned int surfaceFlags;
    unsigned int contents;
    char shaderName[MAX_QPATH];
    int i;

    BuildCollisionShaderFlags(src, &surfaceFlags, &contents);
    snprintf(shaderName, sizeof(shaderName), "%s%08x_%08x",
             COLLISION_SHADER_PREFIX, surfaceFlags, contents);

    for (i = 0; i < numShaderInfo; i++)
    {
        if (!Q_stricmp(shaderName, shaderInfo[i].shader))
            return &shaderInfo[i];
    }

    return AllocCollisionShaderInfo(surfaceFlags, contents);
}

/*
===============
ShaderInfoForShader
===============
*/
shaderInfo_t *ShaderInfoForShader(const char *shaderName)
{
    int i;
    shaderInfo_t *si;
    char shader[MAX_QPATH];
    unsigned int collisionSurface;
    unsigned int collisionContents;

    // strip off extension
    strncpy(shader, shaderName, MAX_QPATH - 1);
    shader[MAX_QPATH - 1] = '\0';
    StripExtension(shader);

    if (ParseCollisionShaderName(shader, &collisionSurface, &collisionContents))
    {
        for (i = 0; i < numShaderInfo; i++)
        {
            if (!Q_stricmp(shader, shaderInfo[i].shader))
                return &shaderInfo[i];
        }
        return AllocCollisionShaderInfo(collisionSurface, collisionContents);
    }

    // search for it
    for (i = 0; i < numShaderInfo; i++)
    {
        si = &shaderInfo[i];
        if (!Q_stricmp(shader, si->shader))
        {
            if (!si->width)
            {
                LoadShaderImage(si);
            }
            return si;
        }
    }

    si = AllocShaderInfo();
    strcpy(si->shader, shader);

    LoadShaderImage(si);

    return si;
}

/*
===============
ParseShaderFile
===============
*/
static void ParseShaderFile(const char *filename, void *buffer, int size)
{
    int i;
    int numInfoParms = sizeof(infoParms) / sizeof(infoParms[0]);
    shaderInfo_t *si;
    jmp_buf parse_jmp;

    // Set up error recovery for this entire file process
    fatal_error_jmp = &parse_jmp;
    if (setjmp(parse_jmp))
    {
        _printf("WARNING: Parsing of shader file %s aborted. Skipping remaining content.\n", filename);
        fatal_error_jmp = NULL;
        return;
    }

    ParseFromMemory((char *)buffer, size, filename, qtrue);

    while (1)
    {

        if (!GetToken(qtrue))
        {
            break;
        }

        // Handle possible stray endif/else at top level (unlikely but possible)
        if (!Q_stricmp(token, "endif") || !Q_stricmp(token, "else"))
        {
            continue;
        }

        // QFusion: Skip 'template' at top level
        if (!Q_stricmp(token, "template"))
        {
            while (TokenAvailable()) GetToken(qfalse);
            continue;
        }

        char shaderName[MAX_QPATH];
        strncpy(shaderName, token, MAX_QPATH - 1);
        shaderName[MAX_QPATH - 1] = '\0';
        
        // _printf("    Defining shader: %s\n", shaderName);

        // Check if this shader is already defined
        qboolean redefined = qfalse;
        for (i = 0; i < numShaderInfo; i++)
        {
            if (!Q_stricmp(shaderInfo[i].shader, shaderName))
            {
                redefined = qtrue;
                break;
            }
        }

        if (redefined)
        {
            // We must skip the block to continue parsing the file
            MatchToken("{");
            int depth = 1;
            while (depth > 0 && GetToken(qtrue))
            {
                if (!strcmp(token, "{")) depth++;
                else if (!strcmp(token, "}")) depth--;
            }
            continue;
        }

        si = AllocShaderInfo();
        strcpy(si->shader, shaderName);
        si->fromScript = qtrue;
        
        MatchToken("{");
        int shaderDepth = 1;

        while (shaderDepth > 0)
        {
            if (!GetToken(qtrue))
            {
                break;
            }

            if (!strcmp(token, "}"))
            {
                shaderDepth--;
                continue;
            }
            if (!strcmp(token, "{"))
            {
                si->hasPasses = qtrue;
                int passDepth = 1;
                while (passDepth > 0)
                {
                    if (!GetToken(qtrue)) break;
                    if (!strcmp(token, "{")) passDepth++;
                    else if (!strcmp(token, "}")) passDepth--;

                    // QFusion: scan for material keyword inside passes
                    if (passDepth == 1 && !Q_stricmp(token, "material") && !si->materialImage[0])
                    {
                        if (TokenAvailable())
                        {
                            GetToken(qfalse);
                            strncpy(si->materialImage, token, MAX_QPATH - 1);
                            si->materialImage[MAX_QPATH - 1] = '\0';
                            DefaultExtension(si->materialImage, ".tga");
                        }
                    }
                }
                continue;
            }

            // Handle QFusion logic keywords
            if (!Q_stricmp(token, "if") || !Q_stricmp(token, "else") || !Q_stricmp(token, "endif"))
            {
                while (TokenAvailable()) GetToken(qfalse);
                continue;
            }

            // Explicitly skip 'template' line
            if (!Q_stricmp(token, "template"))
            {
                while (TokenAvailable())
                {
                    GetToken(qfalse);
                    if (!strcmp(token, "}"))
                    {
                        shaderDepth--;
                        break;
                    }
                    else if (!strcmp(token, "{"))
                    {
                        shaderDepth++;
                    }
                }
                continue;
            }

            if (!Q_stricmp(token, "surfaceparm"))
            {
                GetToken(qfalse);
                for (i = 0; i < numInfoParms; i++)
                {
                    if (!Q_stricmp(token, infoParms[i].name))
                    {
                        si->surfaceFlags |= infoParms[i].surfaceFlags;
                        si->contents |= infoParms[i].contents;
                        if (infoParms[i].clearSolid)
                        {
                            si->contents &= ~CONTENTS_SOLID;
                        }
                        break;
                    }
                }
                if (i == numInfoParms)
                {
                    if (Q_strncasecmp(token, "qer", 3))
                    {
                        _printf("Unknown surfaceparm: \"%s\"\n", token);
                    }
                }
                continue;
            }

            // qer_editorimage <image>
            if (!Q_stricmp(token, "qer_editorimage"))
            {
                GetToken(qfalse);
                strncpy(si->editorimage, token, MAX_QPATH - 1);
                si->editorimage[MAX_QPATH - 1] = '\0';
                DefaultExtension(si->editorimage, ".tga");
                continue;
            }

            // q3map_lightimage <image>
            if (!Q_stricmp(token, "q3map_lightimage"))
            {
                GetToken(qfalse);
                strncpy(si->lightimage, token, MAX_QPATH - 1);
                si->lightimage[MAX_QPATH - 1] = '\0';
                DefaultExtension(si->lightimage, ".tga");
                continue;
            }

            // q3map_surfacelight <value>
            if (!Q_stricmp(token, "q3map_surfacelight"))
            {
                GetToken(qfalse);
                si->value = atoi(token);
                continue;
            }

            // q3map_lightRGB <red> <green> <blue>
            if (!Q_stricmp(token, "q3map_lightRGB") || !Q_stricmp(token, "q3map_lightColor"))
            {
                GetToken(qfalse);
                if (token[0] == '#')
                {
                    ParseColor(token, si->color);
                }
                else
                {
                    float c[3];
                    c[0] = atof(token);
                    GetToken(qfalse);
                    c[1] = atof(token);
                    GetToken(qfalse);
                    c[2] = atof(token);

                    if (c[0] > 1.0001f || c[1] > 1.0001f || c[2] > 1.0001f)
                    {
                        VectorScale(c, 1.0f / 255.0f, si->color);
                    }
                    else
                    {
                        VectorCopy(c, si->color);
                    }
                }
                si->colorOverride = qtrue;
                continue;
            }

            // q3map_vertexcolor <red> <green> <blue>
            if (!Q_stricmp(token, "q3map_vertexcolor"))
            {
                GetToken(qfalse);
                if (token[0] == '#')
                {
                    ParseColor(token, si->vertexColor);
                }
                else
                {
                    float c[3];
                    c[0] = atof(token);
                    GetToken(qfalse);
                    c[1] = atof(token);
                    GetToken(qfalse);
                    c[2] = atof(token);

                    if (c[0] > 1.0001f || c[1] > 1.0001f || c[2] > 1.0001f)
                    {
                        VectorScale(c, 1.0f / 255.0f, si->vertexColor);
                    }
                    else
                    {
                        VectorCopy(c, si->vertexColor);
                    }
                }
                si->overrideVertexColor = qtrue;
                continue;
            }

            // q3map_vertexalpha <value> or vertexalpha <value>
            if (!Q_stricmp(token, "q3map_vertexalpha") || !Q_stricmp(token, "vertexalpha"))
            {
                GetToken(qfalse);
                float a = atof(token);
                if (a > 1.0001f)
                {
                    a /= 255.0f;
                }
                if (a < 0.0f) a = 0.0f;
                if (a > 1.0f) a = 1.0f;
                si->vertexAlpha = a;
                si->overrideVertexAlpha = qtrue;
                continue;
            }

            // q3map_surfacelight_glow <value>
            if (!Q_stricmp(token, "q3map_surfacelight_glow"))
            {
                GetToken(qfalse);
                si->surfaceLightGlow = atof(token);
                continue;
            }

            // q3map_surfacelight_cutoff <value>
            if (!Q_stricmp(token, "q3map_surfacelight_cutoff"))
            {
                GetToken(qfalse);
                si->cutoff = atof(token);
                continue;
            }

            // q3map_surfacelight_energycutoff <value>
            if (!Q_stricmp(token, "q3map_surfacelight_energycutoff"))
            {
                GetToken(qfalse);
                si->energyCutoff = atof(token);
                if (si->energyCutoff > 0.0f && si->energyCutoff < 0.001f)
                    si->energyCutoff = 0.001f;
                continue;
            }

            // q3map_surfacelight_fadeout <value>
            if (!Q_stricmp(token, "q3map_surfacelight_fadeout"))
            {
                GetToken(qfalse);
                si->fadeout = atof(token);
                continue;
            }

            // q3map_surfacelight_nodeluxe
            if (!Q_stricmp(token, "q3map_surfacelight_nodeluxe"))
            {
                si->noDeluxeInfluence = qtrue;
                continue;
            }

            // q3map_surfacelight_grid_ambientscale
            if (!Q_stricmp(token, "q3map_surfacelight_grid_ambientscale"))
            {
                GetToken(qfalse);
                si->gridAmbientScale = atof(token);
                continue;
            }
            
            // q3map_surfacelight_grid_directscale
            if (!Q_stricmp(token, "q3map_surfacelight_grid_directscale"))
            {
                GetToken(qfalse);
                si->gridDirectScale = atof(token);
                continue;
            }

            // q3map_surfacelight_grid_maxambient
            if (!Q_stricmp(token, "q3map_surfacelight_grid_maxambient"))
            {
                GetToken(qfalse);
                si->gridMaxAmbient = atof(token);
                continue;
            }

            // q3map_surfacelight_grid_maxdirect
            if (!Q_stricmp(token, "q3map_surfacelight_grid_maxdirect"))
            {
                GetToken(qfalse);
                si->gridMaxDirect = atof(token);
                continue;
            }

            // q3map_backsplash_nodeluxe
            if (!Q_stricmp(token, "q3map_backsplash_nodeluxe"))
            {
                si->noDeluxeInfluenceBacksplash = qtrue;
                continue;
            }

            // q3map_deluxe_minangle <value> or q3map_deluxeminangle <value>
            if (!Q_stricmp(token, "q3map_deluxe_minangle") || !Q_stricmp(token, "q3map_deluxeminangle"))
            {
                GetToken(qfalse);
                si->deluxeMinAngle = atof(token);
                if (si->deluxeMinAngle < 0.0f) si->deluxeMinAngle = 0.0f;
                if (si->deluxeMinAngle > 89.0f) si->deluxeMinAngle = 89.0f;
                continue;
            }

            // q3map_lightsubdivide <value>
            if (!Q_stricmp(token, "q3map_lightsubdivide"))
            {
                GetToken(qfalse);
                si->lightSubdivide = atoi(token);
                continue;
            }

            // q3map_lightmapsamplesize <value>
            if (!Q_stricmp(token, "q3map_lightmapsamplesize"))
            {
                GetToken(qfalse);
                si->lightmapSampleSize = atoi(token);
                continue;
            }

            // q3map_bevel_convexwidth <value>
            if (!Q_stricmp(token, "q3map_bevel_convexwidth"))
            {
                GetToken(qfalse);
                si->bevelConvexWidth = atof(token);
                continue;
            }

            // q3map_bevel_concavewidth <value>
            if (!Q_stricmp(token, "q3map_bevel_concavewidth"))
            {
                GetToken(qfalse);
                si->bevelConcaveWidth = atof(token);
                continue;
            }

            // q3map_maxsamplesize <value>
            if (!Q_stricmp(token, "q3map_maxsamplesize"))
            {
                GetToken(qfalse);
                si->maxSampleSize = atof(token);
                if (si->maxSampleSize < 0.0f)
                    si->maxSampleSize = 0.0f;
                continue;
            }

            // q3map_minsmooth <value>
            if (!Q_stricmp(token, "q3map_minsmooth"))
            {
                GetToken(qfalse);
                si->minSmoothRadius = atof(token);
                continue;
            }

            // q3map_tracelight
            if (!Q_stricmp(token, "q3map_tracelight"))
            {
                si->forceTraceLight = qtrue;
                continue;
            }

            // q3map_vlight
            if (!Q_stricmp(token, "q3map_vlight"))
            {
                si->forceVLight = qtrue;
                continue;
            }

            // q3map_vertexshadows
            if (!Q_stricmp(token, "q3map_vertexshadows"))
            {
                si->vertexShadows = qtrue;
                continue;
            }

            // q3map_novertexshadows
            if (!Q_stricmp(token, "q3map_novertexshadows"))
            {
                si->noVertexShadows = qtrue;
                continue;
            }

            // q3map_forcesunlight
            if (!Q_stricmp(token, "q3map_forcesunlight"))
            {
                si->forceSunLight = qtrue;
                continue;
            }

            // q3map_vertexscale
            if (!Q_stricmp(token, "q3map_vertexscale"))
            {
                GetToken(qfalse);
                si->vertexScale = atof(token);
                continue;
            }

            // q3map_notjunc
            if (!Q_stricmp(token, "q3map_notjunc"))
            {
                si->notjunc = qtrue;
                continue;
            }

            // q3map_globaltexture
            if (!Q_stricmp(token, "q3map_globaltexture"))
            {
                si->globalTexture = qtrue;
                continue;
            }

            // q3map_doubleside
            if (!Q_stricmp(token, "q3map_doubleside"))
            {
                si->doubleSidedLit = qtrue;
                continue;
            }

            // q3map_backsplash <percent> <distance>
            if (!Q_stricmp(token, "q3map_backsplash"))
            {
                GetToken(qfalse);
                si->backsplashFraction = atof(token) * 0.01;
                GetToken(qfalse);
                si->backsplashDistance = atof(token);
                continue;
            }

            // q3map_backshader <shader>
            if (!Q_stricmp(token, "q3map_backshader"))
            {
                GetToken(qfalse);
                strncpy(si->backShader, token, MAX_QPATH - 1);
                si->backShader[MAX_QPATH - 1] = '\0';
                continue;
            }

            // q3map_flare <shader>
            if (!Q_stricmp(token, "q3map_flare"))
            {
                GetToken(qfalse);
                strncpy(si->flareShader, token, MAX_QPATH - 1);
                si->flareShader[MAX_QPATH - 1] = '\0';
                continue;
            }

            // light <value>
            // old style flare specification
            if (!Q_stricmp(token, "light"))
            {
                GetToken(qfalse);
                strcpy(si->flareShader, "flareshader");
                continue;
            }

            // q3map_sun <red> <green> <blue> <intensity> <degrees> <elivation>
            if (!Q_stricmp(token, "q3map_sun") || !Q_stricmp(token, "q3map_sunExt"))
            {
                float a, b;
                qboolean isExt = !Q_stricmp(token, "q3map_sunExt");

                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                si->sunLight[0] = atof(token);
                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                si->sunLight[1] = atof(token);
                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                si->sunLight[2] = atof(token);

                if (si->sunLight[0] > 1.0001f || si->sunLight[1] > 1.0001f || si->sunLight[2] > 1.0001f)
                {
                    VectorScale(si->sunLight, 1.0f / 255.0f, si->sunLight);
                }

                VectorNormalize(si->sunLight, si->sunLight);

                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                a = atof(token);
                si->sunLightIntensity = a;

                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                a = atof(token);
                a = a / 180 * Q_PI;

                if (!TokenAvailable()) continue;
                GetToken(qfalse);
                b = atof(token);
                b = b / 180 * Q_PI;

                si->sunDirection[0] = cos(a) * cos(b);
                si->sunDirection[1] = sin(a) * cos(b);
                si->sunDirection[2] = sin(b);

                if (isExt)
                {
                    if (TokenAvailable()) GetToken(qfalse); // deviance
                    if (TokenAvailable()) GetToken(qfalse); // samples
                }

                si->surfaceFlags |= SURF_SKY;
                continue;
            }

            // tesssize is used to force liquid surfaces to subdivide
            if (!Q_stricmp(token, "tesssize") || !Q_stricmp(token, "q3map_tesssize"))
            {
                GetToken(qfalse);
                si->subdivisions = atof(token);
                continue;
            }

            // cull none will set twoSided
            if (!Q_stricmp(token, "cull"))
            {
                GetToken(qfalse);
                if (!Q_stricmp(token, "none"))
                {
                    si->twoSided = qtrue;
                }
                continue;
            }

            // deformVertexes autosprite[2]
            if (!Q_stricmp(token, "deformVertexes"))
            {
                GetToken(qfalse);
                if (!Q_strncasecmp(token, "autosprite", 10))
                {
                    si->autosprite = qtrue;
                    si->contents |= CONTENTS_DETAIL;
                }
                continue;
            }

            // ignore all other tokens on the line
            while (TokenAvailable())
            {
                GetToken(qfalse);
                if (!strcmp(token, "}"))
                {
                    shaderDepth--;
                    break;
                }
                else if (!strcmp(token, "{"))
                {
                    shaderDepth++;
                }
            }
        }
    }

    fatal_error_jmp = NULL;
    // _printf("  Finished parsing shader file: %s\n", filename);
}

/*
===============
LoadShaderInfo
===============
*/
static char loadedShaderFiles[MAX_SHADER_FILES][MAX_OS_PATH];
static int numLoadedShaderFiles;
static char current_vfs_path[1024];

static void ParseShaderFile(const char *filename, void *buffer, int size);

static void AddShaderFile(const char *identifier, const char *filename, void *buffer, int size)
{
    int i;

    for (i = 0; i < numLoadedShaderFiles; i++)
    {
        if (!Q_stricmp(loadedShaderFiles[i], identifier))
        {
            free(buffer);
            return;
        }
    }

    if (numLoadedShaderFiles >= MAX_SHADER_FILES)
    {
        _printf("ERROR: MAX_SHADER_FILES exceeded (%d)\n", MAX_SHADER_FILES);
        Error("MAX_SHADER_FILES");
    }

    memset(loadedShaderFiles[numLoadedShaderFiles], 0, MAX_OS_PATH);
    strncpy(loadedShaderFiles[numLoadedShaderFiles], identifier, MAX_OS_PATH - 1);
    numLoadedShaderFiles++;

    ParseShaderFile(filename, buffer, size);
}

static void ShaderLooseCallback(const char *filename)
{
    char full[MAX_OS_PATH];
    char absolute[MAX_OS_PATH];
    void *buffer;
    int size;
    
    // we need to make sure we don't have .bak files or other garbage
    if (strstr(filename, ".shader") != filename + strlen(filename) - 7)
    {
        return;
    }

    if (!Q_ComposePath(full, sizeof(full), "scripts", filename) ||
        !Q_ComposePath(absolute, sizeof(absolute), current_vfs_path, full))
        return;

    size = LoadFile(absolute, &buffer);
    if (size == -1) return;

    AddShaderFile(absolute, full, buffer, size);
}

static void ShaderPakCallback(const char *filename)
{
    char absolute[MAX_OS_PATH];
    void *buffer;
    int size;

    // we need to make sure we don't have .bak files or other garbage
    // extension must be exactly .shader
    const char *ext = strstr(filename, ".shader");
    if (!ext || strcmp(ext, ".shader") != 0)
    {
        return;
    }

    if (strstr(filename, "scripts/"))
    {
        if (!Q_ComposePath(absolute, sizeof(absolute), current_vfs_path, filename))
            return;
        
        size = PakLoadAnyFile(absolute, &buffer);
        if (size == -1) return;

        AddShaderFile(absolute, filename, buffer, size);
    }
}

/*
====================
RegisterMiscModelClipShader
Registers our hardcoded base clip shader for misc_models so we don't rely
on game-specific clip shaders like common/fullclip or common/weaponclip.
====================
*/
static void RegisterMiscModelClipShader(void)
{
    shaderInfo_t *si = AllocShaderInfo();
    strcpy(si->shader, "textures/common/_miscmodelclip");
    si->surfaceFlags = SURF_NODRAW | SURF_NOLIGHTMAP | SURF_NOMARKS | SURF_NODLIGHT;
    si->contents = CONTENTS_SOLID | CONTENTS_TRANSLUCENT | CONTENTS_TRISOUP;
    si->width = 64;
    si->height = 64;

    shaderInfo_t *si2 = AllocShaderInfo();
    strcpy(si2->shader, "common/_miscmodelclip");
    si2->surfaceFlags = SURF_NODRAW | SURF_NOLIGHTMAP | SURF_NOMARKS | SURF_NODLIGHT;
    si2->contents = CONTENTS_SOLID | CONTENTS_TRANSLUCENT | CONTENTS_TRISOUP;
    si2->width = 64;
    si2->height = 64;
}

void LoadShaderInfo(void)
{
    char searchPath[1024];
    int p;
    int start;

    _printf("Scanning for shaders (%s, numVFSPaths: %d)...\n", MAKEBSP_VERSION, numVFSPaths);

    InitSurfaceParms();

    numLoadedShaderFiles = 0;
    numShaderInfo = 0;

    RegisterMiscModelClipShader();

    for (p = 0; p < numVFSPaths; p++)
    {
        int c;

        if (p >= MAX_VFS_PATHS) break;
        if (!vfsPaths[p][0]) continue;

        /*
        pk3dir support (Phase C): pk3dir entries are not independent roots.
        Each plain root scans: its own scripts/, then its pk3dirs' scripts/
        (pk3dir shaders beat pak shaders), then the root's PAK files.
        */
        if (VFS_IsPk3Dir(p)) continue;

        strcpy(current_vfs_path, vfsPaths[p]);

        _printf("Scanning VFS path %d: %s\n", p, vfsPaths[p]);

        // Loose files first
        start = numLoadedShaderFiles;
        if (!Q_ComposePath(searchPath, sizeof(searchPath), vfsPaths[p], "scripts/"))
            continue;
        Sys_ListFiles(searchPath, "*.shader", ShaderLooseCallback);
        if (numLoadedShaderFiles > start)
        {
            _printf("  %d loose shader files parsed from %s\n", numLoadedShaderFiles - start, vfsPaths[p]);
        }

        // Then this root's pk3dirs, still loose (their shaders must beat
        // the root's pak shaders)
        for (c = p + 1; c < numVFSPaths && VFS_ParentOf(c) == p; c++)
        {
            strcpy(current_vfs_path, vfsPaths[c]);

            _printf("  Scanning pk3dir %d: %s\n", c, vfsPaths[c]);

            start = numLoadedShaderFiles;
            if (Q_ComposePath(searchPath, sizeof(searchPath), vfsPaths[c], "scripts/"))
            {
                Sys_ListFiles(searchPath, "*.shader", ShaderLooseCallback);
                if (numLoadedShaderFiles > start)
                {
                    _printf("  %d loose shader files parsed from %s\n", numLoadedShaderFiles - start, vfsPaths[c]);
                }
            }
        }

        strcpy(current_vfs_path, vfsPaths[p]);

        // Then packed files
        start = numLoadedShaderFiles;
        _printf("Scanning PAK files in %s...\n", vfsPaths[p]);
        ScanPakFiles(vfsPaths[p], ShaderPakCallback);
        if (numLoadedShaderFiles > start)
        {
            _printf("  %d shader files parsed from PAKs in %s\n", numLoadedShaderFiles - start, vfsPaths[p]);
        }
        else
        {
            _printf("  No shader files found in PAKs in %s\n", vfsPaths[p]);
        }
    }

    _printf("--- Shader Scanning Complete ---\n");
    _printf("%5i total shader files parsed\n", numLoadedShaderFiles);
    _printf("%5i shaders found\n", numShaderInfo);
}
