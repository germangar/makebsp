/*
===========================================================================
Prefab import (misc_prefab expansion)

Expands host misc_prefab entities into ordinary map entities/brushes/patches
right after the host .map has been parsed, before any normal processing.
===========================================================================
*/
#include "qbsp.h"
#include "map_export.h"
#include <setjmp.h>

// True only while a prefab source is being parsed. Checked by map.c's
// ParseMapEntity so terrainDef never runs the normal terrain build inside a
// prefab source (func_terrain is not allowed in prefabs).
qboolean prefabParseActive = qfalse;

// Current source path (for diagnostics from parser helpers).
static char prefabCurrentSource[1024];

// Per-compile namespace counter (deterministic).
static int prefabNamespaceCounter;

typedef struct
{
    float r[3][3]; // local -> world rotation
    vec3_t origin;
    float scale;
} prefabTransform_t;

typedef struct
{
    char **items;
    int count;
    int cap;
} prefabStringList_t;

//============================================================================
// Small helpers
//============================================================================

static void PrefabListAddUnique(prefabStringList_t *list, const char *s)
{
    int i;

    if (!s || !s[0])
        return;
    for (i = 0; i < list->count; i++)
    {
        if (!strcmp(list->items[i], s))
            return;
    }
    if (list->count == list->cap)
    {
        list->cap = list->cap ? list->cap * 2 : 16;
        list->items = realloc(list->items, list->cap * sizeof(*list->items));
    }
    list->items[list->count++] = copystring(s);
}

static qboolean PrefabListContains(const prefabStringList_t *list, const char *s)
{
    int i;

    for (i = 0; i < list->count; i++)
    {
        if (!strcmp(list->items[i], s))
            return qtrue;
    }
    return qfalse;
}

static void PrefabListFree(prefabStringList_t *list)
{
    int i;

    for (i = 0; i < list->count; i++)
        free(list->items[i]);
    free(list->items);
    list->items = NULL;
    list->count = list->cap = 0;
}

static void PrefabFormatVector(char *buf, int size, const vec3_t v)
{
    snprintf(buf, size, "%.9g %.9g %.9g", v[0], v[1], v[2]);
}

// Rotate vector by a local->world rotation matrix.
static void PrefabRotateVector(const float r[3][3], const vec3_t in, vec3_t out)
{
    vec3_t v;
    int i;

    for (i = 0; i < 3; i++)
        v[i] = r[i][0] * in[0] + r[i][1] * in[1] + r[i][2] * in[2];
    VectorCopy(v, out);
}

//============================================================================
// Angles <-> local->world rotation matrix
//
// makebsp's misc_model AnglesToMatrix() builds rows that are the local axes in
// world space (world = origin + A^T * local). We keep that exact convention:
// L = A^T maps local vectors to world.
//============================================================================

static void PrefabAnglesToMatrix(const vec3_t angles, float a[3][3])
{
    float angle, sr, cr, sp, cp, sy, cy;

    angle = DEG2RAD(angles[1]); // Yaw
    sy = sin(angle);
    cy = cos(angle);
    angle = DEG2RAD(angles[0]); // Pitch
    sp = sin(angle);
    cp = cos(angle);
    angle = DEG2RAD(angles[2]); // Roll
    sr = sin(angle);
    cr = cos(angle);

    a[0][0] = cp * cy;
    a[0][1] = cp * sy;
    a[0][2] = -sp;

    a[1][0] = sr * sp * cy + cr * -sy;
    a[1][1] = sr * sp * sy + cr * cy;
    a[1][2] = sr * cp;

    a[2][0] = cr * sp * cy + -sr * -sy;
    a[2][1] = cr * sp * sy + -sr * cy;
    a[2][2] = cr * cp;
}

static void PrefabAnglesToWorldMatrix(const vec3_t angles, float l[3][3])
{
    float a[3][3];
    int r, c;

    PrefabAnglesToMatrix(angles, a);
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++)
            l[r][c] = a[c][r];
}

static void PrefabMatMul(const float a[3][3], const float b[3][3], float out[3][3])
{
    float tmp[3][3];
    int r, c, k;

    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++)
        {
            float sum = 0.0f;
            for (k = 0; k < 3; k++)
                sum += a[r][k] * b[k][c];
            tmp[r][c] = sum;
        }
    memcpy(out, tmp, sizeof(tmp));
}

static qboolean PrefabMatrixIsIdentity(const float m[3][3])
{
    int r, c;

    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++)
        {
            float expected = (r == c) ? 1.0f : 0.0f;
            if (fabsf(m[r][c] - expected) > 1e-6f)
                return qfalse;
        }
    return qtrue;
}

static void PrefabWorldMatrixToAngles(const float l[3][3], vec3_t angles)
{
    float fx = l[0][0], fy = l[1][0], fz = l[2][0];
    float sp = -fz;
    float cp;

    if (sp > 1.0f)
        sp = 1.0f;
    else if (sp < -1.0f)
        sp = -1.0f;
    cp = sqrtf(1.0f - sp * sp);

    if (cp > 1e-6f)
    {
        angles[0] = atan2f(sp, cp) * (180.0f / Q_PI);
        angles[1] = atan2f(fy, fx) * (180.0f / Q_PI);
        angles[2] = atan2f(l[2][1], l[2][2]) * (180.0f / Q_PI);
    }
    else
    {
        // Gimbal lock: choose roll = 0.
        angles[0] = (sp >= 0.0f) ? 90.0f : -90.0f;
        angles[1] = atan2f(-l[0][1], l[1][1]) * (180.0f / Q_PI);
        angles[2] = 0.0f;
    }
}

//============================================================================
// Transform construction from a misc_prefab entity
//============================================================================

static void PrefabBuildOuterTransform(const entity_t *ent, prefabTransform_t *t)
{
    vec3_t angles;
    float s;
    const char *scaleStr;
    const char *vecStr;
    const char *anglesStr;

    VectorClear(t->origin);
    GetVectorForKey(ent, "origin", t->origin);

    VectorClear(angles);
    anglesStr = ValueForKey(ent, "angles");
    if (anglesStr[0])
    {
        GetVectorForKey(ent, "angles", angles);
    }
    else if (ValueForKey(ent, "angle")[0])
    {
        angles[1] = FloatForKey(ent, "angle");
    }
    PrefabAnglesToWorldMatrix(angles, t->r);

    s = 1.0f;
    scaleStr = ValueForKey(ent, "modelscale");
    if (scaleStr[0])
    {
        float val = (float)atof(scaleStr);
        if (!(val > 0.0f))
        {
            _printf("WARNING: misc_prefab has invalid modelscale '%s'; using 1\n", scaleStr);
            val = 1.0f;
        }
        s = val;
    }
    vecStr = ValueForKey(ent, "modelscale_vec");
    if (vecStr[0] && strcmp(vecStr, "0 0 0"))
    {
        _printf("WARNING: misc_prefab modelscale_vec is not supported; ignoring\n");
    }
    t->scale = s;
}

//============================================================================
// Source loading
//============================================================================

static qboolean PrefabHasMapExtension(const char *path)
{
    const char *dot = NULL;
    const char *p;

    for (p = path; *p; p++)
    {
        if (*p == '.' && (p[1] != '\0' && p[1] != '/' && p[1] != '\\'))
            dot = p;
        else if (*p == '/' || *p == '\\')
            dot = NULL;
    }
    return (dot && !Q_stricmp(dot, ".map"));
}

static qboolean PrefabIsAbsolutePath(const char *p)
{
    if (p[0] == '/' || p[0] == '\\')
        return qtrue;
    if (p[0] && p[1] == ':')
        return qtrue;
    return qfalse;
}

static qboolean PrefabLoadBuffer(const char *path, char **outBuf, int *outLen)
{
    void *tmp = NULL;
    int len = TryLoadFile(path, &tmp);

    if (len < 0)
        return qfalse;

    *outBuf = malloc((size_t)len + 1);
    memcpy(*outBuf, tmp, (size_t)len);
    (*outBuf)[len] = '\0';
    *outLen = len;
    free(tmp);
    return qtrue;
}

static qboolean PrefabLoadSource(const char *rawPath, const char *mapFilename,
                                 char **outBuf, int *outLen, char *resolved,
                                 int resolvedSize)
{
    char rel[1024];
    char mapDir[1024];
    char candidate[2048];
    const char *p;
    int n = 0;

    if (!rawPath || !rawPath[0])
        return qfalse;

    // Normalize backslashes to forward slashes and strip leading "./".
    for (p = rawPath; *p && n < (int)sizeof(rel) - 1; p++)
        rel[n++] = (*p == '\\') ? '/' : *p;
    rel[n] = '\0';
    while (rel[0] == '.' && rel[1] == '/')
        memmove(rel, rel + 2, strlen(rel + 2) + 1);

    if (!PrefabHasMapExtension(rel))
    {
        _printf("WARNING: prefab '%s': unsupported prefab format (expected .map); skipping instance\n", rawPath);
        return qfalse;
    }

    if (PrefabIsAbsolutePath(rel))
    {
        if (PrefabLoadBuffer(rel, outBuf, outLen))
        {
            snprintf(resolved, resolvedSize, "%s", rel);
            return qtrue;
        }
        return qfalse;
    }

    // Normal VFS priority search (loose, pk3dir, pk3).
    {
        void *tmp = NULL;
        int len = vfsLoadFile(rel, &tmp);
        if (len >= 0)
        {
            *outBuf = malloc((size_t)len + 1);
            memcpy(*outBuf, tmp, (size_t)len);
            (*outBuf)[len] = '\0';
            *outLen = len;
            free(tmp);
            snprintf(resolved, resolvedSize, "%s", rel);
            return qtrue;
        }
    }

    // Fallback: relative to the host map source directory.
    snprintf(mapDir, sizeof(mapDir), "%s", mapFilename ? mapFilename : "");
    {
        int i;
        for (i = (int)strlen(mapDir) - 1; i >= 0; i--)
        {
            if (mapDir[i] == '/' || mapDir[i] == '\\')
            {
                mapDir[i + 1] = '\0';
                break;
            }
        }
        if (i < 0)
            mapDir[0] = '\0';
    }
    if (mapDir[0])
    {
        snprintf(candidate, sizeof(candidate), "%s%s", mapDir, rel);
        if (PrefabLoadBuffer(candidate, outBuf, outLen))
        {
            if (resolvedSize > 0)
            {
                size_t n = strlen(candidate);
                if (n >= (size_t)resolvedSize)
                    n = (size_t)resolvedSize - 1;
                memcpy(resolved, candidate, n);
                resolved[n] = '\0';
            }
            return qtrue;
        }
    }
    return qfalse;
}

//============================================================================
// Parser helpers
//============================================================================

// Called from map.c when terrainDef is seen during a prefab parse. The current
// token is "terrainDef"; consume the primitive block without building terrain.
void PrefabSkipTerrainDef(void)
{
    int depth = 0;

    _printf("WARNING: prefab '%s': terrainDef/func_terrain is not allowed in prefabs; skipping\n",
            prefabCurrentSource);

    while (GetToken(qtrue))
    {
        if (!strcmp(token, "{"))
        {
            depth++;
        }
        else if (!strcmp(token, "}"))
        {
            depth--;
            if (depth <= 0)
                break;
        }
        else if (depth == 0)
        {
            // Unexpected token before a block; abort this prefab via the
            // guarded Error path so parser state is rolled back cleanly.
            Error("prefab '%s': malformed terrainDef", prefabCurrentSource);
        }
    }

    // ParseTerrain() consumes both the inner terrainDef block close and the
    // enclosing primitive's closing brace; mirror that here.
    if (depth == 0 && GetToken(qtrue) && strcmp(token, "}") != 0)
        Error("prefab '%s': malformed terrainDef", prefabCurrentSource);
}

static void PrefabFreeGeometry(entity_t *e)
{
    bspbrush_t *b, *nextb;
    parseMesh_t *pm, *nextp;

    for (b = e->brushes; b; b = nextb)
    {
        nextb = b->next;
        FreeBrush(b);
    }
    e->brushes = NULL;
    for (pm = e->patches; pm; pm = nextp)
    {
        nextp = pm->next;
        FreeParseMesh(pm);
    }
    e->patches = NULL;
    FreeParseTrisoupList(e->trisoups);
    e->trisoups = NULL;
}

static void PrefabDiscardEntity(entity_t *e)
{
    PrefabFreeGeometry(e);
    FreeEpairs(e->epairs);
    e->epairs = NULL;
    memset(e, 0, sizeof(*e));
}

static void PrefabRollbackRange(int start, int end, int savedPatches,
                                int savedIndexedShaders)
{
    int i;

    for (i = start; i < end; i++)
    {
        PrefabDiscardEntity(&entities[i]);
    }
    num_entities = start;
    numMapPatches = savedPatches;
    numMapIndexedShaders = savedIndexedShaders;
    if (buildBrush)
        buildBrush->numsides = 0;
}

//============================================================================
// Filtering and key rewriting
//============================================================================

static qboolean PrefabClassAllowed(const char *classname)
{
    static const char *allowed[] = {
        "func_group", "func_trisoup", "func_light", "func_trim", "_decal",
        "misc_model", "misc_decal", "misc_text_decal", "target_position",
        "info_notnull", "light", "lightJunior", NULL
    };
    int i;
    for (i = 0; allowed[i]; i++)
        if (!strcmp(classname, allowed[i]))
            return qtrue;
    return qfalse;
}

static qboolean PrefabClassIsBrushEntity(const char *classname)
{
    return (!strcmp(classname, "func_group") || !strcmp(classname, "func_trisoup") ||
            !strcmp(classname, "func_light") || !strcmp(classname, "func_trim") ||
            !strcmp(classname, "_decal"));
}

static qboolean PrefabClassIsLight(const char *classname)
{
    return (!strcmp(classname, "light") || !strcmp(classname, "lightJunior"));
}

// Player spawns (info_player_*) commonly ride along in map fragments copied
// into prefabs. They are silently dropped like any disallowed class, just
// without the warning spam.
static qboolean PrefabClassIsPlayerSpawn(const char *classname)
{
    return (!strncmp(classname, "info_player", 11) &&
            (classname[11] == '\0' || classname[11] == '_'));
}

static qboolean PrefabBrushIsAllCaulk(const bspbrush_t *b)
{
    int i;
    qboolean anyFace = qfalse;

    for (i = 0; i < b->numsides; i++)
    {
        const side_t *s = &b->sides[i];
        const char *name;

        if (!s->shaderInfo)
            continue; // generated bevel/back sides
        anyFace = qtrue;
        name = s->shaderInfo->shader;
        if (Q_stricmp(name, "textures/common/caulk") != 0 &&
            Q_stricmp(name, "common/caulk") != 0)
            return qfalse;
    }
    return anyFace;
}

static qboolean PrefabBrushIsFog(const bspbrush_t *b)
{
    int i;

    for (i = 0; i < b->numsides; i++)
    {
        const side_t *s = &b->sides[i];
        if (s->contents & CONTENTS_FOG)
            return qtrue;
        if (s->shaderInfo && (s->shaderInfo->contents & CONTENTS_FOG))
            return qtrue;
    }
    return qfalse;
}

static void PrefabPruneBrushes(entity_t *e)
{
    bspbrush_t *b = e->brushes;
    bspbrush_t *prev = NULL;

    while (b)
    {
        bspbrush_t *next = b->next;
        if (PrefabBrushIsFog(b) || PrefabBrushIsAllCaulk(b))
        {
            if (prev)
                prev->next = next;
            else
                e->brushes = next;
            FreeBrush(b);
            b = next;
            continue;
        }
        prev = b;
        b = next;
    }
}

static void PrefabRemoveDisallowedKeys(entity_t *e)
{
    epair_t *ep = e->epairs;
    epair_t *prev = NULL;

    while (ep)
    {
        epair_t *next = ep->next;
        qboolean drop = qfalse;

        if (!Q_stricmp(ep->key, "killtarget"))
            drop = qtrue;
        else if (!Q_strncasecmp(ep->key, "target", 6) &&
                 ep->key[6] >= '0' && ep->key[6] <= '9')
            drop = qtrue;

        if (drop)
        {
            if (prev)
                prev->next = next;
            else
                e->epairs = next;
            free(ep->key);
            free(ep->value);
            free(ep);
            ep = next;
            continue;
        }
        prev = ep;
        ep = next;
    }
}

static qboolean PrefabPrefixInUse(const char *prefix)
{
    int i;

    for (i = 0; i < num_entities; i++)
    {
        epair_t *ep;
        for (ep = entities[i].epairs; ep; ep = ep->next)
        {
            if ((ep->key && Q_stristr(ep->key, prefix)) ||
                (ep->value && Q_stristr(ep->value, prefix)))
                return qtrue;
        }
    }
    return qfalse;
}

static void PrefabAllocatePrefix(char *prefix, int prefixSize)
{
    char candidate[64];

    for (;;)
    {
        snprintf(candidate, sizeof(candidate), "_pf%d_", prefabNamespaceCounter++);
        if (!PrefabPrefixInUse(candidate))
        {
            snprintf(prefix, prefixSize, "%s", candidate);
            return;
        }
    }
}

// Rewrite key values for namespacing. Returns qfalse if a func_trim target
// overflows the 64-byte operator field (caller skips the entity).
static qboolean PrefabApplyNamespaceSafe(entity_t *ent, const char *prefix,
                                         const prefabStringList_t *rawNames,
                                         const char *source)
{
    epair_t *ep = ent->epairs;
    epair_t *prev = NULL;

    while (ep)
    {
        epair_t *next = ep->next;
        const char *key = ep->key;
        qboolean removeEp = qfalse;

        if (!Q_stricmp(key, "targetname") ||
            !Q_stricmp(key, "modelgroup") ||
            !Q_stricmp(key, "modelsgroup") ||
            !Q_stricmp(key, "decalgroup") ||
            !Q_stricmp(key, "smoothgroup"))
        {
            if (ep->value[0])
            {
                char *buf = malloc(strlen(prefix) + strlen(ep->value) + 1);
                strcpy(buf, prefix);
                strcat(buf, ep->value);
                free(ep->value);
                ep->value = buf;
            }
        }
        else if (!Q_stricmp(key, "target"))
        {
            if (ep->value[0])
            {
                if (PrefabListContains(rawNames, ep->value))
                {
                    char *buf = malloc(strlen(prefix) + strlen(ep->value) + 1);
                    strcpy(buf, prefix);
                    strcat(buf, ep->value);
                    free(ep->value);
                    ep->value = buf;
                }
                else
                {
                    _printf("WARNING: prefab '%s': dropping external target '%s' on %s\n",
                            source, ep->value, ValueForKey(ent, "classname"));
                    removeEp = qtrue;
                }
            }
        }

        if (removeEp)
        {
            if (prev)
                prev->next = next;
            else
                ent->epairs = next;
            free(ep->key);
            free(ep->value);
            free(ep);
            ep = next;
            continue;
        }
        prev = ep;
        ep = next;
    }

    if (!strcmp(ValueForKey(ent, "classname"), "func_trim"))
    {
        const char *target = ValueForKey(ent, "target");
        if (strlen(target) >= 64)
        {
            _printf("WARNING: prefab '%s': func_trim namespaced target is too long; skipping entity\n",
                    source);
            return qfalse;
        }
    }
    return qtrue;
}

//============================================================================
// Key transforms
//============================================================================

static void PrefabScaleKey(entity_t *ent, const char *key, float s)
{
    const char *v = ValueForKey(ent, key);
    char buf[64];
    if (!v[0])
        return;
    snprintf(buf, sizeof(buf), "%.9g", (float)atof(v) * s);
    SetKeyValue(ent, key, buf);
}

static void PrefabScaleSurfaceKeys(entity_t *ent, float s)
{
    static const char *keys[] = {
        "smooth", "samplesize", "lightmapsamplesize", "supersample",
        "bevel_convexwidth", "bevel_concavewidth",
        "chamfer_convexwidth", "chamfer_concavewidth", NULL
    };
    int i;
    for (i = 0; keys[i]; i++)
        PrefabScaleKey(ent, keys[i], s);
}

static void PrefabScaleLightLengthKeys(entity_t *ent, float s)
{
    static const char *keys[] = {
        "radius", "nudge", "prestep", "rampoffset", "extradist",
        "cutoff", "subdivide", NULL
    };
    int i;
    for (i = 0; keys[i]; i++)
        PrefabScaleKey(ent, keys[i], s);
}

// Rotate angles/angle and optionally dir vectors by outer rotation. Writes
// canonical `angles` and removes `angle` when it was the source orientation.
// When defaultIdentity is true and the entity has no orientation keys, the
// implicit identity orientation is rotated by the outer rotation (needed for
// point decals/markers whose default facing must follow the prefab). Brush
// entities whose orientation is derived from geometry (func_light/_decal)
// must pass false. When convertAngle is false, a yaw-only `angle` is left
// untouched (light entities: makelight ignores `angle`, and materializing
// `angles` would turn a point light into a spotlight).
static void PrefabRotateDirectionalKeys(entity_t *ent, const float lOuter[3][3],
                                        qboolean rotateDir, qboolean defaultIdentity,
                                        qboolean convertAngle,
                                        const char *source)
{
    static const char *dirKeys[] = { "dir", "sun_dir" };
    qboolean haveAngles = (ValueForKey(ent, "angles")[0] != 0);
    qboolean haveAngle = (ValueForKey(ent, "angle")[0] != 0);
    qboolean identity = PrefabMatrixIsIdentity(lOuter);
    int dk;

    (void)source;

    if (rotateDir && identity == qfalse)
    {
        for (dk = 0; dk < 2; dk++)
        {
            if (ValueForKey(ent, dirKeys[dk])[0])
            {
                vec3_t d, r;
                char buf[128];
                GetVectorForKey(ent, dirKeys[dk], d);
                PrefabRotateVector(lOuter, d, r);
                if (VectorNormalize(r, r) > 0.0f)
                {
                    PrefabFormatVector(buf, sizeof(buf), r);
                    SetKeyValue(ent, dirKeys[dk], buf);
                }
            }
        }
    }

    if (identity)
        return;

    if (haveAngles || (convertAngle && haveAngle) || defaultIdentity)
    {
        float lInner[3][3], lTotal[3][3];
        vec3_t anglesInner, anglesOut;
        char buf[128];

        VectorClear(anglesInner);
        if (haveAngles)
            GetVectorForKey(ent, "angles", anglesInner);
        else if (haveAngle)
            anglesInner[1] = FloatForKey(ent, "angle");

        PrefabAnglesToWorldMatrix(anglesInner, lInner);
        PrefabMatMul(lOuter, lInner, lTotal);
        PrefabWorldMatrixToAngles(lTotal, anglesOut);
        PrefabFormatVector(buf, sizeof(buf), anglesOut);
        SetKeyValue(ent, "angles", buf);
        if (convertAngle && haveAngle)
            RemoveKeyValue(ent, "angle");
    }
}

static void PrefabTransformMiscModel(entity_t *ent, const prefabTransform_t *t)
{
    vec3_t oldOrigin, rotOrigin, newOrigin;
    float lInner[3][3], lTotal[3][3];
    vec3_t anglesInner, anglesOut;
    char buf[256];
    const char *vecStr;

    VectorClear(oldOrigin);
    GetVectorForKey(ent, "origin", oldOrigin);

    // new origin = T + s * L_outer * O_inner
    PrefabRotateVector(t->r, oldOrigin, rotOrigin);
    VectorScale(rotOrigin, t->scale, rotOrigin);
    VectorAdd(rotOrigin, t->origin, newOrigin);
    PrefabFormatVector(buf, sizeof(buf), newOrigin);
    SetKeyValue(ent, "origin", buf);
    VectorCopy(newOrigin, ent->origin);

    // Rotation: L_total = L_outer * L_inner.
    if (!PrefabMatrixIsIdentity(t->r))
    {
        VectorClear(anglesInner);
        if (ValueForKey(ent, "angles")[0])
            GetVectorForKey(ent, "angles", anglesInner);
        else if (ValueForKey(ent, "angle")[0])
            anglesInner[1] = FloatForKey(ent, "angle");

        PrefabAnglesToWorldMatrix(anglesInner, lInner);
        PrefabMatMul(t->r, lInner, lTotal);
        PrefabWorldMatrixToAngles(lTotal, anglesOut);
        PrefabFormatVector(buf, sizeof(buf), anglesOut);
        SetKeyValue(ent, "angles", buf);
        if (ValueForKey(ent, "angle")[0])
            RemoveKeyValue(ent, "angle");
    }

    // Scale: outer uniform multiplies both uniform scale and modelscale_vec.
    if (fabsf(t->scale - 1.0f) > 1e-9f)
    {
        float scale = FloatForKey(ent, "modelscale");
        vec3_t sv;
        qboolean hadVec = qfalse;

        if (scale == 0.0f)
            scale = 1.0f;
        snprintf(buf, sizeof(buf), "%.9g", scale * t->scale);
        SetKeyValue(ent, "modelscale", buf);

        VectorClear(sv);
        vecStr = ValueForKey(ent, "modelscale_vec");
        if (vecStr[0])
        {
            GetVectorForKey(ent, "modelscale_vec", sv);
            if (!(sv[0] == 0.0f && sv[1] == 0.0f && sv[2] == 0.0f))
                hadVec = qtrue;
        }
        if (hadVec)
        {
            VectorScale(sv, t->scale, sv);
            PrefabFormatVector(buf, sizeof(buf), sv);
            SetKeyValue(ent, "modelscale_vec", buf);
        }
    }
}

// Scale a decal projection depth key and add a small world-unit margin.
// Rotated/scaled prefab brushes are reconstructed from snapped planes, so a
// target face intended to sit exactly at `distance` can end up a fraction of a
// unit behind the projector's back plane and be clipped away as coplanar.
// The margin is prefab-import only so non-prefab decal behavior is unchanged.
static void PrefabScaleDecalDistance(entity_t *ent, float s, float margin)
{
    static const char *keys[] = { "distance", "depth" };
    int i;

    for (i = 0; i < 2; i++)
    {
        const char *v = ValueForKey(ent, keys[i]);
        char buf[64];
        if (!v[0])
            continue;
        snprintf(buf, sizeof(buf), "%.9g", (float)atof(v) * s + margin);
        SetKeyValue(ent, keys[i], buf);
    }
}

static void PrefabScaleDecalKeys(entity_t *ent, const char *classname, float s)
{
    if (fabsf(s - 1.0f) <= 1e-9f)
        return;

    PrefabScaleSurfaceKeys(ent, s);

    if (!strcmp(classname, "_decal"))
    {
        PrefabScaleDecalDistance(ent, s, 0.0f);
        PrefabScaleKey(ent, "patchSubdivision", s);
    }
    else if (!strcmp(classname, "misc_decal"))
    {
        PrefabScaleDecalDistance(ent, s, 1.0f);
        PrefabScaleKey(ent, "patchSubdivision", s);
        {
            float oldScale = FloatForKey(ent, "scale");
            char buf[64];
            if (!(oldScale > 0.0f))
                oldScale = 1.0f;
            snprintf(buf, sizeof(buf), "%.9g", oldScale * s);
            SetKeyValue(ent, "scale", buf);
        }
    }
    else if (!strcmp(classname, "misc_text_decal"))
    {
        float height = FloatForKey(ent, "height");
        char buf[64];
        PrefabScaleDecalDistance(ent, s, 1.0f);
        PrefabScaleKey(ent, "patchSubdivision", s);
        PrefabScaleKey(ent, "tracking", s);
        if (height <= 0.0f)
            height = FloatForKey(ent, "size");
        if (height <= 0.0f)
            height = 32.0f;
        snprintf(buf, sizeof(buf), "%.9g", height * s);
        SetKeyValue(ent, "height", buf);
    }
}

//============================================================================
// Brush / patch transforms
//============================================================================

static void PrefabTransformPatchList(parseMesh_t *pm, const float l[3][3],
                                     float s, const vec3_t tEnt)
{
    for (; pm; pm = pm->next)
    {
        int count = pm->mesh.width * pm->mesh.height;
        int i;
        for (i = 0; i < count; i++)
        {
            vec3_t p, r, q;
            VectorCopy(pm->mesh.verts[i].xyz, p);
            PrefabRotateVector(l, p, r);
            VectorScale(r, s, r);
            VectorAdd(r, tEnt, q);
            VectorCopy(q, pm->mesh.verts[i].xyz);
        }
    }
}

static void PrefabTransformTrisoupList(parseTrisoup_t *td, const float l[3][3],
                                       float s, const vec3_t tEnt)
{
    for (; td; td = td->next)
    {
        int i;
        for (i = 0; i < td->numVerts; i++)
        {
            vec3_t p, r;
            VectorCopy(td->verts[i], p);
            PrefabRotateVector(l, p, r);
            VectorScale(r, s, r);
            VectorAdd(r, tEnt, td->verts[i]);
        }
        for (i = 0; i < td->numNormals; i++)
        {
            vec3_t n, rn;
            VectorCopy(td->normals[i], n);
            PrefabRotateVector(l, n, rn);
            if (VectorNormalize(rn, rn) == 0.0f)
            {
                VectorCopy(n, td->normals[i]);
            }
            else
            {
                VectorCopy(rn, td->normals[i]);
            }
        }
    }
}

static qboolean PrefabTransformBrush(bspbrush_t *b, const float l[3][3],
                                     float s, const vec3_t tEnt)
{
    int cacheOld[MAX_BRUSH_SIDES];
    int cacheNew[MAX_BRUSH_SIDES];
    int cacheCount = 0;
    int i;

    for (i = 0; i < b->numsides; i++)
    {
        side_t *side = &b->sides[i];
        int oldPlanenum = side->planenum;
        int newPlanenum = -1;
        int k;
        plane_t *oldPlane;
        vec3_t oldNormal;
        float oldDist;
        float lTex[2][3];
        int row;

        for (k = 0; k < cacheCount; k++)
        {
            if (cacheOld[k] == oldPlanenum)
            {
                newPlanenum = cacheNew[k];
                break;
            }
        }
        if (newPlanenum < 0)
        {
            // If the mirror plane was already transformed, derive this one.
            for (k = 0; k < cacheCount; k++)
            {
                if (cacheOld[k] == (oldPlanenum ^ 1))
                {
                    newPlanenum = cacheNew[k] ^ 1;
                    break;
                }
            }
        }
        oldPlane = &mapplanes[oldPlanenum];
        VectorCopy(oldPlane->normal, oldNormal);
        oldDist = oldPlane->dist;

        if (newPlanenum < 0)
        {
            vec3_t nNew;
            float dNew;
            PrefabRotateVector(l, oldNormal, nNew);
            VectorNormalize(nNew, nNew);
            dNew = s * oldDist + DotProduct(nNew, tEnt);
            newPlanenum = FindFloatPlane(nNew, dNew);
            if (newPlanenum < 0)
                return qfalse;
        }

        // Cache this plane (and its mirror relationship) for the brush.
        if (cacheCount + 2 <= MAX_BRUSH_SIDES)
        {
            cacheOld[cacheCount] = oldPlanenum;
            cacheNew[cacheCount] = newPlanenum;
            cacheCount++;
            cacheOld[cacheCount] = oldPlanenum ^ 1;
            cacheNew[cacheCount] = newPlanenum ^ 1;
            cacheCount++;
        }

        // Texture projection: preserve per-vertex ST under the affine map.
        // q = s * L * p + tEnt  =>  UV gradient g' = (1/s) L g,
        // offset c' = c - g' . tEnt.
        {
            vec3_t texXold, texYold, texXnew, texYnew;
            ComputeAxisBase(oldNormal, texXold, texYold);
            ComputeAxisBase(mapplanes[newPlanenum].normal, texXnew, texYnew);
            for (row = 0; row < 2; row++)
            {
                vec3_t g, gRot, gNew;
                float c, cNew;
                g[0] = side->texMat[row][0] * texXold[0] + side->texMat[row][1] * texYold[0];
                g[1] = side->texMat[row][0] * texXold[1] + side->texMat[row][1] * texYold[1];
                g[2] = side->texMat[row][0] * texXold[2] + side->texMat[row][1] * texYold[2];
                c = side->texMat[row][2];
                PrefabRotateVector(l, g, gRot);
                VectorScale(gRot, 1.0f / s, gNew);
                cNew = c - DotProduct(gNew, tEnt);
                lTex[row][0] = DotProduct(gNew, texXnew);
                lTex[row][1] = DotProduct(gNew, texYnew);
                lTex[row][2] = cNew;
            }
            memcpy(side->texMat, lTex, sizeof(lTex));
        }

        side->planenum = newPlanenum;
    }

    return CreateBrushWindings(b);
}

static void PrefabTransformBrushes(entity_t *ent, const float l[3][3],
                                   float s, const vec3_t tEnt)
{
    bspbrush_t *b = ent->brushes;
    bspbrush_t *prev = NULL;

    while (b)
    {
        bspbrush_t *next = b->next;
        if (!PrefabTransformBrush(b, l, s, tEnt))
        {
            if (prev)
                prev->next = next;
            else
                ent->brushes = next;
            FreeBrush(b);
            b = next;
            continue;
        }
        prev = b;
        b = next;
    }
}

static void PrefabRefreshGeometryEpairs(entity_t *e)
{
    bspbrush_t *b;
    parseMesh_t *pm;
    parseTrisoup_t *td;

    for (b = e->brushes; b; b = b->next)
    {
        FreeEpairs(b->epairs);
        b->epairs = CopyEpairs(e->epairs);
    }
    for (pm = e->patches; pm; pm = pm->next)
    {
        FreeEpairs(pm->epairs);
        pm->epairs = CopyEpairs(e->epairs);
    }
    for (td = e->trisoups; td; td = td->next)
    {
        FreeEpairs(td->epairs);
        td->epairs = CopyEpairs(e->epairs);
    }
}

static void PrefabTransformBrushEntity(entity_t *ent, const char *classname,
                                       const prefabTransform_t *t,
                                       const char *source)
{
    vec3_t o, ro, tEnt;
    float lScale[3][3];
    qboolean hadOrigin = (ValueForKey(ent, "origin")[0] != 0);

    memcpy(lScale, t->r, sizeof(lScale));
    VectorCopy(ent->origin, o);

    // Affine map on parsed geometry: q = s*L*(p + O) + T
    // tEnt = T + s*L*O.
    PrefabRotateVector(t->r, o, ro);
    VectorScale(ro, t->scale, ro);
    VectorAdd(ro, t->origin, tEnt);

    PrefabTransformBrushes(ent, lScale, t->scale, tEnt);
    PrefabTransformPatchList(ent->patches, lScale, t->scale, tEnt);
    PrefabTransformTrisoupList(ent->trisoups, lScale, t->scale, tEnt);

    VectorCopy(tEnt, ent->origin);
    if (hadOrigin)
    {
        char buf[128];
        PrefabFormatVector(buf, sizeof(buf), tEnt);
        SetKeyValue(ent, "origin", buf);
    }

    if (fabsf(t->scale - 1.0f) > 1e-9f)
        PrefabScaleSurfaceKeys(ent, t->scale);

    if (!strcmp(classname, "func_group") || !strcmp(classname, "func_trisoup") ||
        !strcmp(classname, "func_trim"))
    {
        if (fabsf(t->scale - 1.0f) > 1e-9f)
        {
            PrefabScaleKey(ent, "subdivide", t->scale);
            PrefabScaleKey(ent, "subdivisions", t->scale);
            PrefabScaleKey(ent, "cutoff", t->scale);
        }
    }
    else if (!strcmp(classname, "func_light"))
    {
        if (fabsf(t->scale - 1.0f) > 1e-9f)
            PrefabScaleLightLengthKeys(ent, t->scale);
        PrefabRotateDirectionalKeys(ent, t->r, qtrue, qfalse, qtrue, source);
    }
    else if (!strcmp(classname, "_decal"))
    {
        if (fabsf(t->scale - 1.0f) > 1e-9f)
        {
            PrefabScaleKey(ent, "distance", t->scale);
            PrefabScaleKey(ent, "depth", t->scale);
            PrefabScaleKey(ent, "patchSubdivision", t->scale);
        }
        PrefabRotateDirectionalKeys(ent, t->r, qfalse, qfalse, qtrue, source);
    }
}

static void PrefabTransformPointEntity(entity_t *ent, const prefabTransform_t *t,
                                       const char *source)
{
    vec3_t o, ro, newo;
    char buf[128];

    VectorCopy(ent->origin, o);
    PrefabRotateVector(t->r, o, ro);
    VectorScale(ro, t->scale, ro);
    VectorAdd(ro, t->origin, newo);

    PrefabFormatVector(buf, sizeof(buf), newo);
    SetKeyValue(ent, "origin", buf);
    VectorCopy(newo, ent->origin);

    PrefabRotateDirectionalKeys(ent, t->r, qfalse, qtrue, qtrue, source);
}

// Light entities: origin transforms like other point entities, and existing
// orientation keys rotate in place (`target` naming is handled by the
// generic namespace pass, so spot/sun aiming at an internal marker just
// works). No orientation is ever invented: makelight treats any `angles`
// key as a spotlight, so a plain point light must not gain one, and the
// yaw-only `angle` key (ignored by makelight) is never converted.
static void PrefabTransformLightEntity(entity_t *ent, const prefabTransform_t *t,
                                       const char *source)
{
    vec3_t o, ro, newo;
    char buf[128];

    VectorCopy(ent->origin, o);
    PrefabRotateVector(t->r, o, ro);
    VectorScale(ro, t->scale, ro);
    VectorAdd(ro, t->origin, newo);

    PrefabFormatVector(buf, sizeof(buf), newo);
    SetKeyValue(ent, "origin", buf);
    VectorCopy(newo, ent->origin);

    PrefabRotateDirectionalKeys(ent, t->r, qtrue, qfalse, qfalse, source);

    if (fabsf(t->scale - 1.0f) > 1e-9f)
        PrefabScaleLightLengthKeys(ent, t->scale);
}

//============================================================================
// Entity range helpers
//============================================================================

static void PrefabConvertBrushesToBrushPrimitives(int start, int end)
{
    int i, j;
    bspbrush_t *b;

    for (i = start; i < end; i++)
    {
        for (b = entities[i].brushes; b; b = b->next)
        {
            for (j = 0; j < b->numsides; j++)
            {
                side_t *s = &b->sides[j];
                if (s->bevel || s->backSide || !s->shaderInfo)
                    continue;
                ConvertLegacySideToBrushPrimitives(s);
            }
        }
    }
}

static void PrefabConvertBrushesToLegacy(int start, int end)
{
    int i, j;
    bspbrush_t *b;

    for (i = start; i < end; i++)
    {
        for (b = entities[i].brushes; b; b = b->next)
        {
            for (j = 0; j < b->numsides; j++)
            {
                side_t *s = &b->sides[j];
                if (s->bevel || s->backSide || !s->shaderInfo)
                    continue;
                ConvertBrushPrimitiveSideToLegacy(s);
            }
        }
    }
}

//============================================================================
// misc_prefab instance-level keys
//============================================================================

static qboolean PrefabClassAcceptsNoSolid(const char *cn)
{
    return (!strcmp(cn, "func_group") || !strcmp(cn, "func_trisoup") ||
            !strcmp(cn, "func_light") || !strcmp(cn, "misc_model"));
}

static qboolean PrefabClassAcceptsVertexColor(const char *cn)
{
    return (!strcmp(cn, "func_group") || !strcmp(cn, "func_trisoup") ||
            !strcmp(cn, "func_light") || !strcmp(cn, "misc_model") ||
            !strcmp(cn, "_decal") || !strcmp(cn, "misc_decal") ||
            !strcmp(cn, "misc_text_decal"));
}

// Classes whose surfaces can carry decalgroup / smoothgroup and whose
// misc_model children can be linked by modelgroup.
static qboolean PrefabClassAcceptsGroupKeys(const char *cn)
{
    return (!strcmp(cn, "func_group") || !strcmp(cn, "func_trisoup") ||
            !strcmp(cn, "func_light") || !strcmp(cn, "func_trim") ||
            !strcmp(cn, "_decal") || !strcmp(cn, "misc_model"));
}

static qboolean PrefabClassAcceptsDecalGroup(const char *cn)
{
    // Decal projectors also carry a decalgroup key (their filter list).
    return (PrefabClassAcceptsGroupKeys(cn) ||
            !strcmp(cn, "misc_decal") || !strcmp(cn, "misc_text_decal"));
}

// Case-insensitive, boundary-aware token search for space/comma separated
// group lists (the same syntax IsInDecalGroup() accepts).
static qboolean PrefabGroupTokenPresent(const char *list, const char *token)
{
    const char *p;
    size_t len;

    if (!list || !list[0] || !token || !token[0])
        return qfalse;

    len = strlen(token);
    p = list;
    while ((p = Q_stristr(p, token)) != NULL)
    {
        qboolean startOk = (p == list || p[-1] == ' ' || p[-1] == ',');
        qboolean endOk = (p[len] == '\0' || p[len] == ' ' || p[len] == ',');
        if (startOk && endOk)
            return qtrue;
        p += len;
    }
    return qfalse;
}

static qboolean PrefabMergeDecalGroup(entity_t *e, const char *value)
{
    const char *existing = ValueForKey(e, "decalgroup");
    char *merged;
    size_t len;

    if (!value || !value[0])
        return qfalse;
    if (!existing[0])
    {
        SetKeyValue(e, "decalgroup", value);
        return qtrue;
    }
    if (PrefabGroupTokenPresent(existing, value))
        return qfalse;

    len = strlen(existing) + strlen(value) + 2;
    merged = malloc(len);
    snprintf(merged, len, "%s %s", existing, value);
    SetKeyValue(e, "decalgroup", merged);
    free(merged);
    return qtrue;
}

// Single-valued group keys (smoothgroup, modelgroup/modelsgroup) cannot hold
// two names: keep the value authored inside the prefab and only inherit the
// instance-level name when the entity has none.
static qboolean PrefabSetGroupIfEmpty(entity_t *e, const char *key, const char *value)
{
    if (!value || !value[0] || ValueForKey(e, key)[0])
        return qfalse;
    SetKeyValue(e, key, value);
    return qtrue;
}

static qboolean PrefabHasModelGroup(entity_t *e)
{
    return (ValueForKey(e, "modelgroup")[0] || ValueForKey(e, "modelsgroup")[0]);
}

// Apply misc_prefab nosolid / forcedetail / vertexcolor / group modifiers to
// the kept prefab entities in [start, end). Called after filtering,
// namespacing and transforms; skipped entities have already been zeroed.
static void PrefabApplyInstanceFlags(int start, int end, qboolean noSolid,
                                     qboolean forceDetail,
                                     const char *vertexColor,
                                     const entity_t *hostPrefab,
                                     const char *prefix)
{
    int i;
    int modelGroupBrush = -1;
    qboolean hasVertexColor = vertexColor && vertexColor[0];
    const char *hostDecalGroup = ValueForKey(hostPrefab, "decalgroup");
    const char *hostSmoothGroup = ValueForKey(hostPrefab, "smoothgroup");
    const char *hostModelGroupKey = "modelgroup";
    const char *hostModelGroup = ValueForKey(hostPrefab, "modelgroup");
    char *instanceModelGroup = NULL;

    if (!hostModelGroup[0])
    {
        hostModelGroup = ValueForKey(hostPrefab, "modelsgroup");
        hostModelGroupKey = "modelsgroup";
    }
    if (hostModelGroup[0])
    {
        // modelgroup links a brush entity to its misc_models, so it must stay
        // unique per instance. decalgroup is an external tag (host decals must
        // match it) and smoothgroup may intentionally span instances, so those
        // keep the exact host value.
        size_t len = strlen(prefix) + strlen(hostModelGroup) + 1;
        instanceModelGroup = malloc(len);
        snprintf(instanceModelGroup, len, "%s%s", prefix, hostModelGroup);
    }

    if (!noSolid && !forceDetail && !hasVertexColor &&
        !hostDecalGroup[0] && !hostSmoothGroup[0] && !instanceModelGroup)
        return;

    // Pick a single brush entity to act as the instance's modelgroup parent.
    if (instanceModelGroup)
    {
        for (i = start; i < end; i++)
        {
            entity_t *e = &entities[i];
            const char *cn;
            if (!e->epairs)
                continue;
            cn = ValueForKey(e, "classname");
            if (!strcmp(cn, "misc_model") || !PrefabClassAcceptsGroupKeys(cn))
                continue;
            if (PrefabHasModelGroup(e))
                continue;
            modelGroupBrush = i;
            break;
        }
    }

    for (i = start; i < end; i++)
    {
        entity_t *e = &entities[i];
        const char *cn;
        bspbrush_t *b;
        qboolean refresh = qfalse;

        if (!e->epairs)
            continue;
        cn = ValueForKey(e, "classname");

        if (noSolid && PrefabClassAcceptsNoSolid(cn))
        {
            // Force collision off for this instance. Existing per-entity
            // collisiontype settings are overridden. func_* brush entities
            // also need the parse-time nosolid stamp applied now, because
            // ParseMapEntity ran before the prefab key was injected.
            SetKeyValue(e, "collisiontype", "none");
            if (strcmp(cn, "misc_model"))
            {
                for (b = e->brushes; b; b = b->next)
                {
                    b->nosolid = qtrue;
                    b->detail = qtrue;
                }
            }
        }

        if (forceDetail)
        {
            for (b = e->brushes; b; b = b->next)
            {
                b->detail = qtrue;
                b->contents = (b->contents & ~CONTENTS_STRUCTURAL) | CONTENTS_DETAIL;
            }
        }

        if (hasVertexColor && PrefabClassAcceptsVertexColor(cn))
        {
            // Instance-level tint overrides any per-entity vertexcolor.
            SetKeyValue(e, "vertexcolor", vertexColor);
            refresh = qtrue;
        }

        if (hostDecalGroup[0] && PrefabClassAcceptsDecalGroup(cn))
            refresh |= PrefabMergeDecalGroup(e, hostDecalGroup);

        if (hostSmoothGroup[0] && PrefabClassAcceptsGroupKeys(cn))
            refresh |= PrefabSetGroupIfEmpty(e, "smoothgroup", hostSmoothGroup);

        if (instanceModelGroup && PrefabClassAcceptsGroupKeys(cn))
        {
            if (!strcmp(cn, "misc_model"))
            {
                // Only link models when this instance actually has a parent
                // brush entity; otherwise they would be dropped.
                if (modelGroupBrush >= 0 && !PrefabHasModelGroup(e))
                {
                    SetKeyValue(e, hostModelGroupKey, instanceModelGroup);
                    refresh = qtrue;
                }
            }
            else if (i == modelGroupBrush)
            {
                SetKeyValue(e, hostModelGroupKey, instanceModelGroup);
                refresh = qtrue;
            }
        }

        // Refresh geometry epair copies so brush/patch surfaces resolve the
        // injected keys like any authored key; point entities (misc_model,
        // decals) read the entity epairs directly, so it is a no-op for them.
        if (refresh)
            PrefabRefreshGeometryEpairs(e);
    }

    free(instanceModelGroup);
}

//============================================================================
// Instance import
//============================================================================

static qboolean PrefabParseInstance(int prefabStart, const char *sourcePath,
                                    char *buf, int len, int *outEnd)
{
    jmp_buf jb;
    jmp_buf *savedJmp = fatal_error_jmp;
    qboolean failed = qfalse;

    snprintf(prefabCurrentSource, sizeof(prefabCurrentSource), "%s", sourcePath);
    prefabParseActive = qtrue;
    SetScriptSpecialComments(qfalse);
    g_bBrushPrimit = BPRIMIT_UNDEFINED;
    ParseFromMemory(buf, len, sourcePath, qfalse);
    scriptline = 1;

    if (setjmp(jb) != 0)
    {
        failed = qtrue;
    }
    else
    {
        fatal_error_jmp = &jb;
        while (ParseMapEntity())
        {
        }
    }

    fatal_error_jmp = savedJmp;
    prefabParseActive = qfalse;
    SetScriptSpecialComments(qfalse);

    *outEnd = num_entities;
    if (failed)
    {
        _printf("WARNING: prefab '%s': failed to parse; skipping instance\n", sourcePath);
        return qfalse;
    }

    return qtrue;
}

static void PrefabExpandOne(const entity_t *hostPrefab, const char *sourcePath,
                            const char *mapFilename, int hostFormat,
                            qboolean *importedBrushes)
{
    char *buf = NULL;
    int len = 0;
    char resolved[1024];
    int prefabStart = num_entities;
    int prefabEnd = prefabStart;
    int savedPatches = numMapPatches;
    int savedIndexed = numMapIndexedShaders;
    prefabTransform_t outer;
    prefabStringList_t rawNames = {0};
    char prefix[64];
    int i;
    int kept;
    int keptCount;
    qboolean instanceContent = qfalse;
    qboolean prefabNoSolid = BoolForKey(hostPrefab, "nosolid");
    qboolean prefabForceDetail = BoolForKey(hostPrefab, "forcedetail");
    const char *prefabVertexColor = ValueForKey(hostPrefab, "vertexcolor");
    const char *prefabPathRaw = ValueForKey(hostPrefab, "prefab");

    if (!prefabPathRaw[0])
    {
        _printf("WARNING: misc_prefab has empty 'prefab' key; skipping instance\n");
        return;
    }

    if (!PrefabLoadSource(prefabPathRaw, mapFilename, &buf, &len, resolved, sizeof(resolved)))
    {
        _printf("WARNING: misc_prefab '%s': could not load prefab source; skipping instance\n",
                prefabPathRaw);
        return;
    }

    if (!PrefabParseInstance(prefabStart, resolved, buf, len, &prefabEnd))
    {
        PrefabRollbackRange(prefabStart, prefabEnd, savedPatches, savedIndexed);
        g_bBrushPrimit = hostFormat;
        free(buf);
        return;
    }

    // Normalize legacy prefab brushes into Brush Primitives before any
    // pruning/transforms. The prefab transform helpers operate on side->texMat;
    // sides are converted back to legacy vecs at the end if the host is legacy.
    if (g_bBrushPrimit == BPRIMIT_OLDBRUSHES)
        PrefabConvertBrushesToBrushPrimitives(prefabStart, prefabEnd);
    g_bBrushPrimit = BPRIMIT_NEWBRUSHES;

    // Build outer transform from the host misc_prefab entity.
    PrefabBuildOuterTransform(hostPrefab, &outer);
    // Namespace allocated against current map state (host + earlier instances +
    // this instance's raw values).
    PrefabAllocatePrefix(prefix, sizeof(prefix));

    // Pre-collect raw targetnames from allowed top-level entities.
    for (i = prefabStart; i < prefabEnd; i++)
    {
        const char *cn = ValueForKey(&entities[i], "classname");
        if (PrefabClassAllowed(cn))
        {
            const char *tn = ValueForKey(&entities[i], "targetname");
            if (tn[0])
                PrefabListAddUnique(&rawNames, tn);
        }
    }

    // Process each parsed prefab entity.
    for (i = prefabStart; i < prefabEnd; i++)
    {
        entity_t *ent = &entities[i];
        const char *cn = ValueForKey(ent, "classname");

        if (!strcmp(cn, "worldspawn"))
        {
            vec3_t o, ro, tEnt;
            // Prune caulk/fog brushes from prefab worldspawn (patches kept).
            PrefabPruneBrushes(ent);
            VectorCopy(ent->origin, o);
            PrefabRotateVector(outer.r, o, ro);
            VectorScale(ro, outer.scale, ro);
            VectorAdd(ro, outer.origin, tEnt);
            PrefabTransformBrushes(ent, outer.r, outer.scale, tEnt);
            PrefabTransformPatchList(ent->patches, outer.r, outer.scale, tEnt);
            PrefabTransformTrisoupList(ent->trisoups, outer.r, outer.scale, tEnt);

            if (!ent->brushes && !ent->patches && !ent->trisoups)
            {
                // No content left; discard the worldspawn entity and keys.
                FreeEpairs(ent->epairs);
                ent->epairs = NULL;
                memset(ent, 0, sizeof(*ent));
                continue;
            }

            // Convert the prefab worldspawn slot in place into a prefab-owned
            // func_group. All worldspawn keys are discarded; the group starts
            // with only its classname (plus any prefab-level keys later).
            // Normal ProcessMapEntities() func_group handling moves its
            // brushes/patches into worldspawn after import, so the group never
            // reaches output and its geometry behaves like authored geometry
            // of a func_group rather than host worldspawn.
            FreeEpairs(ent->epairs);
            ent->epairs = NULL;
            SetKeyValue(ent, "classname", "func_group");
            VectorClear(ent->origin);
            PrefabRefreshGeometryEpairs(ent);
            *importedBrushes = qtrue;
            instanceContent = qtrue;
            continue;
        }

        if (!PrefabClassAllowed(cn))
        {
            if (PrefabClassIsPlayerSpawn(cn))
            {
                // Silent: spawns in copied map fragments are routine noise.
            }
            else if (!strcmp(cn, "misc_prefab"))
                _printf("WARNING: prefab '%s': nested misc_prefab is not supported; skipping\n", resolved);
            else
                _printf("WARNING: prefab '%s': skipping disallowed entity class '%s'\n", resolved, cn);
            PrefabDiscardEntity(ent);
            continue;
        }

        if (!strcmp(cn, "misc_model"))
        {
            const char *model = ValueForKey(ent, "model");
            const char *dot = NULL;
            const char *p;
            if (!model[0])
            {
                _printf("WARNING: prefab '%s': skipping misc_model with empty model\n", resolved);
                PrefabDiscardEntity(ent);
                continue;
            }
            for (p = model; *p; p++)
            {
                if (*p == '.')
                    dot = p;
                else if (*p == '/' || *p == '\\')
                    dot = NULL;
            }
            if (dot && !Q_stricmp(dot, ".map"))
            {
                _printf("WARNING: prefab '%s': skipping misc_model with .map model '%s'\n",
                        resolved, model);
                PrefabDiscardEntity(ent);
                continue;
            }
        }
        else if (!strcmp(cn, "func_trim"))
        {
            const char *target = ValueForKey(ent, "target");
            if (!target[0] || !PrefabListContains(&rawNames, target))
            {
                _printf("WARNING: prefab '%s': skipping func_trim without an internal target\n", resolved);
                PrefabDiscardEntity(ent);
                continue;
            }
        }
        else if (PrefabClassIsLight(cn))
        {
            // Lights are point entities; geometry on one is malformed and
            // would not be transformed by the light path.
            if (ent->brushes || ent->patches || ent->trisoups)
            {
                _printf("WARNING: prefab '%s': skipping %s with geometry\n", resolved, cn);
                PrefabDiscardEntity(ent);
                continue;
            }
        }

        if (PrefabClassIsBrushEntity(cn))
            PrefabPruneBrushes(ent);

        PrefabRemoveDisallowedKeys(ent);

        if (!PrefabApplyNamespaceSafe(ent, prefix, &rawNames, resolved))
        {
            PrefabDiscardEntity(ent);
            continue;
        }

        // Geometry/key transforms.
        if (!strcmp(cn, "misc_model"))
        {
            PrefabTransformMiscModel(ent, &outer);
            if (fabsf(outer.scale - 1.0f) > 1e-9f)
            {
                PrefabScaleSurfaceKeys(ent, outer.scale);
                PrefabScaleLightLengthKeys(ent, outer.scale);
            }
        }
        else if (PrefabClassIsBrushEntity(cn))
        {
            PrefabTransformBrushEntity(ent, cn, &outer, resolved);
        }
        else if (PrefabClassIsLight(cn))
        {
            PrefabTransformLightEntity(ent, &outer, resolved);
        }
        else
        {
            // Point entities: misc_decal, misc_text_decal, markers.
            PrefabTransformPointEntity(ent, &outer, resolved);
            if (!strcmp(cn, "misc_decal") || !strcmp(cn, "misc_text_decal"))
                PrefabScaleDecalKeys(ent, cn, outer.scale);
            else if (fabsf(outer.scale - 1.0f) > 1e-9f)
                PrefabScaleSurfaceKeys(ent, outer.scale);
        }

        PrefabRefreshGeometryEpairs(ent);
        if (ent->brushes || ent->patches || ent->trisoups)
            *importedBrushes = qtrue;
        instanceContent = qtrue;
    }

    // Apply prefab-level modifier keys (nosolid / forcedetail / vertexcolor /
    // decalgroup / smoothgroup / modelgroup) to the kept entities and brushes.
    PrefabApplyInstanceFlags(prefabStart, prefabEnd, prefabNoSolid,
                             prefabForceDetail, prefabVertexColor,
                             hostPrefab, prefix);

    // Compact kept entities in this instance's appended tail.
    keptCount = 0;
    for (i = prefabStart; i < prefabEnd; i++)
    {
        if (!entities[i].epairs)
            continue;
        if (prefabStart + keptCount != i)
            entities[prefabStart + keptCount] = entities[i];
        keptCount++;
    }
    kept = prefabStart + keptCount;
    for (i = kept; i < prefabEnd; i++)
        memset(&entities[i], 0, sizeof(entity_t));
    num_entities = kept;

    // Legacy host maps compile with side->vecs throughout; convert the kept
    // prefab sides to legacy representation after all transforms.
    if (hostFormat == BPRIMIT_OLDBRUSHES)
        PrefabConvertBrushesToLegacy(prefabStart, kept);

    // If host had no brush format yet and prefab supplied brushes, adopt
    // Brush Primitives globally.
    if (hostFormat == BPRIMIT_UNDEFINED && *importedBrushes)
        g_bBrushPrimit = BPRIMIT_NEWBRUSHES;
    else
        g_bBrushPrimit = hostFormat;

    if (!instanceContent)
        _printf("WARNING: prefab '%s': no importable content\n", resolved);

    PrefabListFree(&rawNames);
    free(buf);
    (void)prefabPathRaw;
}

//============================================================================
// Entry point
//============================================================================

void ExpandPrefabs(const char *mapFilename)
{
    int hostCount = num_entities;
    int hostFormat = g_bBrushPrimit;
    int i;
    qboolean anyPrefab = qfalse;
    qboolean importedBrushes = qfalse;
    qboolean *hostRemove;
    int *prefabHostIndices;
    int numHostPrefabs = 0;

    if (num_entities <= 0)
        return;

    // Quick scan: no misc_prefab -> no-op (byte-identical path).
    for (i = 0; i < hostCount; i++)
    {
        if (!strcmp(ValueForKey(&entities[i], "classname"), "misc_prefab"))
        {
            anyPrefab = qtrue;
            break;
        }
    }
    if (!anyPrefab)
        return;

    hostRemove = malloc(hostCount * sizeof(*hostRemove));
    memset(hostRemove, 0, hostCount * sizeof(*hostRemove));
    prefabHostIndices = malloc(hostCount * sizeof(*prefabHostIndices));

    for (i = 0; i < hostCount; i++)
    {
        if (!strcmp(ValueForKey(&entities[i], "classname"), "misc_prefab"))
            prefabHostIndices[numHostPrefabs++] = i;
    }

    prefabNamespaceCounter = 1;

    for (i = 0; i < numHostPrefabs; i++)
    {
        int idx = prefabHostIndices[i];
        entity_t hostCopy;
        char sourcePath[1024];

        // Copy host entity keys/values before parsing (parsing appends only;
        // host entity stays untouched, but a copy is cheap and safe).
        memset(&hostCopy, 0, sizeof(hostCopy));
        hostCopy.epairs = CopyEpairs(entities[idx].epairs);
        // CopyEpairs skips classname/origin; restore those for ValueForKey use.
        SetKeyValue(&hostCopy, "classname", "misc_prefab");
        {
            char buf[128];
            PrefabFormatVector(buf, sizeof(buf), entities[idx].origin);
            SetKeyValue(&hostCopy, "origin", buf);
        }

        snprintf(sourcePath, sizeof(sourcePath), "%s", ValueForKey(&entities[idx], "prefab"));
        if (hostCopy.epairs)
        {
            PrefabExpandOne(&hostCopy, sourcePath, mapFilename, hostFormat, &importedBrushes);
            if (hostFormat == BPRIMIT_UNDEFINED && g_bBrushPrimit == BPRIMIT_NEWBRUSHES)
                hostFormat = BPRIMIT_NEWBRUSHES;
        }
        FreeEpairs(hostCopy.epairs);

        // Consume host misc_prefab slot.
        hostRemove[idx] = qtrue;
        if (entities[idx].brushes || entities[idx].patches || entities[idx].trisoups)
        {
            _printf("WARNING: host misc_prefab has child geometry; dropping it\n");
        }
        PrefabDiscardEntity(&entities[idx]);
    }

    // Compact host region + kept prefab tail.
    {
        int oldNum = num_entities;
        int write = 0;

        for (i = 0; i < hostCount; i++)
        {
            if (hostRemove[i])
                continue;
            if (write != i)
                entities[write] = entities[i];
            write++;
        }
        for (i = hostCount; i < oldNum; i++)
        {
            entities[write++] = entities[i];
        }
        num_entities = write;
        for (i = write; i < oldNum; i++)
            memset(&entities[i], 0, sizeof(entity_t));
    }

    // Re-stamp entity numbers on all surviving geometry.
    for (i = 0; i < num_entities; i++)
    {
        bspbrush_t *b;
        parseMesh_t *pm;
        parseTrisoup_t *td;
        for (b = entities[i].brushes; b; b = b->next)
            b->entitynum = i;
        for (pm = entities[i].patches; pm; pm = pm->next)
            pm->entitynum = i;
        for (td = entities[i].trisoups; td; td = td->next)
            td->entitynum = i;
    }

    g_bBrushPrimit = (hostFormat == BPRIMIT_UNDEFINED && importedBrushes)
                         ? BPRIMIT_NEWBRUSHES
                         : hostFormat;

    free(hostRemove);
    free(prefabHostIndices);
}
