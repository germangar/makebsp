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

// trisoupDef primitive: an OBJ-flavoured polygon mesh stored inside a map
// entity. Parsed into a container attached to the owning entity (like
// patches), then converted at model-load time into misc_model instances so
// IntegrateTriangleModels, collision generation and triangle-soup emission
// are reused unchanged.

#include "qbsp.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

//============================================================================
// Numeric helpers
//============================================================================

static qboolean TrisoupTryParseInt(const char *s, int *out)
{
    char *end = NULL;
    long v;

    if (!s || !s[0])
        return qfalse;
    errno = 0;
    v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX)
        return qfalse;
    *out = (int)v;
    return qtrue;
}

static int TrisoupRequireInt(const char *s, const char *what)
{
    int v;

    if (!TrisoupTryParseInt(s, &v))
        Error("trisoupDef: invalid integer '%s' for %s at line %i", s, what, scriptline);
    return v;
}

static qboolean TrisoupTryParseFloat(const char *s, float *out)
{
    char *end = NULL;
    double d;
    float f;

    if (!s || !s[0])
        return qfalse;
    errno = 0;
    d = strtod(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !isfinite(d))
        return qfalse;
    f = (float)d;
    if (!isfinite(f))
        return qfalse;
    *out = f;
    return qtrue;
}

static float TrisoupRequireFloat(const char *s, const char *what)
{
    float v;

    if (!TrisoupTryParseFloat(s, &v))
        Error("trisoupDef: invalid number '%s' for %s at line %i", s, what, scriptline);
    return v;
}

// Converts a 1-based positive OBJ index to zero-based; rejects signs, zero,
// non-digits and out-of-range values against the lists defined so far.
static int TrisoupRequireIndex(const char *s, const char *what, int limit)
{
    const char *p = s;
    long v = 0;

    if (!s || !s[0])
        Error("trisoupDef: empty index for %s at line %i", what, scriptline);
    for (; *p; p++)
    {
        int digit;
        if (*p < '0' || *p > '9')
            Error("trisoupDef: invalid index '%s' for %s at line %i", s, what, scriptline);
        digit = *p - '0';
        if (v > (INT_MAX - digit) / 10)
            Error("trisoupDef: index '%s' too large for %s at line %i", s, what, scriptline);
        v = v * 10 + digit;
    }
    if (v <= 0)
        Error("trisoupDef: non-positive index '%s' for %s at line %i", s, what, scriptline);
    if (v > limit)
        Error("trisoupDef: index %li out of range for %s at line %i (only %i defined)",
              v, what, scriptline, limit);
    return (int)v - 1;
}

//============================================================================
// Container management
//============================================================================

void FreeParseTrisoup(parseTrisoup_t *td)
{
    int i;

    if (!td)
        return;

    if (td->epairs)
        FreeEpairs(td->epairs);
    free(td->verts);
    free(td->uvs);
    free(td->normals);
    for (i = 0; i < td->numFaces; i++)
    {
        trisoupFace_t *f = &td->faces[i];
        free(f->v);
        free(f->vt);
        free(f->vn);
        free(f->reversed);
    }
    free(td->faces);
    free(td);
}

void FreeParseTrisoupList(parseTrisoup_t *list)
{
    while (list)
    {
        parseTrisoup_t *next = list->next;
        FreeParseTrisoup(list);
        list = next;
    }
}

void AdjustTrisoupDefsForOrigin(entity_t *ent)
{
    parseTrisoup_t *td;
    int i;

    for (td = ent->trisoups; td; td = td->next)
    {
        for (i = 0; i < td->numVerts; i++)
            VectorSubtract(td->verts[i], ent->origin, td->verts[i]);
    }
}

//============================================================================
// Extension entries (//@$& trisoup-face ...)
//============================================================================

typedef struct trisoupExtEntry_s
{
    int faceIndex; // 1-based as written
    qboolean hasDiagonal;
    int diagonal;
    qboolean hasUvMode;
    int uvMode;
    qboolean hasUvAxis;
    int uvAxis;
    qboolean hasUvScale;
    float uvScaleU, uvScaleV;
    qboolean hasReversed;
    unsigned char *reversed;
    int reversedLen;
} trisoupExtEntry_t;

static int TrisoupParseUVMode(const char *s, qboolean *known)
{
    *known = qtrue;
    if (!Q_stricmp(s, "unset")) return TRISOUP_UVMODE_UNSET;
    if (!Q_stricmp(s, "planar_face")) return TRISOUP_UVMODE_PLANAR_FACE;
    if (!Q_stricmp(s, "planar_axis")) return TRISOUP_UVMODE_PLANAR_AXIS;
    if (!Q_stricmp(s, "atlas")) return TRISOUP_UVMODE_ATLAS;
    if (!Q_stricmp(s, "custom")) return TRISOUP_UVMODE_CUSTOM;
    *known = qfalse;
    return TRISOUP_UVMODE_UNSET;
}

static void TrisoupApplyExtensions(parseTrisoup_t *td, trisoupExtEntry_t *entries, int numEntries)
{
    int i;

    for (i = 0; i < numEntries; i++)
    {
        trisoupExtEntry_t *e = &entries[i];
        trisoupFace_t *face;
        int triCount;

        if (e->faceIndex < 1 || e->faceIndex > td->numFaces)
        {
            _printf("WARNING: trisoupDef: extension references out-of-range face %i; ignored\n",
                    e->faceIndex);
            continue;
        }
        face = &td->faces[e->faceIndex - 1];

        if (e->hasDiagonal && face->numCorners == 4)
            face->diagonal = e->diagonal;

        if (e->hasUvMode)
            face->uvMode = e->uvMode;

        if (e->hasUvAxis && face->uvMode == TRISOUP_UVMODE_PLANAR_AXIS)
            face->uvAxis = e->uvAxis;

        if (e->hasUvScale)
        {
            face->uvScaleU = e->uvScaleU;
            face->uvScaleV = e->uvScaleV;
        }

        if (e->hasReversed)
        {
            triCount = face->numCorners - 2;
            if (e->reversedLen != triCount)
            {
                _printf("WARNING: trisoupDef: face %i reversed mask has %i bits, expected %i; ignored\n",
                        e->faceIndex, e->reversedLen, triCount);
            }
            else
            {
                free(face->reversed);
                face->reversed = malloc((size_t)triCount);
                if (!face->reversed)
                    Error("trisoupDef: out of memory");
                memcpy(face->reversed, e->reversed, (size_t)triCount);
                face->numReversed = triCount;
            }
        }

        if (face->uvMode != TRISOUP_UVMODE_PLANAR_AXIS)
            face->uvAxis = 0;
    }
}

//============================================================================
// Parser
//============================================================================

static void TrisoupDrainLine(void)
{
    while (TokenAvailable())
        GetToken(qfalse);
}

static void TrisoupReadFloatRecord(float *out, int count, const char *record)
{
    int i;

    for (i = 0; i < count; i++)
    {
        if (!GetToken(qfalse))
            Error("trisoupDef: unexpected EOF in '%s' record", record);
        out[i] = TrisoupRequireFloat(token, record);
    }
    if (TokenAvailable())
        Error("trisoupDef: extra token on '%s' line at line %i", record, scriptline);
}

static void TrisoupParseFaceLine(parseTrisoup_t *td)
{
    trisoupFace_t *face;
    int ncorners = 0;
    int cap = 0;
    int *vs = NULL, *vts = NULL, *vns = NULL;
    qboolean hasVtFirst = qfalse, hasVnFirst = qfalse;
    int i, j;

    while (TokenAvailable())
    {
        char buf[MAXTOKEN];
        char *p1, *p2, *p3;
        char *slash;
        int parts = 1;
        qboolean hasVt = qfalse, hasVn = qfalse;
        int vi, vti = -1, vni = -1;

        GetToken(qfalse);
        if (strlen(token) >= sizeof(buf))
            Error("trisoupDef: face corner token too long at line %i", scriptline);
        strcpy(buf, token);

        p1 = buf;
        p2 = NULL;
        p3 = NULL;
        slash = strchr(buf, '/');
        if (slash)
        {
            *slash = '\0';
            p2 = slash + 1;
            slash = strchr(p2, '/');
            if (slash)
            {
                *slash = '\0';
                p3 = slash + 1;
                parts = 3;
            }
            else
            {
                parts = 2;
            }
        }
        if (p3 && strchr(p3, '/'))
            Error("trisoupDef: malformed face corner '%s' at line %i", token, scriptline);
        if (!p1[0])
            Error("trisoupDef: malformed face corner '%s' at line %i", token, scriptline);

        if (parts == 2)
        {
            if (!p2[0])
                Error("trisoupDef: malformed face corner '%s' at line %i", token, scriptline);
            hasVt = qtrue;
        }
        else if (parts == 3)
        {
            if (!p3[0])
                Error("trisoupDef: malformed face corner '%s' at line %i", token, scriptline);
            if (p2[0])
                hasVt = qtrue;
            hasVn = qtrue;
        }

        if (ncorners > 0 && (hasVt != hasVtFirst || hasVn != hasVnFirst))
            Error("trisoupDef: inconsistent corner reference pattern at line %i", scriptline);
        hasVtFirst = hasVt;
        hasVnFirst = hasVn;

        vi = TrisoupRequireIndex(p1, "vertex", td->numVerts);
        if (hasVt)
            vti = TrisoupRequireIndex(p2, "uv", td->numUVs);
        if (hasVn)
            vni = TrisoupRequireIndex(p3, "normal", td->numNormals);

        if (ncorners == cap)
        {
            cap = cap ? cap * 2 : 8;
            vs = realloc(vs, (size_t)cap * sizeof(int));
            vts = realloc(vts, (size_t)cap * sizeof(int));
            vns = realloc(vns, (size_t)cap * sizeof(int));
            if (!vs || !vts || !vns)
                Error("trisoupDef: out of memory");
        }
        vs[ncorners] = vi;
        vts[ncorners] = vti;
        vns[ncorners] = vni;
        ncorners++;
    }

    if (ncorners < 3)
        Error("trisoupDef: face with fewer than 3 corners at line %i", scriptline);

    for (i = 0; i < ncorners; i++)
    {
        for (j = i + 1; j < ncorners; j++)
        {
            if (vs[i] == vs[j])
                Error("trisoupDef: face repeats vertex index %i at line %i", vs[i] + 1, scriptline);
        }
    }

    td->faces = realloc(td->faces, (size_t)(td->numFaces + 1) * sizeof(*td->faces));
    if (!td->faces)
        Error("trisoupDef: out of memory");
    face = &td->faces[td->numFaces++];
    memset(face, 0, sizeof(*face));
    face->numCorners = ncorners;
    face->v = vs;
    face->vt = hasVtFirst ? vts : NULL;
    face->vn = hasVnFirst ? vns : NULL;
    if (!face->vt)
        free(vts);
    if (!face->vn)
        free(vns);
    face->uvMode = TRISOUP_UVMODE_UNSET;
    face->uvScaleU = 1.0f;
    face->uvScaleV = 1.0f;
}

static void TrisoupParseExtensionLine(trisoupExtEntry_t **entries, int *numEntries, int *cap)
{
    trisoupExtEntry_t entry;
    int faceIndex;

    memset(&entry, 0, sizeof(entry));
    entry.uvScaleU = 1.0f;
    entry.uvScaleV = 1.0f;

    if (!TokenAvailable())
    {
        _printf("WARNING: trisoupDef: trisoup-face line missing face index at line %i; ignored\n",
                scriptline);
        return;
    }
    GetToken(qfalse);
    if (!TrisoupTryParseInt(token, &faceIndex))
    {
        _printf("WARNING: trisoupDef: malformed trisoup-face index '%s' at line %i; ignored\n",
                token, scriptline);
        TrisoupDrainLine();
        return;
    }
    entry.faceIndex = faceIndex;

    while (TokenAvailable())
    {
        char buf[MAXTOKEN];
        char *eq;
        char *key, *val;

        GetToken(qfalse);
        if (strlen(token) >= sizeof(buf))
        {
            _printf("WARNING: trisoupDef: trisoup-face extension token too long at line %i; ignored\n",
                    scriptline);
            continue;
        }
        strcpy(buf, token);
        eq = strchr(buf, '=');
        if (!eq || eq == buf)
        {
            _printf("WARNING: trisoupDef: malformed trisoup-face token '%s' at line %i; ignored\n",
                    token, scriptline);
            continue;
        }
        *eq = '\0';
        key = buf;
        val = eq + 1;

        if (!Q_stricmp(key, "diagonal"))
        {
            int d;
            if (TrisoupTryParseInt(val, &d) && (d == 0 || d == 1))
            {
                entry.hasDiagonal = qtrue;
                entry.diagonal = d;
            }
            else
            {
                _printf("WARNING: trisoupDef: invalid diagonal value '%s' at line %i; ignored\n",
                        val, scriptline);
            }
        }
        else if (!Q_stricmp(key, "uv_mode"))
        {
            qboolean known;
            int mode = TrisoupParseUVMode(val, &known);
            if (!known)
                _printf("WARNING: trisoupDef: unknown uv_mode '%s' at line %i; using unset\n",
                        val, scriptline);
            entry.hasUvMode = qtrue;
            entry.uvMode = mode;
        }
        else if (!Q_stricmp(key, "uv_axis"))
        {
            int axis;
            if (!TrisoupTryParseInt(val, &axis))
            {
                _printf("WARNING: trisoupDef: invalid uv_axis value '%s' at line %i; using 0\n",
                        val, scriptline);
                axis = 0;
            }
            else if (axis < 0 || axis > 2)
            {
                _printf("WARNING: trisoupDef: uv_axis %i out of range at line %i; using 0\n",
                        axis, scriptline);
                axis = 0;
            }
            entry.hasUvAxis = qtrue;
            entry.uvAxis = axis;
        }
        else if (!Q_stricmp(key, "uv_scale"))
        {
            char *comma;
            float su, sv;

            comma = strchr(val, ',');
            if (!comma || comma == val || !comma[1] || strchr(comma + 1, ','))
            {
                _printf("WARNING: trisoupDef: malformed uv_scale '%s' at line %i; ignored\n",
                        val, scriptline);
            }
            else
            {
                char uBuf[64], vBuf[64];
                size_t ulen = (size_t)(comma - val);
                if (ulen >= sizeof(uBuf))
                    ulen = sizeof(uBuf) - 1;
                memcpy(uBuf, val, ulen);
                uBuf[ulen] = '\0';
                strncpy(vBuf, comma + 1, sizeof(vBuf) - 1);
                vBuf[sizeof(vBuf) - 1] = '\0';
                if (!TrisoupTryParseFloat(uBuf, &su) || !TrisoupTryParseFloat(vBuf, &sv))
                {
                    _printf("WARNING: trisoupDef: malformed uv_scale '%s' at line %i; ignored\n",
                            val, scriptline);
                }
                else
                {
                    if (!(su > 0.0f) || !(sv > 0.0f))
                    {
                        _printf("WARNING: trisoupDef: non-positive uv_scale '%s' at line %i; using 1,1\n",
                                val, scriptline);
                        su = 1.0f;
                        sv = 1.0f;
                    }
                    entry.hasUvScale = qtrue;
                    entry.uvScaleU = su;
                    entry.uvScaleV = sv;
                }
            }
        }
        else if (!Q_stricmp(key, "reversed"))
        {
            const char *p = val;
            unsigned char *bits = NULL;
            int len = 0;
            qboolean malformed = qfalse;

            while (1)
            {
                if (*p != '0' && *p != '1')
                {
                    malformed = qtrue;
                    break;
                }
                bits = realloc(bits, (size_t)(len + 1));
                if (!bits)
                    Error("trisoupDef: out of memory");
                bits[len++] = (unsigned char)(*p - '0');
                p++;
                if (!*p)
                    break;
                if (*p != ',')
                {
                    malformed = qtrue;
                    break;
                }
                p++;
                if (!*p)
                {
                    malformed = qtrue;
                    break;
                }
            }

            if (malformed || len == 0)
            {
                _printf("WARNING: trisoupDef: malformed reversed mask '%s' at line %i; ignored\n",
                        val, scriptline);
                free(bits);
            }
            else
            {
                free(entry.reversed);
                entry.reversed = bits;
                entry.reversedLen = len;
                entry.hasReversed = qtrue;
            }
        }
        else
        {
            // Unknown key=value tokens are ignored for forward compatibility.
        }
    }

    if (*numEntries == *cap)
    {
        *cap = *cap ? *cap * 2 : 8;
        *entries = realloc(*entries, (size_t)(*cap) * sizeof(**entries));
        if (!*entries)
            Error("trisoupDef: out of memory");
    }
    (*entries)[(*numEntries)++] = entry;
}

void ParseTrisoupDef(void)
{
    parseTrisoup_t *td;
    char shaderPath[MAX_QPATH + 16];
    qboolean sawO = qfalse;
    qboolean sawVersion = qfalse;
    trisoupExtEntry_t *extEntries = NULL;
    int numExtEntries = 0;
    int extCap = 0;
    int i;

    MatchToken("{");

    td = calloc(1, sizeof(*td));
    if (!td)
        Error("trisoupDef: out of memory");

    // Header: <shader> <contents> <surfaceFlags> <collisionType>
    if (!GetToken(qtrue))
        Error("trisoupDef: unexpected EOF reading header");
    if (strlen(token) >= sizeof(td->texture))
        Error("trisoupDef: shader name too long at line %i", scriptline);
    strcpy(td->texture, token);

    if (numMapIndexedShaders == game->maxMapBrushSides)
        Error("MAX_MAP_BRUSHSIDES (%d)", game->maxMapBrushSides);
    strcpy(mapIndexedShaders[numMapIndexedShaders], td->texture);
    numMapIndexedShaders++;

    /* Resolve the header shader token. Legacy tokens are texture names
       relative to textures/, but shaders may also live anywhere in the
       game directory (e.g. model shaders such as
       models/mapmodels/container-crate/skin). Use the token verbatim when
       it already carries the textures/ prefix or when a shader exists at
       that game path (script definition or loose image, via ShaderExists);
       otherwise prepend textures/. Mirrors the editor's
       TriSoup_resolveShaderToken in radiant/trisoup.cpp. */
    if (!Q_strncasecmp(td->texture, "textures/", 9) || ShaderExists(td->texture))
    {
        if (strlen(td->texture) >= sizeof(shaderPath))
            Error("trisoupDef: shader name is too long: %s", td->texture);
        strcpy(shaderPath, td->texture);
    }
    else if (!Q_ComposePath(shaderPath, sizeof(shaderPath), "textures", td->texture))
        Error("trisoupDef: shader name is too long: %s", td->texture);
    td->shaderInfo = ShaderInfoForShader(shaderPath);

    if (!GetToken(qfalse))
        Error("trisoupDef: unexpected EOF reading header");
    td->contents = TrisoupRequireInt(token, "contents");
    if (!GetToken(qfalse))
        Error("trisoupDef: unexpected EOF reading header");
    td->surfaceFlags = TrisoupRequireInt(token, "surfaceFlags");
    if (!GetToken(qfalse))
        Error("trisoupDef: unexpected EOF reading header");
    td->collisionType = TrisoupRequireInt(token, "collisionType");
    if (td->collisionType < 0 || td->collisionType > MC_WRAPDETAIL)
    {
        _printf("WARNING: trisoupDef: collisionType %i out of range at line %i; using Extrude (4)\n",
                td->collisionType, scriptline);
        td->collisionType = MC_EXTRUDE;
    }

    // From here on, //@$& cheat-comment lines are returned as tokens so the
    // version line and extension block can be parsed.
    SetScriptSpecialComments(qtrue);

    if (TokenAvailable())
        Error("trisoupDef: extra token on header line at line %i", scriptline);

    // Body
    while (1)
    {
        if (!GetToken(qtrue))
            Error("trisoupDef: unexpected EOF");
        if (!strcmp(token, "}"))
            break;

        if (token[0] == '#')
        {
            TrisoupDrainLine();
            continue;
        }

        if (!strcmp(token, "trisoupDef"))
        {
            int version;
            if (sawVersion)
                Error("trisoupDef: duplicate version line at line %i", scriptline);
            if (!TokenAvailable())
                Error("trisoupDef: missing version number at line %i", scriptline);
            GetToken(qfalse);
            version = TrisoupRequireInt(token, "version");
            if (version != 1)
                Error("trisoupDef: unsupported version %i at line %i", version, scriptline);
            if (TokenAvailable())
                Error("trisoupDef: extra token on version line at line %i", scriptline);
            sawVersion = qtrue;
            continue;
        }

        if (!strcmp(token, "trisoup-face"))
        {
            TrisoupParseExtensionLine(&extEntries, &numExtEntries, &extCap);
            continue;
        }

        if (!strcmp(token, "o"))
        {
            if (sawO)
                Error("trisoupDef: second mesh object 'o' is not supported in version 1 at line %i", scriptline);
            sawO = qtrue;
            if (!TokenAvailable())
                Error("trisoupDef: 'o' missing name at line %i", scriptline);
            GetToken(qfalse);
            TrisoupDrainLine();
            continue;
        }

        if (!strcmp(token, "usemtl"))
        {
            if (!TokenAvailable())
                Error("trisoupDef: 'usemtl' missing shader at line %i", scriptline);
            GetToken(qfalse);
            TrisoupDrainLine();
            continue;
        }

        if (!strcmp(token, "v"))
        {
            float rec[3];
            TrisoupReadFloatRecord(rec, 3, "v");
            td->verts = realloc(td->verts, (size_t)(td->numVerts + 1) * sizeof(*td->verts));
            if (!td->verts)
                Error("trisoupDef: out of memory");
            td->verts[td->numVerts][0] = rec[0];
            td->verts[td->numVerts][1] = rec[1];
            td->verts[td->numVerts][2] = rec[2];
            td->numVerts++;
            continue;
        }

        if (!strcmp(token, "vt"))
        {
            float rec[2];
            TrisoupReadFloatRecord(rec, 2, "vt");
            td->uvs = realloc(td->uvs, (size_t)(td->numUVs + 1) * sizeof(*td->uvs));
            if (!td->uvs)
                Error("trisoupDef: out of memory");
            td->uvs[td->numUVs][0] = rec[0];
            td->uvs[td->numUVs][1] = rec[1];
            td->numUVs++;
            continue;
        }

        if (!strcmp(token, "vn"))
        {
            float rec[3];
            double len;
            TrisoupReadFloatRecord(rec, 3, "vn");
            len = sqrt((double)rec[0] * rec[0] + (double)rec[1] * rec[1] + (double)rec[2] * rec[2]);
            if (!(len > 0.0) || !isfinite(len))
                Error("trisoupDef: zero or invalid normal vector at line %i", scriptline);
            rec[0] = (float)(rec[0] / len);
            rec[1] = (float)(rec[1] / len);
            rec[2] = (float)(rec[2] / len);
            if (!isfinite(rec[0]) || !isfinite(rec[1]) || !isfinite(rec[2]))
                Error("trisoupDef: invalid normal vector at line %i", scriptline);
            td->normals = realloc(td->normals, (size_t)(td->numNormals + 1) * sizeof(*td->normals));
            if (!td->normals)
                Error("trisoupDef: out of memory");
            td->normals[td->numNormals][0] = rec[0];
            td->normals[td->numNormals][1] = rec[1];
            td->normals[td->numNormals][2] = rec[2];
            td->numNormals++;
            continue;
        }

        if (!strcmp(token, "f"))
        {
            TrisoupParseFaceLine(td);
            continue;
        }

        // Unknown statement: skipped line-wise (single-line forward compat).
        TrisoupDrainLine();
    }

    SetScriptSpecialComments(qfalse);
    MatchToken("}"); // outer primitive wrapper close

    TrisoupApplyExtensions(td, extEntries, numExtEntries);
    for (i = 0; i < numExtEntries; i++)
        free(extEntries[i].reversed);
    free(extEntries);

    td->next = mapent->trisoups;
    mapent->trisoups = td;
}

//============================================================================
// Conversion to miscModelMesh_t
//============================================================================

typedef struct trisoupOutVert_s
{
    float x, y, z;
    float nx, ny, nz;
    float u, v;
    int next; // next variant of the same source vertex
} trisoupOutVert_t;

/*
====================
TrisoupBuildMesh

Tessellates the container faces and fills a miscModelMesh_t. Corner vertices
are split (expanded) only when a source vertex is used with differing
per-corner attributes. Returns qfalse when no usable triangles remain.
====================
*/
static qboolean TrisoupBuildMesh(parseTrisoup_t *td, miscModelMesh_t *mm)
{
    int totalTris = 0;
    int totalCorners = 0;
    int *vHead;
    trisoupOutVert_t *out;
    int outCount = 0;
    int *triIdx;
    int idxCount = 0;
    qboolean allUVs = qtrue;
    int fi, t, k;

    if (td->numFaces <= 0 || td->numVerts <= 0)
        return qfalse;

    for (fi = 0; fi < td->numFaces; fi++)
    {
        trisoupFace_t *face = &td->faces[fi];
        if (!face->vt)
            allUVs = qfalse;
        totalTris += face->numCorners - 2;
    }
    if (totalTris <= 0)
        return qfalse;

    totalCorners = totalTris * 3;
    vHead = malloc((size_t)td->numVerts * sizeof(int));
    out = malloc((size_t)totalCorners * sizeof(*out));
    triIdx = malloc((size_t)totalCorners * sizeof(int));
    if (!vHead || !out || !triIdx)
        Error("trisoupDef: out of memory");
    for (fi = 0; fi < td->numVerts; fi++)
        vHead[fi] = -1;

    for (fi = 0; fi < td->numFaces; fi++)
    {
        trisoupFace_t *face = &td->faces[fi];
        int n = face->numCorners;
        int triCount = n - 2;

        for (t = 0; t < triCount; t++)
        {
            int ca, cb, cc;
            int corners[3];
            vec3_t pa, pb, pc, e1, e2, cross;
            float crossLen;
            float flatN[3];

            if (n == 4)
            {
                if (face->diagonal == 1)
                {
                    if (t == 0) { ca = 1; cb = 2; cc = 3; }
                    else        { ca = 1; cb = 3; cc = 0; }
                }
                else
                {
                    if (t == 0) { ca = 0; cb = 1; cc = 2; }
                    else        { ca = 0; cb = 2; cc = 3; }
                }
            }
            else
            {
                ca = 0;
                cb = t + 1;
                cc = t + 2;
            }

            if (face->reversed && t < face->numReversed && face->reversed[t])
            {
                int tmp = cb;
                cb = cc;
                cc = tmp;
            }

            VectorCopy(td->verts[face->v[ca]], pa);
            VectorCopy(td->verts[face->v[cb]], pb);
            VectorCopy(td->verts[face->v[cc]], pc);

            // Front/render normal convention: (P[c]-P[a]) x (P[b]-P[a]).
            VectorSubtract(pc, pa, e1);
            VectorSubtract(pb, pa, e2);
            CrossProduct(e1, e2, cross);
            crossLen = VectorLength(cross);

            // Zero-area triangles are skipped (valid in the file, but they
            // carry no surface and only disturb UV packing).
            if (!(crossLen > 1e-12f) || !isfinite(crossLen))
                continue;

            flatN[0] = cross[0] / crossLen;
            flatN[1] = cross[1] / crossLen;
            flatN[2] = cross[2] / crossLen;

            corners[0] = ca;
            corners[1] = cb;
            corners[2] = cc;

            for (k = 0; k < 3; k++)
            {
                int corner = corners[k];
                int srcV = face->v[corner];
                float u = 0.0f, v = 0.0f;
                float nx, ny, nz;
                int found = -1;
                int o;

                if (face->vt)
                {
                    u = td->uvs[face->vt[corner]][0];
                    v = td->uvs[face->vt[corner]][1];
                }
                if (face->vn)
                {
                    nx = td->normals[face->vn[corner]][0];
                    ny = td->normals[face->vn[corner]][1];
                    nz = td->normals[face->vn[corner]][2];
                }
                else
                {
                    nx = flatN[0];
                    ny = flatN[1];
                    nz = flatN[2];
                }

                for (o = vHead[srcV]; o >= 0; o = out[o].next)
                {
                    if (out[o].u == u && out[o].v == v &&
                        out[o].nx == nx && out[o].ny == ny && out[o].nz == nz)
                    {
                        found = o;
                        break;
                    }
                }
                if (found < 0)
                {
                    found = outCount++;
                    out[found].x = td->verts[srcV][0];
                    out[found].y = td->verts[srcV][1];
                    out[found].z = td->verts[srcV][2];
                    out[found].nx = nx;
                    out[found].ny = ny;
                    out[found].nz = nz;
                    out[found].u = u;
                    out[found].v = v;
                    out[found].next = vHead[srcV];
                    vHead[srcV] = found;
                }
                triIdx[idxCount++] = found;
            }
        }
    }

    free(vHead);

    if (idxCount == 0 || outCount == 0)
    {
        free(out);
        free(triIdx);
        return qfalse;
    }

    mm->numVerts = outCount;
    mm->numIndices = idxCount;
    mm->positions = malloc((size_t)outCount * 3 * sizeof(float));
    mm->normals = malloc((size_t)outCount * 3 * sizeof(float));
    mm->st = malloc((size_t)outCount * 2 * sizeof(float));
    mm->colors = malloc((size_t)outCount * 4 * sizeof(byte));
    mm->indices = malloc((size_t)idxCount * sizeof(int));
    if (!mm->positions || !mm->normals || !mm->st || !mm->colors || !mm->indices)
        Error("trisoupDef: out of memory");

    ClearBounds(mm->mins, mm->maxs);
    for (fi = 0; fi < outCount; fi++)
    {
        vec3_t p;
        p[0] = out[fi].x;
        p[1] = out[fi].y;
        p[2] = out[fi].z;
        mm->positions[fi * 3 + 0] = out[fi].x;
        mm->positions[fi * 3 + 1] = out[fi].y;
        mm->positions[fi * 3 + 2] = out[fi].z;
        mm->normals[fi * 3 + 0] = out[fi].nx;
        mm->normals[fi * 3 + 1] = out[fi].ny;
        mm->normals[fi * 3 + 2] = out[fi].nz;
        mm->st[fi * 2 + 0] = out[fi].u;
        mm->st[fi * 2 + 1] = out[fi].v;
        mm->colors[fi * 4 + 0] = 255;
        mm->colors[fi * 4 + 1] = 255;
        mm->colors[fi * 4 + 2] = 255;
        mm->colors[fi * 4 + 3] = 255;
        AddPointToBounds(p, mm->mins, mm->maxs);
    }
    memcpy(mm->indices, triIdx, (size_t)idxCount * sizeof(int));

    free(out);
    free(triIdx);

    mm->wasCut = qfalse;
    mm->hasOriginalUVs = allUVs;
    mm->uvChannel = 0;
    mm->flipWinding = qfalse;
    return qtrue;
}

static qboolean TrisoupParseCollisionTypeAlias(const char *s, modelCategory_t *out)
{
    if (!Q_stricmp(s, "object")) { *out = MC_OBJECT; return qtrue; }
    if (!Q_stricmp(s, "wrap")) { *out = MC_WRAP; return qtrue; }
    if (!Q_stricmp(s, "extrude")) { *out = MC_EXTRUDE; return qtrue; }
    if (!Q_stricmp(s, "objectdetail")) { *out = MC_OBJECTDETAIL; return qtrue; }
    if (!Q_stricmp(s, "wrapdetail")) { *out = MC_WRAPDETAIL; return qtrue; }
    if (!Q_stricmp(s, "terrain")) { *out = MC_TERRAIN; return qtrue; }
    if (!Q_stricmp(s, "none") || !Q_stricmp(s, "nosolid") ||
        !Q_stricmp(s, "nonsolid") || !Q_stricmp(s, "0"))
    {
        *out = MC_NONE;
        return qtrue;
    }
    return qfalse;
}

/*
====================
LoadTrisoupDefModels

Converts every trisoupDef container owned by eparent into a misc_model
instance (one mesh per def). Runs after func_trim/decimation so those stages
receive only actual misc_models.
====================
*/
void LoadTrisoupDefModels(entity_t *eparent, int *outEndInst)
{
    parseTrisoup_t *td, *next;

    for (td = eparent->trisoups; td; td = next)
    {
        miscModelMesh_t *mm;
        modelInstance_t *inst;
        const char *entScaleStr;
        const char *colTypeStr;

        next = td->next;

        mm = calloc(1, sizeof(*mm));
        if (!mm)
            Error("trisoupDef: out of memory");
        mm->si = td->shaderInfo;
        snprintf(mm->shaderName, sizeof(mm->shaderName), "%s",
                 td->shaderInfo ? td->shaderInfo->shader : td->texture);

        if (!TrisoupBuildMesh(td, mm))
        {
            free(mm);
            FreeParseTrisoup(td);
            continue;
        }

        if (numModelInstances >= MAX_MODEL_INSTANCES)
            Error("MAX_MODEL_INSTANCES reached");

        inst = &modelInstances[numModelInstances++];
        snprintf(inst->modelName, sizeof(inst->modelName), "trisoupDef_%d",
                 numModelInstances - 1);
        inst->creator = eparent;
        inst->epairs = td->epairs;
        td->epairs = NULL; // transferred to the instance
        inst->fromWorldspawn = (td->entitynum == 0);

        inst->lightmapScale = 1.0f;
        entScaleStr = ValueForEpair(inst->epairs, "lightmapscale");
        if (entScaleStr[0])
        {
            float s = atof(entScaleStr);
            if (s > 0)
            {
                if (s < 0.01f) s = 0.01f;
                if (s > 16.0f) s = 16.0f;
                inst->lightmapScale = s;
            }
        }

        // Header collisionType is always an explicit override; entity-level
        // nosolid/nonsolid or collisiontype keys override it like misc_model.
        inst->has_collision_type_override = qtrue;
        inst->collision_type_override = (modelCategory_t)td->collisionType;
        if (BoolForEpair(inst->epairs, "nosolid") || BoolForEpair(inst->epairs, "nonsolid"))
        {
            inst->collision_type_override = MC_NONE;
        }
        else
        {
            modelCategory_t cat;
            colTypeStr = ValueForEpair(inst->epairs, "collisiontype");
            if (colTypeStr[0])
            {
                if (TrisoupParseCollisionTypeAlias(colTypeStr, &cat))
                    inst->collision_type_override = cat;
                else
                    _printf("WARNING: trisoupDef: unknown collisiontype '%s'; using header type\n",
                            colTypeStr);
            }
        }

        inst->maxtriangles = 0; // authored trisoups are never decimated
        inst->triangle_density = 0.0f;
        VectorClear(inst->dominantNormal);
        inst->hasDominantNormal = qfalse;
        inst->numMeshes = 1;
        inst->meshes[0] = mm;
        inst->numDrawSurfs = 0;
        inst->drawSurfs = malloc(sizeof(mapDrawSurface_t *) * 1024);
        if (!inst->drawSurfs)
            Error("Failed to allocate drawSurfs array");
        inst->num_collision_meshes = 0;

        FreeParseTrisoup(td);
    }

    eparent->trisoups = NULL;
    *outEndInst = numModelInstances;
}
