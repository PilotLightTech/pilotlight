/*
   pl_renderer_internal.h
     - internal renderer API
*/

/*
Index of this file:
// [SECTION] header guard
// [SECTION] includes
// [SECTION] defines
// [SECTION] global APIs
// [SECTION] forward declarations
// [SECTION] enums
// [SECTION] render pass & resource records
// [SECTION] probe state & capture resources
// [SECTION] view state
// [SECTION] scene state
// [SECTION] renderer context
// [SECTION] culling & shadow inputs
// [SECTION] global data
// [SECTION] internal API
*/

//-----------------------------------------------------------------------------
// [SECTION] header guard
//-----------------------------------------------------------------------------

#ifndef PL_RENDERER_INTERNAL_H
#define PL_RENDERER_INTERNAL_H

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include <float.h> // FLT_MAX
#include <limits.h>
#include "pl.h"
#include "pl_renderer_ext.h"
#include "pl_string.h"
#include "pl_memory.h"
#define PL_MATH_INCLUDE_FUNCTIONS
#include "pl_math.h"

// stable extensions
#include "pl_graphics_ext.h"
#include "pl_profile_ext.h"
#include "pl_log_ext.h"
#include "pl_ecs_ext.h"
#include "pl_resource_ext.h"
#include "pl_image_ext.h"
#include "pl_stats_ext.h"
#include "pl_gpu_allocators_ext.h"
#include "pl_job_ext.h"
#include "pl_draw_ext.h"
#include "pl_ui_ext.h"
#include "pl_shader_ext.h"
#include "pl_rect_pack_ext.h"
#include "pl_console_ext.h"
#include "pl_screen_log_ext.h"
#include "pl_vfs_ext.h"
#include "pl_starter_ext.h"
#include "pl_transform_ext.h"

// unstable extensions
#include "pl_freelist_ext.h"
#include "pl_collision_ext.h"
#include "pl_image_ops_ext.h"
#include "pl_terrain_ext.h"
#include "pl_stage_ext.h"
#include "pl_animation_ext.h"
#include "pl_mesh_ext.h"
#include "pl_camera_ext.h"
#include "pl_bvh_ext.h"
#include "pl_shader_library_ext.h"
#include "pl_gjk_ext.h"
#include "pl_script_ext.h"
#include "pl_material_ext.h"
#include "pl_asset_ext.h"
#include "pl_skeleton_ext.h"
#include "pl_texture_ext.h"
#include "pl_json_ext.h"

// shader interop
#include "pl_shader_interop_renderer.h"
#include "pl_shader_interop_terrain.h"

//-----------------------------------------------------------------------------
// [SECTION] defines
//-----------------------------------------------------------------------------

#define PL_MAX_INSTANCES_PER_DRAWABLE 256
#define PL_DRAWABLE_OBJECT_KEY UINT32_MAX

// A prime bucket count distributes the packed 16-bit fields under pl_hms_get's
// modulo indexing. More buckets than entries guarantees lookup termination.
#define PL_PROBE_SELECTION_HASH_SIZE 4093

// v3: SH atlas stored as RGBA16F (v1/v2 used RGBA32F and are rejected; rebake)
#define PL_PROBE_ASSET_VERSION 3

// Diffuse samples captured/projected per scheduler invocation, in one submission.
// prepare_scene currently invokes the scheduler only on frame slot zero.
#define PL_PROBE_SAMPLES_PER_FRAME 4

//-----------------------------------------------------------------------------
// [SECTION] global APIs
//-----------------------------------------------------------------------------

#ifdef PL_UNITY_BUILD
    #include "pl_unity_ext.inc"
#else
    static const plMemoryI*  gptMemory = NULL;
    #define PL_ALLOC(x)      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
    #define PL_REALLOC(x, y) gptMemory->tracked_realloc((x), (y), __FILE__, __LINE__)
    #define PL_FREE(x)       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)

    #ifndef PL_DS_ALLOC
        #define PL_DS_ALLOC(x)                      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
        #define PL_DS_ALLOC_INDIRECT(x, FILE, LINE) gptMemory->tracked_realloc(NULL, (x), FILE, LINE)
        #define PL_DS_FREE(x)                       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)
    #endif

    static struct _plIO* gptIO = 0;

    // stable apis
    static const plDataRegistryI*  gptDataRegistry  = NULL;
    static const plGraphicsI*      gptGfx           = NULL;
    static const plImageI*         gptImage         = NULL;
    static const plStatsI*         gptStats         = NULL;
    static const plGPUAllocatorsI* gptGpuAllocators = NULL;
    static const plJobI*           gptJob           = NULL;
    static const plDrawI*          gptDraw          = NULL;
    static const plIOI*            gptIOI           = NULL;
    static const plShaderI*        gptShader        = NULL;
    static const plProfileI*       gptProfile       = NULL;
    static const plLogI*           gptLog           = NULL;
    static const plRectPackI*      gptRect          = NULL;
    static const plConsoleI*       gptConsole       = NULL;
    static const plVfsI*           gptVfs           = NULL;
    static const plStarterI*       gptStarter       = NULL;
    static const plScreenLogI*     gptScreenLog     = NULL;
    static const plResourceI*      gptResource      = NULL;
    static const plEcsI*           gptEcs           = NULL;
    static const plUiI*            gptUI            = NULL;
    static const plTransformI*     gptTransform     = NULL;
    static const plJsonI*          gptJson          = NULL;
    static const plCameraI*        gptCamera        = NULL;
    static const plCameraEcsI*     gptCameraEcs     = NULL;
    static const plBVHI*           gptBvh           = NULL;
    static const plAnimationI*     gptAnimation     = NULL;
    static const plMeshI*          gptMesh          = NULL;
    static const plShaderLibraryI* gptShaderLibrary = NULL;
    static const plMaterialI*      gptMaterial      = NULL;
    static const plTerrainI*       gptTerrain       = NULL;
    static const plStageI*         gptStage         = NULL;
    static const plFreeListI*      gptFreeList      = NULL;
    static const plImageOpsI*      gptImageOps      = NULL;
    static const plScriptI*        gptScript        = NULL;
    static const plGjkI*           gptGjk           = NULL;
    static const plCollisionI*     gptCollision     = NULL;
    static const plAssetI*         gptAsset         = NULL;
    static const plSkeletonI*      gptSkeleton      = NULL;
    static const plTextureI*       gptTexture       = NULL;
    
#endif

#include "pl_ds.h"

//-----------------------------------------------------------------------------
// [SECTION] forward declarations
//-----------------------------------------------------------------------------

// basic types
typedef struct _plView                  plView;
typedef struct _plScene                 plScene;
typedef struct _plRendererData          plRendererData;
typedef struct _plSkinData              plSkinData;
typedef struct _plDrawable              plDrawable;
typedef struct _plCullData              plCullData;
typedef struct _plEnvironmentProbeData  plEnvironmentProbeData;
typedef struct _plTerrain               plTerrain; // opaque type for a terrain
typedef struct _plOcean                 plOcean;

// enums & flags
typedef int plDrawableFlags;
typedef int plSceneInternalFlags;
typedef int plRenderBucket;

//-----------------------------------------------------------------------------
// [SECTION] enums
//-----------------------------------------------------------------------------

enum _plDrawableFlags
{
    PL_DRAWABLE_FLAG_NONE              = 0,
    PL_DRAWABLE_FLAG_PATH_FORWARD      = 1 << 0,
    PL_DRAWABLE_FLAG_PATH_DEFERRED     = 1 << 1,
    PL_DRAWABLE_FLAG_PATH_TRANSMISSION = 1 << 2,
    PL_DRAWABLE_FLAG_HAS_ALPHA         = 1 << 3, // for shadow pass
    PL_DRAWABLE_FLAG_CASTS_SHADOW      = 1 << 4,
    PL_DRAWABLE_FLAG_PATH_FOLIAGE      = 1 << 5,
    PL_DRAWABLE_FLAG_PROBE             = 1 << 6,
    PL_DRAWABLE_FLAG_WATER_CLIPMAP     = 1 << 7,
};

enum _plSceneInternalFlags
{
    PL_SCENE_INTERNAL_FLAG_NONE                  = 0,
    PL_SCENE_INTERNAL_FLAG_ACTIVE                = 1 << 0,
    PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED = 1 << 1,
    PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED        = 1 << 2,
    PL_SCENE_INTERNAL_FLAG_OBJECT_COUNT_DIRTY    = 1 << 3,
    PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY = 1 << 4,
};

enum _plRenderBucket
{
    PL_RENDER_BUCKET_DEFERRED = 0,
    PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED,
    PL_RENDER_BUCKET_FORWARD,
    PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED,
    PL_RENDER_BUCKET_FORWARD_TRANSPARENT,
    PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED,
    PL_RENDER_BUCKET_TRANSMISSION,
    PL_RENDER_BUCKET_OUTLINE,
    PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED,
    PL_RENDER_BUCKET_OUTLINE_TRANSMISSION,
    PL_RENDER_BUCKET_FOLIAGE,
    PL_RENDER_BUCKET_FOLIAGE_OUTLINE,

    PL_RENDER_BUCKET_COUNT
};

// CPU-recorded workload totals across all scenes/views in the stats frame.
// Call on the render thread only, with a string literal (stats retains the name).
// Each call site caches its counter; plStatsI::new_frame resets the values.
#define PL_RENDERER_STAT(name, value) do { \
    static double* pdRendererStat = NULL; \
    if(!pdRendererStat) pdRendererStat = gptStats->get_counter(name); \
    *pdRendererStat += (double)(value); \
} while(0)

//-----------------------------------------------------------------------------
// [SECTION] render pass & resource records
//-----------------------------------------------------------------------------

typedef struct _plDrawGeometry
{
    plBufferHandle tVertexBuffer;
    plBufferHandle tIndexBuffer;
    uint32_t       uIndexOffset;
    uint32_t       uTriangleCount;
    float          fWaterClipmapStep; // zero for ordinary meshes
} plDrawGeometry;

// Scene-owned reusable CPU storage for one view or probe face at a time.
// Bucket order follows active drawable order; this does not sort transparency.
typedef struct _plRenderBins
{
    uint32_t* sbuVisibleDrawables; // main-view picking/stats only; captures leave this empty
    uint32_t* asbuDrawables[PL_RENDER_BUCKET_COUNT];
    plDrawGeometry tWaterClipmap; // prefix visible to this camera
} plRenderBins;

#if PL_MATERIAL_MAX_FFT_CASCADES != PL_MAX_OCEAN_CASCADES
    #error "Material and GPU ocean cascade limits must agree"
#endif

typedef struct _plOceanCascade
{
    plBufferHandle tSpectrum;
    plTextureHandle tDisplacement;
    plTextureHandle tGradient;
    plTextureHandle tGradientMip0;
    float fPatchSize;
    float fCrestReference;
} plOceanCascade;

typedef struct _plOcean
{
    plAssetHandle tMaterial;
    plMaterialWater tSettings;
    plBufferHandle tScratch; // row and column transforms run sequentially
    double dLastFoamTime; // shared by all cascades and views
    plOceanCascade atCascades[PL_MAX_OCEAN_CASCADES];
} plOcean;

typedef struct _plGbufferFillPassInfo
{
    plRenderBucket    tBucket;
    plShaderHandle    tShader;
    uint32_t          uGlobalIndex;
    plBindGroupHandle tBG2;
    plDrawArea*       ptArea;
} plGbufferFillPassInfo;

typedef struct _plDeferredLightingPassInfo
{
    uint32_t uGlobalIndex;
    uint32_t uProbe;
    plBindGroupHandle tBG2;
    bool bProbe;
    plDrawArea* ptArea;
} plDeferredLightingPassInfo;

// The caller owns the render pass, barriers, bins and area. This is only the
// camera/bind-group context needed by the three shared mesh geometry stages.
typedef struct _plGeometryTarget
{
    plBindGroupHandle tGBufferBG;
    plBindGroupHandle tViewBG;
    uint32_t          uGlobalIndex; // 0 for a view, cubemap face index for a capture
    plDrawArea*       ptArea;
    bool              bProbe;
    bool              bVisibility; // probe visibility overrides solid single-sided bucket culling
} plGeometryTarget;

typedef struct _plForwardPassInfo
{
    plRenderBucket    tBucket;
    plShaderHandle    tShader;
    uint32_t          uGlobalIndex;
    plDrawArea*       ptArea;
    bool              bProbe;
    int               iAlphaFilter; // 0: all, 1: opaque/masked, 2: blended (outlined buckets can contain both)
} plForwardPassInfo;

// ORM alpha is binary16: every integer from 0 through 2048 is exact.
// 0 = background, 1 = geometry without probes, 2 = overflow/sky fallback.
typedef struct _plProbeSelectionTable
{
    plGpuProbeSelection atEntries[PL_MAX_PROBE_SELECTION_INDEX + 1];
    plHashMapStatic64   tLookup;
    uint64_t            auKeys[PL_PROBE_SELECTION_HASH_SIZE];
    uint64_t            auValues[PL_PROBE_SELECTION_HASH_SIZE];
    uint32_t            uCount;
    uint32_t            uPeakEntries;
    uint32_t            uOverflowRequests;
    uint32_t            uInvalidRequests;
} plProbeSelectionTable;

typedef struct _plDrawableKey
{
    uint64_t uEntity;
    uint32_t uSubmesh;
    uint32_t _padding;
} plDrawableKey;

typedef struct _plRendererLight
{
    plEntity        tEntity;
    plFreeListNode* ptShadowBufferOffset;
} plRendererLight;

typedef struct _plShadowPackData
{
    uint32_t    uLightIndex;
    plLightType tType;
} plShadowPackData;

typedef struct _plSkinData
{
    bool            bActive;
    plEntity        tEntity;
    uint32_t        uVertexCount;
    int             iSourceDataOffset;
    int             iDestDataOffset;
    int             iDestVertexOffset;
    plFreeListNode* ptFreeListNode;
} plSkinData;

typedef struct _plVisibleDrawable
{
    uint32_t uDrawableIndex;
} plVisibleDrawable;

typedef struct _plDrawable
{
    uint32_t        uDataOffset;
    uint32_t        uVertexOffset;
    uint32_t        uMaterialIndex;
    uint32_t        uIndexOffset;
    uint32_t        uTriangleCount;
    uint32_t        uInstanceCount;
    uint32_t        uTransformIndex; // used in regular drawing (instance offset)
    uint32_t        uInstanceIndex;  // used in shadows (instance offset)
    plDrawableFlags tFlags;
    bool            bCulled; // scratch overwritten by view/probe/light culling; not persistent visibility
} plDrawable;

typedef struct _plDrawableResources
{
    plFreeListNode* ptTransformNode;
    plFreeListNode* ptInstanceNode;
    plFreeListNode* ptIndexBufferNode;
    plFreeListNode* ptVertexBufferNode;
    plFreeListNode* ptDataBufferNode;
    plFreeListNode* ptSkinBufferNode;
    uint32_t        uSubmeshIndex;
    uint32_t        uSubmeshCount;
    plEntity        tEntity;
    plEntity*       sbtEntities; // for instancing
    uint32_t        uSkinIndex;
} plDrawableResources;

//-----------------------------------------------------------------------------
// [SECTION] probe state & capture resources
//-----------------------------------------------------------------------------

typedef struct _plEnvironmentProbeDataPack
{
    uint32_t uResolution;

    // g-buffer textures
    plTextureHandle tAlbedoTexture;
    plTextureHandle tNormalTexture;
    plTextureHandle tAOMetalRoughnessTexture;
    plTextureHandle tDepthTexture;

    // views
    plTextureHandle atAlbedoTextureViews[6];
    plTextureHandle atNormalTextureViews[6];
    plTextureHandle atAOMetalRoughnessTextureViews[6];
    plTextureHandle atDepthTextureViews[6];

    plBindGroupHandle atLightingBindGroup[6];
} plEnvironmentProbeDataPack;

// CPU scheduling state of one capture location. Reflection probes and the sky
// have one; volumes have one per grid sample. SH/visibility data live in shared atlases.
typedef struct _plProbeSample
{
    plVec3   tCapturePosition; // where it was last captured (detects moves)
    uint32_t uCurrentFace;
    uint32_t uDirtyFaces;
    uint32_t uFilterStep;
    bool     bFiltering;
    bool     bInitialized;
    bool     bRefreshPending;
} plProbeSample;

// Used for persistent probe owners and cached capture workspaces. Local owners
// own filtered outputs/sample state and temporarily borrow raw capture handles.
typedef struct _plEnvironmentProbeData
{
    plEntity       tEntity;
    plEcsTypeKey   tComponentType;
    bool           bDiffuse;
    bool           bReflection;
    bool           bBaked;
    bool           bVisibility;
    plAssetHandle  tBakedAsset;
    uint32_t       uBakedVersion;
    plProbeSample* sbtSamples;   // one per capture location
    uint32_t       uActiveSample; // sample currently captured/filtered (set by the scheduler)
    uint32_t       auProbeCount[3];
    plVec3         tSpacing;
    plVec2         tTargetSize;
    plGpuViewData  tViewData;

    plGpuDirectionLightShadow* sbtDLightShadowData;

    uint32_t uDataPackIndex;
    plTextureHandle tRawOutputTexture;
    plTextureHandle atRawOutputTextureViews[6];
    plTextureHandle tRawOutputMipView; // 2D-array view of every face and mip (source for the reflection mip chain)

    plTextureHandle tRawDistanceTexture;
    plTextureHandle tVisibilityTexture;
    uint32_t        uVisibilitySampler;
    plTextureHandle tDiffuseSHTexture;
    uint32_t        uDiffuseSHSampler;
    plTextureHandle tGGXEnvTexture;
    uint32_t        uGGXEnvSampler;
    plTextureHandle tSheenEnvTexture;
    uint32_t        uSheenEnvSampler;

    // GPU buffers
    plBufferHandle tViewBuffer;

    // bind groups
    plBindGroupHandle tViewBG;
    plBindGroupHandle tGBufferBG;
    plBindGroupHandle tDShadowBG;
    plBindGroupHandle tSunCameraBG;

    plBufferHandle tSunCameraBuffers;
    plBufferHandle tDShadowCameraBuffers;
    plBufferHandle tDLightShadowDataBuffer;

    bool bRealtime; // cached from the owning component once per update
    int iMips;

    // capture workspaces only (plScene::sbtProbeCaptures)
    uint32_t uCaptureFrame;     // frame-in-flight index + batch slot * PL_MAX_FRAMES_IN_FLIGHT owning the host-visible buffers
    bool     bBorrowedTextures; // raw textures belong to the slot-independent workspace
} plEnvironmentProbeData;

//-----------------------------------------------------------------------------
// [SECTION] view state
//-----------------------------------------------------------------------------

// Owned by one view. Working levels follow the active viewport size and are
// released when AO is disabled; the result follows the main view texture capacity.
typedef struct _plViewAO
{
    plTextureHandle atDepth[3];      // full, half, quarter resolution
    plTextureHandle atVisibility[3]; // visibility, view depth, encoded normal
    plVec2          tSize;           // active size used to allocate working levels
    plTextureHandle tResult;         // retained for lighting bindings even with AO disabled
} plViewAO;

// Owned by one view. Chains grow during preparation and are retired on resize
// or when disabled; their CPU array storage is retained until view destruction.
typedef struct _plViewBloom
{
    plTextureHandle* sbtDownChain;
    plTextureHandle* sbtUpChain;
    uint32_t         uChainLength; // active levels, limited by settings and view size
} plViewBloom;

// Owned by one view. These half-resolution targets and their history are separate
// from the scene-owned cloud shadow volume and probe capture resources.
typedef struct _plViewClouds
{
    plTextureHandle tLowResTexture;
    plTextureHandle atHistory[2];  // resolved radiance and transmittance
    plTextureHandle atDistance[2]; // representative cloud distance and source depth

    // The next write slot and the metadata used to validate the previous result.
    uint32_t            uHistoryIndex;
    bool                bHistoryValid;
    uint64_t            ulHistoryFrame;
    float               fHistoryTime;
    plVec2              tHistorySize; // active viewport size, not texture capacity
    plMat4              tHistoryViewProjection;
    plMat4              tHistoryProjection;
    plGpuOrigin         tHistoryCamera;
    plVec3              tHistoryForward;
    plRenderEnvironment tHistoryEnvironment;
} plViewClouds;

// View-owned LUTs and their generation/sampling bindings, indexed by frame slot.
// Transmission and multiscatter LUTs remain scene-owned inputs to these groups.
typedef struct _plViewAtmosphere
{
    plTextureHandle   atSkyViewLut[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle atSkyViewLutBG[PL_MAX_FRAMES_IN_FLIGHT]; // generate the sky-view LUT
    plBindGroupHandle atSkyBG[PL_MAX_FRAMES_IN_FLIGHT];        // sample it while drawing the sky
    plTextureHandle   atAerialLut[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle atAerialLutBG[PL_MAX_FRAMES_IN_FLIGHT];   // generate the aerial LUT
    plBindGroupHandle atAerialBG[PL_MAX_FRAMES_IN_FLIGHT];      // composite into final color using depth
} plViewAtmosphere;

// Owned by one view. GPU requests use frame-slot buffers; begin_frame reads a
// completed slot, and get_hovered_entity consumes its new-result notification.
typedef struct _plViewPicking
{
    plBindGroupHandle atBindGroups[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle    atReadbackBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    bool              abReadbackPending[PL_MAX_FRAMES_IN_FLIGHT];
    bool              abResultReady[PL_MAX_FRAMES_IN_FLIGHT];

    bool     bRequestPending;
    plVec2   tOffset;
    plVec2   tWindowScale;
    plEntity tHoveredEntity; // last completed result, also returned when no new result is ready
} plViewPicking;

// Owned by one view. Mask indices alternate within the jump-flood pass; they
// are independent of frame slots. The composite also copies raw HDR to final.
typedef struct _plViewOutline
{
    plTextureHandle   tMaskTexture0; // seed coordinates, then jump-flood ping-pong
    plTextureHandle   tMaskTexture1;
    plBindGroupHandle atJumpFloodBG[2];
    plBindGroupHandle atCompositeBG[2]; // indexed by uLastMaskIndex
    uint32_t          uLastMaskIndex;
    uint32_t          uWidth;
} plViewOutline;

// View-owned sun/directional shadow inputs, with GPU resources per frame slot.
// The atlas image and instance buffer remain scene-owned; captures use their own inputs.
typedef struct _plViewShadows
{
    plGpuDirectionLightShadow* sbtDirectionalData;

    plBindGroupHandle atDirectionalBG[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle atSunBG[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle    atDirectionalCameraBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle    atSunCameraBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle    atDirectionalDataBuffers[PL_MAX_FRAMES_IN_FLIGHT];
} plViewShadows;

typedef struct _plView
{
    plScene* ptParentScene; // borrowed; must outlive this view
    uint32_t uIndex;
    plGpuViewData tViewData;

    plViewShadows tShadows;

    // bind groups
    plBindGroupHandle tLightingBindGroup;
    plBindGroupHandle atDeferredBG1[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle tTonemapBG;
    plBindGroupHandle atViewBG[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle tFinalTextureBG; // handed out to draw result (see get_view_color_bind_group)

    // size of the rendered area (textures may be larger; see resize_view)
    plVec2 tTargetSize;

    // textures
    plTextureHandle  tAlbedoTexture;               // g-buffer (reused as the pick pass color target)
    plTextureHandle  tNormalTexture;               // g-buffer
    plTextureHandle  tAOMetalRoughnessTexture;     // g-buffer
    plTextureHandle  tRawOutputTexture;            // HDR lighting result (reused as FXAA input after tonemapping)
    plTextureHandle  tContactShadowDepthTexture;   // immutable depth snapshot
    plTextureHandle  tDepthTexture;                // g-buffer
    plTextureHandle  tTransmissionDepthTexture;    // opaque depth snapshot for water
    plTextureHandle  tTransmissionTexture;         // transmission texture
    plTextureHandle  tFinalTexture;                // output texture
    plTextureHandle  tSSGITexture;                 // diffuse screen-space GI
    plViewBloom      tBloom;
    plViewAO         tAO;
    plViewOutline    tOutline;

    // GPU buffers
    plBufferHandle atViewBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atClusterBuffers[PL_MAX_FRAMES_IN_FLIGHT];

    // picking requests, GPU readback & completed results
    plViewPicking tPicking;
    
    // drawing api
    plDrawList3D* pt3DGizmoDrawList;
    plDrawList3D* pt3DDrawList;
    plDrawList3D* pt3DSelectionDrawList;
    plDrawList3D** sbptQueuedDrawlists;
    plDrawList3D** sbptQueuedOverlayDrawlists;

    // view based options
    bool bDrawLightsDebug;
    bool bDrawBoundingBoxesDebug;
    bool bDrawObjectNames;
    bool bDrawBvhDebug;
    bool bFrustumCulling;
    bool bFreezeCameraNextFrame;
    bool bFrozenCamera;
    bool bShowOrigin;
    plCamera tCullCamera;
    bool bShowGrid;
    bool bShowSelectedBoundingBox;

    // grid
    float  fGridCellSize;
    float  fGridMinPixelsBetweenCells;
    plVec4 tGridColorThin;
    plVec4 tGridColorThick;

    // atmosphere LUTs & bindings
    plViewAtmosphere tAtmosphere;

    // cloud resources & temporal history
    plViewClouds tClouds;

} plView;

//-----------------------------------------------------------------------------
// [SECTION] scene state
//-----------------------------------------------------------------------------

// Value inputs captured at prepare_scene entry. No asset ownership is transferred.
typedef struct _plScenePreparedInputs
{
    plRenderSettings    tSettings;
    plRenderEnvironment tEnvironment;
} plScenePreparedInputs;

typedef struct _plScene
{
    plSceneDesc          tInit;
    const char*          pcName;
    plSceneFlags         tFlags;
    plSceneInternalFlags tInternalFlags;
    plComponentLibrary*  ptComponentLibrary;
    plView**             sbptViews; // child views
    plShaderLibrary*     ptShaderLibrary; // borrowed from plRendererData; shared by all scenes
    bool                 bMultiViewport;

    // bind group layouts
    plBindGroupLayoutHandle tViewBGLayout;
    plBindGroupLayoutHandle tShadowGlobalBGLayout;

    plAssetHandle tSettings;
    plAssetHandle tEnvironment;

    // Refreshed once per preparation; shared by its resources, probes and paired views.
    plScenePreparedInputs tPrepared;

    // Scene-owned capture G-buffers, cached by resolution.
    plEnvironmentProbeDataPack* sbtProbeDataPacks;
    // Rebuilt and consumed serially for each view/probe face; freed with the scene.
    plRenderBins tRenderBins;

    // Lifetime total; independent of the per-frame stats reset.
    uint64_t          uResourceGrowthCount;

    // shadow atlas (point & spot lights)
    bool              bShadowAtlasReady;
    uint32_t          uShadowAtlasIndex;
    uint32_t          uShadowAtlasResolution;
    plShadowPackData* sbtShadowRectData;
    plPackRect*       sbtShadowRects;

    // One scene-owned image reused by views/captures; prepare/render must remain paired.
    // Atlas rect 0 is the sun, followed by directional lights.
    plPackRect* sbtShadowViewRects;
    uint32_t    uSunShadowAtlasIndex;
    uint32_t    uSunShadowAtlasResolution;

    // CPU buffers (temporary staging)
    uint32_t* sbuIndexBuffer;
    plVec3*   sbtVertexPosBuffer;
    plVec4*   sbtVertexDataBuffer;
    plVec4*   sbtSkinVertexDataBuffer;

    // projected decals, in scene insertion order
    plEntity* sbtDecals;

    // hashmaps
    plHashMap64 tMaterialHashmap;
    plHashMap64 tTextureIndexHashmap;     // texture handle <-> index
    plHashMap64 tCubeTextureIndexHashmap; // texture handle <-> index
    plHashMap64 tDrawableHashmap;         // entity <-> drawable
    plHashMap64 tInstanceHashmap;         // entity <-> base entity

    // textures
    plTextureHandle tBrdfLutTexture;
    plTextureHandle tSkyboxTexture;
    plTextureHandle tShadowTexture;
    plTextureHandle tSunShadowTexture;

    // meshes (shared)
    plAssetHandle tSphereMesh;

    // shaders
    plShaderHandle tGBufferFillShader;
    plShaderHandle tGBufferFillNoCullShader;
    plShaderHandle tForwardShader;
    plShaderHandle tForwardNoCullShader;
    plShaderHandle tTransmissionShader;
    plShaderHandle tFoliageShader;
    plShaderHandle tGBufferFillWireframeShader;
    plShaderHandle tGBufferFillNoCullWireframeShader;
    plShaderHandle tForwardTransparent;
    plShaderHandle tForwardWireframeTransparent;
    plShaderHandle tForwardNoCullTransparent;
    plShaderHandle tForwardNoCullWireframeTransparent;
    plShaderHandle tForwardWireframeShader;
    plShaderHandle tForwardNoCullWireframeShader;
    plShaderHandle tTransmissionWireframeShader;
    plShaderHandle tOutlineShader;
    plShaderHandle tOutlineNoCullShader;
    plShaderHandle tSunShader;
    plShaderHandle tDirectionalLightingShader;
    plShaderHandle tClusteredLightingShader;
    plShaderHandle tSpotLightingShader;
    plShaderHandle tProbeLightingShader;
    plShaderHandle tPointLightingShader;
    plShaderHandle tTerrainShader;
    plShaderHandle tTerrainShadowShader;
    plShaderHandle tTerrainWireframeShader;
    plShaderHandle tShadowShader;
    plShaderHandle tShadowAlphaShader;

    // compute shaders
    plComputeShaderHandle tSkinningShader;

    // atmosphere rendering stuff
    plShaderHandle        tSkyShader;
    plComputeShaderHandle tSunTransmissionLutShader;
    plComputeShaderHandle tSunMultiscatterShader;
    plComputeShaderHandle tSkyViewLutShader;
    plComputeShaderHandle tSkyAerialLutShader;
    plComputeShaderHandle tSkyAerialShader;
    plComputeShaderHandle tCloudShader;
    plComputeShaderHandle tCloudLowResShader;
    plComputeShaderHandle tCloudCompositeShader;
    plComputeShaderHandle tCloudTemporalShader;
    plComputeShaderHandle tCloudShadowShader;
    plTextureHandle       atCloudShadowTexture[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle     atCloudShadowBG[PL_MAX_FRAMES_IN_FLIGHT];
    uint32_t              auCloudShadowIndex[PL_MAX_FRAMES_IN_FLIGHT];
    bool                  abSunTransmissionLutDirty[PL_MAX_FRAMES_IN_FLIGHT]; // per frame slot; covers the multiscatter LUT too
    uint64_t              uSunTransmissionLutHash;                            // hash of the LUT inputs last marked dirty
    plTextureHandle       atSunTransmissionLut[PL_MAX_FRAMES_IN_FLIGHT];
    plTextureHandle       atSunMultiscatterLut[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle     atSunTransmissionBG1[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle     atSunMultiscatterBG1[PL_MAX_FRAMES_IN_FLIGHT];
    plTextureHandle       tSkyProbeLut;
    plBindGroupHandle     tSkyProbeLutBG2;
    plBindGroupHandle     tSkyProbeBG2;
    
    // bind groups
    plBindGroupHandle tSkyboxBindGroup;
    plBindGroupHandle tSkinBindGroup0;
    plBindGroupHandle atSkinBindGroup1[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle atShadowBG[PL_MAX_FRAMES_IN_FLIGHT];
    plBindGroupHandle atSceneBindGroups[PL_MAX_FRAMES_IN_FLIGHT];

    // GPU buffers
    plBufferHandle atSceneBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atPointLightBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atSpotLightBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atDirectionLightBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atTransformBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle tInstanceBuffer;
    plBufferHandle atDynamicSkinBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atShadowCameraBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atPointLightShadowDataBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle atSpotLightShadowDataBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferHandle tGPUProbeDataBuffers;
    plBufferHandle atFilterWorkingBuffers[6]; // used for runtime filtering
    plBufferHandle tIndexBuffer;
    plBufferHandle tVertexBuffer;
    plBufferHandle tStorageBuffer;
    plBufferHandle tMaterialDataBuffer;

    plBufferHandle        atProbeSelectionBuffers[PL_MAX_FRAMES_IN_FLIGHT];
    plProbeSelectionTable tProbeSelections;
    bool                  bProbeSelectionOverflowReported;

    // Object probe selections are recomputed only when the candidate records change or
    // an object's bounds center moves (cache indexed by transform slot).
    uint64_t  uProbeSelectionSignature;
    uint32_t* sbuProbeSelectionCache;
    plVec3*   sbtProbeSelectionCenters;
    uint32_t  auProbeSelectionsSynced[PL_MAX_FRAMES_IN_FLIGHT]; // table entries already in each frame's buffer

    // freelists
    plFreeList tIndexBufferFreeList;
    plFreeList tVertexBufferFreeList;
    plFreeList tStorageBufferFreeList;
    plFreeList tSkinBufferFreeList;
    plFreeList tMaterialFreeList;
    plFreeList tShadowCameraFreeList;
    plFreeList tTransformFreelist;
    plFreeList tInstanceFreelist;

    // material helpers & hashmaps (material component <-> GPU material)
    plOcean*         sbtOceans;
    plBufferHandle   tWaterClipmapVertices;
    plBufferHandle   tWaterClipmapIndices;
    float            fWaterClipmapStep; // finest spacing requested this frame
    plFreeListNode** sbptMaterialNodes;
    plAssetHandle*   sbtDirtyMaterials;

    // shadows
    plGpuPointLightShadow* sbtPointLightShadowData;
    plGpuSpotLightShadow*  sbtSpotLightShadowData;

    // bindless texture system
    uint32_t uTextureIndexCount;
    uint32_t uCubeTextureIndexCount;

    // drawables
    plDrawable tUnitSphereDrawable;

    // SOA drawables
    plDrawable*          sbtDrawables;
    plDrawableResources* sbtDrawableResources;
    uint32_t*            sbuFreeDrawableSlots;
    uint32_t*            sbuActiveDrawables;

    // bvh data
    plBVH       tBvh;
    plAABB*     sbtBvhAABBs;
    plAABB*     sbtSunCasterBoundsLS; // scratch shared by cascades within one update
    plBVHNode** sbptNodeStack;

    // CPU-side data for GPU buffers
    plGpuSceneData       tSceneData;
    plRenderEnvironment  tProbeEnvironment;
    double               dProbeRefreshQueuedTime;
    double               dProbeEnvironmentChangeTime;
    bool                 bProbeEnvironmentValid;
    bool                 bProbeRefreshPending;
    uint32_t             uProbeUpdateIndex;
    uint32_t             uProbeUpdateSample;
    uint32_t             uScheduledProbe;
    uint32_t             uScheduledSample;
    plGpuPointLight*     sbtPointLightData;
    plGpuSpotLight*      sbtSpotLightData;
    plGpuDirectionLight* sbtDirectionLightData;
    plGpuProbe*          sbtGPUProbeData;
    uint32_t*            sbuProbeCandidates;

    // misc.
    plRendererLight*        sbtPointLights;
    plRendererLight*        sbtSpotLights;
    plRendererLight*        sbtDirectionLights;
    plEnvironmentProbeData* sbtProbeData;
    uint32_t*               sbuFreeProbeDataSlots;
    plEnvironmentProbeData  tDefaultProbeData;
    plEnvironmentProbeData* sbtProbeCaptures; // shared temporary capture resources, one per capture resolution

    // skin data management
    plSkinData* sbtSkinData;
    uint32_t*   sbuFreeSkinSlots;

    // transform index & instancing management
    uint32_t  uTransformCapacity;
    uint32_t  uShadowInstanceCapacity;

    // terrain
    plEntity   tTerrain;
    plTerrain* ptTerrain;
    uint32_t   auCurrentFlatMaterial[5];
    uint32_t   auCurrentSteepMaterial[5];

    // debug stuff
    bool bWireframe;
    bool bShowProbes;
    bool bShowProbeLighting;
    float fProbeDisplayRadius;
    bool bShowProbeRange;
    plShaderDebugMode tShaderDebugMode;

    // shadow caster culling results (0: opaque, 1: alpha tested)
    plVisibleDrawable* sbtVisibleDrawables0;
    plVisibleDrawable* sbtVisibleDrawables1;

    bool bDynamicBVH;

    // tools
    bool bToolShowDrawables;
} plScene;

//-----------------------------------------------------------------------------
// [SECTION] renderer context
//-----------------------------------------------------------------------------

typedef struct _plRendererData
{
    bool            bFullyInitialized;
    plDevice*       ptDevice;
    plDeviceInfo    tDeviceInfo;
    plTempAllocator tTempAllocator;

    // bind groups
    plBindGroupPool* ptBindGroupPool;
    plBindGroupPool* aptTempGroupPools[PL_MAX_FRAMES_IN_FLIGHT];

    // attachment formats per pass type (main is used as a template for views)
    plRenderAttachmentInfo tMainAttachmentInfo;
    plRenderAttachmentInfo tDeferredLightingAttachmentInfo;
    plRenderAttachmentInfo tTransparentAttachmentInfo;
    plRenderAttachmentInfo tPostProcessAttachmentInfo;
    plRenderAttachmentInfo tUVAttachmentInfo;
    plRenderAttachmentInfo tDepthAttachmentInfo;
    plRenderAttachmentInfo tPickAttachmentInfo;

    // renderer specific log channel
    uint64_t uLogChannel;
    uint64_t uLogChannelTerrain;

    // samplers
    plSamplerHandle tSamplerLinearClamp;
    plSamplerHandle tSamplerNearestClamp;
    plSamplerHandle tSamplerLinearRepeat;
    plSamplerHandle tSamplerNearestRepeat;

    // default textures
    plTextureHandle tDummyTexture;
    plTextureHandle tDummyTextureCube;

    plScene** sbptScenes;

    // Shaders, bind group layouts and pipeline variants depend only on the device and
    // the attachment formats above, so all scenes share one library. Created with the
    // first scene and kept until cleanup, so later scenes reuse existing pipelines.
    plShaderLibrary* ptShaderLibrary;

    // Serial recording scratch shared by all scenes, views and captures
    plDrawStream tDrawStream;
    
    // Dynamic allocations for the current frame slot; refreshed by begin_frame
    plDynamicDataBlock tCurrentDynamicDataBlock;

    // stats
    double* pdDrawCalls;

    // asset keys
    plAssetTypeKey tAssetTypeKeyEnvironment;
    plAssetTypeKey tAssetTypeKeySettings;
    plAssetTypeKey tAssetTypeKeyProbe;

    // ecs key cache
    plEcsTypeKey tLightComponentType;
    plEcsTypeKey tReflectionProbeComponentType;
    plEcsTypeKey tDiffuseProbeVolumeComponentType;
    plEcsTypeKey tObjectComponentType;
    plEcsTypeKey tTerrainComponentType;
    plEcsTypeKey tDecalComponentType;
    plEcsTypeKey tEnvironmentComponentType;
    plEcsTypeKey tRendererComponentType;

    // debug tools
    bool bShowTools;
} plRendererData;

//-----------------------------------------------------------------------------
// [SECTION] culling & shadow inputs
//-----------------------------------------------------------------------------

typedef struct _plCullData
{
    plScene*        ptScene;
    plFrustum       tFrustum;
    plVec3          atFrustumCorners[8];
    uint32_t        uFrustumCornerCount;
    plSphere        tSphere;
    plCone          tCone;
} plCullData;

typedef struct _plCSMInfo
{
    plBufferHandle             tDShadowCameraBuffer;
    plBufferHandle             tDLightShadowDataBuffer;
    plGpuDirectionLightShadow* sbtDLightShadowData;
    plBindGroupHandle          tBindGroup;
    bool                       bProbe; // fit the cube around the camera (shared by all six probe faces)
} plCSMInfo;

typedef struct _plCloudShadowGrid
{
    plVec3 tCenter;
    plVec4 atAxes[3];
} plCloudShadowGrid;

//-----------------------------------------------------------------------------
// [SECTION] global data
//-----------------------------------------------------------------------------

// context data
static plRendererData* gptData = NULL;

//-----------------------------------------------------------------------------
// [SECTION] internal API
//-----------------------------------------------------------------------------

// misc.
static inline plDynamicBinding pl__allocate_dynamic_data(plDevice* ptDevice, uint32_t uSize){ return pl_allocate_dynamic_data(gptGfx, gptData->ptDevice, &gptData->tCurrentDynamicDataBlock, uSize);}
static bool pl__renderer_add_drawable_data_to_global_buffer(plScene*, uint32_t uDrawableIndex, uint32_t uSubmeshIndex);
static void pl__renderer_update_object_groups(plScene*);

// drawable index management
static uint32_t pl__renderer_get_drawable_slot   (plScene*);
static void     pl__renderer_return_drawable_slot(plScene*, uint32_t);

// skin index management
static uint32_t pl__renderer_get_skin_slot   (plScene*);
static void     pl__renderer_return_skin_slot(plScene*, uint32_t);

// job system tasks
static void pl__renderer_cull_job            (plInvocationData, void*, void*);
static void pl__renderer_cull_point_light_job(plInvocationData, void*, void*);
static void pl__renderer_cull_spot_light_job (plInvocationData, void*, void*);

// camera helpers
static void pl__camera_build_perspective_frustum(const plCamera*, plFrustum*);
static void pl__camera_build_orthographic_frustum(const plCamera*, plFrustum*);

// shadow atlas helpers
static bool pl__renderer_pack_shadow_atlas     (plScene*);
static bool pl__renderer_pack_view_shadow_atlas(plScene*);

// scene render helpers
static void pl__renderer_perform_skinning           (plCommandBuffer*, plScene*);
static void pl__renderer_generate_direction_view_map(plCommandBuffer*, plScene*, const plCamera*, plCSMInfo);
static void pl__renderer_generate_sun_shadow_map    (plCommandBuffer*, plScene*, plGpuViewData*, plBufferHandle, plBufferHandle, const plCamera*, plBindGroupHandle, bool probe);
static void pl__renderer_generate_shadow_maps       (plCommandBuffer*, plScene*, const plCamera**, uint32_t count);

// bindless helpers
static uint32_t pl__renderer_get_bindless_texture_index(plScene*, plTextureHandle);
static uint32_t pl__renderer_get_bindless_cube_texture_index(plScene*, plTextureHandle);
static void     pl__renderer_return_bindless_texture_index(plScene*, plTextureHandle);
static void     pl__renderer_return_bindless_cube_texture_index(plScene*, plTextureHandle);

// scene helpers
static void     pl__renderer_scene_create_bindgroup_layouts  (plScene*);
static void     pl__renderer_scene_create_shaders            (plScene*);
static void     pl__renderer_scene_create_compute_shaders    (plScene*);
static void     pl__renderer_scene_create_textures           (plScene*);
static void     pl__renderer_scene_create_buffers            (plScene*);
static void     pl__renderer_scene_create_bindgroups         (plScene*);
static void     pl__renderer_scene_update_bindgroups         (plScene*);
static void     pl__renderer_scene_create_brdf_lut           (plScene*);
static void     pl__renderer_scene_create_sky_luts_textures  (plScene*, const plRendererSkyOptions*);
static void     pl__renderer_scene_update_sky_luts_bindgroups(plScene*);
static void     pl__renderer_scene_load_skybox_from_panorama (plScene*, const char* path, int res);
static uint32_t pl__renderer_get_or_create_material_slot     (plScene*, plAssetHandle);
static void     pl__renderer_load_shaders                    (plScene*);
static void     pl__renderer_update_instance_buffer          (plScene*);

// view helpers
static void pl__renderer_view_create_textures           (plView*);
static void pl__renderer_view_create_buffers            (plView*);
static void pl__renderer_view_create_bindgroups         (plView*);
static void pl__renderer_view_update_bindgroups         (plView*);
static void pl__renderer_view_create_sky_luts_textures  (plView*, const plRendererSkyOptions*);
static void pl__renderer_view_update_sky_luts_bindgroups(plView*);

// environment probe helpers
static plProbeCaptureSettings* pl__renderer_probe_capture                  (plScene*, plEcsTypeKey, plEntity);
static const plProbeAsset*     pl__renderer_probe_asset                    (plAssetHandle, plEcsTypeKey);
static void                    pl__renderer_probe_upload_bake              (plScene*, plEnvironmentProbeData*, const plProbeAsset*);
static void                    pl__renderer_probe_create_capture           (plScene*, plEnvironmentProbeData*);
static void                    pl__renderer_probe_create_textures          (plScene*, plEnvironmentProbeData*);
static void                    pl__renderer_probe_create_buffers           (plScene*, plEnvironmentProbeData*);
static void                    pl__renderer_probe_create_bindgroups        (plScene*, plEnvironmentProbeData*);
static void                    pl__renderer_probe_update_bindgroups        (plScene*, plEnvironmentProbeData*);
static void                    pl__renderer_probe_update_capture_bindgroups(plScene*);
static uint32_t                pl__renderer_probe_data_pack_index          (plScene*, uint32_t res);
static void                    pl__renderer_probe_update_all               (plScene*);
static void                    pl__renderer_update_sky_probe               (plScene*);
static void                    pl__renderer_probe_create_environment_map   (plScene*, plEnvironmentProbeData*, uint32_t uSampleCount, bool bIncremental, plCommandBuffer* ptBatchCmd);

// ecs helpers
static bool pl__renderer_add_drawable_objects_to_scene(plScene*, uint32_t count, const plEntity* objects);
static void pl__renderer_add_probes_to_scene          (plScene*, uint32_t count, const plEntity* probes, plEcsTypeKey);
static void pl__renderer_add_lights_to_scene          (plScene*, uint32_t count, const plEntity* lights);

// terrain
static plTerrain* pl__renderer_terrain_create(plCommandBuffer*, plAssetHandle);
static void       pl__renderer_terrain_destroy(plTerrain*);
static void       pl__renderer_terrain_prepare(plTerrain*);
static void       pl__render_chunk(plScene*, plTerrain*, const plCamera*, plCommandBuffer*, plTerrainChunk*, plTerrainChunkFile*, uint32_t, float fViewportWidth);
static void       pl__render_chunk_shadow(plScene*, plTerrain*, const plCamera*, plCommandBuffer*, plTerrainChunk*, plTerrainChunkFile*, uint32_t uGlobalIndex, float fShadowViewportWidth, float fShadowViewportHeight);

// forward declarations
plBindGroupHandle pl_renderer_get_view_color_bind_group  (plView* ptView, plVec2* ptMaxUVOut);
void              pl_renderer_editor_reload_scene_shaders(plScene*);
void              pl_renderer_editor_rebuild_scene_bvh   (plScene*);
void              pl_renderer_update_scene_asset         (plScene*, plAssetHandle);
bool              pl_renderer_remove_component_from_scene(plScene*, plEntity, plEcsTypeKey);

// probe selection
static void                pl__probe_selection_table_reset     (plProbeSelectionTable*, bool bSkyAvailable);
static uint32_t            pl__probe_selection_table_intern    (plProbeSelectionTable*, plGpuProbeSelection);
static uint32_t            pl__renderer_intern_probe_selection(plScene*, plGpuProbeSelection);
static plGpuProbeSelection pl__renderer_select_probes         (const plScene*, plVec3 tPosition);
static void                pl__renderer_update_object_probes  (plScene*);

static inline uint32_t
pl__probe_read_u32(const uint8_t* puData)
{
    return (uint32_t)puData[0] | (uint32_t)puData[1] << 8 | (uint32_t)puData[2] << 16 | (uint32_t)puData[3] << 24;
}

static inline void
pl__probe_write_u32(uint8_t* puData, uint32_t uValue)
{
    for(uint32_t i = 0; i < 4; i++)
        puData[i] = (uint8_t)(uValue >> (8 * i));
}

#endif // PL_RENDERER_INTERNAL_H
