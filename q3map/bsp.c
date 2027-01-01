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
#include "font_baker.h"
#include "../shared/json_parser.h"

#include "../libs/pakstuff.h"
#ifdef _WIN32
extern HWND hwndOut;
#endif

char tempsource[1024];

vec_t microvolume = 1.0;
qboolean nodetail;
qboolean fulldetail;
qboolean nowater;
qboolean onlyents;
qboolean optimizecollision;
qboolean leaktest;
qboolean verboseentities;
qboolean noCurveBrushes;
qboolean fakemap;
qboolean notjunc;
qboolean nomerge;
qboolean nofog;
qboolean bevelnosubdivide;
qboolean mergetrisoups = qtrue;
qboolean patchtris = qfalse;
modelExportFormat_t modelExportFormat = MODEL_EXPORT_NONE;
float    map2ModelScale = 1.0f;
float    patchtrisSubdivide = 0.0f;
qboolean nosubdivide;
qboolean testExpand;
qboolean showseams;
qboolean novis;
extern qboolean saveprt;
qboolean g_fast = qfalse;

qboolean guessUVs = qfalse;

char outbase[32];

// Visibility bridge prototypes
void LoadPortals(char *name);
void CalculateVisibility(qboolean mergeportals);
void Broadcast_Setup(const char *dest);
void Broadcast_Shutdown(void);

int entity_num;

/*
============
ProcessWorldModel

============
*/
void ProcessWorldModel(void)
{
    entity_t *e;
    tree_t *tree;
    bspface_t *faces;
    qboolean leaked;

    BeginModel();

    e = &entities[0];
    e->firstDrawSurf = 0; // numMapDrawSurfs;

    // Set default block size. This MUST happen before any FaceBSP call:
    // SelectSplitPlaneNum's forced block-boundary splits read blockSize
    // while the tree is built (facebsp.c). The old placement after the
    // tree rebuild was dead code - the key was parsed and echoed but
    // never consumed.
    VectorSet(blockSize, 1024, 1024, 1024);
    {
        const char *value = ValueForKey(&entities[0], "blocksize");
        if (value && value[0])
        {
            int s = sscanf(value, "%f %f %f", &blockSize[0], &blockSize[1], &blockSize[2]);
            if (s == 1)
            {
                blockSize[1] = blockSize[2] = blockSize[0];
            }
        }
    }
    _printf("block size = { %1.0f %1.0f %1.0f }\n", blockSize[0], blockSize[1], blockSize[2]);

    // check for patches with adjacent edges that need to LOD together
    PatchMapDrawSurfs(e);

    // loading pass for misc_models (bakes transformations). func_trim and
    // decimation only see the misc_model range; trisoupDef instances are
    // appended afterwards and go straight into integration.
    int startInst, midInst, endInst;
    LoadTriangleModels(&entities[0], &startInst, &midInst);
    PerformMeshCSG(startInst, midInst);
    PerformMeshDecimation(startInst, midInst);
    LoadTrisoupDefModels(&entities[0], &endInst);
    IntegrateTriangleModels(startInst, endInst, &entities[0]);

    // build an initial bsp tree using all of the sides
    // of all of the structural brushes
    faces = MakeStructuralBspFaceList(entities[0].brushes);
    tree = FaceBSP(faces);
    MakeTreePortals(tree);
    FilterStructuralBrushesIntoTree(e, tree);

    // see if the bsp is completely enclosed
    if (FloodEntities(tree))
    {
        // rebuild a better bsp tree using only the
        // sides that are visible from the inside
        FillOutside(tree->headnode);

        // chop the sides to the convex hull of
        // their visible fragments, giving us the smallest
        // polygons
        ClipSidesIntoTree(e, tree);

        faces = MakeVisibleBspFaceList(entities[0].brushes);
        FreeTree(tree);
        tree = FaceBSP(faces);
        MakeTreePortals(tree);
        FilterStructuralBrushesIntoTree(e, tree);

        // flood again to discard portals in the void (also matches
        // NetRadiant q3map2 ProcessWorldModel). Without this, every
        // unreachable leaf of the rebuilt tree receives a real vis
        // cluster and its portals are written to the .prt, inflating
        // cluster/portal counts toward the vis limits.
        FloodEntities(tree);
        FillOutside(tree->headnode);
        leaked = qfalse;
    }
    else
    {
        _printf("**********************\n");
        _printf("******* leaked *******\n");
        _printf("**********************\n");
        LeakFile(tree);
        if (leaktest)
        {
            Error("MAP LEAKED.");
        }
        leaked = qtrue;

        // chop the sides to the convex hull of
        // their visible fragments, giving us the smallest
        // polygons
        ClipSidesIntoTree(e, tree);
    }

    // Process all func_trisoup entities as part of the world model. The
    // entities were discarded in ProcessMapEntities (like func_group /
    // func_light) and only their indices were snapshotted; the cook reads
    // every key from the per-surface epair copies.
    for (int i = 0; i < numTrisoupEntities; i++)
    {
        ProcessFuncTrisoup(trisoupEntities[i]);
    }
    PrintFuncTrisoupSummary();

    // Global -patchtris cook: every remaining world patch becomes trisoup.
    // The func_trisoup and nosolid entity indices were snapshotted in
    // ProcessMapEntities so their patches keep their per-entity settings and
    // cook without collision twins.
    if (patchtris)
    {
        _printf("----- PromoteAllPatchesToTrisoups -----\n");
        PromoteAllPatchesToTrisoups(trisoupEntities, numTrisoupEntities,
                                    nonsolidGroupEntities, numNonsolidGroupEntities);
    }

    // save out information for visibility processing
    NumberClusters(tree);
    if (!leaked)
    {
        WritePortalFile(tree);

        if (!novis)
        {
            char portalfile[1024];
            portalfile[0] = '\0';
            if (!Q_AppendString(portalfile, sizeof(portalfile), source) ||
                !Q_AppendString(portalfile, sizeof(portalfile), ".prt"))
                Error("Portal filename is too long");
            _printf("--- Inline VIS ---\n");

            // 0. Explicitly set healthy defaults for VIS engine switches
            extern qboolean noPassageVis, passageVisOnly, mergevis, nosort;
            extern int testlevel;

            noPassageVis = qfalse;
            passageVisOnly = qfalse;
            nosort = qfalse;
            testlevel = 2;     // Default test level
            // mergevis is user-controlled via -vismerge (default qfalse);
            // do not stomp it here so the inline vis honors the switch.

            void FreeVisibility(void);

            // 1. Load the flat graph data from the just-written .prt file
            LoadPortals(portalfile);

            // 2. Execute the core visibility math with the default merge setting
            CalculateVisibility(mergevis);

            // 3. Cleanup VIS memory
            FreeVisibility();

            // 4. Clean up the bridge file (matching standard VisMain behavior)
            if (!saveprt)
            {
                remove(portalfile);
            }
        }
    }
    FloodAreas(tree);

    // Create collision brushes for triangle models
    CreateTriangleModelCollision(&entities[0]);

    // add references to the detail brushes
    FilterDetailBrushesIntoTree(e, tree);

    // create drawsurfs for triangle models
    AddTriangleModels(tree);

    // drawsurfs that cross fog boundaries will need to
    // be split along the bound
    if (!nofog)
    {
        FogDrawSurfs(); // may fragment drawsurfs
    }

    // subdivide each drawsurf as required by shader tesselation
    if (!nosubdivide)
    {
        SubdivideDrawSurfs(e, tree);
    }

    // merge together all common shaders on the same plane and remove
    // all colinear points, so extra tjunctions won't be generated
    if (!nomerge)
    {
        MergeSides(e, tree); // !@# testing
    }

    if (game->bevelEdges && !bevelnosubdivide)
    {
        ChopTjunctions(e);
    }

    if (game->bevelEdges)
    {
        BevelSurfaceEdges(e);
        MergeBevelStripsIntoParents(e);
        
#ifdef DECIMATE_PLANAR_WITH_MESHLIB
        {
            int numDecimated = 0;
            for (int i = e->firstDrawSurf; i < numMapDrawSurfs; i++)
            {
                if (DecimateSurfaceWithMeshLib(&mapDrawSurfs[i]))
                    numDecimated++;
            }
            qprintf("%6i trisoups optimized with MeshLib\n", numDecimated);
        }
#endif
        
        MergeParentedTrisoups(e);
    }

    if (mergetrisoups)
    {
        MergeAdjacentTrisoups(e);
        CleanupAllTrisoups(e);

        if (!nodecimateplanar)
        {
            DecimateAllTrisoups(e, qtrue);
        }
    }

    if (!notjunc && !(game->bevelEdges && !bevelnosubdivide))
    {
        FixTJunctions(e);
    }

    MakeEntityDecals(e);

    GenerateHalos(e);

    GenerateTrisoupUVs(e);
    GenerateDoublesideSurfaces(e);

    // allocate lightmaps for faces and patches
    AllocateLightmaps(e);

    // add references to the final drawsurfs in the apropriate clusters
    FilterDrawsurfsIntoTree(e, tree);

    EndModel(tree->headnode);

    FreeTree(tree);
}

/*
============
ProcessSubModel

============
*/
void ProcessSubModel(void)
{
    entity_t *e;
    tree_t *tree;
    bspbrush_t *b, *bc;
    node_t *node;
    e = &entities[entity_num];
    e->firstDrawSurf = numMapDrawSurfs;

    int startInst, midInst, endInst;
    LoadTriangleModels(e, &startInst, &midInst);
    PerformMeshCSG(startInst, midInst);
    PerformMeshDecimation(startInst, midInst);
    LoadTrisoupDefModels(e, &endInst);
    IntegrateTriangleModels(startInst, endInst, e);

    PatchMapDrawSurfs(e);

    // Create collision brushes for the submodel's triangle models
    CreateTriangleModelCollision(e);

    BeginModel();

    // Expand the bmodel bounds to include the loaded misc_model geometry.
    // Otherwise, the engine might cull the model because the misc_model is outside
    // the bounds of the original func_plat brushes.
    {
        int i, j;
        dmodel_t *mod = &dmodels[nummodels];
        for (i = e->firstDrawSurf; i < numMapDrawSurfs; i++) {
            mapDrawSurface_t *ds = &mapDrawSurfs[i];
            if (!ds->miscModel) continue;
            for (j = 0; j < ds->numVerts; j++) {
                AddPointToBounds(ds->verts[j].xyz, mod->mins, mod->maxs);
            }
        }
    }

    // just put all the brushes in an empty leaf
    // FIXME: patches?
    node = AllocNode();
    node->planenum = PLANENUM_LEAF;
    for (b = e->brushes; b; b = b->next)
    {
        bc = CopyBrush(b);
        bc->next = node->brushlist;
        node->brushlist = bc;
    }

    tree = AllocTree();
    tree->headnode = node;

    ClipSidesIntoTree(e, tree);

    // subdivide each drawsurf as required by shader tesselation or fog
    if (!nosubdivide)
    {
        SubdivideDrawSurfs(e, tree);
    }

        // merge together all common shaders on the same plane and remove
        // all colinear points, so extra tjunctions won't be generated
        if (!nomerge)
        {
            MergeSides(e, tree); // !@# testing
        }

        if (game->bevelEdges && !bevelnosubdivide)
        {
            ChopTjunctions(e);
        }

        if (game->bevelEdges)
        {
            BevelSurfaceEdges(e);
            MergeBevelStripsIntoParents(e);
            MergeParentedTrisoups(e);
        }

        if (mergetrisoups)
        {
            MergeAdjacentTrisoups(e);
            CleanupAllTrisoups(e);
            if (!nodecimateplanar)
            {
                DecimateAllTrisoups(e, qtrue);
            }
        }

    // add in any vertexes required to fix tjunctions
    if (!notjunc && !(game->bevelEdges && !bevelnosubdivide))
    {
        FixTJunctions(e);
    }

    MakeEntityDecals(e);

    GenerateTrisoupUVs(e);
    GenerateDoublesideSurfaces(e);

    // allocate lightmaps for faces and patches
    AllocateLightmaps(e);

    // add references to the final drawsurfs in the apropriate clusters
    FilterDrawsurfsIntoTree(e, tree);

    EndModel(node);

    FreeTree(tree);
}

/*
============
ProcessModels
============
*/
void ProcessModels(void)
{
    qboolean oldVerbose;
    entity_t *entity;

    oldVerbose = verbose;

    BeginBSPFile();

    for (entity_num = 0; entity_num < num_entities; entity_num++)
    {
        entity = &entities[entity_num];

        if (!entity->brushes && !entity->patches && !entity->trisoups)
        {
            continue;
        }

        qprintf("############### model %i ###############\n", nummodels);
        if (entity_num == 0)
            ProcessWorldModel();
        else if (!IsTrisoupEntityNum(entity_num))
            ProcessSubModel();

        if (!verboseentities)
            verbose = qfalse; // don't bother printing submodels
    }

    verbose = oldVerbose;

    extern int totalLightmappedShaders;
    _printf("%5i total lightmapped shaders\n", totalLightmappedShaders);
    _printf("%5i lightmaps allocated (%dx%d resolution)\n", numLightmaps, LIGHTMAP_WIDTH, LIGHTMAP_HEIGHT);
}

/*
============
Bspinfo
============
*/
void Bspinfo(int count, char **fileNames)
{
    int i;
    char source[1024];
    int size;
    FILE *f;

    if (count < 1)
    {
        _printf("No files to dump info for.\n");
        return;
    }

    for (i = 0; i < count; i++)
    {
        _printf("---------------------\n");
        strcpy(source, fileNames[i]);
        StripExtension(source);
        DefaultExtension(source, ".bsp");
        f = fopen(source, "rb");
        if (f)
        {
            size = Q_filelength(f);
            fclose(f);
        }
        else
            size = 0;
        _printf("%s: %i\n", source, size);

        LoadBSPFile(source);
        PrintBSPFileSizes();
        _printf("---------------------\n");
    }
}

/*
============
AllocateMapGeometryBuffers

Dynamic geometry tables shared by the full compile and the -onlyents
pass: LoadMapFile parses brushes, patches, and shader references through
these tables even when only the entities will be kept.
============
*/
static void AllocateMapGeometryBuffers(void)
{
    mapDrawSurfs = malloc(game->maxMapDrawSurfs * sizeof(mapDrawSurface_t));
    drawExtraSurfaces = malloc(game->maxMapDrawSurfs * sizeof(extraSurface_t));
    mapSurfaceToEmitted = malloc(game->maxMapDrawSurfs * sizeof(int));
    surfaceNeighbors = malloc(game->maxMapDrawSurfs * sizeof(surfaceNeighbor_t*));
    mapplanes = malloc(game->maxMapPlanes * sizeof(plane_t));
    mapIndexedShaders = malloc(game->maxMapBrushSides * sizeof(char[MAX_QPATH]));
    if (!mapDrawSurfs || !drawExtraSurfaces || !mapSurfaceToEmitted || !surfaceNeighbors || !mapplanes || !mapIndexedShaders)
        Error("Failed to allocate dynamic global surfaces for makebsp. Out of memory.");
    memset(surfaceNeighbors, 0, game->maxMapDrawSurfs * sizeof(surfaceNeighbor_t*));
    for (int i = 0; i < game->maxMapDrawSurfs; i++)
        mapSurfaceToEmitted[i] = -1;
}

/*
============
OnlyEnts
============
*/
void OnlyEnts(void)
{
    char out[1024];
    epair_t *preservedEpairs = NULL;
    epair_t *ep;

    out[0] = '\0';
    if (!Q_AppendString(out, sizeof(out), source) ||
        !Q_AppendString(out, sizeof(out), ".bsp"))
        Error("BSP filename is too long");
    LoadBSPFile(out);

    // LoadBSPFile only copies the raw entity lump bytes; parse them into
    // entities[] so the worldspawn key preservation below can actually
    // see the old compile's keys (fresh process: num_entities is 0 here
    // without this call, and the preservation silently no-ops).
    ParseEntities();
    
    // Preserve compiler-injected worldspawn keys from the existing BSP
    if (num_entities > 0)
    {
        for (ep = entities[0].epairs; ep; ep = ep->next)
        {
            if (!Q_stricmp(ep->key, "_lightingIntensity") ||
                !Q_stricmp(ep->key, "_lightmapImageSize") ||
                !Q_stricmp(ep->key, "_lightmapbits") ||
                !Q_stricmp(ep->key, "_q3map2_cmdline") ||
                !Q_stricmp(ep->key, "_q3map2_version") ||
                !Q_stricmp(ep->key, "_makebsp_version") ||
                !Q_stricmp(ep->key, "_makebsp_profile") ||
                (ep->key[0] == '_' && ep->key[1] == '_'))
            {
                epair_t *newep = malloc(sizeof(epair_t));
                newep->key = copystring(ep->key);
                newep->value = copystring(ep->value);
                newep->next = preservedEpairs;
                preservedEpairs = newep;
            }
        }
    }

    num_entities = 0;

    LoadMapFile(name);
    ParseDecalProjectors();
    SetModelNumbers();
    SetLightStyles();

    // Re-inject preserved keys into the newly parsed map worldspawn
    for (ep = preservedEpairs; ep; ep = ep->next)
    {
        SetKeyValue(&entities[0], ep->key, ep->value);
    }

    UnparseEntities();

    WriteBSPFile(out);
}


/*
================
InjectSunEntity

Finds the first sky shader with sun info and creates a light entity if needed
================
*/
void InjectSunEntity(void)
{
    int i;
    shaderInfo_t *si;
    entity_t *e;
    char buf[1024];

    // Check if a sun entity already exists
    for (i = 0; i < num_entities; i++)
    {
        if (ValueForKey(&entities[i], "sun")[0])
        {
            _printf("WARNING: Sun entity already exists, skipping shader injection.\n");
            return;
        }
    }

    // Scan unique shaders emitted into the BSP for any sky sun definitions
    for (i = 0; i < numShaders; i++)
    {
        // Only look at shaders that have the sky surface flag
        if (!(dshaders[i].surfaceFlags & SURF_SKY))
        {
            continue;
        }

        si = ShaderInfoForShader(dshaders[i].shader);
        if (!si)
        {
            continue;
        }

        // Check if it has any sun intensity defined
        if (si->sunLight[0] || si->sunLight[1] || si->sunLight[2])
        {
            if (num_entities >= MAX_MAP_ENTITIES)
            {
                _printf("WARNING: Could not inject sun entity, MAX_MAP_ENTITIES "
                        "reached.\n");
                return;
            }

            _printf("--- InjectSunEntity ---\n");
            _printf("Injecting sun entity from shader: %s\n", si->shader);

            e = &entities[num_entities];
            num_entities++;
            memset(e, 0, sizeof(*e));

            SetKeyValue(e, "classname", "light");
            SetKeyValue(e, "sun", "1");

            // Store the normalized direction vector to avoid precision loss
            snprintf(buf, sizeof(buf), "%f %f %f", si->sunDirection[0], si->sunDirection[1],
                    si->sunDirection[2]);
            SetKeyValue(e, "sun_dir", buf);

            // Store the color and intensity
            snprintf(buf, sizeof(buf), "%f %f %f", si->sunLight[0], si->sunLight[1], si->sunLight[2]);
            SetKeyValue(e, "color", buf);

            snprintf(buf, sizeof(buf), "%f", si->sunLightIntensity);
            SetKeyValue(e, "light", buf);

            // We only ever support ONE global sun direction in our engine
            break;
        }
    }
}

/*
============
main
============
*/
/*
============
ExportGameToJson
============
*/
int VisMain(int argc, char **argv);

/*
================
WriteSurfaceExtraFile

Writes per-surface metadata (radiosity fill mode, smoothing radius)
into a binary .srf sidecar file for the makelight.exe tool.
================
*/
static void WriteSurfaceExtraFile(const char *path)
{
    char srfPath[1024];
    char baseDir[1024];
    char cacheDir[1024];
    char baseName[256];
    FILE *f;

    ExtractFileBase(path, baseName);
    GetMapOutputDir(path, baseDir);
    
    if (!Q_ComposePath(cacheDir, sizeof(cacheDir), baseDir, "cache/"))
        Error("Surface cache path is too long");
    CreatePath(cacheDir);

    char leaf[260];
    snprintf(leaf, sizeof(leaf), "%s.srf", baseName);
    if (!Q_ComposePath(srfPath, sizeof(srfPath), cacheDir, leaf))
        Error("Surface extra path is too long");

    f = fopen(srfPath, "wb");
    if (!f)
    {
        _printf("WARNING: Could not write surface extra file %s\n", srfPath);
        return;
    }

    fwrite(&numDrawSurfaces, sizeof(int), 1, f);
    fwrite(drawExtraSurfaces, sizeof(extraSurface_t), numDrawSurfaces, f);

    // Trailing section: per-emitted-brush detail bitset for -optimizecollision.
    // makelight only reads the surface count and that many extraSurface_t
    // entries, so the appended section is ignored by older readers.
    {
        static const char magic[4] = { 'M', 'B', 'D', 'T' };
        int version = 1;
        int numBrushBytes = (numbrushes + 7) >> 3;
        unsigned char *bits = calloc((size_t)(numBrushBytes > 0 ? numBrushBytes : 1), 1);
        int bnum;

        if (bits)
        {
            for (bnum = 0; bnum < numbrushes; bnum++)
            {
                if (EmittedBrushDetail(bnum))
                    bits[bnum >> 3] |= (unsigned char)(1 << (bnum & 7));
            }
            fwrite(magic, 1, sizeof(magic), f);
            fwrite(&version, sizeof(int), 1, f);
            fwrite(&numbrushes, sizeof(int), 1, f);
            if (numBrushBytes > 0)
                fwrite(bits, 1, (size_t)numBrushBytes, f);
            free(bits);
        }
    }

    fclose(f);
}

static qboolean HasArg(const char *arg, int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], arg)) return qtrue;
    }
    return qfalse;
}

static void ParseWorldspawnKeys(int argc, char **argv)
{
    if (num_entities <= 0) return;
    entity_t *ent = &entities[0];
    const char *val;

    val = ValueForKey(ent, "_lightingIntensity");
    if (val[0]) {
        game->hdr8BitScale = (float)atof(val);
        if (game->hdr8BitScale <= 0.0f) game->hdr8BitScale = 1.0f; // basic sanity check
        _printf("Worldspawn override: _lightingIntensity = %f\n", game->hdr8BitScale);
    }

    val = ValueForKey(ent, "samplesize");
    if (val[0] && !HasArg("-samplesize", argc, argv)) {
        game->defaultSampleSize = atoi(val);
        if (game->defaultSampleSize < 1) game->defaultSampleSize = 1;
        _printf("Worldspawn override: default lightmap sample size = %dx%d units\n", game->defaultSampleSize, game->defaultSampleSize);
    }

    val = ValueForKey(ent, "enforcesamplesize");
    if (val[0] && !HasArg("-enforcesamplesize", argc, argv)) {
        game->enforceSampleSize = atoi(val) != 0;
        _printf("Worldspawn override: enforceSampleSize = %d\n", game->enforceSampleSize);
    }

    // resolve the global patch cook: CLI (-patchtris) > worldspawn key > game profile
    qboolean wsPatchtris = qfalse;
    val = ValueForKey(ent, "patchtris");
    if (val[0] && !HasArg("-patchtris", argc, argv) && modelExportFormat == MODEL_EXPORT_NONE) {
        wsPatchtris = qtrue;
        patchtris = (atoi(val) != 0 || !Q_stricmp(val, "true")) && Q_stricmp(val, "false");
        _printf("Worldspawn override: patchtris = %s\n", patchtris ? "true" : "false");
    }
    if (!patchtris && !wsPatchtris && game->patchtris) {
        patchtris = qtrue;
        _printf("patchtris: enabled by game profile\n");
    }

    val = ValueForKey(ent, "haloshader");
    if (val[0]) {
        game->haloShader = copystring(val);
        _printf("Worldspawn override: haloShader = %s\n", game->haloShader);
    }

    if (modelExportFormat != MODEL_EXPORT_NONE) {
        val = ValueForKey(ent, "map2model_scale");
        if (val[0]) {
            map2ModelScale = atof(val);
            if (map2ModelScale <= 0.0f)
                map2ModelScale = 1.0f;
        }
    }
}

static void PrintMapGeometryStatistics(void)
{
    int numPlanar = 0;
    int numPatches = 0;
    int numTrisoups = 0;
    int numTrisoupsPlanar = 0;
    int numTrisoupTriangles = 0;

    for (int i = 0; i < numMapDrawSurfs; i++)
    {
        mapDrawSurface_t *ds = &mapDrawSurfs[i];
        
        if (ds->patch)
        {
            numPatches++;
        }
        else if (ds->miscModel)
        {
            numTrisoups++;
            if (ds->planarDerived)
            {
                numTrisoupsPlanar++;
            }
            numTrisoupTriangles += (ds->numIndexes / 3);
        }
        else
        {
            numPlanar++;
        }
    }

    _printf("----- Map Geometry Statistics -----\n");
    _printf("%6i MST_PLANAR surfaces\n", numPlanar);
    _printf("%6i MST_PATCH surfaces\n", numPatches);
    _printf("%6i MST_TRIANGLE_SOUP surfaces\n", numTrisoups);
    _printf("%6i   ...derived from planar geometry\n", numTrisoupsPlanar);
    _printf("%6i total trisoup triangles\n", numTrisoupTriangles);
    _printf("-----------------------------------\n");
}

int main(int argc, char **argv)
{
    int i;
    double start, end;
    char path[1024];

    GetExecutablePath(argv[0]);
    DisableConsoleQuickEdit();

    _printf("Makebsp %s (%s) (c) 2026 Germán \"jal\" García and Id Software Inc.\n", MAKEBSP_VERSION, BUILD_INFO);
    _printf("Based on the original q3map by Id Software.\n");

    if (argc < 2)
    {
        Error("usage: q3map [options] mapfile");
    }

    // early check for connect so that early exits (like -info) can broadcast
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-connect") && i + 1 < argc) {
            Broadcast_Setup(argv[i + 1]);
            break;
        }
    }

    // check for general program options
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-info")) {
            Bspinfo(argc - (i + 1), argv + (i + 1));
            Broadcast_Shutdown();
            return 0;
        }

        if (!Q_stricmp(argv[i], "-convertKTX"))
        {
            if (i + 1 < argc)
            {
                ConvertKTX(argv[i + 1]);
                return 0;
            }
            else
            {
                Error("-convertKTX requires a file path argument");
            }
        }

        if (!Q_stricmp(argv[i], "-convertCRN"))
        {
            if (i + 1 < argc)
            {
                ConvertCRN(argv[i + 1]);
                return 0;
            }
            else
            {
                Error("-convertCRN requires a file path argument");
            }
        }
        if (!Q_stricmp(argv[i], "-fontatlas"))
        {
            if (i + 2 < argc)
            {
                const char *fontPath = argv[i + 1];
                int atlasSize = atoi(argv[i + 2]);
                int fontSize = 0;
                
                if (i + 3 < argc && argv[i + 3][0] != '-')
                {
                    fontSize = atoi(argv[i + 3]);
                }
                
                if (BakeFontAtlas(fontPath, atlasSize, fontSize))
                {
                    Broadcast_Shutdown();
                    return 0;
                }
                else
                {
                    Error("Failed to bake font atlas");
                }
            }
            else
            {
                Error("Usage: makebsp -fontatlas <fontfile.ttf> <atlas_size> [font_pixel_size]");
            }
        }
        if (!strcmp(argv[i], "-exportmodels")) {
            Broadcast_Shutdown();
            return 0;
        }
    }

    // Initialize game profile from JSON and CLI
    game = InitGame(argc, argv);

    // Configure the VFS package scanner for the profile's primary package
    // extension (".pk3" always remains enabled as fallback inside the scanner).
    SetPakExtension(game->pakExtension);

    // Pre-scan CLI for VFS path construction
    const char *cliPakPaths[MAX_VFS_PATHS];
    int numCliPakPaths = 0;
    const char *cliUserDirs[MAX_VFS_PATHS];
    int numCliUserDirs = 0;
    const char *cliBasePaths[MAX_VFS_PATHS];
    int numCliBasePaths = 0;
    const char *modGameDirs[MAX_VFS_PATHS];
    int numModGameDirs = 0;
    const char *baseGameDir = game->gameDir;

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-fs_pakpath") && i + 1 < argc)
        {
            if (numCliPakPaths < MAX_VFS_PATHS) cliPakPaths[numCliPakPaths++] = argv[i + 1];
            i++;
        }
        else if ((!strcmp(argv[i], "-userdir") || !strcmp(argv[i], "-fs_homepath")) && i + 1 < argc)
        {
            if (numCliUserDirs < MAX_VFS_PATHS) cliUserDirs[numCliUserDirs++] = argv[i + 1];
            i++;
        }
        else if ((!strcmp(argv[i], "-basepath") || !strcmp(argv[i], "-rootdir") || !strcmp(argv[i], "-fs_basepath")) && i + 1 < argc)
        {
            if (numCliBasePaths < MAX_VFS_PATHS) cliBasePaths[numCliBasePaths++] = argv[i + 1];
            i++;
        }
        else if ((!strcmp(argv[i], "-gamedir") || !strcmp(argv[i], "-fs_game")) && i + 1 < argc)
        {
            if (numModGameDirs < MAX_VFS_PATHS) {
                modGameDirs[numModGameDirs++] = argv[i + 1];
                AddActiveGamedir(argv[i + 1]);
            }
            i++;
        }
        else if (!strcmp(argv[i], "-connect") && i + 1 < argc)
        {
            Broadcast_Setup(argv[i + 1]);
            i++;
        }
    }

    // Default fallbacks if no CLI arguments provided
    if (numCliUserDirs == 0 && game->userDir && game->userDir[0])
        cliUserDirs[numCliUserDirs++] = game->userDir;
        
    if (numCliBasePaths == 0)
        cliBasePaths[numCliBasePaths++] = (game->rootDir && game->rootDir[0]) ? game->rootDir : ".";

    // 1. Pak Paths (Highest priority for searching and preferred write destination)
    for (i = 0; i < numCliPakPaths; i++)
    {
        AddVFSPath(cliPakPaths[i], "");
    }

    // 2. Mod GameDirs Layer
    // Mod directories take precedence over the base game directory, across both user and base paths
    for (int j = 0; j < numModGameDirs; j++)
    {
        for (i = 0; i < numCliUserDirs; i++)
            AddVFSPath(cliUserDirs[i], modGameDirs[j]);
        for (i = 0; i < numCliBasePaths; i++)
            AddVFSPath(cliBasePaths[i], modGameDirs[j]);
    }

    // 3. Base GameDir Layer (Deepest fallback)
    // Only add userdir/baseGameDir if we are not working on a mod.
    if (numModGameDirs == 0)
    {
        for (i = 0; i < numCliUserDirs; i++)
            AddVFSPath(cliUserDirs[i], baseGameDir);
    }
    
    // Always add the rootdir/baseGameDir as the final fallback for base game assets
    for (i = 0; i < numCliBasePaths; i++)
    {
        AddVFSPath(cliBasePaths[i], baseGameDir);
    }

    InitVFSWriteDir();

    // Check for tool modes after VFS is ready
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-visonly")) {
            VisMain(argc, argv);
            Broadcast_Shutdown();
            return 0;
        }
        if (!Q_stricmp(argv[i], "-heightmap")) {
            if (i + 1 < argc) {
                {
                    int p;
                    for (p = 0; p < numVFSPaths; p++)
                        if (!VFS_IsPk3Dir(p))
                            InitPakFile(vfsPaths[p], NULL);
                }
                ProcessHeightmap(argv[i + 1], argc - (i + 2), argv + (i + 2));
                Broadcast_Shutdown();
                return 0;
            } else {
                Error("-heightmap requires a path argument");
            }
        }
    }

    // do a bsp if nothing else was specified
    tempsource[0] = '\0';

    extern qboolean mergevis; // vis.c global, user-settable via -vismerge

    for (i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-tempname"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-tempname requires a string argument");
            strcpy(tempsource, argv[++i]);
        }
        else if (!strcmp(argv[i], "-threads"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-threads requires a numeric argument");
            numthreads = atoi(argv[i + 1]);
            i++;
        }
        else if (!strcmp(argv[i], "-freethreads"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-freethreads requires a numeric argument");
            freethreads = atoi(argv[i + 1]);
            if (freethreads < 0)
                freethreads = 0;
            i++;
        }
        else if (!strcmp(argv[i], "-v"))
        {
            _printf("verbose = true\n");
            verbose = qtrue;
        }
        else if (!strcmp(argv[i], "-nowater"))
        {
            _printf("nowater = true\n");
            nowater = qtrue;
        }
        else if (!strcmp(argv[i], "-nodetail"))
        {
            _printf("nodetail = true\n");
            nodetail = qtrue;
        }
        else if (!strcmp(argv[i], "-fulldetail"))
        {
            _printf("fulldetail = true\n");
            fulldetail = qtrue;
        }
        else if (!strcmp(argv[i], "-onlyents"))
        {
            _printf("onlyents = true\n");
            onlyents = qtrue;
        }
        else if (!strcmp(argv[i], "-optimizecollision"))
        {
            _printf("optimizecollision = true\n");
            optimizecollision = qtrue;
        }
        else if (!strcmp(argv[i], "-micro"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-micro requires a numeric argument");
            microvolume = atof(argv[i + 1]);
            _printf("microvolume = %f\n", microvolume);
            i++;
        }
        else if (!strcmp(argv[i], "-nofog"))
        {
            _printf("nofog = true\n");
            nofog = qtrue;
        }
        else if (!strcmp(argv[i], "-nosubdivide"))
        {
            _printf("nosubdivide = true\n");
            nosubdivide = qtrue;
        }
        else if (!strcmp(argv[i], "-leaktest"))
        {
            _printf("leaktest = true\n");
            leaktest = qtrue;
        }
        else if (!strcmp(argv[i], "-vismerge") || !strcmp(argv[i], "-mergevis"))
        {
            _printf("vismerge = true (merge visibility-equivalent clusters)\n");
            mergevis = qtrue;
        }
        else if (!strcmp(argv[i], "-verboseentities"))
        {
            _printf("verboseentities = true\n");
            verboseentities = qtrue;
        }
        else if (!strcmp(argv[i], "-nocurves"))
        {
            noCurveBrushes = qtrue;
            _printf("no curve brushes\n");
        }
        else if (!strcmp(argv[i], "-notjunc"))
        {
            notjunc = qtrue;
            _printf("no tjunction fixing\n");
        }
        else if (!strcmp(argv[i], "-noautocaulk"))
        {
            noautocaulk = qtrue;
            _printf("early face auto-caulking disabled\n");
        }
        else if (!strcmp(argv[i], "-beveledges"))
        {
            game->bevelEdges = qtrue;
            _printf("edge beveling enabled\n");
        }
        else if (!strcmp(argv[i], "-nobeveledges"))
        {
            game->bevelEdges = qfalse;
            _printf("edge beveling disabled\n");
        }
        else if (!strcmp(argv[i], "-bevelnosubdivide"))
        {
            bevelnosubdivide = qtrue;
            _printf("T-junction surface splitting before beveling disabled\n");
        }
        else if (!strcmp(argv[i], "-bevelconvexwidth"))
        {
            game->bevelConvexWidth = atof(argv[i + 1]);
            _printf("bevel convex width = %f\n", game->bevelConvexWidth);
            i++;
        }
        else if (!strcmp(argv[i], "-bevelconcavewidth"))
        {
            game->bevelConcaveWidth = atof(argv[i + 1]);
            _printf("bevel concave width = %f\n", game->bevelConcaveWidth);
            i++;
        }
        else if (!strcmp(argv[i], "-mergetrisoups"))
        {
            mergetrisoups = atoi(argv[i + 1]) != 0;
            _printf("adjacent trisoup merging = %d\n", mergetrisoups);
            i++;
        }
        else if (!strcmp(argv[i], "-patchtris"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-patchtris requires a numeric argument "
                      "(flattening error tolerance in world units)");
            patchtris = qtrue;
            patchtrisSubdivide = atof(argv[i + 1]);
            if (patchtrisSubdivide > 0.0f)
                _printf("patchtris: cooking all bezier patches "
                        "(error tolerance %f wu)\n",
                        patchtrisSubdivide);
            else
                _printf("patchtris: cooking all bezier patches "
                        "(tolerance from worldspawn/profile default chain)\n");
            i++;
        }
        else if (!strcmp(argv[i], "-map2obj"))
        {
            modelExportFormat = MODEL_EXPORT_OBJ;
            _printf("map2obj: compiling to OBJ model instead of BSP\n");
        }
        else if (!strcmp(argv[i], "-map2ase"))
        {
            modelExportFormat = MODEL_EXPORT_ASE;
            _printf("map2ase: compiling to ASE model instead of BSP\n");
        }
        else if (!strcmp(argv[i], "-nodecimateplanar"))
        {
            nodecimateplanar = qtrue;
            _printf("planar trisoup decimation disabled\n");
        }
        else if (!strcmp(argv[i], "-expand"))
        {
            testExpand = qtrue;
            _printf("Writing expanded.map.\n");
        }
        else if (!strcmp(argv[i], "-showseams"))
        {
            showseams = qtrue;
            _printf("Showing seams on terrain.\n");
        }
        else if (!strcmp(argv[i], "-tmpout"))
        {
            strcpy(outbase, "/tmp");
        }
        else if (!strcmp(argv[i], "-basepath") || !strcmp(argv[i], "-rootdir") ||
                 !strcmp(argv[i], "-fs_basepath"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("%s requires a directory path", argv[i]);
            i++; // Handled in pre-scan
        }
        else if (!strcmp(argv[i], "-userdir") || !strcmp(argv[i], "-fs_homepath") || !strcmp(argv[i], "-fs_pakpath"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("%s requires a directory path", argv[i]);
            i++; // Handled in pre-scan
        }
        else if (!strcmp(argv[i], "-gamedir") || !strcmp(argv[i], "-fs_game"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("%s requires a directory path", argv[i]);
            i++; // Handled in pre-scan
        }
        else if (!strcmp(argv[i], "-connect"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("%s requires an IP address", argv[i]);
            Broadcast_Setup(argv[++i]);
        }
        else if (!strcmp(argv[i], "-game"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-game requires a profile name");
            i++; // Handled in pre-scan
        }
        else if (!strcmp(argv[i], "-visonly") || !strcmp(argv[i], "-bsp"))
        {
            // Handled by mode switcher
        }
        else if (!strcmp(argv[i], "-novis"))
        {
            novis = qtrue;
            _printf("Inline visibility calculation disabled.\n");
        }
        else if (!strcmp(argv[i], "-saveprt"))
        {
            saveprt = qtrue;
            _printf("saveprt = true\n");
        }
        else if (!strcmp(argv[i], "-fakemap"))
        {
            fakemap = qtrue;
            _printf("will generate fakemap.map\n");
        }
        else if (!strcmp(argv[i], "-fast"))
        {
            g_fast = qtrue;
            game->bevelEdges = qfalse;
            mergetrisoups = qfalse;
            _printf("fast compilation mode enabled (disabling edge beveling and trisoup merging)\n");
        }
        else if (!strcmp(argv[i], "-samplesize"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-samplesize requires a numeric argument");
            game->defaultSampleSize = atoi(argv[i + 1]);
            if (game->defaultSampleSize < 1)
                game->defaultSampleSize = 1;
            i++;
            _printf("lightmap sample size is %dx%d units\n", game->defaultSampleSize, game->defaultSampleSize);
        }
        else if (!strcmp(argv[i], "-guessuvs"))
        {
            guessUVs = qtrue;
            _printf("Guessing optimal UV packing resolution\n");
        }
        else if (!strcmp(argv[i], "-enforceSampleSize"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-enforceSampleSize requires a 0|1 argument");
            game->enforceSampleSize = atoi(argv[++i]);
        }
        else if (!strcmp(argv[i], "-bsp"))
        {
            // Redundant, just to satisfy usage
        }
        else if (!strcmp(argv[i], "-lightmapimagesize"))
        {
            if (i + 1 >= argc || argv[i + 1][0] == '-')
                Error("-lightmapimagesize requires a numeric argument");
            int newSize = atoi(argv[i + 1]);
            if (newSize < 128) newSize = 128;
            if (newSize > 4096) newSize = 4096;
            int p = 128;
            while (p * 2 <= newSize) p *= 2;
            if (newSize - p > (p * 2) - newSize) p *= 2;
            newSize = p;

            if (newSize != game->lightmapSize) {
                game->lightmapSize = newSize;
            }
            i++;
        }
        else if (!strcmp(argv[i], "-externallightmaps"))
        {
            game->externalLightmaps = qtrue;
        }
        else
        {
            break;
        }
    }

    if (modelExportFormat != MODEL_EXPORT_NONE)
    {
        if (!patchtris)
        {
            patchtris = qtrue;
            _printf("model export: -patchtris patch cooking enabled "
                    "(tolerance from worldspawn/profile default chain)\n");
        }
        novis = qtrue;
        _printf("model export: inline visibility skipped\n");
    }

    if (g_fast && (game->bevelEdges))
    {
        _printf("Note: -fast mode enabled, disabling edge beveling.\n");
        game->bevelEdges = qfalse;
    }

    if (g_fast && mergetrisoups)
    {
        _printf("Note: -fast mode enabled, disabling trisoup merging.\n");
        mergetrisoups = qfalse;
    }

    if (i != argc - 1)
    {
        _printf("usage: q3map [-<switch> [-<switch> ...]] <mapname>\n"
                "\n"
                "Switches:\n"
                "   v              = verbose output\n"
                "   draw           = enable draw flag\n"
                "   nowater        = don't process water surfaces\n"
                "   nodetail       = ignore detail brushes\n");
        _printf("   fulldetail     = treat all brushes as structural\n"
                "   onlyents       = only update entities in an existing BSP\n"
                "   optimizecollision = prune redundant collision refs in an existing BSP\n"
                "   micro <V>      = set the micro volume threshold to V\n"
                "   nofog          = don't process fog volumes\n"
                "   nosubdivide    = don't subdivide large surfaces\n"
                "   leaktest       = abort on first leak found\n"
                "   verboseentities = verbose entity processing output\n");
        _printf("   nomerge        = don't merge brush faces\n"
                "   notjunc        = skip T-junction narrowing and fixing\n"
                "   noautocaulk    = disable early face auto-caulking\n"
                "   beveledges   = enable edge beveling for smooth corner lighting\n"
                "   nobeveledges = explicitly disable edge beveling\n"
                "   bevelnosubdivide = disable T-junction surface splitting before beveling\n"
                "   bevelconvexwidth  = size of the convex bevel strip (default 1.25)\n");
        _printf("   bevelconcavewidth = size of concave bevel strips (< 0 uses -bevelconvexwidth, 0 skips concave bevels)\n"
                "   mergetrisoups <0/1> = enable/disable global merging of adjacent triangle soups (default 1)\n"
                "   patchtris <F>       = cook all bezier patches to triangle soup\n"
                "                         at flattening error F world units\n"
                "                         (smaller = finer; 0 = worldspawn/profile default).\n"
                "                         The cook is also enabled by the game profile\n"
                "                         'patchtris' flag or the worldspawn 'patchtris' key\n"
                "   map2obj             = compile the map and export the result as\n"
                "                         OBJ/MTL instead of writing the BSP\n"
                "                         (patchtris cooking is always enabled;\n"
                "                          honors worldspawn 'map2model_scale' key)\n"
                "   map2ase             = same as map2obj, but export an ASE model\n"
                "                         (assimp-reader layout, single .ase file)\n"
                "   nodecimateplanar    = disable planar trisoup decimation pass\n"
                "   nosubdivide    = skip space subdivision\n"
                "   expand         = write out an expanded map (debugging)\n"
                "   showseams      = show seams on terrain surfaces\n"
                "   guessuvs       = figure out optimal texture resolution for trisoup before xatlas repacking\n");
        _printf(                "   visonly        = run visibility calculation only (requires .prt file)\n"
                "   novis          = skip inline visibility calculation\n"
                "   vismerge       = merge visibility-equivalent clusters during vis\n"
                "                    (faster vis on over-split maps, slightly coarser PVS)\n"
                "   tmpout         = write output files to /tmp\n"
                "   basepath <P>   = set the base filesystem path to P\n"
                "   game <G>       = set the active game profile to G\n"
                "   fakemap        = generate a fakemap.map after processing\n"
                "   fast           = fast compile (ignores q3map_maxsamplesize, disables beveling and trisoup merging)\n");
        _printf("   saveprt        = do not delete the .prt file after processing\n"
                "   samplesize <N> = set the default lightmap sample size to NxN\n"
                "\n"
                "   enforceSampleSize <0|1> = strictly follow shader/global sample size\n");

        if (i < argc)
        {
            Error("Unrecognized switch or extra argument '%s'", argv[i]);
        }
        else
        {
            Error("No map specified");
        }
    }

    _printf("Active game: %s (BSP format: %s)\n", game->arg, game->bspIdent);

    start = I_FloatTime();

    _printf("guessUVs: %s\n", guessUVs ? "true" : "false");

    ThreadSetDefault();
    // numthreads = 1;		// multiple threads aren't helping because of
    // heavy malloc use
    // Print active VFS paths
    {
        int p;
        for (p = 0; p < numVFSPaths; p++)
            _printf("vfsPath[%d]: %s\n", p, vfsPaths[p]);
        _printf("writedir: %s\n", writedir);
    }

    {
        int p;
        for (p = 0; p < numVFSPaths; p++)
            if (!VFS_IsPk3Dir(p))
                InitPakFile(vfsPaths[p], NULL);
    }

    strcpy(source, ExpandArg(argv[i]));
    StripExtension(source);

    // -onlyents preserves the geometry of the original compile, so all of
    // its byproducts (the .srf sidecar in the cache dir, the .prt/.lin
    // files) must survive too: makelight reads the sidecar afterwards and
    // the portal data stays valid since geometry is unchanged.
    if (!onlyents && !optimizecollision)
    {
        ClearCacheDirectory();

        // delete portal and line files
        path[0] = '\0';
        if (!Q_AppendString(path, sizeof(path), source) ||
            !Q_AppendString(path, sizeof(path), ".prt"))
            Error("Portal filename is too long");
        remove(path);
        path[0] = '\0';
        if (!Q_AppendString(path, sizeof(path), source) ||
            !Q_AppendString(path, sizeof(path), ".lin"))
            Error("Leak filename is too long");
        remove(path);
    }

    if (optimizecollision)
    {
        CollisionPruneBSP();
        Broadcast_Shutdown();
        return 0;
    }

    strcpy(name, ExpandArg(argv[i]));
    if (strcmp(name + strlen(name) - 4, ".reg"))
    {
        // if we are doing a full map, delete the last saved region map
        path[0] = '\0';
        if (!Q_AppendString(path, sizeof(path), source) ||
            !Q_AppendString(path, sizeof(path), ".reg"))
            Error("Region filename is too long");
        remove(path);

        DefaultExtension(name, ".map"); // might be .reg
    }

    //
    // if onlyents, just grab the entites and resave
    //
    if (onlyents)
    {
        // LoadMapFile fully parses the new map (brushes, patches, shader
        // lookups) even though only the entities will be kept, so the
        // dynamic geometry tables and the shader table must exist here too.
        AllocateMapGeometryBuffers();
        LoadShaderInfo();

        OnlyEnts();
        Broadcast_Shutdown();
        return 0;
    }

    //
    // start from scratch
    //
    BSP_AllocateForWrite();

    AllocateMapGeometryBuffers();

    LoadShaderInfo();

    // load original file from temp spot in case it was renamed by the editor on
    // the way in
    if (strlen(tempsource) > 0)
    {
        LoadMapFile(tempsource);
    }
    else
    {
        LoadMapFile(name);
    }

    ParseWorldspawnKeys(argc, argv);

    ParseDecalProjectors();

    SetModelNumbers();
    SetLightStyles();

    FilterDuplicateBrushes();
    AutoCaulkBrushes();

    ProcessModels();

    // Store the resolved compilation configuration in worldspawn for
    // makelight.exe and the engine. The standalone engine keys
    // (_lightingIntensity, _lightmapImageSize) are written by makelight
    // at the end of the lighting pass, when the lit BSP is produced.
    if (num_entities > 0)
    {
        InjectMakebspProfileKey(&entities[0], game);
    }

    InjectSunEntity();
    
    PrintMapGeometryStatistics();

    if (modelExportFormat == MODEL_EXPORT_OBJ)
    {
        Bsp2ObjFromCompiledState(source);
    }
    else if (modelExportFormat == MODEL_EXPORT_ASE)
    {
        Bsp2AseFromCompiledState(source);
    }
    else
    {
        EndBSPFile();
        WriteSurfaceExtraFile(source);
    }

    end = I_FloatTime();
    _printf("%5.0f seconds elapsed\n", end - start);

    // remove temp name if appropriate
    if (strlen(tempsource) > 0)
    {
        remove(tempsource);
    }

    FreeLightmaps();
    FreeFuncTrimOperators();

    Broadcast_Shutdown();

    return 0;
}
