/*
   pl_renderer_ext.h
     - scene renderer (clustered forward/deferred pbr, shadows, sky, post processing, etc.)
     - renderer ecs components (objects, lights, probes, decals, terrain)
*/

/*
Index of this file:
// [SECTION] implementation notes
// [SECTION] header guards & linkage
// [SECTION] API version
// [SECTION] includes
// [SECTION] forward declarations
// [SECTION] extension entry points
// [SECTION] renderer API
// [SECTION] initialization & view descriptions
// [SECTION] renderer options & assets
// [SECTION] enums
// [SECTION] ECS components
*/

//-----------------------------------------------------------------------------
// [SECTION] implementation notes
//-----------------------------------------------------------------------------

/*
    Implementation:
        The provided implementation retrieves the following APIs. Core services
        are included; this lists direct dependencies, not their dependencies.

        * plAnimationI (v0.1.x)
        * plAssetI (v1.x)
        * plBVHI (v0.2.x)
        * plCameraEcsI (v0.1.x)
        * plCameraI (v1.x)
        * plCollisionI (v0.2.x)
        * plConsoleI (v2.x)
        * plDataRegistryI (v1.x)
        * plDrawI (v4.x)
        * plEcsI (v3.x)
        * plFreeListI (v0.2.x)
        * plGPUAllocatorsI (v2.x)
        * plGjkI (v0.1.x)
        * plGraphicsI (v3.x)
        * plIOI (v1.x)
        * plImageI (v1.x)
        * plImageOpsI (v0.2.x)
        * plJobI (v2.x)
        * plJsonI (v1.x)
        * plLogI (v2.x)
        * plMaterialI (v0.2.x)
        * plMemoryI (v1.x)
        * plMeshI (v0.2.x)
        * plProfileI (v2.x)
        * plRectPackI (v2.x)
        * plResourceI (v2.x)
        * plScreenLogI (v2.x)
        * plScriptI (v0.1.x)
        * plShaderI (v3.x)
        * plShaderLibraryI (v0.3.x)
        * plSkeletonI (v0.1.x)
        * plStageI (v0.3.x)
        * plStarterI (v2.x)
        * plStatsI (v1.x)
        * plTerrainI (v0.1.x)
        * plTextureI (v0.1.x)
        * plTransformI (v1.x)
        * plUiI (v2.x)
        * plVfsI (v3.x)
*/

//-----------------------------------------------------------------------------
// [SECTION] header guards & linkage
//-----------------------------------------------------------------------------
 
#ifndef PL_RENDERER_EXT_H
#define PL_RENDERER_EXT_H

#ifdef __cplusplus
extern "C" {
#endif

//-----------------------------------------------------------------------------
// [SECTION] API version
//-----------------------------------------------------------------------------

#define plRendererI_version {0, 3, 0}

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl.inc"
#include "pl_ecs_ext.inl"      // plEntity
#include "pl_resource_ext.inl" // plResourceHandle
#include "pl_asset_ext.inl"    // plAssetHandle
#include "pl_math.h"           // plVec3, plMat4

//-----------------------------------------------------------------------------
// [SECTION] forward declarations
//-----------------------------------------------------------------------------

// basic types
typedef struct _plRendererInit            plRendererInit;            // renderer setup struct
typedef struct _plSceneDesc               plSceneDesc;               // scene initialization struct
typedef struct _plRendererFogOptions      plRendererFogOptions;      // fog options
typedef struct _plRendererBloomOptions    plRendererBloomOptions;    // bloom options
typedef struct _plRendererTonemapOptions  plRendererTonemapOptions;  // tonemap options
typedef struct _plRendererShadowOptions   plRendererShadowOptions;   // shadow options
typedef struct _plRendererLightingOptions plRendererLightingOptions; // lighting options
typedef struct _plRendererSkyOptions      plRendererSkyOptions;      // sky options
typedef struct _plViewDesc                plViewDesc;                // view description creation options
typedef struct _plRenderViewDesc          plRenderViewDesc;          // view descriptions render options
typedef struct _plScene                   plScene;                   // opaque type for scene
typedef struct _plView                    plView;                    // opaque type for view into scene
typedef struct _plProbeCaptureSettings    plProbeCaptureSettings;    // Reflection probes and diffuse volumes share capture settings, not their ECS type or outputs.

// assets
typedef struct _plRenderEnvironment plRenderEnvironment; // renderer environment options
typedef struct _plProbeAsset        plProbeAsset;
typedef struct _plRenderSettings    plRenderSettings;    // general render options

// ecs components
typedef struct _plObjectComponent             plObjectComponent;             // renderable object in the scene
typedef struct _plLightComponent              plLightComponent;              // light component
typedef struct _plReflectionProbeComponent    plReflectionProbeComponent;    // reflection (GGX/sheen) probe
typedef struct _plDiffuseProbeVolumeComponent plDiffuseProbeVolumeComponent;
typedef struct _plTerrainComponent            plTerrainComponent;            // terrain component
typedef struct _plDecalComponent              plDecalComponent;              // projected base-color decal
typedef struct _plEnvironmentComponent        plEnvironmentComponent;        // environment component (just holds a plRenderEnvironment asset)
typedef struct _plRendererComponent           plRendererComponent;           // renderer component (just holds a plRenderSettings asset)

// enums & flags
typedef int plLightFlags;            // -> enum _plLightFlags            // Flag: light flags (PL_LIGHT_FLAG_XXXX)
typedef int plProbeFlags;            // -> enum _plProbeFlags            // Flag: probe flags (PL_PROBE_FLAGS_XXXX)
typedef int plObjectFlags;           // -> enum _plObjectFlags           // Flag: object flags (PL_OBJECT_FLAGS_XXXX)
typedef int plTerrainFlags;          // -> enum _plTerrainFlags          // Flag: terrain flags (PL_TERRAIN_FLAGS_XXXX)
typedef int plRendererLightingFlags; // -> enum _plRendererLightingFlags // Flag: lighting flags (PL_RENDERER_LIGHTING_FLAGS_XXXX)
typedef int plRendererShadowFlags;   // -> enum _plRendererShadowFlags   // Flag: shadow flags (PL_RENDERER_SHADOW_FLAGS_XXXX)
typedef int plRendererBloomFlags;    // -> enum _plRendererBloomFlags    // Flag: bloom flags (PL_RENDERER_BLOOM_FLAGS_XXXX)
typedef int plRendererFogFlags;      // -> enum _plRendererFogFlags      // Flag: fog flags (PL_RENDERER_FOG_FLAGS_XXXX)
typedef int plRendererFogMode;       // -> enum _plRendererFogMode       // Enum: fog mode (PL_RENDERER_FOG_MODE_XXXX)
typedef int plRenderSceneFlags;      // -> enum _plRenderSceneFlags      // Flag: scene flags (PL_RENDERER_SCENE_FLAGS_XXXX)
typedef int plRendererSkyFlags;      // -> enum _plRendererSkyFlags      // Flag: sky rendering flags (PL_RENDERER_SKY_FLAGS_XXXX)
typedef int plRendererSkyMode;       // -> enum _plRendererSkyMode       // Enum: sky rendering mode (PL_RENDERER_SKY_MODE_XXXX)
typedef int plRendererAOMode;        // -> enum _plRendererAOMode        // Enum: ao rendering mode (PL_RENDERER_AO_XXXX)

// external 
typedef struct _plDevice           plDevice;           // pl_graphics_ext.h
typedef struct _plDrawList3D       plDrawList3D;       // pl_draw_ext.h
typedef struct _plSwapchain        plSwapchain;        // pl_graphics_ext.h
typedef union  plBindGroupHandle   plBindGroupHandle;  // pl_graphics_ext.h
typedef struct _plTerrainChunkFile plTerrainChunkFile;
typedef struct _plComponentLibrary plComponentLibrary; // pl_ecs_ext.h
typedef struct _plCamera           plCamera;           // pl_camera_ext.h

// external enums & flags
typedef int plShaderDebugMode; // pl_shader_interop_renderer.h
typedef int plLightType;       // pl_shader_interop_renderer.h
typedef int plTonemapMode;     // pl_shader_interop_renderer.h
typedef int plDrawFlags;       // pl_draw_ext.h

//-----------------------------------------------------------------------------
// [SECTION] extension entry points
//-----------------------------------------------------------------------------

// extension loading
PL_API void pl_load_renderer_ext  (plApiRegistryI*, bool reload);
PL_API void pl_unload_renderer_ext(plApiRegistryI*, bool reload);

//-----------------------------------------------------------------------------
// [SECTION] renderer API
//-----------------------------------------------------------------------------

typedef struct _plRendererI
{
    // Lifetime: initialize -> create scenes/views -> destroy views -> destroy scenes -> cleanup.
    // The caller owns the device and component libraries; keep them valid while in use.
    // setup/shutdown
    bool (*initialize)(const plRendererInit*);
    void (*cleanup)   (void);

    // scenes
    plScene*           (*create_scene)   (const plSceneDesc*);
    void               (*destroy_scene)  (plScene*);
    plRenderSceneFlags (*get_scene_flags)(const plScene*);
    void               (*set_scene_flags)(plScene*, plRenderSceneFlags);

    // scene modifications
    void (*load_component_library)     (plScene*, plComponentLibrary*);
    void (*add_entity_to_scene)        (plScene*, plEntity);
    void (*add_component_to_scene)     (plScene*, plEntity, plEcsTypeKey);
    bool (*remove_entity_from_scene)   (plScene*, plEntity);
    bool (*remove_component_from_scene)(plScene*, plEntity, plEcsTypeKey);
    void (*update_scene_asset)         (plScene*, plAssetHandle); // usually for materials, environments

    // views
    plView*           (*create_view)               (plScene*, const plViewDesc*);
    void              (*destroy_view)              (plView*);
    plBindGroupHandle (*get_view_color_bind_group) (plView*, plVec2* maxUVOut); // for UI/drawing
    void              (*resize_view)               (plView*, plVec2 dims);

    // Per-frame order, after Starter successfully begins the graphics frame:
    //   begin_frame()
    //   prepare_scene(...) // once per scene
    //   prepare_view(A); render_view(A); prepare_view(B); render_view(B); ...
    // Pair preparation/rendering: views share the scene's sun/directional shadow image.
    // These calls also reuse renderer scratch; they are not concurrent recording APIs.
    // Finish view creation/resize and forward settings/environment asset notifications first.
    // prepare_scene copies those two assets, reconciles their dirty resources, and uses the
    // copies for its scheduled probes and all paired views. Later edits apply next preparation.
    // Other scene/ECS/material/debug state and shader reloads must stay stable while recording;
    // the copies do not retain referenced assets or freeze a probe capture across preparations.
    bool (*begin_frame)  (void);
    void (*prepare_scene)(plScene*, const plCamera**, uint32_t cameraCount);
    void (*prepare_view) (plView*, const plCamera*);
    void (*render_view)  (plView*, const plRenderViewDesc*);

    // asset keys
    void           (*register_asset_types)          (void);
    plAssetTypeKey (*get_asset_type_key_environment)(void);
    plAssetTypeKey (*get_asset_type_key_settings)   (void);
    plAssetTypeKey (*get_asset_type_key_probe)      (void);

    // ecs keys
    void         (*register_ecs_components)              (void);
    plEcsTypeKey (*get_ecs_type_key_object)              (void);
    plEcsTypeKey (*get_ecs_type_key_light)               (void);
    plEcsTypeKey (*get_ecs_type_key_reflection_probe)    (void);
    plEcsTypeKey (*get_ecs_type_key_diffuse_probe_volume)(void);
    plEcsTypeKey (*get_ecs_type_key_terrain)             (void);
    plEcsTypeKey (*get_ecs_type_key_environment)         (void);
    plEcsTypeKey (*get_ecs_type_key_renderer)            (void);
    plEcsTypeKey (*get_ecs_type_key_decal)               (void);

    // ecs system updates (run in the following order)
    void (*run_light_update_system)            (plComponentLibrary*);
    void (*run_object_update_system)           (plComponentLibrary*);

    // editor stuff
    plDrawList3D* (*get_drawlist)         (plView*);
    void          (*update_hovered_entity)(plView*, plVec2 offset, plVec2 windowScale); // request a pick under the mouse (offset/scale map window -> view pixels)
    bool          (*get_hovered_entity)   (plView*, plEntity*);                         // true when a new pick result arrived (lags by frames in flight)
    void          (*reload_scene_shaders) (plScene*);
    plDrawList3D* (*get_gizmo_drawlist)   (plView*);
    void          (*rebuild_scene_bvh)    (plScene*);
    
    // Borrowed live terrain data; NULL when index is out of range. Reacquire each
    // frame; invalidated by terrain/scene unload. Do not modify the chunk tree.
    const plTerrainChunkFile* (*get_terrain_chunk_file)(const plScene*, uint32_t index);

    // Queue a borrowed drawlist after begin_frame(), before render_view().
    // Queue resets each frame; keep the list alive through rendering all views.
    // All queued lists draw after post-processing. Overlay draws last through
    // geometry, like the gizmo drawlist, without testing or writing scene depth.
    void (*queue_drawlist)(plView*, plDrawList3D*, bool overlay);

    // misc.
    bool (*bake_probe)(plScene*, plEntity, plEcsTypeKey, const char* path); // save a complete capture and assign its asset
} plRendererI;

//-----------------------------------------------------------------------------
// [SECTION] initialization & view descriptions
//-----------------------------------------------------------------------------

typedef struct _plRendererInit
{
    plDevice*    ptDevice;
    plSwapchain* ptSwapchain;
} plRendererInit;

typedef struct _plSceneDesc
{
    size_t   szIndexBufferSize;      // initial capacity, default: 1 MiB; grows on demand
    size_t   szVertexBufferSize;     // initial capacity, default: 1 MiB; grows on demand
    size_t   szDataBufferSize;       // initial capacity, default: 1 MiB; grows on demand
    size_t   szMaterialBufferSize;   // initial capacity, default: 64 KiB; grows on demand
    size_t   szSkinBufferSize;       // initial capacity, default: 64 KiB; grows on demand
    uint32_t uShadowAtlasResolution; // initial side length, default: 1024; grows to device limit
} plSceneDesc;

typedef struct _plViewDesc
{
    uint32_t uWidth;
    uint32_t uHeight;
} plViewDesc;

typedef struct _plRenderViewDesc
{
    const plCamera* ptCamera;
} plRenderViewDesc;

//-----------------------------------------------------------------------------
// [SECTION] renderer options & assets
//-----------------------------------------------------------------------------

typedef struct _plRenderEnvironment
{
    plRendererSkyMode  eMode;
    plRendererSkyFlags eFlags;
    plVec3             tSunColor;
    plVec3             tSunDirection;
    float              fSunIntensity;
    
    //------------skybox rendering options--------------

    plAssetHandle tSkyboxTexture;
    uint32_t      uSkyboxResolution;

    //----------realistic rendering options------------
    
    // general
    float  fAtmosphereConversion;
    float  fSunRadius;
    float  fPlanetRadius;
    float  fAtmosphereHeight;
    plVec3 tScatteringRayleighGround;
    plVec3 tExtinctionRayleighGround;
    plVec3 tOzoneExtinction;
    float  fScatteringMieGround;
    float  fExtinctionMieGround;
    float  fMieScatteringExponent; // used in mie phase function

    // aerial perspective
    float    fMaxAerialDistance; // in atmosphere units
    float    fAerialDepthExponent; // depth slice distribution exponent
    uint32_t uAerialSamplesPerSlice; // samples per slice

    // Clouds: distances in atmosphere units; wind in atmosphere units/second.
    float    fCloudMultiScatter; // 0..1 higher-order scattering strength
    float    fCloudTemporalBlend; // 0 disables; up to 0.95 history weight (half resolution sky)
    float    fCloudCoverage;
    float    fCloudBaseHeight;
    float    fCloudThickness;
    float    fCloudExtinction; // inverse atmosphere units
    float    fCloudScale; // noise frequency per atmosphere unit
    plVec2   tCloudWind;
    uint32_t uCloudSteps; // 16..128
    uint32_t uCloudResolutionDivisor; // 1 = full, 2 = half (default); probes use full

    // Night sky (PL_RENDERER_SKY_FLAGS_NIGHT_SKY). Intensities are appearance controls.
    float  fStarIntensity; // 0 disables stars; default 1
    float  fStarRotation;  // rotation about world up, radians
    float  fMoonPhase;     // cycle: 0/1 new, 0.25 first quarter, 0.5 full, 0.75 last quarter
    float  fMoonIntensity; // 0 disables the moon; default 1
    float  fMoonRadius;    // angular radius in radians; default 0.01356
    float  fMoonlightIntensity; // full-moon scene illumination, independent of disk brightness; default 0.03
    plVec3 tMoonlightColor; // linear color; default (0.9, 0.93, 1)
} plRenderEnvironment;

typedef struct _plRendererSkyOptions
{
    plVec2 tTransmissionLutResolution;
    plVec2 tSkyLutResolution;
    plVec2 tMultiscatterLutResolution;
    plVec3 tAerialLutResolution;
} plRendererSkyOptions;

typedef struct _plRendererLightingOptions
{
    plRendererLightingFlags tFlags;
} plRendererLightingOptions;

typedef struct _plRendererShadowOptions
{
    plRendererShadowFlags tFlags;
    float                 fMaxShadowRange; // world units
    float                 fConstantDepthBias;
    float                 fSlopeDepthBias;
    uint32_t              uShadowCascadeCount;
    uint32_t              uShadowResolution;
    float                 fContactShadowLength;    // world units; 0 disables tracing
    float                 fContactShadowThickness; // view-space depth tolerance, world units
    float                 fContactShadowBias;      // surface offset, world units
    uint32_t              uContactShadowSteps;     // clamped to [1, 64]
} plRendererShadowOptions;

typedef struct _plRendererTonemapOptions
{
    plTonemapMode tMode;
    float         fExposure;   // default: 1.0
    float         fBrightness; // default: 0.0
    float         fContrast;   // default: 1.0
    float         fSaturation; // default: 1.0
} plRendererTonemapOptions;

typedef struct _plRendererBloomOptions
{
    plRendererBloomFlags tFlags;
    float                fStrength;    // default: 0.05
    float                fRadius;      // default: 1.5
    uint32_t             uChainLength; // default: 5
} plRendererBloomOptions;

// Optional diffuse screen-space global illumination.
typedef struct _plRendererSSGIOptions
{
    bool     bEnabled;
    float    fStrength;    // default 1.0
    float    fRadius;      // world units, default 2.0
    float    fThickness;   // world units, default 0.15
    uint32_t uRayCount;    // 1..32, default 8
    uint32_t uStepCount;   // 1..64, default 16
} plRendererSSGIOptions;

typedef struct _plRendererFogOptions
{
    plRendererFogFlags tFlags;
    plRendererFogMode  tMode;

    // common for all modes
    float  fStart;          // fog start distance
    float  fCutOffDistance; // max fog distance / cutoff
    plVec3 tColor;          // fog color

    // exponential fog mode only
    float fDensity;       // exponential/height fog density
    float fHeight;        // world-space height reference
    float fMaxOpacity;    // 0..1
    float fHeightFalloff; // fog falloff
    
} plRendererFogOptions;

enum _plRendererAOMode // Screen-space AO affects deferred and forward opaque ambient lighting.
{
    PL_RENDERER_AO_NONE = 0,
    PL_RENDERER_AO_SSAO,
    PL_RENDERER_AO_HBAO,
    PL_RENDERER_AO_MSAO
};

typedef struct _plRendererAOOptions
{
    plRendererAOMode tMode;     // default: none
    float            fRadius;   // world units; default: 0.5 (MSAO also uses 2x and 4x)
    float            fStrength; // default: 1.0; zero disables the pass
    float            fBias;     // normal-angle bias, 0..0.5; default: 0.05
} plRendererAOOptions;

typedef struct _plRenderSettings
{
    plRendererLightingOptions tLighting;
    plRendererShadowOptions   tShadows;
    plRendererFogOptions      tFog;
    plRendererBloomOptions    tBloom;
    plRendererSSGIOptions     tSSGI;
    plRendererTonemapOptions  tTonemap;
    plRendererSkyOptions      tSky;
    plRendererAOOptions       tAO;
    bool                      bFXAAEnabled; // post-tonemap antialiasing; default: false
} plRenderSettings;

typedef struct _plProbeCaptureSettings
{
    plProbeFlags  tFlags;
    plAssetHandle tBakedProbe;   // optional .plprobe; clear to resume capture
    uint32_t      uResolution;   // default: 128 reflection, 32 diffuse (power of two)
    uint32_t      uSamples;      // reflection filter samples; default: 128
    uint32_t      uInterval;     // default: 1 (1 to 6 capture faces per scheduled turn)
    float         fRange;        // influence radius
    float         fCaptureRange; // capture far plane; zero uses fRange
} plProbeCaptureSettings;

typedef struct _plProbeAsset
{
    uint32_t uFlags;       // bit 0: SH, bit 1: GGX, bit 2: sheen, bit 3: visibility
    uint32_t uResolution;
    uint32_t uMipCount;
    uint32_t auProbeCount[3]; // zero for a reflection probe
    plVec3   tSpacing;
    uint8_t* puData;       // owned: SH RGBA16F, GGX/sheen RGBA16F mip chains, then visibility RG16F
} plProbeAsset;

//-----------------------------------------------------------------------------
// [SECTION] enums
//-----------------------------------------------------------------------------

enum _plRendererFogFlags
{
    PL_RENDERER_FOG_FLAGS_NONE   = 0,
    PL_RENDERER_FOG_FLAGS_ACTIVE = 1 << 0,
};

enum _plRendererFogMode
{
    PL_RENDERER_FOG_MODE_LINEAR = 0,
    PL_RENDERER_FOG_MODE_EXPONENTIAL
};

enum _plRendererBloomFlags
{
    PL_RENDERER_BLOOM_FLAGS_NONE   = 0,
    PL_RENDERER_BLOOM_FLAGS_ACTIVE = 1 << 0,
};

enum _plRendererLightingFlags
{
    PL_RENDERER_LIGHTING_FLAGS_NONE                 = 0,
    PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED          = 1 << 0,
    PL_RENDERER_LIGHTING_FLAGS_NORMAL_MAPPING       = 1 << 1,
    PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS      = 1 << 2,
    PL_RENDERER_LIGHTING_FLAGS_NO_SHADOWS           = 1 << 3,
    PL_RENDERER_LIGHTING_FLAGS_NO_DIFFUSE_PROBES    = 1 << 4,
    PL_RENDERER_LIGHTING_FLAGS_NO_REFLECTION_PROBES = 1 << 5
};

enum _plRendererSkyMode
{
    PL_RENDERER_SKY_MODE_NONE = 0,
    PL_RENDERER_SKY_MODE_SKYBOX,
    PL_RENDERER_SKY_MODE_REALISTIC,
};

enum _plRendererSkyFlags
{
    PL_RENDERER_SKY_FLAGS_NONE = 0,

    // general options
    PL_RENDERER_SKY_FLAGS_SHADOWS            = 1 << 1,
    PL_RENDERER_SKY_FLAGS_SHOW_VISUALIZER    = 1 << 3,
    PL_RENDERER_SKY_FLAGS_DEBUG_CASCADES     = 1 << 4,
    PL_RENDERER_SKY_FLAGS_NO_CONTACT_SHADOWS = 1 << 7, // main celestial light opt-out

    // realistic options
    PL_RENDERER_SKY_FLAGS_MULTISCATTER       = 1 << 5,
    PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE = 1 << 6,
    PL_RENDERER_SKY_FLAGS_CLOUDS             = 1 << 8,
    PL_RENDERER_SKY_FLAGS_NIGHT_SKY          = 1 << 9,
    PL_RENDERER_SKY_FLAGS_MOONLIGHT          = 1 << 10,
};

enum _plRendererShadowFlags
{
    PL_RENDERER_SHADOW_FLAGS_NONE           = 0,
    PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT = 1 << 0,
    PL_RENDERER_SHADOW_FLAGS_PCF            = 1 << 1,
    PL_RENDERER_SHADOW_FLAGS_CONTACT        = 1 << 2,
};

enum _plTerrainFlags
{
    PL_TERRAIN_FLAGS_NONE        = 0,
    PL_TERRAIN_FLAGS_WIREFRAME   = 1 << 0,
    PL_TERRAIN_FLAGS_SHOW_LEVELS = 1 << 1,
    PL_TERRAIN_FLAGS_SHOW_TILES  = 1 << 2,
};

enum _plLightFlags
{
    PL_LIGHT_FLAG_NONE               = 0,
    PL_LIGHT_FLAG_CAST_SHADOW        = 1 << 0,
    PL_LIGHT_FLAG_VISUALIZER         = 1 << 2,
    PL_LIGHT_FLAG_NO_CONTACT_SHADOWS = 1 << 3, // opt out; global setting remains the master switch
};

enum _plProbeFlags
{
    PL_PROBE_FLAGS_NONE                    = 0,
    PL_PROBE_FLAGS_DIRTY                   = 1 << 0,
    PL_PROBE_FLAGS_REALTIME                = 1 << 1,
    PL_PROBE_FLAGS_INCLUDE_SKY             = 1 << 2,
    PL_PROBE_FLAGS_PARALLAX_CORRECTION_BOX = 1 << 3,
};

enum _plObjectFlags
{
    PL_OBJECT_FLAGS_NONE           = 0,
    PL_OBJECT_FLAGS_RENDERABLE     = 1 << 0,
    PL_OBJECT_FLAGS_CAST_SHADOW    = 1 << 1,
    PL_OBJECT_FLAGS_RECEIVE_SHADOW = 1 << 2,
    PL_OBJECT_FLAGS_OUTLINE        = 1 << 3,
    PL_OBJECT_FLAGS_DIRTY          = 1 << 4,
    PL_OBJECT_FLAGS_WATER_CLIPMAP  = 1 << 5  // horizontal ocean at world Y, for a single water submesh
};

enum _plRenderSceneFlags
{
    PL_RENDERER_SCENE_FLAGS_NONE             = 0,
    PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY = 1 << 0,
    PL_RENDERER_SCENE_FLAGS_SKY_LUTS_DIRTY   = 1 << 1,
    PL_RENDERER_SCENE_FLAGS_SKYBOX_DIRTY     = 1 << 2,
};

//-----------------------------------------------------------------------------
// [SECTION] ECS components
//-----------------------------------------------------------------------------

typedef struct _plObjectComponent
{
    plObjectFlags  tFlags;
    plAssetHandle  tMesh;
    plEntityId     tTransformId; // persistent id of transform entity (serialized)
    uint32_t       uFirstSubmesh;
    uint32_t       uSubmeshCount;
    plAABB         tAABB;
    plEntity       tTransform; // runtime handle resolved from "tTransformId"
    plAssetHandle* atMaterialOverrides;
} plObjectComponent;

// Attach a transform on the same entity. Its world matrix maps the unit box
// [-0.5, 0.5] to the projection volume. Local XY supplies UVs; projection is -Z.
// Decals blend material base color/texture alpha without changing receiver alpha.
typedef struct _plDecalComponent
{
    plAssetHandle tMaterial;
    float         fOpacity;       // [0, 1], default 1
    float         fNormalCutoff;  // cosine against projector +Z, default 0.1
    float         fEdgeFade;      // fraction of box half extent, [0, 1]
    int           iSortOrder;     // higher values blend last
    bool          bEnabled;
} plDecalComponent;

typedef struct _plTerrainComponent
{
    plAssetHandle  tTerrain;
    plTerrainFlags tFlags;
    float          fTau;
    float          fSlopeStart;
    float          fSlopeEnd;
    float          fTerrainShadowConstantDepthBias;
    float          fTerrainShadowSlopeDepthBias;
} plTerrainComponent;

typedef struct _plEnvironmentComponent
{
    plAssetHandle tEnvironment;
} plEnvironmentComponent;

typedef struct _plRendererComponent
{
    plAssetHandle tRenderer;
} plRendererComponent;

typedef struct _plReflectionProbeComponent
{
    plProbeCaptureSettings tSettings;
} plReflectionProbeComponent;

// Axis-aligned grid centered at the entity translation. Spacing is in world units.
typedef struct _plDiffuseProbeVolumeComponent
{
    plProbeCaptureSettings tCapture; // range is the influence distance outside the grid
    plVec3                 tSpacing;
    uint32_t               auProbeCount[3];
    bool                   bVisibility;
    float                  fNormalBias; // world units; applied to visibility queries
} plDiffuseProbeVolumeComponent;

typedef struct _plLightComponent
{
    plLightType  tType;
    plLightFlags tFlags;
    plVec3       tColor;
    float        fIntensity;
    float        fRange;
    float        fRadius;
    float        fInnerConeAngle; // radians; default: 0
    float        fOuterConeAngle; // radians; default: PI/8
    plVec3       tPosition;
    plVec3       tDirection; // world direction; transform +Z overrides this for spot/directional lights
    uint32_t     uShadowResolution; // 0 -> automatic
} plLightComponent;

#ifdef __cplusplus
}
#endif

#endif // PL_RENDERER_EXT_H
