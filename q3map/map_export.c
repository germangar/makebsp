/*
===========================================================================
Map Exporter: Export in-memory entities to Brush Primitives map format
===========================================================================
*/

#include "qbsp.h"
#include "map_export.h"

/*
================
GetSideTexMat / conversion helpers

Legacy brush format stores world-to-texture projection in side->vecs
(absolute texels). Brush Primitives stores it in side->texMat (normalized
by the shader's native texture dimensions, relative to ComputeAxisBase
coordinates of the current plane). These helpers are explicit about the
source/target representation and do not depend on global g_bBrushPrimit.
================
*/
static void ComputeLegacySideTexMat(const side_t *s, float outTexMat[2][3])
{
    vec3_t texX, texY;
    ComputeAxisBase(mapplanes[s->planenum].normal, texX, texY);

    float width = (s->shaderInfo && s->shaderInfo->width > 0) ? (float)s->shaderInfo->width : 512.0f;
    float height = (s->shaderInfo && s->shaderInfo->height > 0) ? (float)s->shaderInfo->height : 512.0f;

    outTexMat[0][0] = DotProduct(s->vecs[0], texX) / width;
    outTexMat[0][1] = DotProduct(s->vecs[0], texY) / width;
    outTexMat[0][2] = (s->vecs[0][3] + mapplanes[s->planenum].dist * DotProduct(s->vecs[0], mapplanes[s->planenum].normal)) / width;

    outTexMat[1][0] = DotProduct(s->vecs[1], texX) / height;
    outTexMat[1][1] = DotProduct(s->vecs[1], texY) / height;
    outTexMat[1][2] = (s->vecs[1][3] + mapplanes[s->planenum].dist * DotProduct(s->vecs[1], mapplanes[s->planenum].normal)) / height;
}

void ConvertLegacySideToBrushPrimitives(side_t *s)
{
    ComputeLegacySideTexMat(s, s->texMat);
    memset(s->vecs, 0, sizeof(s->vecs));
}

void ConvertBrushPrimitiveSideToLegacy(side_t *s)
{
    vec3_t texX, texY;
    int row;

    ComputeAxisBase(mapplanes[s->planenum].normal, texX, texY);

    float width = (s->shaderInfo && s->shaderInfo->width > 0) ? (float)s->shaderInfo->width : 512.0f;
    float height = (s->shaderInfo && s->shaderInfo->height > 0) ? (float)s->shaderInfo->height : 512.0f;

    for (row = 0; row < 2; row++)
    {
        float scale = (row == 0) ? width : height;
        vec3_t grad;

        grad[0] = s->texMat[row][0] * texX[0] + s->texMat[row][1] * texY[0];
        grad[1] = s->texMat[row][0] * texX[1] + s->texMat[row][1] * texY[1];
        grad[2] = s->texMat[row][0] * texX[2] + s->texMat[row][1] * texY[2];
        VectorScale(grad, scale, grad);

        s->vecs[row][0] = grad[0];
        s->vecs[row][1] = grad[1];
        s->vecs[row][2] = grad[2];
        s->vecs[row][3] = s->texMat[row][2] * scale;
    }

    memset(s->texMat, 0, sizeof(s->texMat));
}

static void GetSideTexMat(side_t *s, float outTexMat[2][3])
{
    if (g_bBrushPrimit == BPRIMIT_NEWBRUSHES)
    {
        memcpy(outTexMat, s->texMat, sizeof(s->texMat));
        return;
    }

    ComputeLegacySideTexMat(s, outTexMat);
}

static void WriteBrush(FILE *f, bspbrush_t *b)
{
    int i;
    fprintf(f, "{\nbrushDef\n{\n");
    for (i = 0; i < b->numsides; i++)
    {
        side_t *s = &b->sides[i];
        winding_t *w;

        // Skip internal/generated planes (e.g., axial bevels for collision)
        if (s->bevel || s->backSide || !s->shaderInfo)
        {
            continue;
        }

        w = BaseWindingForPlane(mapplanes[s->planenum].normal, mapplanes[s->planenum].dist);

        fprintf(f, "( %.3f %.3f %.3f ) ", w->points[0][0], w->points[0][1], w->points[0][2]);
        fprintf(f, "( %.3f %.3f %.3f ) ", w->points[1][0], w->points[1][1], w->points[1][2]);
        fprintf(f, "( %.3f %.3f %.3f ) ", w->points[2][0], w->points[2][1], w->points[2][2]);

        FreeWinding(w);

        float texMat[2][3];
        GetSideTexMat(s, texMat);

        fprintf(f, "( ( %.6f %.6f %.6f ) ( %.6f %.6f %.6f ) ) ",
                texMat[0][0], texMat[0][1], texMat[0][2],
                texMat[1][0], texMat[1][1], texMat[1][2]);

        const char *shader = "common/caulk";
        if (s->shaderInfo && s->shaderInfo->shader[0])
        {
            shader = s->shaderInfo->shader;
        }
        if (!Q_strncasecmp(shader, "textures/", 9))
        {
            shader += 9;
        }

        int exportContents = (s->contents & CONTENTS_DETAIL) ? CONTENTS_DETAIL : 0;
        fprintf(f, "%s %d 0 0\n", shader, exportContents);
    }
    fprintf(f, "}\n}\n");
}

static void WritePatch(FILE *f, parseMesh_t *p)
{
    int i, j;
    const char *shader = "common/caulk";
    if (p->shaderInfo && p->shaderInfo->shader[0])
    {
        shader = p->shaderInfo->shader;
    }
    if (!Q_strncasecmp(shader, "textures/", 9))
    {
        shader += 9;
    }

    fprintf(f, "{\npatchDef2\n{\n");
    fprintf(f, "%s\n", shader);
    fprintf(f, "( %i %i 0 0 0 )\n", p->mesh.width, p->mesh.height);
    fprintf(f, "(\n");

    for (j = 0; j < p->mesh.width; j++)
    {
        fprintf(f, "( ");
        for (i = 0; i < p->mesh.height; i++)
        {
            drawVert_t *v = &p->mesh.verts[i * p->mesh.width + j];
            fprintf(f, "( %.3f %.3f %.3f %.5f %.5f ) ",
                    v->xyz[0], v->xyz[1], v->xyz[2], v->st[0], v->st[1]);
        }
        fprintf(f, ")\n");
    }

    fprintf(f, ")\n}\n}\n");
}

static void WriteTrisoupFloat(FILE *f, float v)
{
    if (v == 0.0f)
        fprintf(f, "0");
    else
        fprintf(f, "%.9g", (double)v);
}

static const char *TrisoupUVModeName(int mode)
{
    switch (mode)
    {
    case TRISOUP_UVMODE_PLANAR_FACE: return "planar_face";
    case TRISOUP_UVMODE_PLANAR_AXIS: return "planar_axis";
    case TRISOUP_UVMODE_ATLAS: return "atlas";
    case TRISOUP_UVMODE_CUSTOM: return "custom";
    case TRISOUP_UVMODE_UNSET:
    default: return "unset";
    }
}

static void WriteTrisoup(FILE *f, parseTrisoup_t *td)
{
    int i, j;
    qboolean anyExt = qfalse;
    const char *shader = td->texture[0] ? td->texture : "NULL";

    fprintf(f, "{\ntrisoupDef\n{\n");
    fprintf(f, "%s %d %d %d\n", shader, td->contents, td->surfaceFlags, td->collisionType);
    fprintf(f, "//@$& trisoupDef 1\n");
    fprintf(f, "o trisoup\n");
    fprintf(f, "usemtl %s\n", shader);

    for (i = 0; i < td->numVerts; i++)
    {
        fprintf(f, "v ");
        WriteTrisoupFloat(f, td->verts[i][0]);
        fprintf(f, " ");
        WriteTrisoupFloat(f, td->verts[i][1]);
        fprintf(f, " ");
        WriteTrisoupFloat(f, td->verts[i][2]);
        fprintf(f, "\n");
    }
    for (i = 0; i < td->numUVs; i++)
    {
        fprintf(f, "vt ");
        WriteTrisoupFloat(f, td->uvs[i][0]);
        fprintf(f, " ");
        WriteTrisoupFloat(f, td->uvs[i][1]);
        fprintf(f, "\n");
    }
    for (i = 0; i < td->numNormals; i++)
    {
        fprintf(f, "vn ");
        WriteTrisoupFloat(f, td->normals[i][0]);
        fprintf(f, " ");
        WriteTrisoupFloat(f, td->normals[i][1]);
        fprintf(f, " ");
        WriteTrisoupFloat(f, td->normals[i][2]);
        fprintf(f, "\n");
    }

    for (i = 0; i < td->numFaces; i++)
    {
        trisoupFace_t *face = &td->faces[i];
        fprintf(f, "f");
        for (j = 0; j < face->numCorners; j++)
        {
            fprintf(f, " %d", face->v[j] + 1);
            if (face->vt && face->vn)
                fprintf(f, "/%d/%d", face->vt[j] + 1, face->vn[j] + 1);
            else if (face->vt)
                fprintf(f, "/%d", face->vt[j] + 1);
            else if (face->vn)
                fprintf(f, "//%d", face->vn[j] + 1);
        }
        fprintf(f, "\n");
    }

    for (i = 0; i < td->numFaces; i++)
    {
        trisoupFace_t *face = &td->faces[i];
        if (face->diagonal != 0 ||
            face->uvMode != TRISOUP_UVMODE_UNSET ||
            face->uvAxis != 0 ||
            face->uvScaleU != 1.0f || face->uvScaleV != 1.0f ||
            (face->reversed && face->numReversed > 0))
        {
            anyExt = qtrue;
            break;
        }
    }

    if (anyExt)
    {
        fprintf(f, "// trisoupDef expansion (not part of OBJ: per-face diagonal, winding overrides, UV metadata)\n");
        for (i = 0; i < td->numFaces; i++)
        {
            trisoupFace_t *face = &td->faces[i];
            if (face->diagonal == 0 &&
                face->uvMode == TRISOUP_UVMODE_UNSET &&
                face->uvAxis == 0 &&
                face->uvScaleU == 1.0f && face->uvScaleV == 1.0f &&
                !(face->reversed && face->numReversed > 0))
            {
                continue;
            }
            fprintf(f, "//@$& trisoup-face %d", i + 1);
            if (face->diagonal != 0 && face->numCorners == 4)
                fprintf(f, " diagonal=%d", face->diagonal);
            if (face->uvMode != TRISOUP_UVMODE_UNSET)
                fprintf(f, " uv_mode=%s", TrisoupUVModeName(face->uvMode));
            if (face->uvMode == TRISOUP_UVMODE_PLANAR_AXIS && face->uvAxis != 0)
                fprintf(f, " uv_axis=%d", face->uvAxis);
            if (face->uvScaleU != 1.0f || face->uvScaleV != 1.0f)
            {
                fprintf(f, " uv_scale=");
                WriteTrisoupFloat(f, face->uvScaleU);
                fprintf(f, ",");
                WriteTrisoupFloat(f, face->uvScaleV);
            }
            if (face->reversed && face->numReversed > 0)
            {
                fprintf(f, " reversed=");
                for (j = 0; j < face->numReversed; j++)
                {
                    if (j)
                        fprintf(f, ",");
                    fprintf(f, "%d", face->reversed[j] ? 1 : 0);
                }
            }
            fprintf(f, "\n");
        }
    }

    fprintf(f, "}\n}\n");
}

void ExportMapAsBrushPrimitives(const char *filename)
{
    FILE *f;
    int i;
    bspbrush_t *b;
    parseMesh_t *p;
    parseTrisoup_t *td;
    epair_t *ep;

    _printf("--- ExportMapAsBrushPrimitives: writing %s ---\n", filename);

    f = fopen(filename, "wb");
    if (!f)
    {
        Error("ExportMapAsBrushPrimitives: Can't write %s\n", filename);
    }

    for (i = 0; i < num_entities; i++)
    {
        entity_t *ent = &entities[i];

        if (!ent->epairs)
        {
            continue;
        }

        fprintf(f, "// Entity %i\n{\n", i);

        for (ep = ent->epairs; ep; ep = ep->next)
        {
            fprintf(f, "\"%s\" \"%s\"\n", ep->key, ep->value);
        }

        for (b = ent->brushes; b; b = b->next)
        {
            WriteBrush(f, b);
        }

        for (p = ent->patches; p; p = p->next)
        {
            WritePatch(f, p);
        }

        for (td = ent->trisoups; td; td = td->next)
        {
            WriteTrisoup(f, td);
        }

        fprintf(f, "}\n");
    }

    fclose(f);
}
