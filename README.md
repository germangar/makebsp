# Makebsp

> [!NOTE]
> **Public Beta Available**: Pre-compiled binaries for Windows and Linux can be downloaded from the [Releases page](https://github.com/germangar/makebsp/releases).

Makebsp is a high-performance idTech 3 BSP compiler modernization based on the original id Software `q3map` source code.

## Table of Contents
- [💡 Key Features](#-key-features)
    - [1. High-Performance Ray Tracing (Intel Embree)](#1-high-performance-ray-tracing-intel-embree)
    - [2. 32-bit Floating Point Pipeline](#2-32-bit-floating-point-pipeline)
    - [3. Improved Model Support (misc_model)](#3-improved-model-support-misc_model)
    - [4. Automatic Edge Beveling](#4-automatic-edge-beveling)
    - [5. Deluxe Mapping V2](#5-deluxe-mapping-v2)
    - [6. Macro Ambient Occlusion (MAO)](#6-macro-ambient-occlusion-mao)
    - [7. Brush-to-Light Generation (func_light)](#7-brush-to-light-generation-func_light)
    - [8. In-Editor Configurable Surface Colors](#8-in-editor-configurable-surface-colors)
    - [9. Modernized Color & Lighting Models](#9-modernized-color--lighting-models)
    - [10. High-Quality 2D Filtering](#10-high-quality-2d-filtering)
    - [11. Customizable Game Profiles (JSON)](#11-customizable-game-profiles-json)
    - [12. Automatic Light Halos](#12-automatic-light-halos)
    - [13. Expanded Decal & Text Projection Pipeline](#13-expanded-decal--text-projection-pipeline)
    - [14. Prefab Import (misc_prefab)](#14-prefab-import-misc_prefab)
    - [15. TrisoupDef Primitives](#15-trisoupdef-primitives)
- [🛠 Recommended Workflow](#-recommended-workflow)
- [⚙️ Game Profiles (makebspdata)](#-game-profiles-makebspdata)
- [🎨 Shader Modifications](#-shader-modifications)
- [📦 Entity Keys Reference](#-entity-keys-reference)
    - [worldspawn](#entity-worldspawn)
    - [misc_model](#entity-misc_model)
    - [misc_prefab](#entity-misc_prefab)
    - [func_trim](#entity-func_trim)
    - [func_group](#entity-func_group)
    - [func_trisoup](#entity-func_trisoup)
    - [func_light](#entity-func_light)
    - [light](#entity-light)
    - [_decal](#entity-_decal)
    - [misc_decal](#entity-misc_decal)
    - [misc_text_decal](#entity-misc_text_decal)
- [💻 CLI Command Reference](#-cli-command-reference)
- [📸 Screenshots](#-screenshots)

---

> [!TIP]
> ### 🚀 Quick start: Typical Compilation Lines
> 
> `makebsp` and `makelight` are called separately. The first is responsible for BSP geometry and VIS portal generation (doing both by default), and the second is in charge of the lighting. Because they handle these tasks automatically, you do not need to pass legacy switches like `-bsp`, `-vis`, or `-light`.
> 
> Here are the most common build setups:
> 
> **FAST (For quick Work-In-Progress compilations)**:
> ```bash
> makebsp.exe -game <gamename> -leaktest -fast -samplesize 8 <mapname>
> makelight.exe -game <gamename> -fast <mapname>
> ```
> * **What `-fast` does in `makebsp`**: It ignores requests for high-resolution lightmaps (overriding `q3map_maxsamplesize`) and completely disables edge beveling to prioritize raw compilation speed.
> * **What `-fast` does in `makelight`**: It enables an optimized, rasterized voxelization mode with CSR filters, and forces a simplified, faster uniform path for radiosity calculations (skipping high-quality trisoup radiosity).
> 
> **DEFAULT (For standard, good quality compilations)**:
> ```bash
> makebsp.exe -game <gamename> <mapname>
> makelight.exe -game <gamename> <mapname>
> ```
> 
> **RELEASE (For the highest quality final releases)**:
> ```bash
> makebsp.exe -game <gamename> <mapname>
> makelight.exe -game <gamename> -upscale <mapname>
> makebsp.exe -game <gamename> -optimizecollision <mapname>
> ```
> * **Final step**: `-optimizecollision` runs on the already-lit BSP and rewrites it in place, removing collision fragments already covered by stronger or equal collision brushes. Run it after `makelight`, not before.

---
## 💡 Key Features

### 1. High-Performance Ray Tracing (Intel Embree)
The legacy BSP-traversal ray caster has been replaced with the industry-standard **Intel Embree 4.4.0** BVH builder and intersection kernels.
- **Unified Data Cache:** To maximize performance, the toolchain pre-calculates and caches the world-space origin and normal of every lightmap texel and volumetric voxel. This cached geometry is shared across all lighting stages (Direct, Radiosity, and Ambient), eliminating redundant coordinate reconstruction.
- **Intelligent Light Culling:** The tool uses an advanced culling system that calculates a light's physical "reach" based on energy intensity and a configurable `cutoff` threshold. The cutoff is auto-scaled with light intensity (`max(0.1, anchor * sqrt(intensity/300))`), so a single value serves both dim and powerful lights. This allows the ray tracer to ignore surfaces outside a light's influence radius with zero overhead.
- **Performance Gain:** The combination of Intel's highly optimized BVH kernels and our internal geometric caching results in a 10x performance gain during the ray tracing phase compared to traditional tools.

### 2. 32-bit Floating Point Pipeline
- **Internal Buffers:** All lighting data (luxels, light grid) is accumulated in float32 buffers to prevent rounding artifacts and light clipping.
- **Dynamic Normalization:** Final 8-bit output conversion is deferred allowing for superior tonemapping and highlight compression.

### 3. Improved Model Support (misc_model)
`misc_model` entities are no longer second class citizens. They are fully integrated into the world geometry.
- **Omnidirectional Lightmapping:** Triangle soups receive high-quality, seamless lightmaps. The UV-to-world rasterizer preserves the integrity of the mesh regardless of its topology.
- **Automatic Collision (HACD):** Every model placed into the map is solid by default. Optimized convex collision hulls are automatically generated using the **HACD (Hierarchical Approximate Convex Decomposition)** algorithm.
- **Solid and Lightmapped by Default:** Unless explicitly disabled in the shader, all models are solid and lightmapped just like world brushes.
- **Modelgroups:** `misc_model`s can be part of `func_*` entities through them, bundling their visuals and collision seamlessly.
- **Supported Formats:**:
    - **Wavefront:** `.obj` (+ `.mtl`)
    - **Autodesk:** `.fbx`, `.ase`
    - **glTF:** `.gltf`, `.glb`
    - **Quake:** `.md3`, `.md5`
    - **LightWave:** `.lwo`
    - **Inter-Quake Model:** `.iqm`

### 4. Automatic Edge Beveling
A highly requested feature that visually rounds the sharp edges of structural and detail brushes, creating a bevel effect.
- **Natural Highlights:** Prevents the classic "razor sharp" look of early 3D engines and naturally catches specular highlights on corners.
- **Deep Control Hierarchy:** Bevel width and concave/convex joint separation can be controlled globally via CLI or JSON profiles, overridden per-material in `.shader` files, or finely tuned on a per-entity basis using entity keys.
- **T-Junction Preservation:** Integrates perfectly with the engine's T-junction fixing logic to guarantee watertight, crack-free meshes even after subdivision and corner contraction.
- **Geometry Optimization (Trisoup Conversion):** As a byproduct of the beveling pass, fragmented planar surfaces are automatically promoted and merged into larger, continuous triangle soups. This significantly reduces draw calls and ensures seamless lightmap filtering across complex brushwork that would otherwise be split into hundreds of individual surfaces.

### 5. Deluxe Mapping V2
An improved, irradiance-preserving deluxe mapping system.
- **Iterative Accumulation:** Light directions are resolved during each contribution, preventing "rim bloom" artifacts[1] and ensuring stable directional highlights even in areas with opposing light sources.
- [1] It's not possible to fully eliminate them. They're part of the nature of deluxemapping, but they happen less often and the smooth filter can hide them when they happen.

### 6. Macro Ambient Occlusion (MAO)
A new volumetric ambient occlusion pass computes spatial "openness" for both the light grid and lightmaps.
- **Atmospheric Depth:** Large-scale features (caves, corridors, plazas) naturally darken or brighten based on their enclosure, grounding objects in the environment without requiring thousands of point lights.
- **Bent Normals:** Per-texel ambient energy includes a directional hint (Bent Normal), ensuring normal maps respond correctly to the primary direction of incoming ambient light.

### 7. Brush-to-Light Generation (func_light)
The `func_light` entity allows mappers to create complex light setups directly from brush geometry without any shader scripting.
- **Surface & Spot Lights:** Any brush surface can be instantly turned into an emissive light source or a spotlight emitter.
- **Ease of Use:** Mappers can control light intensity, color, and attenuation directly via entity keys, making high-quality emissive lighting accessible without modifying assets.
- **Render-Only Fixtures:** The `nosolid` key (aliases: `nonsolid`, or `collisiontype none`/`nosolid`/`nonsolid`/`0`) makes a func_light's brushes non-solid while fully preserving rendering and light emission.


### 8. In-Editor Configurable Surface Colors & Transparency
Mappers can now tint and recolor materials, as well as control surface transparency/alpha, directly within the map editor without having to author duplicate shader files (the shader must have been created for this purpose, tho).
- **Entity Level Tinting & Transparency:** By applying the `vertexcolor` and/or `vertexalpha` keys to entities like `misc_model`, `func_group`, `func_trisoup`, `func_light`, or decals, the compiler automatically overrides the vertex colors and alpha of all associated surfaces.
- **Independent Alpha Override:** The `vertexalpha` key can be used alone without `vertexcolor`, allowing objects to retain their dynamic vertex lighting calculations while overriding their transparency.
- **Workflow Efficiency:** This allows for rapid iteration and material reuse. For example, a single "car" model or "crate" brushwork group can be placed multiple times in a map, each tinted a different color or given semi-transparency exclusively via entity keys.


### 9. Modernized Color & Lighting Models
- **Global Color Pipeline:** A unified color parser supports floating-point RGB (0..1), integer RGB (0..255), and Hexadecimal codes (`#RRGGBB`).
- **Artistic Integrity:** The compiler no longer automatically normalizes light colors. This preserves the original brightness and "mood" intended by the mapper.
- **Advanced Shading Models:** Support for industry-standard attenuation models (Inverse-Square, Unreal, Smoothstep) and shading kernels (Half-Lambert, Quadratic).

### 10. High-Quality 2D Filtering
Post-process lightmap filtering has been rebuilt for maximum quality and seamlessness across geometry charts.
- **Stitch Filtering:** The toolchain automatically identifies adjacent surfaces sharing world-space edges (partners) and performs cross-surface bilinear sampling to eliminate visible seams.
- **Volumetric Filtering:** Specialized world-space filtering for complex "triangle soup" (models) ensures smooth lighting gradients even on meshes with disconnected UV islands.
- **Kitbashing (Smooth Groups):** Mappers can group disjoint or intersecting `misc_model` entities using the `smoothgroup` key, blending their volumetric lightmaps as if they were a single continuous mesh.
- **Per-Surface Customization:** Mappers can override the global smoothing settings on a per-entity basis using the `smooth` key, allowing for sharper shadows on some objects and softer, more diffuse lighting on others.
- **GPU Acceleration:** All filtering and anti-aliasing passes are fully GPU-accelerated via OpenCL, allowing for high-quality multi-pass smoothing without significant compile-time penalties.

### 11. Customizable Game Profiles (JSON)
Externalized game-specific configurations into customizable JSON profiles.
- **Engine Adaptability:** Mappers can easily define new profiles for different game engines, specifying unique BSP versions, lump counts, and hard limits (max verts/indexes).
- **Global Defaults:** Every lighting parameter—including default lightmap sizes, shading models and their soft biases (`shadingSoftBias` / `sunSoftBias`), and attenuation curves—can be tuned per game profile to ensure consistent results across different projects.

### 12. Automatic Light Halos
Spotlights and directed light sources can now automatically generate volumetric "halos" (billboards) to simulate atmospheric scattering.
- **Dynamic Sizing:** Halo dimensions are automatically calculated based on the light's intensity and radius, ensuring the visual effect matches the physical light cone.
- **Shader Control:** Mappers can override the default halo effect using the `haloshader` key or disable it entirely for specific lights. The halo size can also be controlled with the `haloscale` key.
- **Vertex Color Integration:** Halos inherit their color from the light source.

### 13. Expanded Decal & Text Projection Pipeline
Decal authoring and surface projections have been extensively overhauled and modernized with powerful new workflows:
- **Multi-Brush & Patch Decals (`_decal`):** A single `_decal` entity can now contain multiple brushes as well as curved Bezier patches as its projection source, automatically deriving projection planes and unified bounding frustums.
- **Geometry-Free Decals (`misc_decal`):** A pure point entity that projects a 2D quad decal directly onto world geometry, patches, and `misc_model` meshes without requiring in-map brush or patch construction in the editor. Supports custom dimensions, scale, distance/depth, rotation, targeting, and `decalgroup` filtering.
- **Dynamic Text Decals (`misc_text_decal`):** Generate lightmapped text decals directly from strings using TrueType font atlas descriptors. Supports configurable font size/height, tracking (character spacing), horizontal alignment (`left`, `center`, `right`), vertical alignment (`baseline`, `top`, `center`, `bottom`), custom tinting, and opacity.
- **Curvature-Adaptive Extrusion & Decimation:** Projected decal meshes automatically apply curvature-biased normal extrusion and MeshLib polygon decimation to eliminate Z-fighting artifacts on curved surfaces while keeping geometry clean and efficient.

### 14. Prefab Import (misc_prefab)
Prefab `.map` files can be placed directly in the host map and are expanded into ordinary map content at compile time, before the normal `_decal`, `func_trim`, `func_light`, `func_trisoup`/`func_group`. There is no separate prefab format in the compiled BSP: the imported brushes, patches, models, lights, and decals compile exactly as if they had been authored in the host map.
- **Instance Isolation:** Target names are namespaced per instance, so repeated placements never collide with the host map or with each other..
- **Prefab-Level Modifiers:** The `nosolid` and `forcedetail` keys apply non solid and/or detail behavior to the whole instance, and the `vertexcolor` key tints every vertexcolor-capable entity inside the prefab.
- **Supported Content:** `func_group`, `func_trisoup`, `func_light`, `func_trim`, `_decal`, `misc_model`, `misc_decal`, `misc_text_decal`, `target_position`, `info_notnull`, and `light`/`lightJunior`.

### 15. TrisoupDef Primitives
Makebsp parses the native `trisoupDef` primitive authored by MakeRadiant: an OBJ-flavoured polygon mesh stored inside a map entity, with exact polygon loops, quad diagonal choices, per-corner UVs and normals, and an authored collision type ([format specification](https://github.com/TeamForbiddenLLC/netradiant-custom-warfork/blob/master/docs/extended-map-specs/trisoupDef.md)).
- **Model Pipeline Integration:** Each `trisoupDef` is converted at model-load time into a `misc_model` instance, reusing the normal triangle-soup integration, collision generation and surface emission paths unchanged. Authored trisoups are never decimated.
- **Tessellation:** Polygon faces are fan-tessellated using the authored quad diagonal and any per-triangle winding overrides from the extension lines; zero-area triangles are skipped.
- **Authored UVs and Normals:** Per-corner `vt` values are used as stored (`(0,0)` when a face has no UVs). Per-corner `vn` normals are normalized and copied to the output vertices when present; faces without authored normals get a flat normal derived from the triangle winding.
- **Collision Type:** The header `collisionType` (0=None, 1=Object, 2=Wrap, 3=Terrain, 4=Extrude, 5=ObjectDetail, 6=WrapDetail) is applied as an explicit override, so `None` suppresses collision and out-of-range values fall back to Extrude with a warning. Entity-level `nosolid`/`collisiontype` keys still override the header, exactly like `misc_model`.
- **Entity Origin:** Vertex positions are origin-adjusted like brushes and patches (the entity `origin` is subtracted), so `trisoupDef` primitives work inside moving entities such as `func_mover`.

---

## 🛠 Recommended Workflow

To achieve the best results and maintain organized projects, it is recommended to follow the configuration hierarchy of the toolchain:

### 1. Game Profile (Global Defaults)
The JSON files in the `makebspdata/` directory should define the **baseline standards** for your project. This includes engine-specific limits and the general "look" of the lighting that should apply to all maps in that game. 

### 2. Worldspawn (Map-Specific Setup)
The **Worldspawn entity** should be used to define map-specific lighting and surface treatments. Any key set in the Worldspawn (e.g., `samplesize`, `ambient`, `shading`, `radiosity`,  `deluxe`) will override the defaults in the game profile. This allows each map to have its own unique atmospheric character without changing the compiler's global configuration.

### 3. CLI Arguments (Build Modifiers)
Command-line arguments should be treated as **build-specific modifiers**. Use them to toggle between "fast" development builds and "high-quality" final bakes. For example:
- **Dev Build:** Use `-fast` (which ignores high-resolution lightmap requests in `makebsp` and forces fast rasterized voxelization in `makelight`) or a larger `-samplesize` via CLI to get quick feedback.
- **Final Build:** Use `-upscale` or smaller `-samplesize` to maximize fidelity for the release version, then run `makebsp -optimizecollision <mapname>` after `makelight` to strip redundant collision refs from the lit BSP.

By following this hierarchy, your map source files (`.map`) remain portable and consistent, while you retain the flexibility to control the compile-time/quality tradeoff on a per-build basis.

Global settings follow **game profile < worldspawn < CLI**. Entity-specific overrides are exceptions scoped to the object that carries them and therefore sit above the global configuration for that object: **game profile < worldspawn < CLI < entity key**. For example, a light entity's `softbias` overrides the global/CLI shading bias for that light, while unrelated lights continue to use the global value.

> **A Note on Sky Shaders and Lighting**<br>
> It is **highly recommended not to configure lighting directly inside your sky shaders** (e.g., using `q3map_surfacelight` or `q3map_sun`). 
> - **Ambient Overlap:** The tool automatically calculates directional ambient irradiance from surfaces exposed to the sky (via the `ambient_sky` worldspawn key). If your sky shader also emits surface light, these two systems will overlap and blow out your lighting.
> - **Sun Entities:** For sunlight, use a standard `light` entity and set the `sun` key to `1` (or add `-sun` to the entity name/class depending on your editor's setup). This produces the exact same result as a shader-based sun but allows you to control the sun's direction, color, and intensity on a per-map basis without needing to duplicate and modify shader files for every new map.

---

## ⚙️ Game Profiles (makebspdata)

The compiler uses a flexible, data-driven profile system powered by `.json` files located in the `makebspdata/` directory. By default, the compiler provides two core profiles: `qfusion.json` and `quake3.json`. 

You can load a specific game profile at compile time using the `-game <name>` CLI argument.

### 1. Atomic Overrides (Sparse Loading)
The game profile parser is designed around **atomic loading**. When a `.json` profile is loaded, the compiler establishes the default QFusion settings in memory as a baseline. 

If your `.json` file only contains a few keys (e.g., just `"flareShader": "my_flare"`), the compiler will safely load your specific overrides while keeping all other default settings intact. A game profile does not need to list every single property to be valid.

### 2. Profile Inheritance (`"template"`)
To maximize modularity, profiles can inherit from one another using the `"template"` key. 
If your profile specifies `"template": "quake3"`, the compiler will automatically pause, load the entire `quake3.json` profile to establish a new baseline, and *then* apply your profile's specific keys on top.

```json
{
  "game": "my_mod",
  "template": "quake3",
  "bspVersion": 47,
  "flareShader": "textures/my_mod/custom_flare"
}
```
*Note: The compiler has built-in infinite loop protection. If two profiles try to inherit each other in a circle, the compiler will cleanly break the loop (at a depth of 4) and throw a warning.*

### 3. Custom Surface Parameters (`customSurfaceParms`)
The compiler no longer relies strictly on hardcoded C arrays for surface flags. Modders can inject custom engine-specific `surfaceparm` flags directly into the compiler through the game profile!

These parameters will be automatically recognized by the shader parser and mapped into the BSP surfaces.

```json
  "customSurfaceParms": [
    { "name": "nowalljump", "clearSolid": false, "surfaceFlags": "0x80000", "contentFlags": 0 },
    { "name": "forcefield", "clearSolid": true,  "surfaceFlags": 0, "contentFlags": "0x40000" }
  ]
```
- **Base Support**: Supports both standard decimal integers (e.g. `524288`) and hexadecimal strings (e.g. `"0x80000"`) for bit flags.
- **clearSolid**: If set to `true`, surfaces using this parameter will have the `CONTENTS_SOLID` flag automatically stripped from them.

---

## 🎨 Shader Modifications

List of additions and modifications made to shader parsing and features compared to the original q3map.

### New Shader Directives
- **q3map_vertexcolor <R G B>**: Overrides the vertex color for the surface (supports floating-point `0.0..1.0`, integer `0..255`, or `#RRGGBB` hex).
- **q3map_vertexalpha <value>**: Overrides the vertex alpha (transparency/opacity) for the surface (supports `0.0..1.0` float or `0..255` integer ranges).
- **q3map_surfacelight_glow <value>**: Sets the backface glow fraction for surface lights (enabled by default in CONTENTS_LAVA and CONTENTS_SLIME).
- **q3map_surfacelight_cutoff <value>**: Auto-scaled cutoff anchor for the surface light family: the discard budget applied to a reference light 300, scaled by the family's total emission.
- **q3map_surfacelight_energycutoff <value>**: Absolute energy threshold before the surface light is completely culled (legacy behavior, overrides the anchor).
- **q3map_surfacelight_fadeout <value>**: Percentage of the surface light's reach to use for a softness fade at the cutoff (0.0 to 1.0). Values above 0 override the game profile default; 0 falls back to it.
- **q3map_surfacelight_nodeluxe**: Prevents the surface light from influencing the deluxe map's directionality. Instead it will only contribute color/energy (to prevent bumpmap distortions caused by trim lights).
- **q3map_surfacelight_grid_ambientscale <value>**: Overrides this surface light's multiplier on its grid ambient contribution, beating the map-wide default (worldspawn `grid_ambientscale` / profile `lightgridAmbientScale`). Unset surfaces inherit the map default.
- **q3map_surfacelight_grid_directscale <value>**: Overrides this surface light's multiplier on its grid direct contribution, beating the map-wide default (worldspawn `grid_directscale` / profile `lightgridDirectScale`). Unset surfaces inherit the map default.
- **q3map_surfacelight_grid_maxambient <value>**: Absolute luma ceiling on this surface light's contribution to the volumetric ambient light grid, overriding the shared derived ambient budget. Unset surfaces use the shared budget.
- **q3map_surfacelight_grid_maxdirect <value>**: Absolute luma ceiling on this surface light's contribution to the volumetric direct light grid. Unset surfaces are uncapped.
- **q3map_backsplash_nodeluxe**: Prevents the surface light's backsplash from influencing the deluxe map's directionality.
- **q3map_deluxe_minangle <value>**: Alias: `q3map_deluxeminangle`. Overrides the minimum incidence angle threshold (in degrees, 0.0 to 89.0) for deluxemap directionality on this material. Useful for softening or clamping deluxemap angles on specific surfaces without changing global defaults.
- **q3map_lightColor <R G B>**: Alias for `q3map_lightRGB`. Sets the light emission color for the surface.
- **q3map_maxsamplesize <value>**: Enforces a minimum lightmap resolution (quality floor) by establishing a maximum limit on the surface's `samplesize` value. Ignored during `-fast` compilations.
- **q3map_minsmooth <value>**: Enforces a minimum lightmap smooth filter radius. It only acts if the global setting has a smaller smooth value than the requested minimum. Can be overridden by an entity's `smooth` key.
- **q3map_bevel_convexwidth <value>**: Overrides the width of the beveled strip generated on convex edges for this material.
- **q3map_bevel_concavewidth <value>**: Overrides the width of the beveled strip generated on concave (inner) joints for this material. Set to 0 to disable concave beveling.
- **q3map_doubleside**: Bare keyword with no argument (no `1`/`0`). Example (a lightmapped grate, converted from `cull none`):
  ```shader
  textures/grates/simplegrid
  {
      qer_editorimage textures/grates/simplegrid.png
      qer_alphafunc gequal 0.5
      surfaceparm trans
      surfaceparm nomarks
      surfaceparm alphashadow
      //cull none // q3map_doubleside creates a backside now.
      q3map_doubleside
      nopicmip

      {
          material textures/grates/simplegrid.png $blankBumpImage $whiteimage
          alphaFunc GE128
          depthWrite
      }
  }
  ```
  The `material` stage is modulated by the surface lightmap in Warfork/QFusion, so each side receives its own per-side lit lightmap. Opt-in, experimental per-side lighting for transparent, lightmapped single-sided surfaces (typically used with `surfaceparm trans`, `alphashadow`, or `lightfilter`). `makebsp` keeps the original surface and emits a compiler-generated reverse copy with opposite winding/normals, so each side gets an independent lightmap lit from its own normal. Intended for shaders with normal single-sided culling: `cull none` already renders both sides and makes this directive a silent no-op, so remove `cull none` when converting such a shader. Collision geometry is unchanged. Each eligible surface adds one lit draw surface; both `makebsp` and `makelight` must be rebuilt and used as a matched pair because the `.srf` sidecar format changed. The reverse copy is receiver-only and never added to shadow/filter tracing, so alphashadow/lightfilter geometry is not doubled. Generated decals, halos, flares, `q3map_backshader` surfaces, and generated collision helpers are not duplicated. Existing maps are unaffected unless a shader uses the directive.

### Color Handling
- **Global Application:** The new color processing pipeline applies globally. It works for shader commands (e.g., `q3map_lightRGB`, `q3map_lightColor`, `q3map_vertexcolor`) as well as entity keys (e.g., `color`, `_color`).
- **Format Autodetection:** The compiler automatically detects and parses colors provided in three formats:
  - Standard floating-point RGB (0.0 to 1.0)
  - Integer RGB (0 to 255)
  - Hexadecimal color codes (e.g., `#RRGGBB`)
- **No Color Normalization:** The compiler no longer automatically normalizes color vectors. The color values you specify are used exactly as intended, preserving the original brightness and artistic intent rather than artificially brightening the light emission.

### General Changes
- **Default Backsplash:** The default light backsplash for surface lights is now disabled (0.0) unless explicitly requested by the game profile, via the `q3map_backsplash` directive or the entity key 'backsplash'. Backsplash is enabled by default for spotlights.

### Stage / Pass Directives
- **material <image>**: Scanned inside rendering passes. This QFusion-specific keyword is recognized and its image will be used as a fallback to derive average surface colors and light colors if `qer_editorimage` or `q3map_lightimage` are not specified.

### Surface Parameters (`surfaceparm <parameter>`)
- **nosolid**: Acts as an alias for `nonsolid`. Clears the solid flag from the surface.

---

## 📦 Entity Keys Reference

> **Note on Underscore Prefixes:** This compiler ignores single underscore prefixes (`_`) on entity keys. For example, using `_color` is treated exactly the same as `color`, and `_shading` is treated the same as `shading`. This allows mappers to use standard Quake 3 convention keys interchangeably with our new parameters.

### Entity: worldspawn

**Lighting / Global Ambiance**
- **ambient**: Macro occlusion ambient light intensity. Default 0.
- **color**: Sets the global ambient color. Default 1 1 1.
- **ambient_sky**: The RGB color vector for the sky ambient light. Used for surfaces facing upwards, overriding the global color.
- **shading**: Global light shading mode. Valid modes are: halflambert, lambert, quadratic, doublequadratic, unreal. Default lambert.
- **shading_softbias**: Soft bias for the shading model's terminator wrap (`0.0` to `1.0`). Higher values wrap light around back-facing geometry (softer terminator). Defaults to the shading model's built-in default (`0.15` lambert/quadratic/doublequadratic/unreal, `0.25` halflambert). Explicitly set values are preserved when the shading model is overridden by CLI or game profile.
- **sunshading_softbias**: Soft bias specifically for the sun's terminator wrap (`0.0` to `1.0`). Defaults to the shading model's built-in default like `shading_softbias`, but can be tuned independently.
- **attenuation**: Global default distance falloff model for lights. Valid modes are: standard, soft, linear, unreal, smoothstep.
- **exposurefilter**: Global tonemapping exposure filter. Valid modes are: softknee, reinhard, filmic, linear (or off). Default reinhard.
- **saturation**: Global lightmap saturation multiplier (1.0 = normal, 1.5 = +50%, 0.0 = greyscale).
- **saturationramp**: Saturation contrast curve (prevents clipping in highlights/shadows). Valid modes are: filmic, power, halfpower, midtone, off.
- **cutoff**: Auto-scaled cutoff anchor (the discard budget for a reference light 300). Lights dimmer than the knee `300*(0.1/cutoff)^2` keep full default fidelity. Defaults to the game profile cutoff value (1.0).
- **energycutoff**: Absolute energy threshold before any light is completely culled (legacy behavior, overrides auto scaling globally).
- **fadeout**: Percentage of a light's reach to use for a softness fade (0.0 to 1.0). Defaults to the game profile fadeout value (0.05).
- **backsplashspot**: Default entity spotlight backsplash fraction (0.0 to 1.0).
- **backsplashsurface**: Default surface light backsplash fraction (0.0 to 1.0).
- **haloshader**: Global default shader to use for light halos. Set to "none" or "0" to disable them.
- **ambient_testradius**: Radius in world units to test for solid in macro-ambient occlusion (default: 512).
- **ambient_gatheradius**: Gather radius of light probes for spherical interpolation (default: 256).
- **ambient_gridscale**: Relative multiplier on the macro-ambient (MAO) contribution to the light grid (1.0 = the calibrated default; the raw-to-grid magnitude calibration is built in), scaling its ambient and directional splits as a unit. Defaults to the game profile value (`ambientGridScale`, qfusion default 1.0).
- **ambient_gridmaxluma**: Absolute per-component luma ceiling applied to the MAO grid contribution after scaling, preventing open, sky-lit cells from flooding the grid. Defaults to the game profile value (`lightgridMaoMaxLuma`, 72.0). Set to 0 to disable the cap.
- **grid_smoothambient**: Radius in world units for smoothing the ambient component of the light grid. Set to 0 to disable. Default 256.0.
- **grid_smoothambient_passes**: Number of iterative smoothing passes to apply to the ambient light grid. Default 4.
- **grid_smoothdirect**: Radius in world units for smoothing the directional component of the light grid. Default 128.0 (qfusion only) or 0.0 (disabled).
- **grid_smoothdirect_passes**: Number of iterative smoothing passes to apply to the directional light grid. Default 3.
- **grid_clamp_minambient**: Minimum luma floor applied to the final processed ambient light grid, as a percentage of the 8-bit display range (`255 * hdr8BitScale`). Cells below it are lifted toward the map ambient hue. Set to 0 to disable.
- **grid_clamp_maxambient**: Luma ceiling applied to the final processed ambient light grid, preserving its color. Set to 0 to disable.
- **grid_clamp_maxdirect**: Luma ceiling applied to the final processed direct light grid, preserving its color. Set to 0 to disable.
- **grid_ambientscale**: Map-wide default multiplier on the grid ambient contribution for all lights that don't carry their own `grid_ambientscale`. Defaults to the game profile value (`lightgridAmbientScale`, default 1.0). Per-light entity keys, surface shader keys (`q3map_surfacelight_grid_ambientscale`), and sidecar overrides win over it.
- **grid_directscale**: Map-wide default multiplier on the grid direct contribution for all lights that don't carry their own `grid_directscale`. Defaults to the game profile value (`lightgridDirectScale`, qfusion default 1.75; quake3 profile 0.2). Per-light entity keys and shader/sidecar overrides win over it.
- **_lightingIntensity**: [qfusion engine key] Custom fixed normalization scale for 8-bit LDR lightmap output.Defaults to 3.0
- **_makebsp_profile**: [engine key, compiler-injected] Single-line compilation configuration written to worldspawn by `makebsp` and refreshed by `makelight` at the end of its pass: one line of `-<field> <value>` tokens mirroring the JSON game profile field names (`-lightmapSize 2048 -hdr rgb8 -hdr8BitScale 3.00 -shading halflambert ...`, booleans as `1|0`, floats with 2 decimals). `makelight` boots from it: the lightmap atlas, sample size, hdr format and its 8-bit scale are hardlocked from the BSP stage, while every other field is re-resolved by `makelight`'s own profile/worldspawn/CLI and the key is re-injected with the final values. Survives `-onlyents` rebuilds. See `bsp_extended_capabilities.md` for the engine contract.
- **_q3map2_cmdline**: [engine key, makelight-injected] Legacy-compatibility provenance key: a flat q3map2-style command line (space-separated switches, no stage segments) simulating the compilation configuration for engines that read the q3map2 setup. Only fields with a real q3map2 equivalent are emitted (`-samplesize`, `-lightmapsize`, `-keeplights`, `-external`, `-deluxe`, `-lightanglehl 1`, and the `-sRGBtex`/`-sRGBcolor`/`-sRGBlight` colorspace toggles); profile fields without one are omitted. Written by `makelight` at the end of its pass, after the `_makebsp_profile` refresh.

**Lightmaps & Rendering Passes**
- **samplesize**: Global default lightmap sample size in game units (e.g., 16). Default depends on game profile (4 or 8).
- **deluxe**: Enable (1) or disable (0) deluxe mapping globally (direction maps). Default depends on game profile (1 or 0).
- **deluxe_minangle**: Minimum angle (in degrees) to blend deluxemaps (0 to 90). Higher value = softer bumpmapping. Default depends on game profile (15.0 or 40.0). Can be overridden per-material using `q3map_deluxe_minangle`.
- **supersample**: Global supersampling trace radius (e.g., 0.5 or 2.0). Defaults to 0 (disabled). Exceeding 8.0 is not recommended.
- **smooth**: Global lightmap smooth filter radius. Defaults to 0.35. Set to 0.0 to disable global smoothing.
- **smoothpasses**: Number of smoothing passes applied to the lightmaps. Defaults to 4.
- **antialiasing**: Number of global antialiasing passes. Defaults to 0 (disabled)

**Radiosity (Bounce Light)**
- **radiosity**: Global radiosity (bounced light) intensity. Defaults to 1.0. Set to 0 to disable radiosity.
- **rad_color_ratio**: Radiosity color transfer (how much the texture color tints the bounce light). Default 1.0. When using ambient lighting reducing 'rad_color_ratio' transfers the ambient sky color into the radiosity light.
- **rad_interval**: Radiosity surface voxelization interval/grid size. Default 4. Must be a factor of 2. The bigger the faster the radiosity passes, but it impacts the intensity.
- **rad_ao_intensity**: Ambient Occlusion intensity multiplier (0.0 to 1.0) applied during the first radiosity pass. This is the small scale occlusion shading visible on corners and holes. The bigger value, the darker the occlusion shadows. Default 0.5.
- **rad_ao_min**: Minimum ambient occlusion fade distance. Default 0 world units. The ambient occlusion will fade from rad_ao_intensity at rad_ao_min to 0.0 at rad_ao_max.
- **rad_ao_max**: Maximum ambient occlusion fade distance. Default 24 world units.
- **rad_gridscale**: Multiplier on the radiosity (bounced light) contribution to the light grid's ambient component. Defaults to the game profile value (`rad_gridscale`, qfusion default 1.5).

**Geometry & BSP**
- **blocksize**: Global size of BSP map splitting blocks (e.g., 1024).
- **enforcesamplesize**: Forces makebsp to subdivide brushes to match the requested lightmap sample size. Integer boolean (1 or 0). Default 1.
- **patchtris**: Enables the global patch cooking: every world bezier patch is converted to triangle soup as if wrapped in a `func_trisoup` (0/1). Tolerance comes from the worldspawn `trisoup_subdivide` key or the game profile default. Equivalent to the `-patchtris` CLI switch, which still wins over this key. Defaults to the game profile `patchtris` flag (off).
- **bevel_convexwidth**: Global override for the width of the convex bevel strips on worldspawn brushes.
- **bevel_concavewidth**: Global override for the width of the concave bevel strips on worldspawn brushes.

### Entity: misc_model

**User keys**
- **smooth**: lightmap smooth filter radius to use on this model.
- **smoothgroup**: Groups disjoint or intersecting models together. Models sharing the same `smoothgroup` name will share their volumetric lightmap smoothing passes, eliminating lighting seams between kitbashed pieces.
- **vertexcolor**: Overrides the vertex color for all surfaces of this model instance.
- **vertexalpha**: Overrides the vertex alpha (opacity) for all surfaces of this model instance (`0.0` = fully transparent, `1.0` = fully opaque, or `0..255`). Can be used independently to preserve vertex lighting while setting transparency.
- **upscale**: Enable or disable raytracing at 2x lightmap resolution.
- **supersample**: Supersampling radius override for the model's lightmaps.
- **lightmapscale**: Entity-level scaling factor for lightmap resolution on the model (clamped between 0.01 and 16.0).
- **forceuvgen**: Enable (default) or disable to force generating new lightmap UVs from scratch. Disabled uses the model UVs.
- **collisiontype**: Overrides how the model's collision mesh is generated. Supported values:
  - `object` *(default)*: Standard hierarchical convex decomposition (HACD) for solid props with distinct geometric parts. Think of it as clipping. It adjusts to the model shape, but not tight.
  - `wrap`: Loose/soft-wrap convex decomposition (HACD) creating a smooth outer envelope around complex organic or vehicle meshes. Recommended for small objects the player would step over.
  - `extrude`: Solid per-polygon extruded collision prisms deflated along smoothed vertex normals with Minkowski edge bevels. Adjusts to the trisoup at a cost of performance and more prone to glitch. Ideal for thin sheets, architectural details, pipes, or hollow/concave meshes.
  - `objectdetail`: Dual-mode collision combining detailed extruded solid geometry (for accurate weapon/bullet hits) with an outer 'object type' playerclip HACD hull for smooth player traversal.
  - `wrapdetail`: Dual-mode collision combining detailed extruded solid geometry (for accurate weapon/bullet hits) with an outer 'wrap type' playerclip hull for smooth player traversal over complex props.
  - `terrain`: Extruded collision geometry for terrain meshes.
  - `none` (aliases: `nosolid`, `nonsolid`): Completely disables collision generation for the model.
- **Collision surface properties**: Generated collision hulls use a synthetic, non-drawing clip shader derived from the material used by the collision mesh. Gameplay surfaceparms such as `slick`, `ladder`, `noimpact`, `nomarks`, `flesh`, `metalsteps`, `nosteps`, `nodamage`, `dust`, and custom profile flags are retained for engine traces. Rendering and lighting state (texture, passes, translucency, alpha shadows, lightfilters, lightmaps, surface-light emission, and dynamic-light behavior) is not inherited by the collision helper.
- **castshadows**: Enable (1) or disable (0) the entity's geometry from casting shadows into the lightmap. Default 1.
- **modelgroup**: Links this `misc_model` to a brush model entity (like `func_plat` or `func_door`). When set to the same `modelgroup` name as a parent brush entity, the model's visuals and automatically generated collision hulls are bundled with the brush model and move seamlessly with it.
- **decalgroup**: Used by `_decal` entities. If the `_decal` entity specifies a `decalgroup`, its projection will only be applied to brushes, patches, and models that share the exact same `decalgroup` name.
- **maxtriangles**: Sets a maximum budget for the number of triangles for this instance. If the model exceeds this budget, it will be automatically decimated to meet its triangles quota (as far as the decimation doesn't deform the model beyond recognition).

**Editor keys**
- **model**: The path to the 3D model file to load.
- **origin**: The base translation/position of the model in the world (X Y Z).
- **angles**: The rotation of the model (Pitch Yaw Roll).
- **modelscale**: A uniform scaling factor applied to all axes (defaults to 1.0).
- **modelscale_vec**: A non-uniform scaling vector (X Y Z). If set to 0 0 0, it falls back to modelscale.

### Entity: misc_prefab

Places another `.map` file (a prefab) into the host map. The prefab is expanded into normal map content during compilation and the `misc_prefab` entity itself never reaches the output BSP. Imported entities keep their own keys and behave exactly like authored host entities (for example, a prefab `func_trisoup`'s `shadeangle` is preserved), with length-based keys rescaled by the instance scale where applicable.

**Placement keys**
- **prefab**: Path to the prefab `.map` source (required). Resolved through the normal VFS search paths, then relative to the host map's directory.
- **origin**: Placement origin (X Y Z). Default `0 0 0`.
- **angles**: Full rotation (Pitch Yaw Roll) applied to the whole instance. If omitted, the yaw-only **angle** key is used instead. Default `0 0 0`.
- **modelscale**: Uniform positive scale applied to the whole instance. Default `1`. Non-uniform `modelscale_vec` is not supported and is ignored with a warning.

**Instance modifier keys**
- **nosolid**: Forces collision off for the entire instance, brushes, patches, misc_models... everything. Overrides any per-entity collision settings inside the prefab.
- **forcedetail**: Applies the detail flag (`CONTENTS_DETAIL`, clearing `CONTENTS_STRUCTURAL`) to **every brush in the prefab**, regardless of which entity owns it in the source map file.
- **vertexcolor**: Applies the given color (same formats as the per-entity keys: float `R G B`, integer `0..255`, or `#RRGGBB`) to every entity inside the prefab that can carry a `vertexcolor` key (`func_group`, `func_trisoup`, `func_light`, `misc_model`, `_decal`, `misc_decal`, `misc_text_decal`, including the prefab's loose worldspawn geometry), overriding any per-entity `vertexcolor` inside the prefab. Entities that cannot carry vertex colors are untouched.
- **decalgroup**: Applies the given decal group tag to every surface-bearing entity in the prefab (`func_group`, `func_trisoup`, `func_light`, `func_trim`, `_decal`, `misc_model`, plus prefab decals and the loose worldspawn geometry). The value is kept exact (not namespaced) so host-map decals can target prefab content; if an entity already has its own `decalgroup`, the instance name is appended to its space/comma-separated list.
- **smoothgroup**: Applies the given smooth group to every surface-bearing entity in the prefab, including loose worldspawn geometry. Entities that already have a `smoothgroup` inside the prefab keep their own value.
- **modelgroup**: Links the prefab's `misc_model`s to one parent brush entity inside the prefab (the loose worldspawn geometry's `func_group`, or the first brush entity without its own `modelgroup`), namespaced per instance so repeated placements do not collide. Entities that already have their own `modelgroup`/`modelsgroup` keep it.

**Import rules**
- **Format**: Prefabs may be in Brush Primitives or legacy brush format. Legacy prefab brushes are converted to Brush Primitives internally before transforms (using the shader's native texture dimensions, matching the legacy map export conversion) and converted back to legacy `vecs` if the host map itself uses legacy brushes. A missing, malformed, or unparsable prefab is skipped with a warning and never aborts the host compile.
- **Supported entities**: `func_group`, `func_trisoup`, `func_light`, `func_trim`, `_decal`, `misc_model`, `misc_decal`, `misc_text_decal`, `target_position`, `info_notnull`, and `light`/`lightJunior`, plus the prefab's loose worldspawn brushes and patches. Everything else — movers, items, portals, `func_terrain`/`terrainDef`, nested `misc_prefab`, and unknown classes — is skipped with a warning; player spawns (`info_player_*`) are skipped silently, since they routinely ride along in copied map fragments.
- **Worldspawn isolation**: All prefab worldspawn keys are discarded; host worldspawn settings always win.
- **Namespacing**: Internal `targetname`/`target` and group names (`modelgroup`, `decalgroup`, `smoothgroup`) are rewritten per instance so repeated placements stay independent.
- **Pruning**: All-caulk brushes and any brush with a fog face are dropped on import; patches and mis_models are always kept.

### Entity: func_trim

An iterative plane-trimming CSG cutting tool for `misc_model` entities. It allows mappers to use standard editor brushes to slice away parts of 3D models directly during compilation:

- **Visible Faces (Cutting Planes)**: Any brush face with a visible (drawable) texture acts as an active cutting plane. It slices and discards everything located on the outer (front/positive) side of that face's plane, keeping only the geometry behind it. The trimming plane is infinite, not limited to the brush boundaries (but see the spatial-overlap requirement under **Targeting** below). To limit the trimming to a misc_model it must be targetted.
- **Invisible Faces (Caulk / Nodraw / skip)**: Faces textured with invisible shaders (like `caulk`, `nodraw`, `skip`, or non-drawable materials) are ignored and will not cut the model.
- **BSP Suppression**: The `func_trim` entity and its cutting brushes are completely removed from the final compiled BSP (leaving no brush geometry or collision behind).

**Targeting**
- **target**: If specified, the `func_trim` will only cut `misc_model` entities that have a matching `targetname`. If left blank, it acts globally and cuts any intersecting `misc_model`.
- **Multiple matches**: If several `misc_model` entities share the same `targetname`, every one of them is trimmed — and if several `func_trim` entities share the same `target`, their planes accumulate on each matching model.
- **Spatial overlap required**: Despite the cutting planes themselves being infinite, a `func_trim` only applies to models whose bounding box actually intersects the bounding box of the `func_trim` brushes. A targeted `misc_model` placed entirely beyond the trim brush's extents will not be cut, even if an (extended) cutting plane would pass through it — move or enlarge the trim brush so it overlaps the model.

> [!NOTE]
> **Order of Operations (Trimming & Decimation)**: `func_trim` operations are applied **before** `maxtriangles` decimation. Slicing away unnecessary model portions first reduces the initial triangle count, which allows any subsequent decimation pass to better preserve detail on the remaining visible mesh.

### Entity: func_group

**Brushes**
- **smooth**: lightmap smooth filter radius to use on this group's surfaces.
- **vertexcolor**: Overrides the vertex color for all surfaces of this group.
- **vertexalpha**: Overrides the vertex alpha (opacity) for all surfaces of this group (`0.0` to `1.0` or `0` to `255`).
- **upscale**: Enable or disable raytracing at 2x lightmap resolution.
- **supersample**: Supersampling radius override for the group's lightmaps.
- **samplesize**: (Alias: `lightmapsamplesize`). Overrides the lightmap sample size for this entity's surfaces.
- **enforcesamplesize**: Subividide the surfaces if they can't match the samplesize. Integer boolean (1 or 0).
- **castshadows**: Enable (1) or disable (0) the entity's brushes from casting shadows into the lightmap. Default 1.
- **modelgroup**: Links `misc_model`s to this entity. Models with the matching `modelgroup` name will be bundled with it.
- **decalgroup**: Used by `_decal` entities. If the `_decal` entity specifies a `decalgroup` key, its projection will only be applied to brushes, patches, and models that share the exact same `decalgroup` name.
- **bevel_convexwidth**: Overrides the bevel width for convex edges on this group's surfaces.
- **bevel_concavewidth**: Overrides the bevel width for concave edges on this group's surfaces.
- **nosolid**: (Aliases: `nonsolid`, or `collisiontype` with value `none`, `nosolid`, `nonsolid`, or `0`). Makes the entire entity render-only: its brushes produce no collision brushes in the BSP (they are forced to detail and excluded from all leafbrush references and from the brush lumps), and its solid patches no longer generate the invisible collision twin when cooked through `-patchtris`. Rendering is fully preserved. If such geometry is the only thing sealing the map, the map will leak — this is intended.

**Terrain** *(This is the original untouched and unverified q3map terrain.)*
- **terrain**: If set to "1", converts the brushes in this group into a blended terrain surface using an alphamap.
- **shader**: Specifies the base shader to use for terrain generation (required if terrain is "1").
- **alphamap**: Path to the image file used to blend terrain layers (required if terrain is "1").
- **layers**: Number of terrain layers to blend from the alphamap (required if terrain is "1").

### Entity: func_trisoup

Converts standard map brushes into a continuous, smoothed triangle soup (mesh). This is useful for creating complex organic shapes out of brushes and applying smooth vertex normal shading across them, similar to a 3D model.

**Trisoup set up**
- **No-lightmap surfaces**: Brush faces and patches inside `func_trisoup` (including global `-patchtris`/`patchtris` cooks) with a `nolightmap` shader are converted, smoothed, and merged like lightmapped trisoups. Because they have no lightmap chart, they bypass the xatlas lightmap-UV pass and the lightmap atlas size budget when merging (still matching shader, fog, groups, vertex color/alpha, tangents, and per-surface lighting/shadow settings). In `makelight` they take the normal trisoup vertex-lit path with no lightmap. Unflagged no-lightmap trisoups (`misc_model`, terrain, shader-subdivision children) keep the regular lightmap-budget and xatlas behavior. Planar-derived trisoups are decimated when the whole merged group is planar-derived; patch-derived geometry stays out of the planar decimation pass.
- **shadeangle**: The angle threshold (in degrees) used to calculate smooth vertex normals across the mesh. Edges with an angle less than this value will have their normals blended for smooth lighting. Defaults to 46.0.
- **subdivide**: (Alias: `subdivisions`). Flattening error tolerance in world units used when cooking this entity's bezier patches into the trisoup. Smaller values produce finer curves. Falls back to the worldspawn `trisoup_subdivide` key, then the game profile default (6.0).
- **nosolid**: (Aliases: `nonsolid`, or `collisiontype` with value `none`, `nosolid`, `nonsolid`, or `0`). Makes the entire entity render-only: its brushes produce no collision brushes in the BSP (they are forced to detail and excluded from all leafbrush references and from the brush lumps), and its solid patches no longer generate the invisible collision twin. Rendering is fully preserved. If such geometry is the only thing sealing the map, the map will leak — this is intended.

**Brushes**
- **smooth**: Lightmap smooth filter radius to use on this entity's surfaces.
- **smoothgroup**: Shares volumetric lightmap smoothing passes with other entities using the same group name.
- **vertexcolor**: Overrides the vertex color for all surfaces of this group.
- **vertexalpha**: Overrides the vertex alpha (opacity) for all surfaces of this group (`0.0` to `1.0` or `0` to `255`).
- **upscale**:  Enable or disable raytracing at 2x lightmap resolution.
- **supersample**: Supersampling radius override for the entity's lightmaps.
- **samplesize**: (Alias: `lightmapsamplesize`). Overrides the lightmap sample size for this entity's surfaces.
- **enforcesamplesize**: Subdivide the surfaces if they can't match the samplesize. Integer boolean (1 or 0).
- **decalgroup**: Used by `_decal` entities. If the `_decal` entity specifies a `decalgroup` key, its projection will only be applied to brushes, patches, and models that share the exact same `decalgroup` name.
- **bevel_convexwidth**: To do (Currently inactive because brushes are converted to a trisoup prior to the beveling pass).
- **bevel_concavewidth**: To do (Currently inactive because brushes are converted to a trisoup prior to the beveling pass).

### Entity: func_light

**Light set up**
- **type**: Can be "point" (alias:"pointlight"), "spot" (alias:"spotlight" or default), or "surface" (alias:"surfacelight"). Determines whether to generate point lights, spotlights, or emissive surfaces from the brushes.
- **nudge**: Distance to nudge the generated light entities away from the brush surfaces. Defaults to 1.0 for spotlights (ignored for surface lights).
- **light**: The emission strength or intensity of the light.
- **color**: The color of the light. If not specified, it will attempt to derive it from the surface texture (lightimage).
- **backsplash**: Backsplash percentage for surface lights and spotlights (how much light bounces back). Default: surface 0.0/spot 0.1.
- **grid_ambientscale**: Multiplier for this light's contribution to the volumetric ambient light grid. Default 1.0. Set to 0 to skip grid ambient contribution.
- **grid_directscale**: Multiplier for this light's contribution to the volumetric direct light grid. Default 1.0. Set to 0 to skip grid direct contribution.
- **grid_maxambient**: Absolute luma ceiling on this light's contribution to the volumetric ambient light grid, overriding the shared derived ambient budget. Default 0 (use the shared budget; sun entities default to 40.0).
- **grid_maxdirect**: Absolute luma ceiling on this light's contribution to the volumetric direct light grid. Default 0 (uncapped).
- **nodeluxe**: If set to 1, the light will not influence the deluxe map's directionality.
- **backsplash_nodeluxe**: If set to 1, the backsplash generated by this light will not influence the deluxe map's directionality.
- **attenuation**: Distance falloff model. Valid modes are: standard, soft, linear, unreal, smoothstep.
- **cutoff**: Auto-scaled cutoff anchor (discard budget for a reference light 300, scaled by this light's intensity). Defaults to the game profile cutoff value (1.0).
- **energycutoff**: Absolute energy threshold before the light is completely culled (legacy behavior, overrides the anchor).
- **fadeout**: Percentage of the light's reach to use for a softness fade at the cutoff (0.0 to 1.0). Defaults to the game profile fadeout value (0.05).
- **prestep**: (Aliases: `rampoffset`, `extradist`). Distance offset applied to the core of the light to prevent infinite brightness at the origin. Defaults to 16.0. (Ignored for surface lights).
- **softbias**: Terminator-wrap override for point-type and spot-type `func_light` entities (`0.0` to `1.0`). Generated child light entities inherit it, and the value overrides the global/CLI bias for those lights only. Surface-type `func_light` ignores this key because it produces area/surface lights, which continue using the global bias.

**Surfacelights**
- **subdivide**: Controls how finely surface lights are subdivided.

**Spotlights**
- **radius**: Radius of the spotlight cone at the target distance (defaults to 64).
- **softness**: Spotlight cone softness multiplier (defaults to 1.0).
- **target**: Target entity name to aim the spotlight at.
- **dir**: Explicit direction vector (X Y Z) for the spotlight (when not using a target).
- **angles**: Rotation angles (Pitch Yaw Roll) for the spotlight (when not using a target).
- **haloshader**: Specific shader to use for the volumetric halo. Set to "none" or "0" to disable the halo for this light.
- **haloscale**: Scales the size of the generated halo surface. Defaults to 1.0.

**Brushes**
- **smooth**: Lightmap smooth filter radius to use on this entity's surfaces.
- **vertexcolor**: Overrides the vertex color for all surfaces of this group.
- **vertexalpha**: Overrides the vertex alpha (opacity) for all surfaces of this group (`0.0` to `1.0` or `0` to `255`).
- **upscale**:  Enable or disable raytracing at 2x lightmap resolution.
- **supersample**: Supersampling radius override for the entity's lightmaps.
- **samplesize**: (Alias: `lightmapsamplesize`). Overrides the lightmap sample size for this entity's surfaces.
- **enforcesamplesize**: Subdivide the surfaces if they can't match the samplesize. Integer boolean (1 or 0).
- **castshadows**: Enable (1) or disable (0) the entity's brushes from casting shadows into the lightmap. Default 1.
- **modelgroup**: Links `misc_model`s to this entity. Models with the matching `modelgroup` name will be bundled with it.
- **decalgroup**: Used by `_decal` entities. If the `_decal` entity specifies a `decalgroup` key, its projection will only be applied to brushes, patches, and models that share the exact same `decalgroup` name.
- **bevel_convexwidth**: Overrides the bevel width for convex edges on this entity's surfaces.
- **bevel_concavewidth**: Overrides the bevel width for concave edges on this entity's surfaces.
- **nosolid**: (Aliases: `nonsolid`, or `collisiontype` with value `none`, `nosolid`, `nonsolid`, or `0`). Makes the entity render-only: its brushes produce no collision brushes in the BSP (they are forced to detail and excluded from all leafbrush references and from the brush lumps), and its solid patches no longer generate the invisible collision twin when cooked through `-patchtris`. Rendering and light emission are fully preserved. If such geometry is the only thing sealing the map, the map will leak — this is intended.

### Entity: light

**Light set up**
- **light**: The emission strength or intensity of the light.
- **color**: The color of the light.
- **grid_ambientscale**: Multiplier for this light's contribution to the volumetric ambient light grid. Defaults to the map-wide default (worldspawn `grid_ambientscale`, itself defaulting to the game profile `lightgridAmbientScale`). Set to 0 to skip grid ambient contribution. On sun light entities this scales the sun's ambient transfer (applied before its absolute cap).
- **grid_directscale**: Multiplier for this light's contribution to the volumetric direct light grid. Defaults to the map-wide default (worldspawn `grid_directscale`, itself defaulting to the game profile `lightgridDirectScale`). Set to 0 to skip grid direct contribution.
- **grid_maxambient**: Absolute luma ceiling on this light's contribution to the volumetric ambient light grid, overriding the shared derived ambient budget. Default 0 (use the shared budget; sun entities default to 40.0).
- **grid_maxdirect**: Absolute luma ceiling on this light's contribution to the volumetric direct light grid. Default 0 (uncapped).
- **nodeluxe**: If set to 1, the light will not influence the deluxe map's directionality.
- **backsplash_nodeluxe**: If set to 1, the backsplash generated by this light will not influence the deluxe map's directionality.
- **attenuation**: Distance falloff model. Valid modes are: standard, soft, linear, unreal, smoothstep.
- **cutoff**: Auto-scaled cutoff anchor (discard budget for a reference light 300, scaled by this light's intensity). Defaults to the game profile cutoff value (1.0).
- **energycutoff**: Absolute energy threshold before the light is completely culled (legacy behavior, overrides the anchor).
- **fadeout**: Percentage of the light's reach to use for a softness fade (0.0 to 1.0). Defaults to the game profile fadeout value (0.05).
- **prestep**: (Aliases: `rampoffset`, `extradist`). Distance offset applied to the core of the light to prevent infinite brightness at the origin. Defaults to 16.0.
- **style**: [currently broken] Light style index for dynamic lighting (e.g. flickering, pulsing).
- **lightimage**: If color is not specified, uses the average color of this shader.
- **softbias**: Terminator-wrap bias override for this light (`0.0` to `1.0`). On point and spotlights, it replaces the global/CLI shading bias for that light; on a `sun 1` entity, it replaces the global/CLI sun bias. Spotlight backsplash lights deliberately use the global bias instead of inheriting the primary light's value. When the key is absent, the existing game-profile/worldspawn/CLI resolution applies. This key is independent from `softness`, which controls spotlight cone-edge softness.

**Spotlights**
- **radius**: Radius of the spotlight cone at the target distance.
- **softness**: Spotlight cone softness multiplier (defaults to 1.0).
- **backsplash**: Backsplash percentage (how much light bounces back). Default 0.1.
- **target**: Target entity name to aim the spotlight at.
- **dir**: Explicit direction vector (X Y Z) for the spotlight (when not using a target).
- **angles**: Rotation angles (Pitch Yaw Roll) for the spotlight (when not using a target).
- **haloshader**: Specific shader to use for the volumetric halo. Set to "none" or "0" to disable the halo for this light.
- **haloscale**: Scales the size of the generated halo surface. Defaults to 1.0.

### Entity: _decal

Projects a 2D surface onto map geometry. In Makebsp, a single `_decal` entity can contain multiple brushes as well as curved Bezier patches as its projection sources.
- **Surface Types**: Can be casted on all surface types (brushes, patches, and `misc_model`s).
- **Multi-Source Support**: Can bundle multiple projection brushes and curved patches in the same entity.
- **Limitations**: Distance alphablending is not supported.

**Keys**
- **target**: Target entity name used to determine the projection direction and bounds. If omitted, the decal projects along its calculated surface normal or straight down.
- **distance** / **depth**: Projection distance/depth in game units (default: 64).
- **decalgroup**: If specified, this decal will *only* project onto brushes, patches, and models that share the exact same `decalgroup` key. For brushes and patches, the key must be applied to the `func_group` they belong to.
- **patchSubdivision**: Adjusts the resolution of the decal when projected onto curved patches. The default is 0.4. Lowering this value (e.g. down to 0.1) increases the triangle density for a smoother curve, while higher values (e.g. 1.0 or 4.0) reduce the triangle count.
- **vertexcolor**: If specified, overwrites the vertex lighting of the projected decal geometry with a custom color.
- **vertexalpha**: If specified, overwrites the vertex alpha (opacity) of the projected decal geometry (`0.0` to `1.0` or `0` to `255`).

### Entity: misc_decal

A point entity that projects a 2D quad decal onto map geometry without requiring in-map brush or patch geometry as the projection source. The quad is centered at the entity's origin and faces opposite to the projection direction.

- **Projection Direction**: Determined by the `angles` key, or by targeting another entity (such as a `target_position`) via the `target` key. If neither is specified, it projects in the direction defined by the `angles` key (defaulting to the +X axis, or "East", if angles are zero/not set). To project straight down, set the Pitch to `90`.
- **Targeting / Groups**: Multiple `misc_decal` entities can safely target the same target entity (e.g. `target_position`) without conflict.

**Keys**
- **shader**: The shader to project (e.g., `textures/decals/logo`). Required; defaults to `textures/common/nodraw` with a warning if omitted.
- **width**: The width of the projecting quad source in game units. If omitted, defaults to the shader's image width multiplied by `0.25` (or `64` if the image size cannot be resolved).
- **height**: The height of the projecting quad source in game units. If omitted, defaults to the shader's image height multiplied by `0.25` (or `64` if the image size cannot be resolved).
- **scale**: A multiplier applied to the final width and height of the decal. Useful for scaling decals proportionally without calculating the absolute dimensions. Default: `1.0`.
- **distance** / **depth**: The projection depth/distance in game units. Default: `64`.
- **angles**: Rotation angles (Pitch Yaw Roll) that define the projection direction if no `target` is set.
- **rotate**: An angle (in degrees) to rotate the projected decal clockwise around the projection axis. Particularly useful for spinning the decal when pointing at a target entity.
- **target**: Target entity name used to determine the projection direction. If specified, the projection vector points from the `misc_decal` towards the target entity.
- **decalgroup**: If specified, this decal will *only* project onto brushes, patches, and models that share the exact same `decalgroup` key.
- **vertexcolor**: If specified, overwrites the vertex lighting of the generated decal geometry with a flat custom color (format: `R G B` or hex `#RRGGBB`).
- **vertexalpha**: If specified, overwrites the vertex alpha (opacity) of the generated decal geometry (`0.0` to `1.0` or `0` to `255`).

### Entity: misc_text_decal

A point entity that renders a string of text into projected decal geometry using pre-baked font atlas descriptors (JSON).

- **Font Atlas Support**: Automatically extracts glyph UV coordinates, dimensions, offsets, and character advances from JSON font descriptors generated via makebsp's `-fontatlas` CLI command
- **Projection Direction**: Same as `misc_decal`, uses `angles`, `angle`, or `target` aiming.

**Keys**
- **text**: The text string to project (e.g. `"SECTOR 7"`, `"CAUTION"`).
- **font**: The font descriptor name/path or font shader (e.g. `"fonts/roboto"` or `"fonts/roboto.json"`). Can also use `shader` or `texture` as fallbacks.
- **height** / **size**: Desired character height in game units. Font glyphs and advances are scaled proportionally based on the font descriptor's native baseline size. Default: `32.0`.
- **align**: Horizontal text alignment relative to the entity origin: `left` (default), `center` (or `middle`), `right`.
- **valign**: Vertical text alignment relative to the entity origin: `baseline` (default), `top`, `center` (or `middle`), `bottom`.
- **tracking**: Additional spacing in game units added between consecutive characters. Default: `0.0`.
- **distance** / **depth**: Projection depth/distance in game units. Default: `64.0`.
- **angles**: Rotation angles (Pitch Yaw Roll) defining the projection direction.
- **rotate**: Angle in degrees to rotate the entire text line around the projection axis.
- **target**: Target entity to aim the text projection at.
- **decalgroup**: Restricts projection to matching receiver surfaces.
- **vertexcolor**: Custom color tint applied to the generated text vertices (`R G B` or hex `#RRGGBB`).
- **vertexalpha**: Opacity override applied to the text vertices (`0.0` to `1.0` or `0` to `255`).

---

## 💻 CLI Command Reference

### Makebsp CLI
Makebsp is the primary tool for BSP compilation, visibility calculation, and utility tasks.

**BSP Compilation (Default Mode)**
Used to compile a `.map` file into a `.bsp` file.
*New or relevant to makebsp:*
- `-game <G>`: Load a specific game profile (e.g., quake3, qfusion) from `makebspdata/<G>.json`.
- `-samplesize <N>`: Sets the default lightmap sample size (e.g., 4, 8, 16). Lower values = higher resolution.
- `-lightmapimagesize <N>`: Forces a specific lightmap atlas size (e.g., 1024, 2048, 4096).
- `-externallightmaps`: Forces pure external lightmap mode (lightmaps stored as external files on disk; zeroes out the internal BSP lump).
- `-enforceSampleSize <0|1>`: If enabled (1), strictly follows the sample size defined in shaders or globally, forcing subdivision if necessary.
- `-guessuvs`: [Experimental] Automatically calculates optimal UV packing resolution for triangle soup (models) before repacking.
- `-patchtris <F>`: Converts every world bezier patch into a continuous triangle soup, as if each patch had been individually wrapped in a `func_trisoup` entity. Cooked patches receive unique lightmap UVs (xatlas) and weld with adjacent triangle soups; solid patches keep their collision through a synthetic invisible clip surface. That clip preserves the source material's gameplay surfaceparms and collision contents, while stripping visual, translucency, alpha-shadow, lightfilter, lightmap, and light-emission behavior. No-lightmap cooked patches skip xatlas and merge without the lightmap atlas budget (like `func_trisoup` no-lightmap brushes/patches). Wrapped patches (cylinders) get their seam closed: coincident end columns/rows are detected, position-snapped to their midpoint, and their normals averaged, removing the classic patch shading seam and hairline cracks. Texture UVs are untouched (a wrapped surface inherently requires a texture seam), and `misc_model` geometry is never affected. `<F>` is the flattening error tolerance in world units (smaller = finer; `0` = use the worldspawn `trisoup_subdivide` key or the game profile default). The cook can also be enabled without the CLI via the game profile `patchtris` flag or the worldspawn `patchtris` key (the CLI switch wins over both). Patches inside explicit `func_trisoup` entities are left alone and keep their own per-entity settings. Patches with invisible (`nodraw`) or sky shaders stay native; all visible patches are cooked — including lightmap-less materials such as environment-mapped chrome.
- `-map2obj`: Compile mode that runs the full BSP compilation (all standard switches compose as usual) but writes the result as a Wavefront `.obj`/`.mtl` model next to the map instead of the `.bsp` file. Bezier patches are always cooked to triangle soup (`-patchtris` semantics are forced; an explicit `-patchtris <F>` overrides the tolerance, otherwise the worldspawn/profile default of 6.0 world units applies) and the resulting soups weld with adjacent trisoups for seamless curve/brush unions. Only visible geometry is exported — the cooked patches' invisible collision twins, shader-skipped patches, and `surfaceparm nodraw` surfaces are not included. Inline visibility is skipped and no `.bsp`/`.srf` files are written. Every draw surface is exported faithfully as compiled (brush faces with bevel strips, welded triangle soups, decals), grouped per surface (q3map2-style `g` groups under one object). Materials carry the raw shader name (`newmtl`/`usemtl textures/...`), so map editors resolve them to the actual shader and render textured immediately; `map_Kd` references the extension-less shader path for easy re-import into `.map` files. Axis conversion is Q3 Z-up -> OBJ Y-up (X=X, Y=Z, Z=-Y), the exact inverse of makebsp's `misc_model` and NetRadiant's `assmodel` importers, so exported models display correctly in the editor and re-compile identically through `misc_model`. Prints a per-type summary (planar/trisoup surfaces, verts, faces, skipped patches/flares). The optional worldspawn key `map2model_scale <F>` uniformly scales the exported model by `F` (about the world origin, affecting positions only — UVs, normals, and geometry connectivity are untouched). It is only read in model export modes (`-map2obj`/`-map2ase`) and ignored otherwise; a missing or non-positive value leaves the model unscaled.
- `-map2ase`: Compile mode identical to `-map2obj` (full BSP compilation, patches always cooked to triangle soup, inline visibility skipped, no `.bsp`/`.srf` files written, honors the `map2model_scale` worldspawn key) but writes a single ASCII Scene Export `.ase` model next to the map instead of OBJ/MTL. The layout is built for the assimp ASE reader — the same importer makebsp uses for `misc_model` — so exported models round-trip through the compiler: one `*GEOMOBJECT` per draw surface named `mat<material>model<model>surf<surface>`, positions in raw Q3 Z-up space (assimp applies its own Z-up -> Y-up root transform on load, exactly the inverse of makebsp's model importer), and texture coordinates carrying the same V-flipped values as the OBJ export (undone by the importer's `aiProcess_FlipUVs` pass, which treats every format alike). `*MESH_NORMALS` is placed after `*MESH_FACE_LIST` and interleaved per face (`*MESH_FACENORMAL` followed by three `*MESH_VERTEXNORMAL` corner entries): assimp sizes its normal storage from the parsed face list and matches vertex normals to the active face by index, so any other ordering silently discards the compiled smooth normals. Faces use the same (a, c, b) winding as the OBJ export, each surface is typed via `*COMMENT "SURFACETYPE ..."`, and the `*MATERIAL_LIST` contains only the shaders actually used, with the raw shader name and an extension-less `*BITMAP` path. Surfaces whose every triangle was rejected as degenerate emit no object. Prints the same per-type summary as `-map2obj`.
- `-heightmap <path|dir> [anchor] [range <anchor> <lo> <hi>] [-channel <c>] [-o <path>] [-embed]`: Side-tool mode (runs instead of a BSP compile) that re-anchors a greyscale heightmap **in place** so its 0..255 range is fully usable — useful for normalmaps that carry a heightmap in their alpha channel, or standalone `_h`/`_height` textures that were authored with a compressed contrast or offset. Supported image formats are TGA/BMP/PNG; VFS-relative paths (loose files or files inside a `.pk3`/`.pak`) are resolved through the game's search paths, and the processed result is always written back as a **loose file at the same relative path** under the writable game dir (so packed inputs become loose overrides). A directory argument switches to **batch mode**: the tree is scanned recursively and two file families are processed (image extensions `tga/png/bmp` only) — standalone heightmaps (`_h`, `_height`, `_hmap`, `_offset`, `_disp`, re-anchored via their luma) and height-in-alpha normalmaps (`_norm`, `_nrm`, `_local`, `_ddn`, `_n`, `_nh`, re-anchored via their alpha channel, RGB preserved); with `-embed`, standalone results are additionally pushed into the alpha of a same-directory sibling normalmap. **jpg/jpeg is deliberately excluded everywhere** (batch, single-file, and embed targets): it is a degrading format, the toolchain has no jpg writer, and heightmaps/normalmaps should not be stored in one — a jpg input is skipped with a notice instead of processed or lost. The `top` transform is **idempotent**: files already at the top of their range (including a `_norm` whose alpha was just refreshed by an embed from its own `_h`) are detected as unchanged and left untouched on disk, so re-running a batch over the same tree changes nothing. Each file is reported individually; flat images (min == max) and files that fail to load or are read-only are logged and skipped without aborting the run, and a final `processed/failed` summary is printed. Files inside `.pk3`/`.pak` archives are not unpacked by batch mode. `anchor` (default `top`) shifts the range without stretching it: `top` moves the maximum to 255, `bottom` moves the minimum to 0, `center` recenters the mid-point on 127.5. `range <anchor> <lo> <hi>` both offsets **and stretches**, mapping the input range onto `[lo, hi]` with the given anchor pinning which input extremum lands on the target (e.g. `range bottom 0 127` remaps a 0..255 file into a half-range 0..127 band; `range center -8 8` produces a signed ±8 bump band around the neutral 127.5). `-channel <rgb|a|r|g|b|luma>` selects which channel is read/overwritten (default: alpha for normalmaps, luma for standalone maps; `rgb` is a no-op channel that writes through unchanged, useful with `-embed`). `-o <path>` writes to an explicit output file instead of overwriting the input. `-embed` additionally injects the processed heightmap into the alpha channel of the **same-directory** sibling normalmap (`_norm`/`_nrm`/`_local`/`_ddn`/`_n`/`_nh`), but only when a matching-size normalmap exists next to the heightmap (no cross-directory search, so PBR `albedo_norm` pairs are never touched by accident); if it is missing or a different size the embed is skipped with a notice. Flat inputs (min == max) are reported and left untouched.
- `-noautocaulk`: Disables early automatic face caulking (by default, makebsp automatically strips and caulks redundant coplanar, contained, or fully submerged faces before BSP construction).
- `-rootdir / -basepath / -fs_basepath <P>`: Set the engine root directory path. Can be specified multiple times to build layered search paths.
- `-userdir / -fs_homepath <P>`: Set the user/home directory path (where the compiled BSP will be written). Can be specified multiple times.
- `-gamedir / -fs_game <P>`: Set the active mod/game directory name. Can be specified multiple times.

*From q3map:*
- `-onlyents`: Only update the entities lump in an existing BSP file.
- `-optimizecollision`: Load an existing BSP file, remove collision leaf-brush references whose brush fragments are already covered by stronger or equal collision brushes in the same leaf, and rewrite the BSP in place. `CONTENTS_TRISOUP` `misc_model` collision hulls are treated as ordinary solid collision and may be pruned, so run it **after** `makelight` has finished (before lighting, `makelight`'s PointInSolid opacity checks may miss those pruned hulls). Prints a `--- OptimizeCollision ---` header and one summary line with the pruned, single-brush, and union counts; `-v` shows detailed stats. The compile appends a per-brush detail bitset to the cache `.srf` sidecar so this pass sees the same detail flags as the compile; if the sidecar is missing or stale it falls back to inferring detail from shader content flags.
- `-onlytextures`: Only update the texture info in an existing BSP file.
- `-micro <V>`: Set the threshold volume for "microbrushes" to be ignored (default is very small).
- `-fulldetail`: Treat all brushes as structural (ignores the "detail" flag).
- `-nodetail`: Completely ignore detail brushes during BSP construction.
- `-nowater`: Skip processing of water surfaces.
- `-nofill`: Skip the outside-filling stage (can be used for "leaky" maps during development).
- `-nofog`: Skip processing of fog volumes.
- `-novis`: Skip inline visibility calculation.
- `-vismerge`: Merge visibility-equivalent clusters during the vis pass. Faster vis on over-split maps at the cost of a slightly coarser PVS. Notice: It doesn't optimize the output.
- `-nosubdivide`: Disable subdivision of large surfaces.
- `-nocurves`: Ignore all curved surfaces (patches).
- `-notjunc`: Skip T-junction narrowing and fixing.
- `-beveledges`: Enables automatic edge beveling for smooth corner lighting (automatically skipped when compiling with `-fast`).
- `-nobeveledges`: Explicitly disables edge beveling (overrides game profile defaults).
- `-bevelnosubdivide`: Disables T-junction surface splitting prior to beveling.
- `-mergetrisoups <0|1>`: Enable/disable global merging of adjacent planar triangle soups (default 1).
- `-nodecimateplanar`: Disable the planar trisoup decimation pass.
- `-bevelconvexwidth <V>`: Sets the global size of convex bevel strips (default 1.25).
- `-bevelconcavewidth <V>`: Sets the global size of concave bevel strips (< 0 uses convex width, 0 skips concave bevels).
- `-saveprt`: Do not delete the .prt file after processing.
- `-leaktest`: Abort immediately if a leak is found.
- `-v`: Enable verbose output.
- `-threads <N>`: Manually set the number of worker threads.
- `-freethreads <N>`: Use all detected logical processors except N of them (minimum 1 thread; e.g. `-freethreads 2` on a 12-thread CPU uses 10 worker threads, leaving headroom for the editor/OS). Ignored when `-threads` is given explicitly.
- `-fast`: Drop quality for quick development tests (disables edge beveling and ignores `q3map_maxsamplesize`).

**Other Main Switches**
These switches change the primary mode of the executable.
- `-visonly`: [Notice: The standard visibility is already calculated with the bsp] Standalone Visibility calculation (requires .prt file).
  - `-merge`: Merges adjacent visibility data (can reduce file size).
  - `-nopassage`: Disables the passage-flow visibility optimization.
- `-exportmodels <bspname>`: Exports all `misc_model` (Triangle Soup) geometry from a BSP into `.obj` files. Models processed with -meta/forcemeta will be split in multple mini-meshes and unusable. Only useful for models originally compiled for vertex lighting.
    - `-ignoreplanar 1|0`: When enabled (default 1), skips exporting trisoup surfaces that are perfectly flat/planar (useful to avoid exporting standard wall geometry that was meta'd).
- `-info <bspname>`: Displays detailed statistics and lump information for the specified BSP file.
- `-fontatlas <fontfile.ttf> <atlas_size> [font_pixel_size]`: Bakes a TrueType/OpenType font (`.ttf`, `.otf`) into an atlas texture (`.tga`) and descriptor (`.json`) for use with `misc_text_decal`.
    - `<atlas_size>`: Resolution of the output texture atlas (e.g. `1024`, `2048`).
    - `[font_pixel_size]`: (Optional) Explicit pixel glyph height. If omitted or set to `0`, Makebsp automatically calculates the largest possible font size that fits all 95 ASCII characters into the atlas.
    - *Tip (Windows)*: You can drag and drop any `.ttf` or `.otf` file onto `convert_FONT.bat` to automatically generate a 2048x2048 atlas.

---

### Makelight CLI

**Radiosity**
- `-rad_passes <N>`: Number of radiosity (light bounce) iterations.
- `-radiosity <F>`: Global intensity multiplier for bounced light.
- `-rad_ao_intensity <F>`: Intensity of the crease ambient occlusion effect (0.0 to 1.0).
- `-rad_ao_min / -rad_ao_max`: Define the distance range for the radiosity ambient occlusion effect.
- `-rad_gridscale <F>`: Multiplier on the radiosity contribution to the light grid's ambient component.

**Ambient lighting**
- `-ambient_grid_samples <N>`: Hemisphere ray count per Light Grid point for macro ambient.
- `-ambient_samples <N>`: Hemisphere ray count per Lightmap Texel for macro ambient.
- `-ambient_testradius <F>`: Maximum ray length for macro-ambient occlusion in world units.
- `-ambient_gatheradius <F>`: Gather radius for spherical interpolation in world units.
- `-ambient_gridscale <F>`: Relative multiplier on the macro-ambient (MAO) contribution to the light grid (1.0 = calibrated default).

**Attenuation (Shading is angle attenuation)**
- `-shading <type>`: Set the shading model (lambert, halflambert, quadratic, doublequadratic, unreal).
- `-shading_softbias <F>`: Override the default soft bias (0.0 to 1.0) for the shading model.
- `-sunshading <type>`: Override the shading model specifically for the sun.
- `-sunshading_softbias <F>`: Override the soft bias (0.0 to 1.0) specifically for the sun's terminator wrap.
- `-attenuation <type>`: Set the distance falloff model (standard, soft, linear, unreal, smoothstep).

**Deluxe Mapping (Directional Lightmaps)**
- `-deluxe <0|1>`: Enable (1) or disable (0) deluxemapping (direction maps).
- `-deluxe_minangle <A>`: Clamp the minimum incidence angle for deluxe vectors (the higher the value the less 'bumpmapped'). Can be overridden per-material using `q3map_deluxe_minangle`.
- `-deluxe_radiosity_exaggerate <F>`: Exaggerate the incidence angle for bounced light. (may produce glitches on specular surfaces)
- `-deluxe_ambient_exaggerate <F>`: Exaggerate the incidence angle for ambient light. (Its impact is very low no matter how big it is)

**Post-Processing & Filtering**
- `-exposurefilter <type>`: Highlight compression filter (softknee, reinhard, filmic). To reduce hotspots.
- `-saturation <F>`: Global lightmap saturation multiplier (1.0 = normal, 1.5 = +50%, 0.0 = greyscale).
- `-saturationramp <type>`: Saturation contrast curve (prevents clipping). Valid modes: filmic, power, halfpower, midtone, off.
- `-antialiasing <N>`: Number of post-process anti-aliasing passes (The smooth filter is better, IMO).
- `-smoothpasses <N>`: Number of lightmap smoothing/blurring passes.
- `-smooth <R>`: Radius for smoothing and jittered supersampling.
- `-supersample <radius>`: Enable trace-time supersampling using a 8x jittered pattern. The radius defines the spread of the jitter in world units (e.g., 0.5 or 1.0). Set to 0 to disable.

**Performance & Debug**
- `-fast`: Drop quality for quick tests (disables edge beveling in makebsp).
- `-lowmem`: Enables memory-mapped file mode to reduce RAM usage on extremely large maps.
- `-opencl <0|1>`: Enable (1) or disable (0) OpenCL GPU acceleration for supported passes.
- `-embree_packet <1|4|8|16>`: Select the Embree CPU traversal packet width. `1` is the shipped scalar default and preserves bit parity; `4`, `8`, and `16` enable packet traversal for testing.
- `-exportlightmaps`: Export a copy of the lightmaps as images for visual inspection (keeps internal BSP lightmaps if external mode is off).
- `-externallightmaps`: Store lightmaps purely as external image files (zeroes out the internal BSP lump for engines like DarkPlaces/Xonotic).
- `-debuglightmaps`: Generate BMP files showing lightmap allocation and atlas usage.
- `-debuglightmapsalpha`: Generate BMP files showing exact lit pixels (highly accurate debug).
- `-nodirect`: Skip the direct lighting pass.
- `-directonly`: Only perform direct lighting (skips radiosity and ambient).
- `-radiosityonly`: Only perform the radiosity (bounce) pass.
- `-ambientonly`: Only perform the macro-ambient pass. 
- `-novertex`: Disable vertex lighting generation.
- `-nogrid`: Disable volumetric light grid generation.

**Light Grid (Volumetric Lighting)**
- `-grid_ambientbias <F>`: Non-linear gamma bias applied to the ambient component of the light grid.
- `-grid_directbias <F>`: Non-linear gamma bias applied per-light to the directional component of the light grid.
- `-grid_smoothambient <F>`: Radius in world units for smoothing the ambient component of the light grid.
- `-grid_smoothambient_passes <N>`: Number of iterative smoothing passes to apply to the ambient light grid.
- `-grid_smoothdirect <F>`: Radius in world units for smoothing the directional component of the light grid.
- `-grid_smoothdirect_passes <N>`: Number of iterative smoothing passes to apply to the directional light grid.
- `-grid_clamp_minambient <F>`: Minimum luma floor applied to the final processed ambient light grid (percentage of the 8-bit display range).
- `-grid_clamp_maxambient <F>`: Luma ceiling applied to the final processed ambient light grid.
- `-grid_clamp_maxdirect <F>`: Luma ceiling applied to the final processed direct light grid.

---

## 📸 Screenshots

> [!NOTE]
> These screenshots were taken in the game Warfork with the 'medium' profile. No engine quality maximizing was done to capture the images. The maps are compiled with samplesize 4 and upscale.

![Screenshot 1](screenshots/img01.png)

![Screenshot 2](screenshots/img02.png)

![Screenshot 3](screenshots/img03.png)

![Screenshot 4](screenshots/img04.png)

![Screenshot 5](screenshots/img05.png)

![Screenshot 6](screenshots/img06.png)

![Screenshot 7](screenshots/img07.png)

![Screenshot 8](screenshots/img08.png)

![Screenshot 9](screenshots/img09.png)

![Screenshot 10](screenshots/img10.png)
