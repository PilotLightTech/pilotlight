/*
   pl_draw_ext.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] defines
// [SECTION] structs for backends
// [SECTION] internal structs
// [SECTION] global data
// [SECTION] internal api
// [SECTION] public api implementation
// [SECTION] default font stuff
// [SECTION] internal api implementation
// [SECTION] extension loading
// [SECTION] unity build
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include <float.h>
#include <stdlib.h>
#include "pl.h"
#define PL_MATH_INCLUDE_FUNCTIONS
#include "pl_draw_ext.h"
#include "pl_memory.h"
#include "pl_string.h"

#ifdef PL_UNITY_BUILD
    #include "pl_unity_ext.inc"
#endif

// stb libs
#include "stb_rect_pack.h"
#include "stb_truetype.h"

// extensions
#include "pl_vfs_ext.h" // file
#include "pl_graphics_ext.h"
#include "pl_shader_ext.h"
#include "pl_stats_ext.h"
#include "pl_log_ext.h"

//-----------------------------------------------------------------------------
// [SECTION] defines
//-----------------------------------------------------------------------------

#ifndef PL_MAX_DRAWLISTS
    #define PL_MAX_DRAWLISTS 64
#endif

// Integer-width coverage rows baked into every font atlas.
#define PL_DRAW_CORNER_RADIUS_MAX 16
#define PL_DRAW_LINE_WIDTH_MAX 63
#define PL_DRAW_LINE_DETAIL_COUNT 13
#define PL_DRAW_LINE_ROW_COUNT (PL_DRAW_LINE_WIDTH_MAX + 1 + PL_DRAW_LINE_DETAIL_COUNT)

// Submitted workload totals; plStatsI::new_frame resets these counters.
#define PL_DRAW_STAT(name, value) do { \
    static double* pdDrawStat = NULL; \
    if(!pdDrawStat) pdDrawStat = gptStats->get_counter(name); \
    *pdDrawStat += (double)(value); \
} while(0)

// advanced callbacks (you probably shouldn't be using this, mostly for backends)
typedef void (*plDrawCallback)(const plDrawList2D*, const plDrawCommand*);
#define plDrawCallbackResetRenderState (plDrawCallback)(-8)

//-----------------------------------------------------------------------------
// [SECTION] structs for backends
//-----------------------------------------------------------------------------

typedef struct _plDraw3DData
{
    plMat4 tMVP;
    plVec4 tOriginHigh;
    plVec4 tOriginLow;
    float  fAspect;
    float  afPadding[3];
} plDraw3DData;

typedef struct _plDrawVertex
{
    float    afPos[2];
    float    afUv[2];
    uint32_t uColor;
} plDrawVertex;

typedef struct _plDrawVertex3DSolid
{
    float    afPos[3];
    uint32_t uColor;
} plDrawVertex3DSolid;

typedef struct _plDrawVertex3DLine
{
    float    afPos[3];
    float    fDirection;
    float    fThickness;
    float    fMultiply;
    float    afPosOther[3];
    uint32_t uColor;
} plDrawVertex3DLine;

typedef struct _plDraw3DText
{
    plFont*  ptFont;
    float    fSize;
    plVec3   tP;
    uint32_t uColor;
    char     acText[PL_MAX_NAME_LENGTH];
    float    fWrap;
} plDraw3DText;

typedef struct _plDraw3DBufferCache
{
    plBufferHandle tVertexBuffer;
    plBufferHandle tIndexBuffer;
    uint32_t       uVertexBytes;
    uint32_t       uIndexBytes;
} plDraw3DBufferCache;

typedef struct _plDrawList3D
{
    plDrawList3DFlags tFlags;
    plDraw3DBufferCache atBufferCache[2]; // solids, lines

    // solid
    plDrawVertex3DSolid* sbtSolidVertexBuffer;
    uint32_t*            sbtSolidIndexBuffer;

    // lines
    plDrawVertex3DLine*  sbtLineVertexBuffer;
    uint32_t*            sbtLineIndexBuffer;

    // text
    plDraw3DText*  sbtTextEntries;
    plDrawList2D*  pt2dDrawlist;
    plDrawLayer2D* ptLayer;
} plDrawList3D;

typedef struct _plDrawCommand
{
    uint32_t       uVertexOffset;
    uint32_t       uIndexOffset;
    uint32_t       uElementCount;
    plTextureID    tTextureId;
    plRect         tClip;
    bool           bSdf;
    bool           bLinearSampler; // baked line coverage requires bilinear filtering
    plDrawCallback tUserCallback;
    void*          pUserCallbackData;
    uint32_t       uUserCallbackDataSize;
} plDrawCommand;

typedef struct _plDrawList2D
{
    plDrawVertex*  sbtVertexBuffer;
    uint32_t*      sbuIndexBuffer;
    uint32_t       uIndexBufferByteSize;
    plDrawCommand* sbtDrawCommands;
    
    // [INTERNAL]
    plDrawLayer2D** _sbtSubmittedLayers;
    plDrawLayer2D** _sbtLayerCache;
    plDrawLayer2D** _sbtLayersCreated;
    plRect*         _sbtClipStack;
} plDrawList2D;

typedef struct _plFontAtlas
{

    plVec2         tAtlasSize;
    plTextureID    tTexture;
    unsigned char* pucPixelsAsRGBA32;
    void*          ptUserData;

    // [INTERNAL]
    plFont*           _ptFontListHead;
    plFontCustomRect* _sbtCustomRects;
    unsigned char*    _pucPixelsAsAlpha8;
    plVec2            _tWhiteUv;
    int               _iGlyphPadding;
    size_t            _szPixelDataSize;
    plFontCustomRect* _ptWhiteRect;
    float             _fTotalArea;
    plVec4            _atLineUv[PL_DRAW_LINE_ROW_COUNT];
    bool              _bLinesReady;
    plVec4            _aatCornerUv[PL_DRAW_CORNER_RADIUS_MAX + 1][PL_DRAW_CORNER_RADIUS_MAX + 1];
} plFontAtlas;

//-----------------------------------------------------------------------------
// [SECTION] internal structs
//-----------------------------------------------------------------------------

typedef struct _plPipelineEntry
{
    uint32_t           uMSAASampleCount;
    plShaderHandle     tRegularPipeline;
    plShaderHandle     tSecondaryPipeline;
    plDrawFlags        tFlags;
    plRenderAttachmentInfo tFormatInfo;
} plPipelineEntry;

typedef struct _plBufferInfo
{
    plBufferHandle tVertexBuffer;
    uint32_t       uVertexBufferSize;
    uint32_t       uVertexBufferOffset;
} plBufferInfo;

typedef struct _plFontCustomRect
{
    uint32_t       uWidth;
    uint32_t       uHeight;
    uint32_t       uX;
    uint32_t       uY;
    unsigned char* pucBytes;
} plFontCustomRect;

typedef struct _plFontChar
{
    uint16_t x0;
    uint16_t y0;
    uint16_t x1;
    uint16_t y1;
    float    xOff;
    float    yOff;
    float    xAdv;
    float    xOff2;
    float    yOff2;
} plFontChar;

typedef struct _plDrawLayer2D
{
    plDrawList2D*  ptDrawlist;
    plDrawCommand* sbtCommandBuffer;
    uint32_t*      sbuIndexBuffer;
    plVec2*        sbtPath;
    plVec2*        sbtUserPath;
    plVec2*        sbtStrokePoints;
    plVec2*        sbtStrokeScratch;
    uint32_t       uVertexCount;
} plDrawLayer2D;

typedef struct _plFontPrepData
{
    stbtt_fontinfo    tFontInfo;
    stbtt_pack_range* ptRanges;
    stbrp_rect*       ptRects;
    uint32_t          uTotalCharCount;
    float             fScale;
    bool              bPrepped;
    float             fAscent;
    float             fDescent;
} plFontPrepData;

typedef struct _plDrawContext
{
    // 2D resources
    plPoolAllocator tDrawlistPool2D;
    plDrawList2D    atDrawlists2DBuffer[PL_MAX_DRAWLISTS];
    plDrawList2D*   aptDrawlists2D[PL_MAX_DRAWLISTS];
    uint32_t        uDrawlistCount2D;

    // 3D resources
    plPoolAllocator tDrawlistPool3D;
    plDrawList3D    atDrawlists3DBuffer[PL_MAX_DRAWLISTS];
    plDrawList3D*   aptDrawlists3D[PL_MAX_DRAWLISTS];
    uint32_t        uDrawlistCount3D;

    // current font
    plFontAtlas* ptAtlas;

    // backend
    plDevice*            ptDevice;
    plTempAllocator      tTempAllocator;
    plSamplerHandle      tFontSampler;
    plSamplerHandle      tNearSampler;
    plBindGroupHandle    tFontSamplerBindGroup;
    plBindGroupHandle    tNearSamplerBindGroup;
    plBindGroupHandle    tCurrentSamplerBindGroup;
    plPipelineEntry*     sbt3dPipelineEntries;
    plPipelineEntry*     sbt2dPipelineEntries;
    plBindGroupPool*     ptBindGroupPool;

    // bind group layouts
    plBindGroupLayoutHandle tSamplerBindGroupLayout;
    plBindGroupLayoutHandle tTextureBindGroupLayout;

    // shared resources
    plBufferHandle atIndexBuffer[PL_MAX_FRAMES_IN_FLIGHT];
    uint32_t       auIndexBufferSize[PL_MAX_FRAMES_IN_FLIGHT];
    uint32_t       auIndexBufferOffset[PL_MAX_FRAMES_IN_FLIGHT];

    plBufferInfo atBufferInfo[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferInfo at3DBufferInfo[PL_MAX_FRAMES_IN_FLIGHT];
    plBufferInfo atLineBufferInfo[PL_MAX_FRAMES_IN_FLIGHT];

    // dynamic buffer system
    plDynamicDataBlock tCurrentDynamicDataBlock;

    // formatting buffer
    char* sbcTempTextBuffer;
} plDrawContext;

//-----------------------------------------------------------------------------
// [SECTION] global data
//-----------------------------------------------------------------------------

static plDrawContext* gptDrawCtx = NULL;
static uint64_t uLogChannelDrawBackend = UINT64_MAX;

static unsigned char*        ptrBarrierOutE_ = NULL;
static unsigned char*        ptrBarrierOutB_ = NULL;
static const unsigned char * ptrBarrierInB_;
static unsigned char*        ptrDOut_ = NULL;

#ifndef PL_UNITY_BUILD
    static const plMemoryI*  gptMemory = NULL;
    #define PL_ALLOC(x)      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
    #define PL_REALLOC(x, y) gptMemory->tracked_realloc((x), (y), __FILE__, __LINE__)
    #define PL_FREE(x)       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)

    #ifndef PL_DS_ALLOC
        #define PL_DS_ALLOC(x)                      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
        #define PL_DS_ALLOC_INDIRECT(x, FILE, LINE) gptMemory->tracked_realloc(NULL, (x), FILE, LINE)
        #define PL_DS_FREE(x)                       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)
    #endif

    static const plVfsI*      gptVfs = NULL;
    static const plGraphicsI* gptGfx    = NULL;
    static const plStatsI*    gptStats  = NULL;
    static const plShaderI*   gptShader = NULL;
    static const plLogI*      gptLog    = NULL;
    static const plIOI*       gptIOI    = NULL;
    static plIO*              gptIO     = NULL;
#endif

#include "pl_ds.h"

//-----------------------------------------------------------------------------
// [SECTION] internal api
//-----------------------------------------------------------------------------

static inline float
pl__draw_framebuffer_scale(void)
{
    // Match the logical-coordinate to framebuffer conversion used at submission.
    // Platform display scales are uniform; use the larger axis conservatively
    // for the scalar AA width and tessellation tolerance if they differ.
    const plVec2 tScale = gptIO ? gptIO->tMainFramebufferScale : (plVec2){1.0f, 1.0f};
    const float fX = tScale.x > 0.0f ? tScale.x : 1.0f;
    const float fY = tScale.y > 0.0f ? tScale.y : 1.0f;
    return pl_max(fX, fY);
}

static void pl__convex_fill_aa_ex(plDrawLayer2D*, const plVec2*, uint32_t, uint32_t, float, plTextureID, plVec2);
static uint32_t pl__circle_segments     (float fRadius, uint32_t uRequestedSegments);
static void pl__convex_fill_aa          (plDrawLayer2D*, const plVec2*, uint32_t, uint32_t uColor, float fHalfFringe);
static void pl__prepare_draw_command    (plDrawLayer2D*, plTextureID, bool sdf);
static void pl__prepare_draw_command_ex (plDrawLayer2D*, plTextureID, bool sdf, bool linearSampler);
static void pl__reserve_triangles       (plDrawLayer2D*, uint32_t uIndexCount, uint32_t uVertexCount);
static void pl__add_vertex              (plDrawLayer2D*, plVec2 tPos, uint32_t uColor, plVec2 tUv);
static void pl__add_index               (plDrawLayer2D*, uint32_t uVertexStart, uint32_t i0, uint32_t i1, uint32_t i2);
static bool pl__draw_can_merge_commands (const plDrawCommand* ptFirstCommand, const plDrawCommand* ptSecondCommand);
static void pl__draw_append_draw_command(plDrawList2D*, plDrawCommand);

static const plFontGlyph* pl__find_glyph(plFont* ptFont, uint32_t c);

// math
#define pl__add_vec2(left, right)      (plVec2){(left).x + (right).x, (left).y + (right).y}
#define pl__subtract_vec2(left, right) (plVec2){(left).x - (right).x, (left).y - (right).y}
#define pl__mul_vec2_f(left, right)    (plVec2){(left).x * (right), (left).y * (right)}
#define pl__mul_f_vec2(left, right)    (plVec2){(left) * (right).x, (left) * (right).y}

// stateful drawing
#define pl__submit_path(ptLayer, tOptions)\
    pl_draw_add_lines((ptLayer), (ptLayer)->sbtPath, pl_sb_size((ptLayer)->sbtPath), (tOptions));\
    pl_sb_reset((ptLayer)->sbtPath);

#define PL_NORMALIZE2F_OVER_ZERO(VX,VY) \
    { float d2 = (VX) * (VX) + (VY) * (VY); \
    if (d2 > 0.0f) { float inv_len = 1.0f / sqrtf(d2); (VX) *= inv_len; (VY) *= inv_len; } } (void)0

static inline void
pl__add_3d_indexed_lines(plDrawList3D* ptDrawlist, uint32_t uIndexCount, const plVec3* atPoints,const uint32_t* auIndices, plDrawLineOptions tOptions)
{

    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtLineVertexBuffer);
    const uint32_t uIndexStart = pl_sb_size(ptDrawlist->sbtLineIndexBuffer);
    const uint32_t uLineCount = uIndexCount / 2;

    pl_sb_resize(ptDrawlist->sbtLineVertexBuffer, uVertexStart + 4 * uLineCount);
    pl_sb_resize(ptDrawlist->sbtLineIndexBuffer, uIndexStart + 6 * uLineCount);

    uint32_t uCurrentVertex = uVertexStart;
    uint32_t uCurrentIndex = uIndexStart;
    for(uint32_t i = 0; i < uLineCount; i++)
    {
        const uint32_t uIndex0 = auIndices[i * 2];
        const uint32_t uIndex1 = auIndices[i * 2 + 1];

        const plVec3 tP0 = atPoints[uIndex0];
        const plVec3 tP1 = atPoints[uIndex1];

        plDrawVertex3DLine tNewVertex0 = {
            {tP0.x, tP0.y, tP0.z},
            -1.0f,
            tOptions.fThickness,
            1.0f,
            {tP1.x, tP1.y, tP1.z},
            tOptions.uColor
        };

        plDrawVertex3DLine tNewVertex1 = {
            {tP1.x, tP1.y, tP1.z},
            -1.0f,
            tOptions.fThickness,
            -1.0f,
            {tP0.x, tP0.y, tP0.z},
            tOptions.uColor
        };

        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex] = tNewVertex0;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 1] = tNewVertex1;

        tNewVertex0.fDirection = 1.0f;
        tNewVertex1.fDirection = 1.0f;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 2] = tNewVertex1;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 3] = tNewVertex0;

        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 1] = uCurrentVertex + 1;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 2] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 3] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 4] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 5] = uCurrentVertex + 3;

        uCurrentVertex += 4;
        uCurrentIndex += 6;
    }
}

static inline void
pl_draw_add_3d_lines(plDrawList3D* ptDrawlist, uint32_t uCount, const plVec3* atPoints, plDrawLineOptions tOptions)
{
    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtLineVertexBuffer);
    const uint32_t uIndexStart = pl_sb_size(ptDrawlist->sbtLineIndexBuffer);

    pl_sb_resize(ptDrawlist->sbtLineVertexBuffer, uVertexStart + 4 * uCount);
    pl_sb_resize(ptDrawlist->sbtLineIndexBuffer, uIndexStart + 6 * uCount);

    uint32_t uCurrentVertex = uVertexStart;
    uint32_t uCurrentIndex = uIndexStart;
    for(uint32_t i = 0; i < uCount; i++)
    {
        const plVec3 tP0 = atPoints[i * 2];
        const plVec3 tP1 = atPoints[i * 2 + 1];

        plDrawVertex3DLine tNewVertex0 = {
            {tP0.x, tP0.y, tP0.z},
            -1.0f,
            tOptions.fThickness,
            1.0f,
            {tP1.x, tP1.y, tP1.z},
            tOptions.uColor
        };

        plDrawVertex3DLine tNewVertex1 = {
            {tP1.x, tP1.y, tP1.z},
            -1.0f,
            tOptions.fThickness,
            -1.0f,
            {tP0.x, tP0.y, tP0.z},
            tOptions.uColor
        };

        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex] = tNewVertex0;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 1] = tNewVertex1;

        tNewVertex0.fDirection = 1.0f;
        tNewVertex1.fDirection = 1.0f;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 2] = tNewVertex1;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 3] = tNewVertex0;

        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 1] = uCurrentVertex + 1;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 2] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 3] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 4] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 5] = uCurrentVertex + 3;

        uCurrentVertex += 4;
        uCurrentIndex += 6;
    }
}

static inline void
pl__add_3d_path(plDrawList3D* ptDrawlist, uint32_t uCount, const plVec3* atPoints, plDrawLineOptions tOptions)
{
    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtLineVertexBuffer);
    const uint32_t uIndexStart = pl_sb_size(ptDrawlist->sbtLineIndexBuffer);

    pl_sb_resize(ptDrawlist->sbtLineVertexBuffer, uVertexStart + 4 * (uCount - 1));
    pl_sb_resize(ptDrawlist->sbtLineIndexBuffer, uIndexStart + 6 * (uCount - 1));

    uint32_t uCurrentVertex = uVertexStart;
    uint32_t uCurrentIndex = uIndexStart;
    for(uint32_t i = 0; i < uCount - 1; i++)
    {
        const plVec3 tP0 = atPoints[i];
        const plVec3 tP1 = atPoints[i + 1];

        plDrawVertex3DLine tNewVertex0 = {
            {tP0.x, tP0.y, tP0.z},
            -1.0f,
            tOptions.fThickness,
            1.0f,
            {tP1.x, tP1.y, tP1.z},
            tOptions.uColor
        };

        plDrawVertex3DLine tNewVertex1 = {
            {tP1.x, tP1.y, tP1.z},
            -1.0f,
            tOptions.fThickness,
            -1.0f,
            {tP0.x, tP0.y, tP0.z},
            tOptions.uColor
        };

        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex] = tNewVertex0;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 1] = tNewVertex1;

        tNewVertex0.fDirection = 1.0f;
        tNewVertex1.fDirection = 1.0f;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 2] = tNewVertex1;
        ptDrawlist->sbtLineVertexBuffer[uCurrentVertex + 3] = tNewVertex0;

        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 1] = uCurrentVertex + 1;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 2] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 3] = uCurrentVertex + 0;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 4] = uCurrentVertex + 2;
        ptDrawlist->sbtLineIndexBuffer[uCurrentIndex + 5] = uCurrentVertex + 3;

        uCurrentVertex += 4;
        uCurrentIndex += 6;
    }
}

// backend
static plBufferHandle         pl__create_staging_buffer(const plBufferDesc*, const char* pcName, uint32_t uIdentifier);
static const plPipelineEntry* pl__get_3d_pipeline (uint32_t uMSAASampleCount, plDrawFlags, const plRenderAttachmentInfo* ptFormatInfo);
static const plPipelineEntry* pl__get_2d_pipeline (uint32_t uMSAASampleCount, const plRenderAttachmentInfo* ptFormatInfo);

static inline bool
pl__format_info_equal(const plRenderAttachmentInfo* ptInfo0, const plRenderAttachmentInfo* ptInfo1)
{
    if(ptInfo0->eDepthFormat == ptInfo1->eDepthFormat
        && ptInfo0->eStencilFormat == ptInfo1->eStencilFormat)
    {
        for(uint32_t i = 0; i < PL_MAX_RENDER_TARGETS; i++)
        {
            if(ptInfo0->aeColorFormats[i] != ptInfo1->aeColorFormats[i])
            {
                return false;
            }
        }
        return true;
    }
    return false;
}

//-----------------------------------------------------------------------------
// [SECTION] public api implementation
//-----------------------------------------------------------------------------

plBindGroupHandle pl_draw_create_bind_group_for_texture(plTextureHandle);

void
pl_draw_initialize(const plDrawInit* ptInit)
{
    gptDrawCtx->ptDevice = ptInit->ptDevice;
    plDevice* ptDevice = gptDrawCtx->ptDevice;

    size_t szBufferSize = sizeof(gptDrawCtx->atDrawlists3DBuffer);
    size_t szItems = pl_pool_allocator_init(&gptDrawCtx->tDrawlistPool3D, 0, sizeof(plDrawList3D), 0,
        &szBufferSize, gptDrawCtx->atDrawlists3DBuffer);
    pl_pool_allocator_init(&gptDrawCtx->tDrawlistPool3D, szItems, sizeof(plDrawList3D), 0,
        &szBufferSize, gptDrawCtx->atDrawlists3DBuffer);

    szBufferSize = sizeof(gptDrawCtx->atDrawlists2DBuffer);
    szItems = pl_pool_allocator_init(&gptDrawCtx->tDrawlistPool2D, 0, sizeof(plDrawList2D), 0,
        &szBufferSize, gptDrawCtx->atDrawlists2DBuffer);
    pl_pool_allocator_init(&gptDrawCtx->tDrawlistPool2D, szItems, sizeof(plDrawList2D), 0,
        &szBufferSize, gptDrawCtx->atDrawlists2DBuffer);

    pl_sb_reserve(gptDrawCtx->sbt3dPipelineEntries, 32);
    pl_sb_reserve(gptDrawCtx->sbt2dPipelineEntries, 32);

    // create initial buffers
    const plBufferDesc tIndexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_INDEX,
        .szByteSize  = 4096,
        .pcDebugName = "Draw Ext Idx Buffer"
    };

    const plBufferDesc tVertexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_VERTEX,
        .szByteSize  = 4096,
        .pcDebugName = "Draw Ext Vtx Buffer"
    }; 

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptDrawCtx->auIndexBufferSize[i] = 4096;
        gptDrawCtx->atBufferInfo[i].uVertexBufferSize = 4096;
        gptDrawCtx->at3DBufferInfo[i].uVertexBufferSize = 4096;
        gptDrawCtx->atLineBufferInfo[i].uVertexBufferSize = 4096;
        gptDrawCtx->atIndexBuffer[i] = pl__create_staging_buffer(&tIndexBufferDesc, "draw idx buffer", i);
        gptDrawCtx->atBufferInfo[i].tVertexBuffer= pl__create_staging_buffer(&tVertexBufferDesc, "draw vtx buffer", i);
        gptDrawCtx->at3DBufferInfo[i].tVertexBuffer= pl__create_staging_buffer(&tVertexBufferDesc, "3d draw vtx buffer", i);
        gptDrawCtx->atLineBufferInfo[i].tVertexBuffer= pl__create_staging_buffer(&tVertexBufferDesc, "3d line draw vtx buffer", i);
    }

    // 2d
    const plSamplerDesc tSamplerDesc = {
        .eMagFilter      = PL_FILTER_LINEAR,
        .eMinFilter      = PL_FILTER_LINEAR,
        .fMinMip         = -1000.0f,
        .fMaxMip         = 1000.0f,
        .fMaxAnisotropy  = 1.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eUAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "2D Drawing Font Sampler"
    };
    gptDrawCtx->tFontSampler = gptGfx->create_sampler(ptDevice, &tSamplerDesc);

    const plSamplerDesc tNearSamplerDesc = {
        .eMagFilter      = PL_FILTER_NEAREST,
        .eMinFilter      = PL_FILTER_NEAREST,
        .fMinMip         = -1000.0f,
        .fMaxMip         = 1000.0f,
        .fMaxAnisotropy  = 1.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eUAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "2D Drawing Near Sampler"
    };
    gptDrawCtx->tNearSampler = gptGfx->create_sampler(ptDevice, &tNearSamplerDesc);

    const plBindGroupPoolDesc tPoolDesc = {
        .eFlags = PL_BIND_GROUP_POOL_FLAGS_INDIVIDUAL_RESET,
        .szSamplerBindings = 10,
        .szSampledTextureBindings = 10000
    };
    gptDrawCtx->ptBindGroupPool = gptGfx->create_bind_group_pool(ptDevice, &tPoolDesc);

    const plBindGroupLayoutDesc tSamplerBindGroupLayout = {
        .atSamplerBindings = {
            {.uSlot =  0, .eStages = PL_SHADER_STAGE_FRAGMENT}
        }
    };
    gptDrawCtx->tSamplerBindGroupLayout = gptGfx->create_bind_group_layout(ptDevice, &tSamplerBindGroupLayout);

    const plBindGroupLayoutDesc tDrawingBindGroup = {
        .atTextureBindings = { 
            {.uSlot = 0, .eStages = PL_SHADER_STAGE_FRAGMENT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
        }
    };
    gptDrawCtx->tTextureBindGroupLayout = gptGfx->create_bind_group_layout(ptDevice, &tDrawingBindGroup);

    {
        const plBindGroupDesc tSamplerBindGroupDesc = {
            .ptPool      = gptDrawCtx->ptBindGroupPool,
            .tLayout     = gptDrawCtx->tSamplerBindGroupLayout,
            .pcDebugName = "font sampler bind group"
        };
        gptDrawCtx->tFontSamplerBindGroup = gptGfx->create_bind_group(ptDevice, &tSamplerBindGroupDesc);
        gptDrawCtx->tCurrentSamplerBindGroup = gptDrawCtx->tFontSamplerBindGroup;

        const plBindGroupUpdateData tBGData0 = {
            .atSamplerBindings = {
                { .uSlot = 0, .tSampler = gptDrawCtx->tFontSampler}
            }
        };
        gptGfx->update_bind_group(ptDevice, gptDrawCtx->tFontSamplerBindGroup, &tBGData0);
    }

    {
        const plBindGroupDesc tSamplerBindGroupDesc = {
            .ptPool      = gptDrawCtx->ptBindGroupPool,
            .tLayout     = gptDrawCtx->tSamplerBindGroupLayout,
            .pcDebugName = "near sampler bind group"
        };
        gptDrawCtx->tNearSamplerBindGroup = gptGfx->create_bind_group(ptDevice, &tSamplerBindGroupDesc);

        const plBindGroupUpdateData tBGData0 = {
            .atSamplerBindings = {
                { .uSlot = 0, .tSampler = gptDrawCtx->tNearSampler}
            }
        };
        gptGfx->update_bind_group(ptDevice, gptDrawCtx->tNearSamplerBindGroup, &tBGData0);
    }
}

static void
pl__release_3d_buffer_cache(plDrawList3D* ptDrawlist)
{
    for(uint32_t i = 0; i < 2; i++)
    {
        plDraw3DBufferCache* ptCache = &ptDrawlist->atBufferCache[i];
        if(ptCache->uVertexBytes)
            gptGfx->queue_buffer_for_deletion(gptDrawCtx->ptDevice, ptCache->tVertexBuffer);
        if(ptCache->uIndexBytes)
            gptGfx->queue_buffer_for_deletion(gptDrawCtx->ptDevice, ptCache->tIndexBuffer);
        *ptCache = (plDraw3DBufferCache){0};
    }
}

void
pl_draw_clear_3d_drawlist(plDrawList3D* ptDrawlist)
{
    pl__release_3d_buffer_cache(ptDrawlist);
    pl_sb_reset(ptDrawlist->sbtSolidVertexBuffer);
    pl_sb_reset(ptDrawlist->sbtLineVertexBuffer);
    pl_sb_reset(ptDrawlist->sbtSolidIndexBuffer);
    pl_sb_reset(ptDrawlist->sbtLineIndexBuffer);
    pl_sb_reset(ptDrawlist->sbtTextEntries);
}

void
pl_draw_cleanup(void)
{

    plDevice* ptDevice = gptDrawCtx->ptDevice;
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptGfx->destroy_buffer(ptDevice, gptDrawCtx->atBufferInfo[i].tVertexBuffer);
        gptGfx->destroy_buffer(ptDevice, gptDrawCtx->at3DBufferInfo[i].tVertexBuffer);
        gptGfx->destroy_buffer(ptDevice, gptDrawCtx->atLineBufferInfo[i].tVertexBuffer);
        gptGfx->destroy_buffer(ptDevice, gptDrawCtx->atIndexBuffer[i]);
    }

    gptGfx->cleanup_bind_group_pool(gptDrawCtx->ptBindGroupPool);

    pl_sb_free(gptDrawCtx->sbt3dPipelineEntries);
    pl_sb_free(gptDrawCtx->sbt2dPipelineEntries);
    pl_temp_allocator_free(&gptDrawCtx->tTempAllocator);

    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount3D; i++)
    {
        plDrawList3D* ptDrawlist = gptDrawCtx->aptDrawlists3D[i];
        if(ptDrawlist)
        {
            pl__release_3d_buffer_cache(ptDrawlist);
            if(ptDrawlist->sbtSolidIndexBuffer)
            {
                pl_sb_free(ptDrawlist->sbtSolidIndexBuffer);
            }
            if(ptDrawlist->sbtSolidVertexBuffer)
            {
                pl_sb_free(ptDrawlist->sbtSolidVertexBuffer);
            }
            if(ptDrawlist->sbtLineVertexBuffer)
            {
                pl_sb_free(ptDrawlist->sbtLineVertexBuffer);
            }
            if(ptDrawlist->sbtLineIndexBuffer)
            {
                pl_sb_free(ptDrawlist->sbtLineIndexBuffer);
            }
            if(ptDrawlist->sbtTextEntries)
            {
                pl_sb_free(ptDrawlist->sbtTextEntries);
            }
        }
    }
    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount2D; i++)
    {
        plDrawList2D* ptDrawlist = gptDrawCtx->aptDrawlists2D[i];
        if(ptDrawlist)
        {
            pl_sb_free(ptDrawlist->_sbtClipStack);
            pl_sb_free(ptDrawlist->sbtDrawCommands);
            pl_sb_free(ptDrawlist->_sbtLayerCache);
            pl_sb_free(ptDrawlist->_sbtSubmittedLayers);
            pl_sb_free(ptDrawlist->sbtVertexBuffer);
            pl_sb_free(ptDrawlist->sbuIndexBuffer);

            for(uint32_t j = 0; j < pl_sb_size(ptDrawlist->_sbtLayersCreated); j++)
            {
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtCommandBuffer);
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtPath);
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtUserPath);
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtStrokePoints);
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtStrokeScratch);
                pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbuIndexBuffer);
                PL_FREE(ptDrawlist->_sbtLayersCreated[j]);
            }
            pl_sb_free(ptDrawlist->_sbtLayersCreated);
        }
    }
    pl_sb_free(gptDrawCtx->sbcTempTextBuffer);
}

plDrawList2D*
pl_draw_request_2d_drawlist(void)
{
    plDrawList2D* ptDrawlist = pl_pool_allocator_alloc(&gptDrawCtx->tDrawlistPool2D);

    if(ptDrawlist)
    {
        pl_sb_reserve(ptDrawlist->sbtVertexBuffer, 1024);
        gptDrawCtx->aptDrawlists2D[gptDrawCtx->uDrawlistCount2D] = ptDrawlist;
        gptDrawCtx->uDrawlistCount2D++;
    }
    return ptDrawlist;
}

plDrawLayer2D*
pl_draw_request_2d_layer(plDrawList2D* ptDrawlist)
{
   plDrawLayer2D* ptLayer = NULL;
   
   // check if ptDrawlist has any cached layers
   // which reduces allocations necessary since
   // cached layers' buffers are only reset
   if(pl_sb_size(ptDrawlist->_sbtLayerCache) > 0)
   {
        ptLayer = pl_sb_pop(ptDrawlist->_sbtLayerCache);
   }

   else // create new layer
   {
        ptLayer = PL_ALLOC(sizeof(plDrawLayer2D));
        memset(ptLayer, 0, sizeof(plDrawLayer2D));
        ptLayer->ptDrawlist = ptDrawlist;
        pl_sb_push(ptDrawlist->_sbtLayersCreated, ptLayer);
   }
   pl_sb_reserve(ptLayer->sbuIndexBuffer, 1024);
   return ptLayer;
}

plDrawList3D*
pl_draw_request_3d_drawlist(plDrawList3DFlags tFlags)
{
    plDrawList3D* ptDrawlist = pl_pool_allocator_alloc(&gptDrawCtx->tDrawlistPool3D);

    if(ptDrawlist)
    {
        ptDrawlist->tFlags = tFlags;
        pl_sb_reserve(ptDrawlist->sbtLineIndexBuffer, 1024);
        pl_sb_reserve(ptDrawlist->sbtLineVertexBuffer, 1024);
        pl_sb_reserve(ptDrawlist->sbtSolidIndexBuffer, 1024);
        pl_sb_reserve(ptDrawlist->sbtSolidVertexBuffer, 1024);

        gptDrawCtx->aptDrawlists3D[gptDrawCtx->uDrawlistCount3D] = ptDrawlist;
        gptDrawCtx->uDrawlistCount3D++;

        if(ptDrawlist->pt2dDrawlist == NULL)
        {
            ptDrawlist->pt2dDrawlist = pl_draw_request_2d_drawlist();
            ptDrawlist->ptLayer = pl_draw_request_2d_layer(ptDrawlist->pt2dDrawlist);
        }
    }
    return ptDrawlist;
}

void
pl_draw_return_2d_drawlist(plDrawList2D* ptDrawlist)
{
    pl_sb_free(ptDrawlist->sbtVertexBuffer);
    pl_sb_free(ptDrawlist->_sbtLayerCache);
    pl_sb_free(ptDrawlist->_sbtSubmittedLayers);
    pl_sb_free(ptDrawlist->_sbtClipStack);
    pl_sb_free(ptDrawlist->sbtDrawCommands);
    pl_sb_free(ptDrawlist->sbuIndexBuffer);

    for(uint32_t j = 0; j < pl_sb_size(ptDrawlist->_sbtLayersCreated); j++)
    {
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtCommandBuffer);
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtPath);
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtUserPath);
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtStrokePoints);
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbtStrokeScratch);
        pl_sb_free(ptDrawlist->_sbtLayersCreated[j]->sbuIndexBuffer);
        PL_FREE(ptDrawlist->_sbtLayersCreated[j]);
    }
    pl_sb_free(ptDrawlist->_sbtLayersCreated);

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount2D; i++)
    {
        if(gptDrawCtx->aptDrawlists2D[i] != ptDrawlist) // skip returning drawlist
        {
            plDrawList2D* ptCurrentDrawlist = gptDrawCtx->aptDrawlists2D[i];
            gptDrawCtx->aptDrawlists2D[uCurrentIndex] = ptCurrentDrawlist;
            uCurrentIndex++;
        }
    }
    pl_pool_allocator_free(&gptDrawCtx->tDrawlistPool2D, ptDrawlist);
    gptDrawCtx->uDrawlistCount2D--;
}

void
pl_draw_return_2d_layer(plDrawLayer2D* ptLayer)
{
    ptLayer->uVertexCount = 0;
    pl_sb_reset(ptLayer->sbtCommandBuffer);
    pl_sb_reset(ptLayer->sbuIndexBuffer);
    pl_sb_reset(ptLayer->sbtPath);
    pl_sb_reset(ptLayer->sbtUserPath);
    pl_sb_push(ptLayer->ptDrawlist->_sbtLayerCache, ptLayer);
}

void
pl_draw_return_3d_drawlist(plDrawList3D* ptDrawlist)
{
    pl__release_3d_buffer_cache(ptDrawlist);
    ptDrawlist->tFlags = PL_DRAW_LIST_3D_FLAG_NONE;
    pl_draw_return_2d_layer(ptDrawlist->ptLayer);
    pl_draw_return_2d_drawlist(ptDrawlist->pt2dDrawlist);
    pl_sb_free(ptDrawlist->sbtLineIndexBuffer);
    pl_sb_free(ptDrawlist->sbtLineVertexBuffer);
    pl_sb_free(ptDrawlist->sbtSolidIndexBuffer);
    pl_sb_free(ptDrawlist->sbtSolidVertexBuffer);
    pl_sb_free(ptDrawlist->sbtTextEntries);
    ptDrawlist->pt2dDrawlist = NULL;
    ptDrawlist->ptLayer = NULL;

    ptDrawlist->sbtSolidIndexBuffer = NULL;
    ptDrawlist->sbtSolidVertexBuffer = NULL;
    ptDrawlist->sbtLineIndexBuffer = NULL;
    ptDrawlist->sbtLineVertexBuffer = NULL;
    ptDrawlist->sbtTextEntries = NULL;

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount3D; i++)
    {
        if(gptDrawCtx->aptDrawlists3D[i] != ptDrawlist) // skip returning drawlist
        {
            plDrawList3D* ptCurrentDrawlist = gptDrawCtx->aptDrawlists3D[i];
            gptDrawCtx->aptDrawlists3D[uCurrentIndex] = ptCurrentDrawlist;
            uCurrentIndex++;
        }
    }
    pl_pool_allocator_free(&gptDrawCtx->tDrawlistPool3D, ptDrawlist);
    gptDrawCtx->uDrawlistCount3D--;
}

void
pl_draw_submit_2d_layer(plDrawLayer2D* ptLayer)
{
    pl_sb_push(ptLayer->ptDrawlist->_sbtSubmittedLayers, ptLayer);
    const uint32_t uCurrentIndexCount = pl_sb_size(ptLayer->ptDrawlist->sbuIndexBuffer);
    const uint32_t uAdditionalIndexCount = pl_sb_size(ptLayer->sbuIndexBuffer);
    if(uAdditionalIndexCount == 0)
        return;
    ptLayer->ptDrawlist->uIndexBufferByteSize += uAdditionalIndexCount * sizeof(uint32_t);
    pl_sb_add_n(ptLayer->ptDrawlist->sbuIndexBuffer, uAdditionalIndexCount);
    memcpy(&ptLayer->ptDrawlist->sbuIndexBuffer[uCurrentIndexCount], ptLayer->sbuIndexBuffer,
        uAdditionalIndexCount * sizeof(uint32_t));
}

void
pl_draw_primitive_reserve(plDrawLayer2D* ptLayer, uint32_t uIndexCount, uint32_t uVertexCount)
{
    pl__reserve_triangles(ptLayer, uIndexCount, uVertexCount);
}

void
pl_draw_primitive_vertex(plDrawLayer2D* ptLayer, plVec2 tPos, uint32_t uColor, plVec2 tUv)
{
    pl_sb_push(ptLayer->sbuIndexBuffer, pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer));
    pl__add_vertex(ptLayer, tPos, uColor, tUv);
}

void
pl_draw_primitive_write_index(plDrawLayer2D* ptLayer, uint32_t uIndex)
{
    pl_sb_push(ptLayer->sbuIndexBuffer, uIndex);
}

void
pl_draw_primitive_write_vertex(plDrawLayer2D* ptLayer, plVec2 tPos, uint32_t uColor, plVec2 tUv)
{
    pl__add_vertex(ptLayer, tPos, uColor, tUv);
}

uint32_t
pl_draw_primitive_get_next_index(plDrawLayer2D* ptLayer)
{
    return pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
}

// Supersampled rounded-square/ring tiles. Nine-slicing stretches straight edges and
// center while retaining one framebuffer pixel per texel at each corner.
static plFontCustomRect
pl__bake_corner(uint32_t uRadius, uint32_t uThickness)
{
    const uint32_t uSize = uRadius * 2 + 4;
    plFontCustomRect tRect = {
        .uWidth = uSize,
        .uHeight = uSize,
        .pucBytes = malloc(uSize * uSize)};
    const float fInnerRadius = (float)(uRadius - uThickness);
    for(uint32_t uY = 0; uY < uSize; uY++)
    {
        for(uint32_t uX = 0; uX < uSize; uX++)
        {
            uint32_t uCoveredSamples = 0;
            for(uint32_t uSampleY = 0; uSampleY < 8; uSampleY++)
            {
                for(uint32_t uSampleX = 0; uSampleX < 8; uSampleX++)
                {
                    const float fPixelX = (float)uX + ((float)uSampleX + 0.5f) / 8.0f;
                    const float fPixelY = (float)uY + ((float)uSampleY + 0.5f) / 8.0f;
                    const float fDeltaX = pl_max(0.0f, pl_max((float)(uRadius + 1) - fPixelX, fPixelX - (float)(uRadius + 3)));
                    const float fDeltaY = pl_max(0.0f, pl_max((float)(uRadius + 1) - fPixelY, fPixelY - (float)(uRadius + 3)));
                    const float fDistanceSquared = fDeltaX * fDeltaX + fDeltaY * fDeltaY;
                    uCoveredSamples += fDistanceSquared <= (float)(uRadius * uRadius) && (uThickness == 0 || fDistanceSquared > fInnerRadius * fInnerRadius);
                }
            }
            tRect.pucBytes[uY * uSize + uX] = (unsigned char)((uCoveredSamples * 255 + 32) / 64);
        }
    }
    return tRect;
}

static bool
pl__rounded_baked(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, float fRadius, float fThickness, plDrawRectFlags eFlags, uint32_t uColor)
{
    if(eFlags != 0 && eFlags != PL_DRAW_RECT_FLAG_ROUND_CORNERS_ALL)
        return false;

    // A circular coverage tile cannot represent nonuniform framebuffer scaling.
    if(gptIO && gptIO->tMainFramebufferScale.x != gptIO->tMainFramebufferScale.y)
        return false;

    const float fScale = pl__draw_framebuffer_scale();
    const float fPixelRadius = fRadius * fScale;
    const float fPixelThickness = fThickness * fScale;

    if(fPixelRadius < 1 || fPixelRadius > PL_DRAW_CORNER_RADIUS_MAX || fPixelThickness < 0 || fPixelThickness > fPixelRadius)
        return false;

    // Fractional dimensions use the geometric path, without silently snapping.
    const float afValues[] = {tMin.x * fScale, tMin.y * fScale, tMax.x * fScale, tMax.y * fScale, fPixelRadius, fPixelThickness};
    for(uint32_t uIndex = 0; uIndex < 6; uIndex++)
    {
        if(fabsf(afValues[uIndex] - roundf(afValues[uIndex])) > 0.0001f)
            return false;
    }

    if(tMax.x - tMin.x < 2 * fRadius || tMax.y - tMin.y < 2 * fRadius)
        return false;

    const plVec4 tUv = gptDrawCtx->ptAtlas->_aatCornerUv[(uint32_t)roundf(fPixelRadius)][(uint32_t)roundf(fPixelThickness)];
    if(tUv.z <= tUv.x || tUv.w <= tUv.y)
        return false;

    const float fPixel = 1.0f / fScale;
    const float afX[] = {tMin.x - fPixel, tMin.x + fRadius, tMax.x - fRadius, tMax.x + fPixel};
    const float afY[] = {tMin.y - fPixel, tMin.y + fRadius, tMax.y - fRadius, tMax.y + fPixel};
    const float fSplit = (fPixelRadius + 1.0f) / (2.0f * fPixelRadius + 4.0f);
    const float afU[] = {tUv.x, tUv.x + (tUv.z - tUv.x) * fSplit, tUv.z - (tUv.z - tUv.x) * fSplit, tUv.z};
    const float afV[] = {tUv.y, tUv.y + (tUv.w - tUv.y) * fSplit, tUv.w - (tUv.w - tUv.y) * fSplit, tUv.w};

    pl__prepare_draw_command_ex(ptLayer, gptDrawCtx->ptAtlas->tTexture, false, true);
    pl__reserve_triangles(ptLayer, 54, 16);

    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    for(uint32_t uRow = 0; uRow < 4; uRow++)
    {
        for(uint32_t uIndex = 0; uIndex < 4; uIndex++)
            pl__add_vertex(ptLayer, (plVec2){afX[uIndex], afY[uRow]}, uColor, (plVec2){afU[uIndex], afV[uRow]});
    }

    for(uint32_t uRow = 0; uRow < 3; uRow++)
    {
        for(uint32_t uIndex = 0; uIndex < 3; uIndex++)
        {
            uint32_t uVertexIndex = uRow * 4 + uIndex;
            pl__add_index(ptLayer, uVertexStart, uVertexIndex, uVertexIndex + 1, uVertexIndex + 5);
            pl__add_index(ptLayer, uVertexStart, uVertexIndex, uVertexIndex + 5, uVertexIndex + 4);
        }
    }
    return true;
}

static inline float
pl__stroke_bias(float fThickness)
{
    const float fPixels = fThickness * pl__draw_framebuffer_scale();
    const float fWhole = floorf(fPixels);
    return (floorf(fWhole * 0.5f) + fmodf(fWhole, 2.0f) * (fPixels - fWhole)) / pl__draw_framebuffer_scale();
}

// Polyline tessellation adapted from Dear ImGui (MIT).
// Defaults: AA caps, clipped bevels above miter limit 4; inside is path-right.
#define PL_STROKE_VERTEX(X, Y, UV, COL) pl__add_vertex(ptLayer, ((plVec2){(X), (Y)}), (COL), (UV))
#define PL_STROKE_TRIANGLE(A, B, C)    pl__add_index(ptLayer, 0, (uint32_t)(A), (uint32_t)(B), (uint32_t)(C))

static void
pl__stroke_polyline(plDrawLayer2D* ptLayer, const plVec2* ptPoints, int iPointCount, uint32_t uColor, float fThickness, plDrawStrokeFlags eFlags, float fMaxInnerOffset)
{
    if(iPointCount < 2 || (uColor & 0xff000000u) == 0)
        return;

    float fScreenThickness = fThickness * pl__draw_framebuffer_scale();
    if(fScreenThickness < 1.0f)
    {
        if(fScreenThickness < 1.0f / 255.0f)
            return;
        uColor = (uColor & 0x00ffffffu) | ((uint32_t)((float)(uColor >> 24) * fScreenThickness + 0.5f) << 24);
        fScreenThickness = 1.0f;
        fThickness = 1.0f / pl__draw_framebuffer_scale();
    }

    pl_sb_resize(ptLayer->sbtStrokeScratch, (uint32_t)iPointCount * 2);
    plVec2* ptNormals = ptLayer->sbtStrokeScratch;
    float* pfSquaredLengths = (float*)(ptNormals + iPointCount);

    // Calculate normals for each line segment
    for(int iIndex = 0; iIndex < iPointCount - 1; iIndex++)
    {
        float fDeltaX = ptPoints[iIndex + 1].x - ptPoints[iIndex].x;
        float fDeltaY = ptPoints[iIndex + 1].y - ptPoints[iIndex].y;
        const float fDistanceSquared = fDeltaX * fDeltaX + fDeltaY * fDeltaY;
        const float fInverseLength = (fDistanceSquared > 0.0f) ? (1.0f / sqrtf(fDistanceSquared)) : 0.0f;
        ptNormals[iIndex].x = -fDeltaY * fInverseLength;
        ptNormals[iIndex].y = fDeltaX * fInverseLength;
        pfSquaredLengths[iIndex] = fDistanceSquared;
    }

    if((eFlags & PL_DRAW_STROKE_CLOSED) != 0)
    {
        const float fDeltaX = ptPoints[0].x - ptPoints[iPointCount - 1].x;
        const float fDeltaY = ptPoints[0].y - ptPoints[iPointCount - 1].y;
        const float fDistanceSquared = fDeltaX * fDeltaX + fDeltaY * fDeltaY;
        const float fInverseLength = (fDistanceSquared > 0.0f) ? (1.0f / sqrtf(fDistanceSquared)) : 0.0f;
        ptNormals[iPointCount - 1].x = -fDeltaY * fInverseLength;
        ptNormals[iPointCount - 1].y = fDeltaX * fInverseLength;
        pfSquaredLengths[iPointCount - 1] = fDistanceSquared;
    }
    else
    {
        ptNormals[iPointCount - 1] = ptNormals[iPointCount - 2];
        pfSquaredLengths[iPointCount - 1] = 0.0f;
    }

    plVec2 tUv0;
    plVec2 tUv1;
    float fFringe = 0.0f;
    const bool bAntiAliased = !(eFlags & PL_DRAW_STROKE_NO_AA) && gptDrawCtx->ptAtlas->_bLinesReady;
    if(bAntiAliased)
    {
        uint32_t uRow = fScreenThickness <= 4.0f ? PL_DRAW_LINE_WIDTH_MAX + 1 + (uint32_t)((fScreenThickness - 1.0f) * 4.0f + 0.5f) : (uint32_t)pl_min(fScreenThickness + 0.5f, (float)PL_DRAW_LINE_WIDTH_MAX);
        plVec4 tUv = gptDrawCtx->ptAtlas->_atLineUv[uRow];
        tUv0 = (plVec2){tUv.x, tUv.z};
        tUv1 = (plVec2){tUv.y, tUv.z};
        fFringe = fScreenThickness * tUv.w / pl__draw_framebuffer_scale();
    }
    else
    {
        tUv0 = tUv1 = gptDrawCtx->ptAtlas->_tWhiteUv;
        fFringe = 0.0f;
    }

    const uint32_t uTransparentColor = uColor & ~0xff000000u;

    const plDrawStrokeFlags eStrokePos = eFlags & (PL_DRAW_STROKE_INSIDE | PL_DRAW_STROKE_OUTSIDE | PL_DRAW_STROKE_CENTER_BIASED);

    const bool bClosed = (eFlags & PL_DRAW_STROKE_CLOSED) != 0;
    const bool bMitersOnly = (eFlags & PL_DRAW_STROKE_JOIN_MITER) != 0;
    const float fMiterDistanceLimitSqr = 4.0f * 4.0f;

    float fThickness0 = (fThickness + fFringe) * 0.5f; // Center (or legacy)
    if(eStrokePos == PL_DRAW_STROKE_OUTSIDE)
        fThickness0 = fThickness + fFringe * 0.5f;
    else if(eStrokePos == PL_DRAW_STROKE_CENTER_BIASED)
        fThickness0 = pl__stroke_bias(fThickness) + fFringe * 0.5f;
    else if(eStrokePos == PL_DRAW_STROKE_INSIDE)
        fThickness0 = fFringe * 0.5f;
    float fThickness1 = (fThickness + fFringe) - fThickness0;

    int iIndexCount = 0;
    int iVertexCount = 0;
    const int iMaxVerticesPerPoint = bMitersOnly ? 2 : 4;
    const int iMaxTrianglesPerPoint = bMitersOnly ? 2 : 5;
    if(bClosed)
    {
        iVertexCount = iPointCount * iMaxVerticesPerPoint + 2;
        iIndexCount = (iPointCount * iMaxTrianglesPerPoint + 2) * 3;
    }
    else
    {
        iVertexCount = (iPointCount - 2) * iMaxVerticesPerPoint + (4 * 2);
        iIndexCount = ((iPointCount - 2) * iMaxTrianglesPerPoint + 2 + (2 * 2)) * 3;
    }

    pl__prepare_draw_command_ex(ptLayer, gptDrawCtx->ptAtlas->tTexture, false, bAntiAliased);
    const uint32_t uIndexStart = pl_sb_size(ptLayer->sbuIndexBuffer);
    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    pl__reserve_triangles(ptLayer, (uint32_t)iIndexCount, (uint32_t)iVertexCount);

    const float fRatio = fThickness0 / (fThickness0 + fThickness1); // The points that use uv2 are placed directly on the path (offset = 0), calculate the texture position from stroke offsets.
    const plVec2 tUv2 = {tUv0.x + (tUv1.x - tUv0.x) * fRatio, tUv0.y};

    // Clamp inner offset and adjust texture coordinates to match the change.
    // This is used by some of the convex shape rendering to avoid rendering artifacts when thickness is about to fill the whole shape.
    if(fThickness1 > fMaxInnerOffset)
    {
        fThickness1 = fMaxInnerOffset;
        const float fScale = (fThickness0 + fThickness1) / (fThickness + fFringe);
        const float fDu = tUv1.x - tUv0.x;
        tUv1.x = tUv0.x + fDu * fScale;
    }

    const float fHalfAa = 0.5f / pl__draw_framebuffer_scale(); // Used for end caps, does not use "fringe" since end cap AA is not using the texture.
    const bool bAntiAliasedEnds = bAntiAliased && !(eFlags & PL_DRAW_STROKE_NO_AA_CAPS);

    const int iFirstVertexOffset = (int)uVertexStart;
    int iBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);

    plVec2 tPointA = {0};
    plVec2 tPointB = {0};
    plVec2 tDirection = {0};
    plVec2 tPoint1 = {0};
    plVec2 tNormal1 = {0};
    float fLengthSquared1 = 0.0f;

    int iPointIndex = 0;
    int iPointEnd = iPointCount;
    if(!bClosed)
    {
        // Start cap
        iPointIndex++;
        iPointEnd--;
        tPoint1 = ptPoints[0];
        tNormal1 = ptNormals[0];
        fLengthSquared1 = pfSquaredLengths[0];

        tDirection.x = tNormal1.y;
        tDirection.y = -tNormal1.x;
        if(eFlags & PL_DRAW_STROKE_CAP_SQUARE)
        {
            tPoint1.x -= tDirection.x * fThickness * 0.5f;
            tPoint1.y -= tDirection.y * fThickness * 0.5f;
        }

        if(!bAntiAliasedEnds)
        {
            iBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
            PL_STROKE_VERTEX(tPoint1.x - tNormal1.x * fThickness0, tPoint1.y - tNormal1.y * fThickness0, tUv0, uColor);
            PL_STROKE_VERTEX(tPoint1.x + tNormal1.x * fThickness1, tPoint1.y + tNormal1.y * fThickness1, tUv1, uColor);
        }
        else
        {
            tPointA.x = tPoint1.x - tDirection.x * fHalfAa;
            tPointA.y = tPoint1.y - tDirection.y * fHalfAa;
            tPointB.x = tPoint1.x + tDirection.x * fHalfAa;
            tPointB.y = tPoint1.y + tDirection.y * fHalfAa;

            iBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
            PL_STROKE_VERTEX(tPointA.x - tNormal1.x * fThickness0, tPointA.y - tNormal1.y * fThickness0, tUv0, uTransparentColor);
            PL_STROKE_VERTEX(tPointA.x + tNormal1.x * fThickness1, tPointA.y + tNormal1.y * fThickness1, tUv1, uTransparentColor);

            int iNextBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
            PL_STROKE_VERTEX(tPointB.x - tNormal1.x * fThickness0, tPointB.y - tNormal1.y * fThickness0, tUv0, uColor);
            PL_STROKE_VERTEX(tPointB.x + tNormal1.x * fThickness1, tPointB.y + tNormal1.y * fThickness1, tUv1, uColor);

            // AA cap
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);
            iBaseIndex = iNextBaseIndex;
        }
    }
    else
    {
        // Wrap around segment
        tPoint1 = ptPoints[iPointCount - 1];
        tNormal1 = ptNormals[iPointCount - 1];
        fLengthSquared1 = pfSquaredLengths[iPointCount - 1];

        // This will be filled later, allocate space.
        iBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
        PL_STROKE_VERTEX(0, 0, tUv0, uColor);
        PL_STROKE_VERTEX(0, 0, tUv1, uColor);
    }

    if(bMitersOnly)
    {
        while(iPointIndex < iPointEnd)
        {
            plVec2 tNormal0 = tNormal1;
            tPoint1 = ptPoints[iPointIndex];
            tNormal1 = ptNormals[iPointIndex];

            // theta is the angle between two segments
            const float fCosTheta = tNormal0.x * tNormal1.x + tNormal0.y * tNormal1.y;

            // miter offset formula is derived here: https://www.angusj.com/clipper2/Docs/Trigonometry.htm
            const float fCosThetaClamped = pl_max(-0.999999f, fCosTheta); // Avoid div by 0.
            const float fMiterScaleFactor = pl_min(1000.0f, 1.0f / (1.0f + fCosThetaClamped));
            const float fMiterOffsetX = (tNormal0.x + tNormal1.x) * fMiterScaleFactor;
            const float fMiterOffsetY = (tNormal0.y + tNormal1.y) * fMiterScaleFactor;

            // Miter
            const int iNextBaseIndex = (uint32_t)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
            PL_STROKE_VERTEX(tPoint1.x - fMiterOffsetX * fThickness0, tPoint1.y - fMiterOffsetY * fThickness0, tUv0, uColor); // 2
            PL_STROKE_VERTEX(tPoint1.x + fMiterOffsetX * fThickness1, tPoint1.y + fMiterOffsetY * fThickness1, tUv1, uColor); // 3

            // Connect prev to next
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);

            iBaseIndex = iNextBaseIndex;

            iPointIndex++;
        }
    }
    else
    {
        while(iPointIndex < iPointEnd)
        {
            plVec2 tNormal0 = tNormal1;
            float fLengthSquared0 = fLengthSquared1;
            tPoint1 = ptPoints[iPointIndex];
            tNormal1 = ptNormals[iPointIndex];
            fLengthSquared1 = pfSquaredLengths[iPointIndex];

            // theta is the angle between two segments
            const float fCosTheta = tNormal0.x * tNormal1.x + tNormal0.y * tNormal1.y;
            const float fSinTheta = tNormal0.y * tNormal1.x - tNormal0.x * tNormal1.y;

            // miter offset formula is derived here: https://www.angusj.com/clipper2/Docs/Trigonometry.htm
            const float fCosThetaClamped = pl_max(-0.999999f, fCosTheta); // Avoid div by 0.
            const float fMiterScaleFactor = pl_min(1000.0f, 1.0f / (1.0f + fCosThetaClamped));
            float fMiterOffsetX = (tNormal0.x + tNormal1.x) * fMiterScaleFactor;
            float fMiterOffsetY = (tNormal0.y + tNormal1.y) * fMiterScaleFactor;

            const float fMiterDistanceSqr = fMiterOffsetX * fMiterOffsetX + fMiterOffsetY * fMiterOffsetY;

            if(fMiterDistanceSqr > fMiterDistanceLimitSqr)
            {
                // Clipped bevel

                // Limit the inner miter offset to avoid overshooting.
                const float fRefThickness = (fSinTheta < 0.0f) ? fThickness1 : fThickness0;
                const float fRefThicknessSqr = fRefThickness * fRefThickness;
                const float fLimitSqr = pl_max(pl_max(fLengthSquared0, fLengthSquared1), fRefThicknessSqr);
                const float fRefMiterDistSqr = fMiterDistanceSqr * fRefThicknessSqr;
                if(fRefMiterDistSqr > fLimitSqr)
                {
                    const float fScale = sqrtf(fLimitSqr / fRefMiterDistSqr);
                    fMiterOffsetX *= fScale;
                    fMiterOffsetY *= fScale;
                }

                float fBevelNormalX = tNormal0.x + tNormal1.x;
                float fBevelNormalY = tNormal0.y + tNormal1.y;
                PL_NORMALIZE2F_OVER_ZERO(fBevelNormalX, fBevelNormalY);

                const float fSideOffset = ((tNormal0.x * fBevelNormalX + tNormal0.y * fBevelNormalY) - 1.0f) / (tNormal0.y * fBevelNormalX - tNormal0.x * fBevelNormalY);
                const float fSideOffsetX = fBevelNormalY * fSideOffset;
                const float fSideOffsetY = -fBevelNormalX * fSideOffset;

                // Bevel
                if(fSinTheta < 0.0f)
                {
                    PL_STROKE_VERTEX(tPoint1.x - (fBevelNormalX + fSideOffsetX) * fThickness0, tPoint1.y - (fBevelNormalY + fSideOffsetY) * fThickness0, tUv0, uColor); // 2
                    PL_STROKE_VERTEX(tPoint1.x, tPoint1.y, tUv2, uColor);                                                                                               // 3
                    const int iNextBaseIndex = (uint32_t)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                    PL_STROKE_VERTEX(tPoint1.x - (fBevelNormalX - fSideOffsetX) * fThickness0, tPoint1.y - (fBevelNormalY - fSideOffsetY) * fThickness0, tUv0, uColor); // 4
                    PL_STROKE_VERTEX(tPoint1.x + fMiterOffsetX * fThickness1, tPoint1.y + fMiterOffsetY * fThickness1, tUv1, uColor);                                   // 5

                    // Connect prev to next
                    PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 5);
                    PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 5, iBaseIndex + 1);
                    // Bevel
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 5, iBaseIndex + 2);
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 2, iBaseIndex + 4);
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 4, iBaseIndex + 5);
                    iBaseIndex = iNextBaseIndex;
                }
                else
                {
                    PL_STROKE_VERTEX(tPoint1.x + (fBevelNormalX + fSideOffsetX) * fThickness1, tPoint1.y + (fBevelNormalY + fSideOffsetY) * fThickness1, tUv1, uColor); // 2
                    PL_STROKE_VERTEX(tPoint1.x, tPoint1.y, tUv2, uColor);                                                                                               // 3
                    const int iNextBaseIndex = (uint32_t)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                    PL_STROKE_VERTEX(tPoint1.x - fMiterOffsetX * fThickness0, tPoint1.y - fMiterOffsetY * fThickness0, tUv0, uColor);                                   // 4
                    PL_STROKE_VERTEX(tPoint1.x + (fBevelNormalX - fSideOffsetX) * fThickness1, tPoint1.y + (fBevelNormalY - fSideOffsetY) * fThickness1, tUv1, uColor); // 5

                    // Connect prev to next
                    PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 4, iBaseIndex + 2);
                    PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 1);
                    // Bevel
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 2, iBaseIndex + 4);
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 4, iBaseIndex + 5);
                    PL_STROKE_TRIANGLE(iBaseIndex + 3, iBaseIndex + 5, iBaseIndex + 2);
                    iBaseIndex = iNextBaseIndex;
                }
            }
            else
            {
                // Miter
                const int iNextBaseIndex = (uint32_t)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                PL_STROKE_VERTEX(tPoint1.x - fMiterOffsetX * fThickness0, tPoint1.y - fMiterOffsetY * fThickness0, tUv0, uColor); // 2
                PL_STROKE_VERTEX(tPoint1.x + fMiterOffsetX * fThickness1, tPoint1.y + fMiterOffsetY * fThickness1, tUv1, uColor); // 3

                // Connect prev to next
                PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
                PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);
                iBaseIndex = iNextBaseIndex;
            }

            iPointIndex++;
        }
    }

    // End cap
    if(!bClosed)
    {
        tPoint1 = ptPoints[iPointCount - 1];
        tNormal1 = ptNormals[iPointCount - 1];

        // End cap
        tDirection.x = tNormal1.y;
        tDirection.y = -tNormal1.x;
        if(eFlags & PL_DRAW_STROKE_CAP_SQUARE)
        {
            tPoint1.x += tDirection.x * fThickness * 0.5f;
            tPoint1.y += tDirection.y * fThickness * 0.5f;
        }

        if(!bAntiAliasedEnds)
        {
            PL_STROKE_VERTEX(tPoint1.x - tNormal1.x * fThickness0, tPoint1.y - tNormal1.y * fThickness0, tUv0, uColor);
            PL_STROKE_VERTEX(tPoint1.x + tNormal1.x * fThickness1, tPoint1.y + tNormal1.y * fThickness1, tUv1, uColor);

            // Connect
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);
        }
        else
        {
            tPointA.x = tPoint1.x - tDirection.x * fHalfAa;
            tPointA.y = tPoint1.y - tDirection.y * fHalfAa;
            tPointB.x = tPoint1.x + tDirection.x * fHalfAa;
            tPointB.y = tPoint1.y + tDirection.y * fHalfAa;

            int iNextBaseIndex = (int)pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
            PL_STROKE_VERTEX(tPointA.x - tNormal1.x * fThickness0, tPointA.y - tNormal1.y * fThickness0, tUv0, uColor);
            PL_STROKE_VERTEX(tPointA.x + tNormal1.x * fThickness1, tPointA.y + tNormal1.y * fThickness1, tUv1, uColor);

            PL_STROKE_VERTEX(tPointB.x - tNormal1.x * fThickness0, tPointB.y - tNormal1.y * fThickness0, tUv0, uTransparentColor);
            PL_STROKE_VERTEX(tPointB.x + tNormal1.x * fThickness1, tPointB.y + tNormal1.y * fThickness1, tUv1, uTransparentColor);

            // Connect
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);
            iBaseIndex = iNextBaseIndex;

            // AA cap
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 2, iBaseIndex + 3);
            PL_STROKE_TRIANGLE(iBaseIndex + 0, iBaseIndex + 3, iBaseIndex + 1);
        }
    }
    else
    {
        // Connect the path.
        ptLayer->ptDrawlist->sbtVertexBuffer[iFirstVertexOffset + 0] = ptLayer->ptDrawlist->sbtVertexBuffer[iBaseIndex + 0];
        ptLayer->ptDrawlist->sbtVertexBuffer[iFirstVertexOffset + 1] = ptLayer->ptDrawlist->sbtVertexBuffer[iBaseIndex + 1];
    }

    const uint32_t uUsedIndices = pl_sb_size(ptLayer->sbuIndexBuffer) - uIndexStart;
    const uint32_t uUsedVertices = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer) - uVertexStart;
    PL_ASSERT(uUsedIndices <= (uint32_t)iIndexCount && uUsedVertices <= (uint32_t)iVertexCount);
    pl_sb_back(ptLayer->sbtCommandBuffer).uElementCount -= (uint32_t)iIndexCount - uUsedIndices;
    ptLayer->uVertexCount -= (uint32_t)iVertexCount - uUsedVertices;
}
#undef PL_STROKE_VERTEX
#undef PL_STROKE_TRIANGLE

static void
pl__draw_lines(plDrawLayer2D* ptLayer, plVec2* ptPoints, uint32_t uPointCount, plDrawLineOptions tOptions, float fMaxInnerOffset)
{
    if(uPointCount < 2 || !(tOptions.fThickness > 0.0f))
        return;

    // Remove duplicate segments before normal construction (including the closing point).
    pl_sb_reset(ptLayer->sbtStrokePoints);
    for(uint32_t uIndex = 0; uIndex < uPointCount; uIndex++)
    {
        if(pl_sb_size(ptLayer->sbtStrokePoints) && ptPoints[uIndex].x == pl_sb_back(ptLayer->sbtStrokePoints).x && ptPoints[uIndex].y == pl_sb_back(ptLayer->sbtStrokePoints).y)
            continue;
        pl_sb_push(ptLayer->sbtStrokePoints, ptPoints[uIndex]);
    }
    uPointCount = pl_sb_size(ptLayer->sbtStrokePoints);
    if(uPointCount < 2)
        return;
    if(ptLayer->sbtStrokePoints[0].x == ptLayer->sbtStrokePoints[uPointCount - 1].x && ptLayer->sbtStrokePoints[0].y == ptLayer->sbtStrokePoints[uPointCount - 1].y)
    {
        uPointCount--;
        tOptions.tFlags |= PL_DRAW_STROKE_CLOSED;
    }
    if(uPointCount < 2)
        return;

    pl__stroke_polyline(ptLayer, ptLayer->sbtStrokePoints, (int)uPointCount, tOptions.uColor, tOptions.fThickness, tOptions.tFlags, fMaxInnerOffset);
}

void
pl_draw_add_lines(plDrawLayer2D* ptLayer, plVec2* ptPoints, uint32_t uPointCount, plDrawLineOptions tOptions)
{
    pl__draw_lines(ptLayer, ptPoints, uPointCount, tOptions, FLT_MAX);
}

static void
pl__path_point(plVec2** pptPath, plVec2 tPoint)
{
    if(pl_sb_size(*pptPath))
    {
        plVec2 tDelta = pl__subtract_vec2(tPoint, pl_sb_back(*pptPath));
        if(tDelta.x * tDelta.x + tDelta.y * tDelta.y < 1e-8f)
            return;
    }
    pl_sb_push(*pptPath, tPoint);
}

static void
pl__path_ellipse(plVec2** pptPath, plVec2 tCenter, plVec2 tRadii, float fRotation, float fStartAngle, float fEndAngle, uint32_t uSegments)
{
    if(tRadii.x < 0 || tRadii.y < 0)
        return;

    if(tRadii.x == 0 && tRadii.y == 0)
    {
        pl__path_point(pptPath, tCenter);
        return;
    }
    if(uSegments == 0)
        uSegments = (uint32_t)pl_min(4096.0f, ceilf(fabsf(fEndAngle - fStartAngle) / PL_2PI * (float)pl__circle_segments(pl_max(tRadii.x, tRadii.y), 0)));

    uSegments = pl_max(1u, pl_min(uSegments, 4096u));
    const float fCosRotation = cosf(fRotation);
    const float fSinRotation = sinf(fRotation);
    for(uint32_t uIndex = 0; uIndex <= uSegments; uIndex++)
    {
        // Reuse the exact first point for a full turn, avoiding a tiny closing edge.
        const float fAngle = (uIndex == uSegments && fabsf(fabsf(fEndAngle - fStartAngle) - PL_2PI) < 1e-5f) ? fStartAngle : fStartAngle + (fEndAngle - fStartAngle) * ((float)uIndex / (float)uSegments);
        const float fX = cosf(fAngle) * tRadii.x;
        const float fY = sinf(fAngle) * tRadii.y;
        pl__path_point(pptPath, (plVec2){tCenter.x + fCosRotation * fX - fSinRotation * fY, tCenter.y + fSinRotation * fX + fCosRotation * fY});
    }
}

static float
pl__path_distance_squared(plVec2 tPoint, plVec2 tSegmentStart, plVec2 tSegmentEnd)
{
    plVec2 tDelta = pl__subtract_vec2(tSegmentEnd, tSegmentStart);
    plVec2 tOffset = pl__subtract_vec2(tPoint, tSegmentStart);
    float fLengthSquared = tDelta.x * tDelta.x + tDelta.y * tDelta.y;
    float fParameter = 0.0f;
    if(fLengthSquared > 0)
        fParameter = pl_max(0.0f, pl_min(1.0f, (tOffset.x * tDelta.x + tOffset.y * tDelta.y) / fLengthSquared));
    tOffset.x -= tDelta.x * fParameter;
    tOffset.y -= tDelta.y * fParameter;
    return tOffset.x * tOffset.x + tOffset.y * tOffset.y;
}

static void
pl__path_cubic_adaptive(plVec2** pptPath, plVec2 tPoint0, plVec2 tPoint1, plVec2 tPoint2, plVec2 tPoint3, uint32_t uDepth)
{
    if(uDepth == 10 || (pl__path_distance_squared(tPoint1, tPoint0, tPoint3) <= 0.0625f / (pl__draw_framebuffer_scale() * pl__draw_framebuffer_scale()) && pl__path_distance_squared(tPoint2, tPoint0, tPoint3) <= 0.0625f / (pl__draw_framebuffer_scale() * pl__draw_framebuffer_scale())))
    {
        pl__path_point(pptPath, tPoint3);
        return;
    }
    plVec2 tMidpoint01 = pl__mul_vec2_f(pl__add_vec2(tPoint0, tPoint1), 0.5f);
    plVec2 tMidpoint12 = pl__mul_vec2_f(pl__add_vec2(tPoint1, tPoint2), 0.5f);
    plVec2 tMidpoint23 = pl__mul_vec2_f(pl__add_vec2(tPoint2, tPoint3), 0.5f);
    plVec2 tMidpoint012 = pl__mul_vec2_f(pl__add_vec2(tMidpoint01, tMidpoint12), 0.5f);
    plVec2 tMidpoint123 = pl__mul_vec2_f(pl__add_vec2(tMidpoint12, tMidpoint23), 0.5f);
    plVec2 tMidpoint = pl__mul_vec2_f(pl__add_vec2(tMidpoint012, tMidpoint123), 0.5f);
    pl__path_cubic_adaptive(pptPath, tPoint0, tMidpoint01, tMidpoint012, tMidpoint, uDepth + 1);
    pl__path_cubic_adaptive(pptPath, tMidpoint, tMidpoint123, tMidpoint23, tPoint3, uDepth + 1);
}

static void
pl__path_cubic(plVec2** pptPath, plVec2 tControl0, plVec2 tControl1, plVec2 tEnd, uint32_t uSegments)
{
    if(!pl_sb_size(*pptPath))
        return;
    const plVec2 tStart = pl_sb_back(*pptPath);
    if(uSegments == 0)
    {
        pl__path_cubic_adaptive(pptPath, tStart, tControl0, tControl1, tEnd, 0);
        return;
    }
    uSegments = pl_min(uSegments, 4096u);
    for(uint32_t uIndex = 1; uIndex <= uSegments; uIndex++)
    {
        float fParameter = (float)uIndex / (float)uSegments;
        float fInverseParameter = 1.0f - fParameter;
        pl__path_point(pptPath, (plVec2){fInverseParameter * fInverseParameter * fInverseParameter * tStart.x + 3 * fInverseParameter * fInverseParameter * fParameter * tControl0.x + 3 * fInverseParameter * fParameter * fParameter * tControl1.x + fParameter * fParameter * fParameter * tEnd.x,
                                    fInverseParameter * fInverseParameter * fInverseParameter * tStart.y + 3 * fInverseParameter * fInverseParameter * fParameter * tControl0.y + 3 * fInverseParameter * fParameter * fParameter * tControl1.y + fParameter * fParameter * fParameter * tEnd.y});
    }
}

static void
pl__path_quad(plVec2** pptPath, plVec2 tControl, plVec2 tEnd, uint32_t uSegments)
{
    if(!pl_sb_size(*pptPath))
        return;
    plVec2 tStart = pl_sb_back(*pptPath);
    plVec2 tControl0 = pl__add_vec2(tStart, pl__mul_vec2_f(pl__subtract_vec2(tControl, tStart), 2.0f / 3.0f));
    plVec2 tControl1 = pl__add_vec2(tEnd, pl__mul_vec2_f(pl__subtract_vec2(tControl, tEnd), 2.0f / 3.0f));
    pl__path_cubic(pptPath, tControl0, tControl1, tEnd, uSegments);
}

static void
pl__path_rectangle(plVec2** pptPath, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags)
{
    if(!(tMax.x > tMin.x) || !(tMax.y > tMin.y))
        return;
    fRadius = pl_max(0.0f, pl_min(fRadius, pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f));
    if(eFlags == PL_DRAW_RECT_FLAG_NONE)
        eFlags = PL_DRAW_RECT_FLAG_ROUND_CORNERS_ALL;
    const plDrawRectFlags aeMasks[4] = {PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_RIGHT, PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_RIGHT, PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_LEFT, PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_LEFT};
    const plVec2 atCorners[4] = {{tMax.x, tMin.y}, tMax, {tMin.x, tMax.y}, tMin};
    for(uint32_t uCorner = 0; uCorner < 4; uCorner++)
    {
        if(fRadius == 0.0f || !(eFlags & aeMasks[uCorner]) || (eFlags & PL_DRAW_RECT_FLAG_ROUND_CORNERS_NONE))
        {
            pl__path_point(pptPath, atCorners[uCorner]);
            continue;
        }
        const plVec2 atCenters[4] = {{tMax.x - fRadius, tMin.y + fRadius}, {tMax.x - fRadius, tMax.y - fRadius}, {tMin.x + fRadius, tMax.y - fRadius}, {tMin.x + fRadius, tMin.y + fRadius}};
        pl__path_ellipse(pptPath, atCenters[uCorner], (plVec2){fRadius, fRadius}, 0, ((float)uCorner - 1.0f) * PL_PI_2, (float)uCorner * PL_PI_2, uSegments);
    }
}

void
pl_draw_path_clear(plDrawLayer2D* ptLayer)
{
    pl_sb_reset(ptLayer->sbtUserPath);
}

void
pl_draw_path_line_to(plDrawLayer2D* ptLayer, plVec2 tPoint)
{
    pl__path_point(&ptLayer->sbtUserPath, tPoint);
}

void
pl_draw_path_arc_to(plDrawLayer2D* ptLayer, plVec2 tCenter, float fRadius, float fStartAngle, float fEndAngle, uint32_t uSegments)
{
    pl__path_ellipse(&ptLayer->sbtUserPath, tCenter, (plVec2){fRadius, fRadius}, 0, fStartAngle, fEndAngle, uSegments);
}

void
pl_draw_path_ellipse_to(plDrawLayer2D* ptLayer, plVec2 tCenter, plVec2 tRadii, float fRotation, float fStartAngle, float fEndAngle, uint32_t uSegments)
{
    pl__path_ellipse(&ptLayer->sbtUserPath, tCenter, tRadii, fRotation, fStartAngle, fEndAngle, uSegments);
}

void
pl_draw_path_bezier_quad_to(plDrawLayer2D* ptLayer, plVec2 tControl, plVec2 tEnd, uint32_t uSegments)
{
    pl__path_quad(&ptLayer->sbtUserPath, tControl, tEnd, uSegments);
}

void
pl_draw_path_bezier_cubic_to(plDrawLayer2D* ptLayer, plVec2 tControl0, plVec2 tControl1, plVec2 tEnd, uint32_t uSegments)
{
    pl__path_cubic(&ptLayer->sbtUserPath, tControl0, tControl1, tEnd, uSegments);
}

void
pl_draw_path_rect(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags)
{
    pl__path_rectangle(&ptLayer->sbtUserPath, tMin, tMax, fRadius, uSegments, eFlags);
}

void
pl_draw_path_stroke(plDrawLayer2D* ptLayer, plDrawLineOptions tOptions)
{
    pl_draw_add_lines(ptLayer, ptLayer->sbtUserPath, pl_sb_size(ptLayer->sbtUserPath), tOptions);
    pl_sb_reset(ptLayer->sbtUserPath);
}

void
pl_draw_path_fill_convex(plDrawLayer2D* ptLayer, plDrawSolidOptions tOptions)
{
    pl__convex_fill_aa(ptLayer, ptLayer->sbtUserPath, pl_sb_size(ptLayer->sbtUserPath), tOptions.uColor, 0.5f / pl__draw_framebuffer_scale());
    pl_sb_reset(ptLayer->sbtUserPath);
}

void
pl_draw_add_line_h(plDrawLayer2D* ptLayer, float fX0, float fX1, float fY, plDrawLineOptions tOptions)
{
    plVec2 atPoints[2] = {{fX0, fY}, {fX1, fY}};
    pl_draw_add_lines(ptLayer, atPoints, 2, tOptions);
}

void
pl_draw_add_line_v(plDrawLayer2D* ptLayer, float fX, float fY0, float fY1, plDrawLineOptions tOptions)
{
    plVec2 atPoints[2] = {{fX, fY0}, {fX, fY1}};
    pl_draw_add_lines(ptLayer, atPoints, 2, tOptions);
}

void
pl_add_2d_callback(plDrawLayer2D* ptLayer, plDrawCallback tCallback, void* pUserData, uint32_t uUserDataSize)
{

    plDrawCommand tNewDrawCommand = 
    {
        .tUserCallback         = tCallback,
        .uUserCallbackDataSize = uUserDataSize,
        .pUserCallbackData     = pUserData
    };
    pl_sb_push(ptLayer->sbtCommandBuffer, tNewDrawCommand);
}

void
pl_draw_add_line(plDrawLayer2D* ptLayer, plVec2 p0, plVec2 p1, plDrawLineOptions tOptions)
{
    pl_sb_push(ptLayer->sbtPath, p0);
    pl_sb_push(ptLayer->sbtPath, p1);
    pl__submit_path(ptLayer, tOptions);
}

static void
pl__draw_add_text(plDrawLayer2D* ptLayer, plVec2 p, const char* pcText, plDrawTextOptions tOptions)
{

    if(tOptions.pcTextEnd == NULL)
    {
        tOptions.pcTextEnd = pcText;
        while(*tOptions.pcTextEnd != '\0')
            tOptions.pcTextEnd++;
    }

    plFont* ptFont = tOptions.ptFont;
    const float fSize = tOptions.fSize == 0.0f ? ptFont->fSize : tOptions.fSize;
    const char* pcTextEnd = tOptions.pcTextEnd;

    const float fScale = fSize > 0.0f ? fSize / ptFont->fSize : 1.0f;

    float fLineSpacing = fScale * ptFont->_fLineSpacing;
    const plVec2 tOriginalPosition = p;
    bool bFirstCharacter = true;
    bool bNoTransform = tOptions.tTransform.x11 == 0;

    while(pcText < pcTextEnd)
    {
        uint32_t c = (uint32_t)*pcText;
        if(c < 0x80)
            pcText += 1;
        else
        {
            pcText += pl_text_char_from_utf8(&c, pcText, NULL);
            if(c == 0) // malformed UTF-8?
                break;
        }

        if(c == '\n')
        {
            p.x = tOriginalPosition.x;
            p.y += fLineSpacing;
        }
        else if(c == '\r')
        {
            // do nothing
        }
        else if(bNoTransform)
        {

            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);
      
            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            // if(bFirstCharacter)
            // {
            //     if(ptGlyph->fLeftBearing > 0.0f) p.x += ptGlyph->fLeftBearing * fScale;
            //     bFirstCharacter = false;
            // }

            x0 = p.x + ptGlyph->x0 * fScale;
            x1 = p.x + ptGlyph->x1 * fScale;
            y0 = p.y + ptGlyph->y0 * fScale;
            y1 = p.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                p.x = tOriginalPosition.x;
                p.y += fLineSpacing;
            }
            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            p.x += ptGlyph->fXAdvance * fScale;
            if(c != ' ')
            {
                pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, (bool)ptGlyph->iSDF);
                pl__reserve_triangles(ptLayer, 6, 4);
                const uint32_t uVtxStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                pl__add_vertex(ptLayer, (plVec2){x0, y0}, tOptions.uColor, (plVec2){s0, t0});
                pl__add_vertex(ptLayer, (plVec2){x1, y0}, tOptions.uColor, (plVec2){s1, t0});
                pl__add_vertex(ptLayer, (plVec2){x1, y1}, tOptions.uColor, (plVec2){s1, t1});
                pl__add_vertex(ptLayer, (plVec2){x0, y1}, tOptions.uColor, (plVec2){s0, t1});

                pl__add_index(ptLayer, uVtxStart, 1, 0, 2);
                pl__add_index(ptLayer, uVtxStart, 2, 0, 3);
            }
        }
        else
        {

            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);
      
            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            // if(bFirstCharacter)
            // {
            //     if(ptGlyph->fLeftBearing > 0.0f) p.x += ptGlyph->fLeftBearing * fScale;
            //     bFirstCharacter = false;
            // }

            x0 = p.x + ptGlyph->x0 * fScale;
            x1 = p.x + ptGlyph->x1 * fScale;
            y0 = p.y + ptGlyph->y0 * fScale;
            y1 = p.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                p.x = tOriginalPosition.x;
                p.y += fLineSpacing;
            }
            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            p.x += ptGlyph->fXAdvance * fScale;
            if(c != ' ')
            {
                pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, (bool)ptGlyph->iSDF);
                pl__reserve_triangles(ptLayer, 6, 4);
                const uint32_t uVtxStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x0 - tOriginalPosition.x, y0 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s0, t0});
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x1 - tOriginalPosition.x, y0 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s1, t0});
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x1 - tOriginalPosition.x, y1 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s1, t1});
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x0 - tOriginalPosition.x, y1 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s0, t1});

                pl__add_index(ptLayer, uVtxStart, 1, 0, 2);
                pl__add_index(ptLayer, uVtxStart, 2, 0, 3);
            }
        }
    }
}

static void
pl__draw_add_text_clipped(plDrawLayer2D* ptLayer, plVec2 p, const char* pcText, plVec2 tMin, plVec2 tMax, plDrawTextOptions tOptions)
{

    if(tOptions.pcTextEnd == NULL)
    {
        tOptions.pcTextEnd = pcText;
        while (*tOptions.pcTextEnd != '\0')
            tOptions.pcTextEnd++;
    }

    // const plVec2 tTextSize = pl_calculate_text_size_ex(font, size, text, pcTextEnd, wrap);
    if(tMin.x >= tMax.x || tMin.y >= tMax.y)
        return;

    const plRect tClipRect = {tMin, tMax};

    plFont* ptFont = tOptions.ptFont;
    const float fSize = tOptions.fSize == 0.0f ? ptFont->fSize : tOptions.fSize;
    const char* pcTextEnd = tOptions.pcTextEnd;

    const float fScale = fSize > 0.0f ? fSize / ptFont->fSize : 1.0f;

    float fLineSpacing = fScale * ptFont->_fLineSpacing;
    const plVec2 tOriginalPosition = p;
    bool bFirstCharacter = true;
    bool bNoTransform = tOptions.tTransform.x11 == 0;

    while(pcText < pcTextEnd)
    {
        uint32_t c = (uint32_t)*pcText;
        if(c < 0x80)
            pcText += 1;
        else
        {
            pcText += pl_text_char_from_utf8(&c, pcText, NULL);
            if(c == 0) // malformed UTF-8?
                break;
        }

        if(c == '\n')
        {
            p.x = tOriginalPosition.x;
            p.y += fLineSpacing;
        }
        else if(c == '\r')
        {
            // do nothing
        }
        else if(bNoTransform)
        {
            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);

            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            // if(bFirstCharacter)
            // {
            //     if(ptGlyph->fLeftBearing > 0.0f)
            //         p.x += ptGlyph->fLeftBearing * fScale;
            //     bFirstCharacter = false;
            // }

            x0 = p.x + ptGlyph->x0 * fScale;
            x1 = p.x + ptGlyph->x1 * fScale;
            y0 = p.y + ptGlyph->y0 * fScale;
            y1 = p.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                p.x = tOriginalPosition.x;
                p.y += fLineSpacing;
            }
            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            p.x += ptGlyph->fXAdvance * fScale;
            if(c != ' ' && x1 > x0 && y1 > y0 && x0 < tMax.x && x1 > tMin.x && y0 < tMax.y && y1 > tMin.y)
            {
                // Clip the glyph quad and UVs, including partially visible edge glyphs.
                const float fClippedX0 = pl_maxf(x0, tMin.x);
                const float fClippedY0 = pl_maxf(y0, tMin.y);
                const float fClippedX1 = pl_minf(x1, tMax.x);
                const float fClippedY1 = pl_minf(y1, tMax.y);
                const float fScaleU = (s1 - s0) / (x1 - x0);
                const float fScaleV = (t1 - t0) / (y1 - y0);
                s1 = s0 + (fClippedX1 - x0) * fScaleU;
                t1 = t0 + (fClippedY1 - y0) * fScaleV;
                s0 += (fClippedX0 - x0) * fScaleU;
                t0 += (fClippedY0 - y0) * fScaleV;
                x0 = fClippedX0;
                y0 = fClippedY0;
                x1 = fClippedX1;
                y1 = fClippedY1;
                pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, (bool)ptGlyph->iSDF);
                pl__reserve_triangles(ptLayer, 6, 4);
                const uint32_t uVtxStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                pl__add_vertex(ptLayer, (plVec2){x0, y0}, tOptions.uColor, (plVec2){s0, t0});
                pl__add_vertex(ptLayer, (plVec2){x1, y0}, tOptions.uColor, (plVec2){s1, t0});
                pl__add_vertex(ptLayer, (plVec2){x1, y1}, tOptions.uColor, (plVec2){s1, t1});
                pl__add_vertex(ptLayer, (plVec2){x0, y1}, tOptions.uColor, (plVec2){s0, t1});

                pl__add_index(ptLayer, uVtxStart, 1, 0, 2);
                pl__add_index(ptLayer, uVtxStart, 2, 0, 3);
            }
        }
        else
        {
            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);

            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            // if(bFirstCharacter)
            // {
            //     if(ptGlyph->fLeftBearing > 0.0f)
            //         p.x += ptGlyph->fLeftBearing * fScale;
            //     bFirstCharacter = false;
            // }

            x0 = p.x + ptGlyph->x0 * fScale;
            x1 = p.x + ptGlyph->x1 * fScale;
            y0 = p.y + ptGlyph->y0 * fScale;
            y1 = p.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                p.x = tOriginalPosition.x;
                p.y += fLineSpacing;
            }
            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            p.x += ptGlyph->fXAdvance * fScale;

            plVec2 tPoint1 = pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x0 - tOriginalPosition.x, y0 - tOriginalPosition.y, 1.0f}).xy);
            plVec2 tPoint2 = pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x1 - tOriginalPosition.x, y1 - tOriginalPosition.y, 1.0f}).xy);

            if(c != ' ' && pl_rect_contains_point(&tClipRect, tPoint1) && pl_rect_contains_point(&tClipRect, tPoint2))
            {
                pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, (bool)ptGlyph->iSDF);
                pl__reserve_triangles(ptLayer, 6, 4);
                const uint32_t uVtxStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
                pl__add_vertex(ptLayer, tPoint1, tOptions.uColor, (plVec2){s0, t0});
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x1 - tOriginalPosition.x, y0 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s1, t0});
                pl__add_vertex(ptLayer, tPoint2, tOptions.uColor, (plVec2){s1, t1});
                pl__add_vertex(ptLayer, pl_add_vec2(tOriginalPosition, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){x0 - tOriginalPosition.x, y1 - tOriginalPosition.y, 1.0f}).xy), tOptions.uColor, (plVec2){s0, t1});

                pl__add_index(ptLayer, uVtxStart, 1, 0, 2);
                pl__add_index(ptLayer, uVtxStart, 2, 0, 3);
            }
        }
    }
}

void
pl_draw_add_text_va(plDrawLayer2D* ptLayer, plVec2 p, plDrawTextOptions tOptions, const char* pcFmt, va_list args)
{
    pl_sb_vsprintf(gptDrawCtx->sbcTempTextBuffer, pcFmt, args);

    if(tOptions.pcTextEnd)
    {
        uint64_t uTextLength = (uint64_t)(tOptions.pcTextEnd - pcFmt);
        tOptions.pcTextEnd = gptDrawCtx->sbcTempTextBuffer + uTextLength;
    }
    else
    {
        tOptions.pcTextEnd = gptDrawCtx->sbcTempTextBuffer + pl_sb_size(gptDrawCtx->sbcTempTextBuffer) - 1;
    }

    // no clipping
    if(tOptions.tClipMax.x == 0.0f && tOptions.tClipMin.x == 0.0f)
    {
        pl__draw_add_text(ptLayer, p, gptDrawCtx->sbcTempTextBuffer, tOptions);
    }
    else // clipping
    {
        pl__draw_add_text_clipped(ptLayer, p, gptDrawCtx->sbcTempTextBuffer, tOptions.tClipMin, tOptions.tClipMax, tOptions);
    }
    pl_sb_reset(gptDrawCtx->sbcTempTextBuffer);
}

void
pl_draw_add_text(plDrawLayer2D* ptLayer, plVec2 p, plDrawTextOptions tOptions, const char* pcFmt, ...)
{
    va_list argptr;
    va_start(argptr, pcFmt);
    pl_draw_add_text_va(ptLayer, p, tOptions, pcFmt, argptr);
    va_end(argptr);    
}

void
pl_draw_add_triangle(plDrawLayer2D* ptLayer, plVec2 tP0, plVec2 tP1, plVec2 tP2, plDrawLineOptions tOptions)
{
    pl_sb_push(ptLayer->sbtPath, tP0);
    pl_sb_push(ptLayer->sbtPath, tP1);
    pl_sb_push(ptLayer->sbtPath, tP2);
    pl_sb_push(ptLayer->sbtPath, tP0);
    pl__submit_path(ptLayer, tOptions);    
}

void
pl_draw_add_triangle_filled(plDrawLayer2D* ptLayer, plVec2 tPoint0, plVec2 tPoint1, plVec2 tPoint2, plDrawSolidOptions tOptions)
{
    const plVec2 atPoints[] = {tPoint0, tPoint1, tPoint2};
    pl__convex_fill_aa(ptLayer, atPoints, 3, tOptions.uColor, 0.5f / pl__draw_framebuffer_scale());
}

void
pl_draw_add_triangle_filled_gradient(plDrawLayer2D* ptLayer, plVec2 p0, plVec2 p1, plVec2 p2, uint32_t uColor0, uint32_t uColor1, uint32_t uColor2)
{
    pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, false);
    pl__reserve_triangles(ptLayer, 3, 3);

    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    pl__add_vertex(ptLayer, p0, uColor0, gptDrawCtx->ptAtlas->_tWhiteUv);
    pl__add_vertex(ptLayer, p1, uColor1, gptDrawCtx->ptAtlas->_tWhiteUv);
    pl__add_vertex(ptLayer, p2, uColor2, gptDrawCtx->ptAtlas->_tWhiteUv);

    pl__add_index(ptLayer, uVertexStart, 0, 1, 2);
}

void
pl_draw_add_triangles_filled(plDrawLayer2D* ptLayer, plVec2* atPoints, uint32_t uCount, plDrawSolidOptions tOptions)
{
    pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, false);
    pl__reserve_triangles(ptLayer, 3 * uCount, 3 * uCount);

    for(uint32_t i = 0; i < uCount; i++)
    {
        const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
        pl__add_vertex(ptLayer, atPoints[i * 3 + 0], tOptions.uColor, gptDrawCtx->ptAtlas->_tWhiteUv);
        pl__add_vertex(ptLayer, atPoints[i * 3 + 1], tOptions.uColor, gptDrawCtx->ptAtlas->_tWhiteUv);
        pl__add_vertex(ptLayer, atPoints[i * 3 + 2], tOptions.uColor, gptDrawCtx->ptAtlas->_tWhiteUv);
        pl__add_index(ptLayer, uVertexStart, 0, 1, 2);
    }
}

void
pl_draw_add_rect(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, plDrawLineOptions tOptions)
{
    if(!(tMax.x > tMin.x) || !(tMax.y > tMin.y))
        return;
    plVec2 atPoints[4] = {tMin, {tMax.x, tMin.y}, tMax, {tMin.x, tMax.y}};
    tOptions.tFlags |= PL_DRAW_STROKE_CLOSED;
    pl__draw_lines(ptLayer, atPoints, 4, tOptions, pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f);
}

void
pl_draw_add_rect_filled(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, plDrawSolidOptions tOptions)
{
    if(!(tMax.x > tMin.x) || !(tMax.y > tMin.y))
        return;
    plVec2 atPoints[4] = {tMin, {tMax.x, tMin.y}, tMax, {tMin.x, tMax.y}};
    pl__convex_fill_aa(ptLayer, atPoints, 4, tOptions.uColor, pl_min(0.5f / pl__draw_framebuffer_scale(), pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f));
}

void
pl_draw_add_rect_filled_gradient(plDrawLayer2D* ptLayer, plVec2 tMinP, plVec2 tMaxP, uint32_t uTL, uint32_t uTR, uint32_t uBL, uint32_t uBR)
{
    pl__prepare_draw_command(ptLayer, gptDrawCtx->ptAtlas->tTexture, false);
    pl__reserve_triangles(ptLayer, 6, 4);

    const plVec2 tBottomLeft = { tMinP.x, tMaxP.y };
    const plVec2 tTopRight =   { tMaxP.x, tMinP.y };

    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    pl__add_vertex(ptLayer, tMinP,       uTL, gptDrawCtx->ptAtlas->_tWhiteUv);
    pl__add_vertex(ptLayer, tBottomLeft, uBL, gptDrawCtx->ptAtlas->_tWhiteUv);
    pl__add_vertex(ptLayer, tMaxP,       uBR, gptDrawCtx->ptAtlas->_tWhiteUv);
    pl__add_vertex(ptLayer, tTopRight,   uTR, gptDrawCtx->ptAtlas->_tWhiteUv);

    pl__add_index(ptLayer, uVertexStart, 0, 1, 2);
    pl__add_index(ptLayer, uVertexStart, 0, 2, 3);
}

void
pl_draw_add_rect_rounded(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags, plDrawLineOptions tOptions)
{
    fRadius = pl_min(fRadius, pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f);
    if(uSegments == 0 && fRadius > 0 && tOptions.fThickness > 0 && !(tOptions.tFlags & PL_DRAW_STROKE_NO_AA))
    {
        plDrawStrokeFlags eAlignment = tOptions.tFlags & (PL_DRAW_STROKE_INSIDE | PL_DRAW_STROKE_OUTSIDE | PL_DRAW_STROKE_CENTER_BIASED);
        float fOffset = tOptions.fThickness * 0.5f;
        if(eAlignment == PL_DRAW_STROKE_INSIDE)
            fOffset = 0;
        else if(eAlignment == PL_DRAW_STROKE_OUTSIDE)
            fOffset = tOptions.fThickness;
        else if(eAlignment == PL_DRAW_STROKE_CENTER_BIASED)
            fOffset = pl__stroke_bias(tOptions.fThickness);

        if(pl__rounded_baked(ptLayer, (plVec2){tMin.x - fOffset, tMin.y - fOffset}, (plVec2){tMax.x + fOffset, tMax.y + fOffset}, fRadius + fOffset, tOptions.fThickness, eFlags, tOptions.uColor))
            return;
    }
    pl_sb_reset(ptLayer->sbtPath);
    pl__path_rectangle(&ptLayer->sbtPath, tMin, tMax, fRadius, uSegments, eFlags);
    tOptions.tFlags |= PL_DRAW_STROKE_CLOSED;
    pl_draw_add_lines(ptLayer, ptLayer->sbtPath, pl_sb_size(ptLayer->sbtPath), tOptions);
    pl_sb_reset(ptLayer->sbtPath);
}

void
pl_draw_add_rect_rounded_filled(plDrawLayer2D* ptLayer, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags, plDrawSolidOptions tOptions)
{
    fRadius = pl_min(fRadius, pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f);
    if(uSegments == 0 && pl__rounded_baked(ptLayer, tMin, tMax, fRadius, 0, eFlags, tOptions.uColor))
        return;
    pl_sb_reset(ptLayer->sbtPath);
    pl__path_rectangle(&ptLayer->sbtPath, tMin, tMax, fRadius, uSegments, eFlags);
    pl__convex_fill_aa(ptLayer, ptLayer->sbtPath, pl_sb_size(ptLayer->sbtPath), tOptions.uColor, pl_min(0.5f / pl__draw_framebuffer_scale(), pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f));
    pl_sb_reset(ptLayer->sbtPath);
}

void
pl_draw_add_quad(plDrawLayer2D* ptLayer, plVec2 tP0, plVec2 tP1, plVec2 tP2, plVec2 tP3, plDrawLineOptions tOptions)
{
    pl_sb_push(ptLayer->sbtPath, tP0);
    pl_sb_push(ptLayer->sbtPath, tP1);
    pl_sb_push(ptLayer->sbtPath, tP2);
    pl_sb_push(ptLayer->sbtPath, tP3);
    pl_sb_push(ptLayer->sbtPath, tP0);
    pl__submit_path(ptLayer, tOptions);
}

void
pl_draw_add_quad_filled(plDrawLayer2D* ptLayer, plVec2 tP0, plVec2 tP1, plVec2 tP2, plVec2 tP3, plDrawSolidOptions tOptions)
{
    const plVec2 atPoints[] = {tP0, tP1, tP2, tP3};
    pl__convex_fill_aa(ptLayer, atPoints, 4, tOptions.uColor, 0.5f / pl__draw_framebuffer_scale());
}

void
pl_draw_add_circle(plDrawLayer2D* ptLayer, plVec2 tP, float fRadius, uint32_t uSegments, plDrawLineOptions tOptions)
{
    if(!(fRadius > 0.0f))
        return;
    uSegments = pl__circle_segments(fRadius, uSegments);
    const float fIncrement = PL_2PI / (float)uSegments;
    const uint32_t uPathStart = pl_sb_size(ptLayer->sbtPath);
    for(uint32_t i = 0; i < uSegments; i++)
    {
        const float fTheta = (float)i * fIncrement;
        pl_sb_push(ptLayer->sbtPath, ((plVec2){tP.x + fRadius * cosf(fTheta), tP.y + fRadius * sinf(fTheta)}));
    }
    // Copy the first point exactly so the stroke recognizes the closed seam.
    plVec2 tFirst = ptLayer->sbtPath[uPathStart];
    pl_sb_push(ptLayer->sbtPath, tFirst);
    pl__draw_lines(ptLayer, &ptLayer->sbtPath[uPathStart], uSegments + 1, tOptions, fRadius * cosf(PL_PI / (float)uSegments));
    pl_sb_resize(ptLayer->sbtPath, uPathStart);
}

void
pl_draw_add_circle_filled(plDrawLayer2D* ptLayer, plVec2 tP, float fRadius, uint32_t uSegments, plDrawSolidOptions tOptions)
{
    if(!(fRadius > 0.0f))
        return;
    uSegments = pl__circle_segments(fRadius, uSegments);
    const float fIncrement = PL_2PI / (float)uSegments;
    const uint32_t uPathStart = pl_sb_size(ptLayer->sbtPath);
    for(uint32_t i = 0; i < uSegments; i++)
    {
        const float fTheta = (float)i * fIncrement;
        pl_sb_push(ptLayer->sbtPath, ((plVec2){tP.x + fRadius * cosf(fTheta), tP.y + fRadius * sinf(fTheta)}));
    }
    // Limit the inset to the polygon's apothem for subpixel circles.
    const float fHalfFringe = pl_min(0.5f / pl__draw_framebuffer_scale(), fRadius * cosf(PL_PI / (float)uSegments));
    pl__convex_fill_aa(ptLayer, &ptLayer->sbtPath[uPathStart], uSegments, tOptions.uColor, fHalfFringe);
    pl_sb_resize(ptLayer->sbtPath, uPathStart);
}

void
pl_draw_add_polygon(plDrawLayer2D* ptLayer, plVec2* tPoints, uint32_t uPointsSize, plDrawLineOptions tOptions)
{
    if(uPointsSize < 2) return;
    for(uint32_t i = 0; i < uPointsSize; i++)
    {
        pl_sb_push(ptLayer->sbtPath, tPoints[i]);
    }

    pl_sb_push(ptLayer->sbtPath, tPoints[0]);
    pl__submit_path(ptLayer, tOptions);
}

void
pl_draw_add_convex_polygon_filled(plDrawLayer2D* ptLayer, plVec2* tPoints, uint32_t uPointsSize, plDrawSolidOptions tOptions)
{
    pl__convex_fill_aa(ptLayer, tPoints, uPointsSize, tOptions.uColor, 0.5f / pl__draw_framebuffer_scale());
}

void
pl_draw_add_image_ex(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tPMin, plVec2 tPMax, plVec2 tUvMin, plVec2 tUvMax, uint32_t uColor)
{
    pl__prepare_draw_command(ptLayer, tTexture, false);
    pl__reserve_triangles(ptLayer, 6, 4);

    const plVec2 tBottomLeft = { tPMin.x, tPMax.y };
    const plVec2 tTopRight =   { tPMax.x, tPMin.y };

    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    pl__add_vertex(ptLayer, tPMin,      uColor, tUvMin);
    pl__add_vertex(ptLayer, tBottomLeft, uColor, (plVec2){tUvMin.x, tUvMax.y});
    pl__add_vertex(ptLayer, tPMax,      uColor, tUvMax);
    pl__add_vertex(ptLayer, tTopRight,   uColor, (plVec2){tUvMax.x, tUvMin.y});

    pl__add_index(ptLayer, uVertexStart, 0, 1, 2);
    pl__add_index(ptLayer, uVertexStart, 0, 2, 3);
}

void
pl_draw_add_image_rounded_ex(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tMin, plVec2 tMax, plVec2 tUvMin, plVec2 tUvMax, uint32_t uColor, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags)
{
    if(tMax.x <= tMin.x || tMax.y <= tMin.y || (uColor >> 24) == 0)
        return;
    if(fRadius <= 0.0f || (eFlags & PL_DRAW_RECT_FLAG_ROUND_CORNERS_NONE))
    {
        pl_draw_add_image_ex(ptLayer, tTexture, tMin, tMax, tUvMin, tUvMax, uColor);
        return;
    }

    pl_sb_reset(ptLayer->sbtPath);
    pl__path_rectangle(&ptLayer->sbtPath, tMin, tMax, fRadius, uSegments, eFlags);
    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    const float fHalfFringe = pl_min(0.5f / pl__draw_framebuffer_scale(), pl_min(tMax.x - tMin.x, tMax.y - tMin.y) * 0.5f);
    pl__convex_fill_aa_ex(ptLayer, ptLayer->sbtPath, pl_sb_size(ptLayer->sbtPath), uColor, fHalfFringe, tTexture, tUvMin);
    pl_sb_reset(ptLayer->sbtPath);

    // Map the complete rectangle to the supplied UV range. Clamp the outward
    // AA fringe to that range, including flipped UVs and cropped images.
    const plVec2 tInverseSize = {1.0f / (tMax.x - tMin.x), 1.0f / (tMax.y - tMin.y)};
    const plVec2 tUvSize = {tUvMax.x - tUvMin.x, tUvMax.y - tUvMin.y};
    for(uint32_t uIndex = uVertexStart; uIndex < pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer); uIndex++)
    {
        plDrawVertex* ptVertex = &ptLayer->ptDrawlist->sbtVertexBuffer[uIndex];
        const float fX = pl_max(0.0f, pl_min((ptVertex->afPos[0] - tMin.x) * tInverseSize.x, 1.0f));
        const float fY = pl_max(0.0f, pl_min((ptVertex->afPos[1] - tMin.y) * tInverseSize.y, 1.0f));
        ptVertex->afUv[0] = tUvMin.x + fX * tUvSize.x;
        ptVertex->afUv[1] = tUvMin.y + fY * tUvSize.y;
    }
}

void
pl_draw_add_image_rounded(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags)
{
    pl_draw_add_image_rounded_ex(ptLayer, tTexture, tMin, tMax, (plVec2){0.0f, 0.0f}, (plVec2){1.0f, 1.0f}, PL_COLOR_32_WHITE, fRadius, uSegments, eFlags);
}

void
pl_draw_add_image_quad_ex(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tP0, plVec2 tP1, plVec2 tP2, plVec2 tP3, plVec2 tUv0, plVec2 tUv1, plVec2 tUv2, plVec2 tUv3, uint32_t uColor)
{
    pl__prepare_draw_command(ptLayer, tTexture, false);
    pl__reserve_triangles(ptLayer, 6, 4);


    const uint32_t uVertexStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    pl__add_vertex(ptLayer, tP0, uColor, tUv0);
    pl__add_vertex(ptLayer, tP1, uColor, tUv1);
    pl__add_vertex(ptLayer, tP2, uColor, tUv2);
    pl__add_vertex(ptLayer, tP3, uColor, tUv3);

    pl__add_index(ptLayer, uVertexStart, 0, 1, 2);
    pl__add_index(ptLayer, uVertexStart, 0, 2, 3);
}

void
pl_draw_add_image_quad(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tP0, plVec2 tP1, plVec2 tP2, plVec2 tP3)
{
    pl_draw_add_image_quad_ex(ptLayer, tTexture, tP0, tP1, tP2, tP3, (plVec2){0}, (plVec2){0.0f, 1.0f}, (plVec2){1.0f, 1.0f}, (plVec2){1.0f, 0.0f}, PL_COLOR_32_WHITE);
}

void
pl_draw_add_image(plDrawLayer2D* ptLayer, plTextureID tTexture, plVec2 tPMin, plVec2 tPMax)
{
    pl_draw_add_image_ex(ptLayer, tTexture, tPMin, tPMax, (plVec2){0}, (plVec2){1.0f, 1.0f}, PL_COLOR_32_WHITE);
}

void
pl_draw_add_bezier_quad(plDrawLayer2D* ptLayer, plVec2 tP0, plVec2 tP1, plVec2 tP2, uint32_t uSegments, plDrawLineOptions tOptions)
{
    pl_sb_reset(ptLayer->sbtPath);
    pl__path_point(&ptLayer->sbtPath, tP0);
    pl__path_quad(&ptLayer->sbtPath, tP1, tP2, uSegments);
    pl__submit_path(ptLayer, tOptions); 
}

void
pl_draw_add_bezier_cubic(plDrawLayer2D* ptLayer, plVec2 tP0, plVec2 tP1, plVec2 tP2, plVec2 tP3, uint32_t uSegments, plDrawLineOptions tOptions)
{
    pl_sb_reset(ptLayer->sbtPath);
    pl__path_point(&ptLayer->sbtPath, tP0);
    pl__path_cubic(&ptLayer->sbtPath, tP1, tP2, tP3, uSegments);
    pl__submit_path(ptLayer, tOptions); 
}

plFont*
pl_draw_add_font_from_memory_ttf(plFontAtlas* ptAtlas, plFontConfig tConfig, void* pData)
{
    ptAtlas->_iGlyphPadding = 1;

    plFont* ptFont = NULL;
    if(tConfig.ptMergeFont)
        ptFont = tConfig.ptMergeFont;
    else
    {
        ptFont = PL_ALLOC(sizeof(plFont));
        memset(ptFont, 0, sizeof(plFont));
        ptFont->_fLineSpacing = 0.0f;
        ptFont->fSize = tConfig.fSize;
        ptFont->_ptNextFont = ptAtlas->_ptFontListHead;
        ptAtlas->_ptFontListHead = ptFont;
    }
    const uint32_t uConfigIndex = pl_sb_size(ptFont->_sbtConfigs);
    const uint32_t uPrepIndex = uConfigIndex;
    pl_sb_add(ptFont->_sbtConfigs);
    pl_sb_push(ptFont->_sbtPreps, (plFontPrepData){0});

    plFontPrepData* ptPrep = &ptFont->_sbtPreps[uPrepIndex];
    stbtt_InitFont(&ptPrep->tFontInfo, (unsigned char*)pData, 0);

    // prepare stb
    
    // get vertical font metrics
    int fAscent = 0;
    int fDescent = 0;
    int fLineGap = 0;
    stbtt_GetFontVMetrics(&ptPrep->tFontInfo, &fAscent, &fDescent, &fLineGap);

    // calculate scaling factor
    ptPrep->fScale = 1.0f;
    if(ptFont->fSize > 0)
        ptPrep->fScale = stbtt_ScaleForPixelHeight(&ptPrep->tFontInfo, ptFont->fSize);
    else
        ptPrep->fScale = stbtt_ScaleForMappingEmToPixels(&ptPrep->tFontInfo, -ptFont->fSize);

    // calculate SDF pixel increment
    if(tConfig.bSdf)
        tConfig._fSdfPixelDistScale = (float)tConfig.ucOnEdgeValue / (float) tConfig.iSdfPadding;

    // calculate base line spacing
    ptPrep->fAscent = ceilf(fAscent * ptPrep->fScale);
    ptPrep->fDescent = floorf(fDescent * ptPrep->fScale);
    ptFont->_fLineSpacing = pl_max(ptFont->_fLineSpacing, (ptPrep->fAscent - ptPrep->fDescent + ptPrep->fScale * (float)fLineGap));

    // convert individual chars to ranges
    for(uint32_t i = 0; i < tConfig.uRangeCount; i++)
    {
        pl_sb_push(tConfig._sbtRanges, tConfig.ptRanges[i]);
    }

    // convert individual chars to ranges
    for(uint32_t i = 0; i < tConfig.uIndividualCharCount; i++)
    {
        plFontRange tRange = {
            .uCharCount      = 1,
            .iFirstCodePoint = tConfig.piIndividualChars[i],
            ._uConfigIndex   = uConfigIndex
        };
        pl_sb_push(tConfig._sbtRanges, tRange);
    }

    // find total number of glyphs/chars required
    // const uint32_t uGlyphOffset = pl_sb_size(ptFont->_sbtGlyphs);
    uint32_t uTotalCharCount = 0u;
    for(uint32_t i = 0; i < pl_sb_size(tConfig._sbtRanges); i++)
    {
        uTotalCharCount += tConfig._sbtRanges[i].uCharCount;
        tConfig._sbtRanges[i]._uConfigIndex = uConfigIndex;
    }
    
    pl_sb_reserve(ptFont->_sbtGlyphs, pl_sb_size(ptFont->_sbtGlyphs) + uTotalCharCount);
    pl_sb_resize(tConfig._sbtCharData, uTotalCharCount);

    if(tConfig.bSdf)
    {
        pl_sb_reserve(ptAtlas->_sbtCustomRects, pl_sb_size(ptAtlas->_sbtCustomRects) + uTotalCharCount); // is this correct
    }

    ptPrep->ptRanges = PL_ALLOC(sizeof(stbtt_pack_range) * pl_sb_size(tConfig._sbtRanges));
    memset(ptPrep->ptRanges, 0, sizeof(stbtt_pack_range) * pl_sb_size(tConfig._sbtRanges));

    // find max codepoint & set range pointers into font char data
    int k = 0;
    int iMaxCodePoint = 0;
    uTotalCharCount = 0u;
    bool bMissingGlyphAdded = false;

    for(uint32_t i = 0; i < pl_sb_size(tConfig._sbtRanges); i++)
    {
        plFontRange* ptRange = &tConfig._sbtRanges[i];
        ptRange->_uConfigIndex = uConfigIndex;
        ptPrep->uTotalCharCount += ptRange->uCharCount;
        pl_sb_push(ptFont->_sbtRanges, *ptRange);
    }

    if(!tConfig.bSdf)
    {
        ptPrep->ptRects = PL_ALLOC(sizeof(stbrp_rect) * ptPrep->uTotalCharCount);
    }

    for(uint32_t i = 0; i < pl_sb_size(tConfig._sbtRanges); i++)
    {
        plFontRange* ptRange = &tConfig._sbtRanges[i];

        if(ptRange->iFirstCodePoint + (int)ptRange->uCharCount > iMaxCodePoint)
            iMaxCodePoint = ptRange->iFirstCodePoint + (int)ptRange->uCharCount;

        // prepare stb stuff
        ptPrep->ptRanges[i].font_size = tConfig.fSize;
        ptPrep->ptRanges[i].first_unicode_codepoint_in_range = ptRange->iFirstCodePoint;
        ptPrep->ptRanges[i].chardata_for_range = (stbtt_packedchar*)&tConfig._sbtCharData[uTotalCharCount];
        ptPrep->ptRanges[i].num_chars = ptRange->uCharCount;
        ptPrep->ptRanges[i].h_oversample = (unsigned char) tConfig.uHOverSampling;
        ptPrep->ptRanges[i].v_oversample = (unsigned char) tConfig.uVOverSampling;

        // flag all characters as NOT packed
        memset(ptPrep->ptRanges[i].chardata_for_range, 0, sizeof(stbtt_packedchar) * ptRange->uCharCount);

        if(tConfig.bSdf)
        {
            tConfig._uSdfRectOffset = pl_sb_size(ptAtlas->_sbtCustomRects);
            for (uint32_t j = 0; j < (uint32_t)ptPrep->ptRanges[i].num_chars; j++) 
            {
                int iCodePoint = 0;
                if(ptPrep->ptRanges[i].array_of_unicode_codepoints)
                    iCodePoint = ptPrep->ptRanges[i].array_of_unicode_codepoints[j];
                else
                    iCodePoint = ptPrep->ptRanges[i].first_unicode_codepoint_in_range + j;


                int iWidth = 0;
                int iHeight = 0;
                int iXOff = 0;
                int iYOff = 0;
                unsigned char* pucBytes = stbtt_GetCodepointSDF(&ptPrep->tFontInfo,
                        stbtt_ScaleForPixelHeight(&ptPrep->tFontInfo, tConfig.fSize),
                        iCodePoint,
                        tConfig.iSdfPadding,
                        tConfig.ucOnEdgeValue,
                        tConfig._fSdfPixelDistScale,
                        &iWidth, &iHeight, &iXOff, &iYOff);

                int xAdvance = 0u;
                stbtt_GetCodepointHMetrics(&ptPrep->tFontInfo, iCodePoint, &xAdvance, NULL);

                tConfig._sbtCharData[uTotalCharCount + j].xOff = (float)(iXOff);
                tConfig._sbtCharData[uTotalCharCount + j].yOff = (float)(iYOff);
                tConfig._sbtCharData[uTotalCharCount + j].xOff2 = (float)(iXOff + iWidth);
                tConfig._sbtCharData[uTotalCharCount + j].yOff2 = (float)(iYOff + iHeight);
                tConfig._sbtCharData[uTotalCharCount + j].xAdv = ptPrep->fScale * (float)xAdvance;

                plFontCustomRect tCustomRect = {
                    .uWidth   = (uint32_t)iWidth,
                    .uHeight  = (uint32_t)iHeight,
                    .pucBytes = pucBytes
                };
                pl_sb_push(ptAtlas->_sbtCustomRects, tCustomRect);
                ptAtlas->_fTotalArea += iWidth * iHeight;
                
            }
            k += ptPrep->ptRanges[i].num_chars;
        }
        else // regular font
        {
            for(uint32_t j = 0; j < ptRange->uCharCount; j++)
            {
                int iCodepoint = 0;
                if(ptPrep->ptRanges[i].array_of_unicode_codepoints)
                    iCodepoint = ptPrep->ptRanges[i].array_of_unicode_codepoints[j];
                else
                    iCodepoint = ptPrep->ptRanges[i].first_unicode_codepoint_in_range + j;

                // bitmap
                int iGlyphIndex = stbtt_FindGlyphIndex(&ptPrep->tFontInfo, iCodepoint);
                if(iGlyphIndex == 0 && bMissingGlyphAdded)
                    ptPrep->ptRects[k].w = ptPrep->ptRects[k].h = 0;
                else
                {
                    int x0 = 0;
                    int y0 = 0;
                    int x1 = 0;
                    int y1 = 0;
                    stbtt_GetGlyphBitmapBoxSubpixel(&ptPrep->tFontInfo, iGlyphIndex,
                                                    ptPrep->fScale * tConfig.uHOverSampling,
                                                    ptPrep->fScale * tConfig.uVOverSampling,
                                                    0, 0, &x0, &y0, &x1, &y1);
                    ptPrep->ptRects[k].w = (stbrp_coord)(x1 - x0 + ptAtlas->_iGlyphPadding + tConfig.uHOverSampling - 1);
                    ptPrep->ptRects[k].h = (stbrp_coord)(y1 - y0 + ptAtlas->_iGlyphPadding + tConfig.uVOverSampling - 1);
                    ptAtlas->_fTotalArea += ptPrep->ptRects[k].w * ptPrep->ptRects[k].h;
                    if(iGlyphIndex == 0)
                        bMissingGlyphAdded = true; 
                }
                k++;
            }
        }
        uTotalCharCount += ptRange->uCharCount;
    }
    if(ptFont->_uCodePointCount == 0)
    {
        ptFont->_auCodePoints = PL_ALLOC(sizeof(uint32_t) * (uint32_t)iMaxCodePoint);
        ptFont->_uCodePointCount = (uint32_t)iMaxCodePoint;
    }
    else
    {
        uint32_t* puOldCodePoints = ptFont->_auCodePoints;
        ptFont->_auCodePoints = PL_ALLOC(sizeof(uint32_t) * ((uint32_t)iMaxCodePoint + ptFont->_uCodePointCount));
        memcpy(ptFont->_auCodePoints, puOldCodePoints, ptFont->_uCodePointCount * sizeof(uint32_t));
        ptFont->_uCodePointCount += (uint32_t)iMaxCodePoint;
        PL_FREE(puOldCodePoints);
    }
    ptFont->_sbtConfigs[uConfigIndex] = tConfig;
    return ptFont;
}

plFont*
pl_draw_add_font_from_file_ttf(plFontAtlas* ptAtlas, plFontConfig tConfig, const char* pcFile)
{
    size_t szFileSize = gptVfs->get_file_size_str(pcFile);
    plVfsFileHandle tHandle = gptVfs->open_file(pcFile, PL_VFS_FILE_MODE_READ);
    if(szFileSize)
    {
        
        uint8_t* puData = PL_ALLOC(szFileSize);
        memset(puData, 0, szFileSize);
        gptVfs->read_file(tHandle, puData, &szFileSize);
        gptVfs->close_file(tHandle);

        plFont* ptFont = pl_draw_add_font_from_memory_ttf(ptAtlas, tConfig, puData);
        return ptFont;
    }
    return NULL;
}

plVec2
pl_draw_calculate_text_size(const char* pcText, plDrawTextOptions tOptions)
{

    if(pcText == NULL || pcText[0] == 0)
    {
        return (plVec2){0};
    }

    if(tOptions.pcTextEnd == NULL)
    {
        tOptions.pcTextEnd = pcText;
        while(*tOptions.pcTextEnd != '\0')
            tOptions.pcTextEnd++;
    }
    
    plVec2 tResult = {0};
    plVec2 tCursor = {0};

    plFont* ptFont = tOptions.ptFont;
    const float fSize = tOptions.fSize == 0.0f ? ptFont->fSize : tOptions.fSize;
    const char* pcTextEnd = tOptions.pcTextEnd;

    const float fScale = fSize > 0.0f ? fSize / ptFont->fSize : 1.0f;

    const float fLineSpacing = fScale * ptFont->_fLineSpacing;
    plVec2 tOriginalPosition = {FLT_MAX, FLT_MAX};
    bool bFirstCharacter = true;
    bool bNoTransform = tOptions.tTransform.x11 == 0;

    while(pcText < pcTextEnd)
    {
        uint32_t c = (uint32_t)*pcText;
        if(c < 0x80)
            pcText += 1;
        else
        {
            pcText += pl_text_char_from_utf8(&c, pcText, NULL);
            if(c == 0) // malformed UTF-8?
                break;
        }

        if(c == '\n')
        {
            tCursor.x = tOriginalPosition.x;
            tCursor.y += fLineSpacing;
        }
        else if(c == '\r')
        {
            // do nothing
        }
        else
        {

            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);

            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            if(bFirstCharacter)
            {
                // if(ptGlyph->fLeftBearing > 0.0f)
                //     tCursor.x += ptGlyph->fLeftBearing * fScale;
                bFirstCharacter = false;
                tOriginalPosition.x = tCursor.x + ptGlyph->x0 * fScale;
                tOriginalPosition.y = tCursor.y + ptGlyph->y0 * fScale;
            }

            x0 = tCursor.x + ptGlyph->x0 * fScale;
            x1 = tCursor.x + ptGlyph->x1 * fScale;
            y0 = tCursor.y + ptGlyph->y0 * fScale;
            y1 = tCursor.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                tCursor.x = tOriginalPosition.x;
                tCursor.y += fLineSpacing;
            }

            if(x0 < tOriginalPosition.x)
                tOriginalPosition.x = x0;
            if(y0 < tOriginalPosition.y)
                tOriginalPosition.y = y0;

            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            if(x1 > tResult.x)
                tResult.x = x1;
            if(y1 > tResult.y)
                tResult.y = y1;

            tCursor.x += ptGlyph->fXAdvance * fScale;
        }   
    }
    plVec2 tTextSize = pl_sub_vec2(tResult, tOriginalPosition);
    if(bNoTransform)
        return tTextSize;
    else
    {
        plVec2 tOriginalPosition2 = pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){0.0f, 0.0f, 1.0f}).xy;
        plVec2 tMin = pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tTextSize.x, 0.0f, 1.0f}).xy;
        // plVec2 tMid = pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tTextSize.x, tTextSize.y * 0.5f, 1.0f}).xy;
        plVec2 tMax = pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tTextSize.x, tTextSize.y, 1.0f}).xy;

        float fLength = pl_length_vec2(pl_sub_vec2(tMin, tOriginalPosition2));
        float fHeight = pl_length_vec2(pl_sub_vec2(tMax, tMin));
        return (plVec2){fLength, fHeight};
    }
}

plRect
pl_draw_calculate_text_bb(plVec2 tP, const char* pcText, plDrawTextOptions tOptions)
{
    if(pcText == NULL || pcText[0] == 0)
    {
        return (plRect){0};
    }

    if(tOptions.pcTextEnd == NULL)
    {
        tOptions.pcTextEnd = pcText;
        while(*tOptions.pcTextEnd != '\0')
            tOptions.pcTextEnd++;
    }

    plVec2 tTextSize = {0};
    plVec2 tCursor = {0};

    plFont* ptFont = tOptions.ptFont;
    const float fSize = tOptions.fSize == 0.0f ? ptFont->fSize : tOptions.fSize;
    const char* pcTextEnd = tOptions.pcTextEnd;

    const float fScale = fSize > 0.0f ? fSize / ptFont->fSize : 1.0f;

    float fLineSpacing = fScale * ptFont->_fLineSpacing;
    const plVec2 tOriginalPosition2 = tP;
    plVec2 tOriginalPosition = {FLT_MAX, FLT_MAX};
    bool bFirstCharacter = true;
    bool bNoTransform = tOptions.tTransform.x11 == 0;

    while(pcText < pcTextEnd)
    {
        uint32_t c = (uint32_t)*pcText;
        if(c < 0x80)
            pcText += 1;
        else
        {
            pcText += pl_text_char_from_utf8(&c, pcText, NULL);
            if(c == 0) // malformed UTF-8?
                break;
        }

        if(c == '\n')
        {
            tCursor.x = tOriginalPosition.x;
            tCursor.y += fLineSpacing;
        }
        else if(c == '\r')
        {
            // do nothing
        }
        else
        {

            const plFontGlyph* ptGlyph = pl__find_glyph(ptFont, c);

            float x0,y0,s0,t0; // top-left
            float x1,y1,s1,t1; // bottom-right

            // adjust for left side bearing if first char
            if(bFirstCharacter)
            {
                // if(ptGlyph->fLeftBearing > 0.0f)
                //     tCursor.x += ptGlyph->fLeftBearing * fScale;
                bFirstCharacter = false;
                tOriginalPosition.x = tCursor.x + ptGlyph->x0 * fScale;
                tOriginalPosition.y = tCursor.y + ptGlyph->y0 * fScale;
            }

            x0 = tCursor.x + ptGlyph->x0 * fScale;
            x1 = tCursor.x + ptGlyph->x1 * fScale;
            y0 = tCursor.y + ptGlyph->y0 * fScale;
            y1 = tCursor.y + ptGlyph->y1 * fScale;

            if(tOptions.fWrap > 0.0f && x1 > tOriginalPosition.x + tOptions.fWrap)
            {
                x0 = tOriginalPosition.x + ptGlyph->x0 * fScale;
                y0 = y0 + fLineSpacing;
                x1 = tOriginalPosition.x + ptGlyph->x1 * fScale;
                y1 = y1 + fLineSpacing;

                tCursor.x = tOriginalPosition.x;
                tCursor.y += fLineSpacing;
            }

            if(x0 < tOriginalPosition.x)
                tOriginalPosition.x = x0;
            if(y0 < tOriginalPosition.y)
                tOriginalPosition.y = y0;

            s0 = ptGlyph->u0;
            t0 = ptGlyph->v0;
            s1 = ptGlyph->u1;
            t1 = ptGlyph->v1;

            if(x1 > tTextSize.x)
                tTextSize.x = x1;
            if(y1 > tTextSize.y)
                tTextSize.y = y1;

            tCursor.x += ptGlyph->fXAdvance * fScale;
        }
    }

    tTextSize = pl_sub_vec2(tTextSize, tOriginalPosition);
    const plVec2 tStartOffset = pl_add_vec2(tP, tOriginalPosition);
    plRect tResult = pl_calculate_rect(tStartOffset, tTextSize);
    if(!bNoTransform)
    {

        plVec2 tTopLeft = pl_rect_top_left(&tResult);                             
        plVec2 tTopRight = pl_rect_top_right(&tResult);
        plVec2 tBottomLeft = pl_rect_bottom_left(&tResult);
        plVec2 tBottomRight = pl_rect_bottom_right(&tResult);    

        tTopLeft = pl_add_vec2(tOriginalPosition2, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tTopLeft.x - tOriginalPosition2.x, tTopLeft.y - tOriginalPosition2.y, 1.0f}).xy);
        tTopRight = pl_add_vec2(tOriginalPosition2, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tTopRight.x - tOriginalPosition2.x, tTopRight.y - tOriginalPosition2.y, 1.0f}).xy);
        tBottomLeft = pl_add_vec2(tOriginalPosition2, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tBottomLeft.x - tOriginalPosition2.x, tBottomLeft.y - tOriginalPosition2.y, 1.0f}).xy);
        tBottomRight = pl_add_vec2(tOriginalPosition2, pl_mul_mat3_vec3(&tOptions.tTransform, (plVec3){tBottomRight.x - tOriginalPosition2.x, tBottomRight.y - tOriginalPosition2.y, 1.0f}).xy);
        
        tResult.tMin = tTopLeft;
        tResult.tMax = tTopLeft;

        if(tTopRight.x < tResult.tMin.x)    tResult.tMin.x = tTopRight.x;
        if(tTopRight.x > tResult.tMax.x)    tResult.tMax.x = tTopRight.x;
        if(tBottomLeft.x < tResult.tMin.x)  tResult.tMin.x = tBottomLeft.x;
        if(tBottomLeft.x > tResult.tMax.x)  tResult.tMax.x = tBottomLeft.x;
        if(tBottomRight.x < tResult.tMin.x) tResult.tMin.x = tBottomRight.x;
        if(tBottomRight.x > tResult.tMax.x) tResult.tMax.x = tBottomRight.x;

        if(tTopRight.y < tResult.tMin.y)    tResult.tMin.y = tTopRight.y;
        if(tTopRight.y > tResult.tMax.y)    tResult.tMax.y = tTopRight.y;
        if(tBottomLeft.y < tResult.tMin.y)  tResult.tMin.y = tBottomLeft.y;
        if(tBottomLeft.y > tResult.tMax.y)  tResult.tMax.y = tBottomLeft.y;
        if(tBottomRight.y < tResult.tMin.y) tResult.tMin.y = tBottomRight.y;
        if(tBottomRight.y > tResult.tMax.y) tResult.tMax.y = tBottomRight.y;
    }
    return tResult;
}

void
pl_draw_push_clip_rect_pt(plDrawList2D* ptDrawlist, const plRect* ptRect, bool bAccumulate)
{
    plRect tRect = *ptRect;
    if(bAccumulate && pl_sb_size(ptDrawlist->_sbtClipStack) > 0)
        tRect = pl_rect_clip_full(&tRect, &pl_sb_back(ptDrawlist->_sbtClipStack));
    pl_sb_push(ptDrawlist->_sbtClipStack, tRect);
}

void
pl_draw_push_clip_rect(plDrawList2D* ptDrawlist, plRect tRect, bool bAccumulate)
{
    if(bAccumulate && pl_sb_size(ptDrawlist->_sbtClipStack) > 0)
        tRect = pl_rect_clip_full(&tRect, &pl_sb_back(ptDrawlist->_sbtClipStack));
    pl_sb_push(ptDrawlist->_sbtClipStack, tRect);
}

void
pl_draw_pop_clip_rect(plDrawList2D* ptDrawlist)
{
    pl_sb_pop(ptDrawlist->_sbtClipStack);
}

const plRect*
pl_draw_get_clip_rect(plDrawList2D* ptDrawlist)
{
     if(pl_sb_size(ptDrawlist->_sbtClipStack) > 0)
        return &pl_sb_back(ptDrawlist->_sbtClipStack);
    return NULL;
}

plFontAtlas*
pl_draw_create_font_atlas(void)
{
    plFontAtlas* ptAtlas = PL_ALLOC(sizeof(plFontAtlas));
    memset(ptAtlas, 0, sizeof(plFontAtlas));
    return ptAtlas;
}

void
pl_draw_set_font_atlas(plFontAtlas* ptAtlas)
{
    gptDrawCtx->ptAtlas = ptAtlas;
}

plFontAtlas*
pl_draw_get_current_font_atlas(void)
{
    return gptDrawCtx->ptAtlas;
}

plFont*
pl_draw_get_first_font(plFontAtlas* ptAtlas)
{
    plFont* ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {
        if(ptFont->_ptNextFont)
            ptFont = ptFont->_ptNextFont;
        else
            break;
    }
    return ptFont;
}

bool
pl_draw_build_font_atlas(plCommandBuffer* ptCommandBuffer, plFontAtlas* ptAtlas)
{

    // Bake opaque coverage bands with transparent padding. Linear filtering
    // reconstructs the fringe; each width samples the center of its own row.
    const uint32_t uLineRectIndex = pl_sb_size(ptAtlas->_sbtCustomRects);
    plFontCustomRect tLineRect = {
        .uWidth = PL_DRAW_LINE_WIDTH_MAX + 2,
        .uHeight = PL_DRAW_LINE_ROW_COUNT,
        .pucBytes = malloc((PL_DRAW_LINE_WIDTH_MAX + 2) * PL_DRAW_LINE_ROW_COUNT)};
    memset(tLineRect.pucBytes, 0, tLineRect.uWidth * tLineRect.uHeight);
    for(uint32_t uWidth = 1; uWidth <= PL_DRAW_LINE_WIDTH_MAX; uWidth++)
        memset(tLineRect.pucBytes + uWidth * tLineRect.uWidth + (tLineRect.uWidth - uWidth) / 2, 255, uWidth);
    for(uint32_t uDetail = 0; uDetail < PL_DRAW_LINE_DETAIL_COUNT; uDetail++)
    {
        unsigned char* pucRow = tLineRect.pucBytes + (PL_DRAW_LINE_WIDTH_MAX + 1 + uDetail) * tLineRect.uWidth;
        uint32_t uX = 0;
        for(uint32_t uIndex = 0; uIndex < 4; uIndex++)
            pucRow[uX++] = (unsigned char)(uIndex * 255 / 4);
        for(uint32_t uIndex = 0; uIndex < 1 + uDetail; uIndex++)
            pucRow[uX++] = 255;
        for(int iIndex = 3; iIndex >= 0; iIndex--)
            pucRow[uX++] = (unsigned char)(iIndex * 255 / 4);
    }
    pl_sb_push(ptAtlas->_sbtCustomRects, tLineRect);
    ptAtlas->_fTotalArea += (float)(tLineRect.uWidth * tLineRect.uHeight);
    ptAtlas->_bLinesReady = false;

    uint32_t auCornerIndices[PL_DRAW_CORNER_RADIUS_MAX + 1][PL_DRAW_CORNER_RADIUS_MAX + 1] = {0};
    memset(ptAtlas->_aatCornerUv, 0, sizeof(ptAtlas->_aatCornerUv));
    for(uint32_t uRadius = 1; uRadius <= PL_DRAW_CORNER_RADIUS_MAX; uRadius++)
    {
        for(uint32_t uThickness = 0; uThickness <= uRadius; uThickness++)
        {
            auCornerIndices[uRadius][uThickness] = pl_sb_size(ptAtlas->_sbtCustomRects);
            plFontCustomRect tCorner = pl__bake_corner(uRadius, uThickness);
            pl_sb_push(ptAtlas->_sbtCustomRects, tCorner);
            ptAtlas->_fTotalArea += (float)(tCorner.uWidth * tCorner.uHeight);
        }
    }

    // create our white location
    plFontCustomRect ptWhiteRect = {
        .uWidth = 8u,
        .uHeight = 8u,
        .uX = 0u,
        .uY = 0u,
        .pucBytes = malloc(64)};
    memset(ptWhiteRect.pucBytes, 255, 64);
    pl_sb_push(ptAtlas->_sbtCustomRects, ptWhiteRect);
    ptAtlas->_ptWhiteRect = &pl_sb_back(ptAtlas->_sbtCustomRects);
    ptAtlas->_fTotalArea += 64;

    // calculate final texture area required
    const float fTotalAtlasAreaSqrt = (float)sqrt((float)ptAtlas->_fTotalArea) + 1.0f;
    ptAtlas->tAtlasSize.x = 512;
    ptAtlas->tAtlasSize.y = 0;
    if(fTotalAtlasAreaSqrt >= 4096 * 0.7f)
        ptAtlas->tAtlasSize.x = 4096;
    else if(fTotalAtlasAreaSqrt >= 2048 * 0.7f)
        ptAtlas->tAtlasSize.x = 2048;
    else if(fTotalAtlasAreaSqrt >= 1024 * 0.7f)
        ptAtlas->tAtlasSize.x = 1024;

    // begin packing
    stbtt_pack_context tSpc = {0};
    stbtt_PackBegin(&tSpc, NULL, (uint32_t)ptAtlas->tAtlasSize.x, 1024 * 32, 0, ptAtlas->_iGlyphPadding, NULL);

    // allocate SDF rects
    stbrp_rect* ptRects = PL_ALLOC(pl_sb_size(ptAtlas->_sbtCustomRects) * sizeof(stbrp_rect));
    memset(ptRects, 0, sizeof(stbrp_rect) * pl_sb_size(ptAtlas->_sbtCustomRects));

    // transfer our data to stb data
    for(uint32_t uIndex = 0; uIndex < pl_sb_size(ptAtlas->_sbtCustomRects); uIndex++)
    {
        ptRects[uIndex].w = (int)ptAtlas->_sbtCustomRects[uIndex].uWidth;
        ptRects[uIndex].h = (int)ptAtlas->_sbtCustomRects[uIndex].uHeight;
    }

    // pack bitmap fonts
    plFont* ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {
        const uint32_t uRangeCount = pl_sb_size(ptFont->_sbtRanges);
        for(uint32_t uRow = 0; uRow < uRangeCount; uRow++)
        {
            plFontRange* ptRange = &ptFont->_sbtRanges[uRow];
            if(!ptFont->_sbtConfigs[ptRange->_uConfigIndex].bSdf)
            {
                plFontPrepData* ptPrep = &ptFont->_sbtPreps[ptRange->_uConfigIndex];
                if(!ptPrep->bPrepped)
                {
                    stbtt_PackSetOversampling(&tSpc, ptFont->_sbtConfigs[ptRange->_uConfigIndex].uHOverSampling,
                        ptFont->_sbtConfigs[ptRange->_uConfigIndex].uVOverSampling);
                    stbrp_pack_rects((stbrp_context*)tSpc.pack_info, ptPrep->ptRects, ptPrep->uTotalCharCount);
                    for(uint32_t uK = 0; uK < ptPrep->uTotalCharCount; uK++)
                    {
                        if(ptPrep->ptRects[uK].was_packed)
                            ptAtlas->tAtlasSize.y = pl_max((float)ptAtlas->tAtlasSize.y, (float)(ptPrep->ptRects[uK].y + ptPrep->ptRects[uK].h));
                    }
                    ptPrep->bPrepped = true;
                }
            }
        }
        ptFont = ptFont->_ptNextFont;
    }

    // pack SDF fonts
    stbtt_PackSetOversampling(&tSpc, 1, 1);
    stbrp_pack_rects((stbrp_context*)tSpc.pack_info, ptRects, pl_sb_size(ptAtlas->_sbtCustomRects));

    const uint32_t uCustomRectCount = pl_sb_size(ptAtlas->_sbtCustomRects);
    for(uint32_t uIndex = 0; uIndex < uCustomRectCount; uIndex++)
    {
        if(ptRects[uIndex].was_packed)
            ptAtlas->tAtlasSize.y = pl_max((float)ptAtlas->tAtlasSize.y, (float)(ptRects[uIndex].y + ptRects[uIndex].h));
    }

    // grow cpu side buffers if needed
    if(ptAtlas->_szPixelDataSize < ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y)
    {
        if(ptAtlas->_pucPixelsAsAlpha8)
        {
            PL_FREE(ptAtlas->_pucPixelsAsAlpha8);
        }
        if(ptAtlas->pucPixelsAsRGBA32)
        {
            PL_FREE(ptAtlas->pucPixelsAsRGBA32);
        }

        ptAtlas->_pucPixelsAsAlpha8 = PL_ALLOC((uint32_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y));
        ptAtlas->pucPixelsAsRGBA32 = PL_ALLOC((uint32_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y * 4));

        memset(ptAtlas->_pucPixelsAsAlpha8, 0, (uint32_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y));
        memset(ptAtlas->pucPixelsAsRGBA32, 0, (uint32_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y * 4));
    }
    tSpc.pixels = ptAtlas->_pucPixelsAsAlpha8;
    ptAtlas->_szPixelDataSize = (size_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y);

    // rasterize bitmap fonts
    ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {
        const uint32_t uConfigCount = pl_sb_size(ptFont->_sbtConfigs);
        for(uint32_t uRow = 0; uRow < uConfigCount; uRow++)
        {
            plFontPrepData* ptPrep = &ptFont->_sbtPreps[uRow];
            if(!ptFont->_sbtConfigs[uRow].bSdf)
                stbtt_PackFontRangesRenderIntoRects(&tSpc, &ptPrep->tFontInfo, ptPrep->ptRanges,
                    pl_sb_size(ptFont->_sbtConfigs[uRow]._sbtRanges), ptPrep->ptRects);
        }
        ptFont = ptFont->_ptNextFont;
    }

    // update SDF/custom data
    for(uint32_t uIndex = 0; uIndex < uCustomRectCount; uIndex++)
    {
        ptAtlas->_sbtCustomRects[uIndex].uX = (uint32_t)ptRects[uIndex].x;
        ptAtlas->_sbtCustomRects[uIndex].uY = (uint32_t)ptRects[uIndex].y;
    }

    ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {
        uint32_t uCharDataOffset = 0;
        const uint32_t uConfigCount = pl_sb_size(ptFont->_sbtConfigs);
        for(uint32_t uRow = 0; uRow < uConfigCount; uRow++)
        {
            plFontConfig* ptConfig = &ptFont->_sbtConfigs[uRow];
            if(ptConfig->bSdf)
            {
                for(uint32_t uIndex = 0u; uIndex < pl_sb_size(ptConfig->_sbtCharData); uIndex++)
                {
                    ptConfig->_sbtCharData[uIndex].x0 = (uint16_t)ptRects[uCharDataOffset + uIndex].x;
                    ptConfig->_sbtCharData[uIndex].y0 = (uint16_t)ptRects[uCharDataOffset + uIndex].y;
                    ptConfig->_sbtCharData[uIndex].x1 = (uint16_t)(ptRects[uCharDataOffset + uIndex].x + ptAtlas->_sbtCustomRects[ptConfig->_uSdfRectOffset + uCharDataOffset + uIndex].uWidth);
                    ptConfig->_sbtCharData[uIndex].y1 = (uint16_t)(ptRects[uCharDataOffset + uIndex].y + ptAtlas->_sbtCustomRects[ptConfig->_uSdfRectOffset + uCharDataOffset + uIndex].uHeight);
                }
                uCharDataOffset += pl_sb_size(ptConfig->_sbtCharData);
            }
        }
        ptFont = ptFont->_ptNextFont;
    }

    // end packing
    stbtt_PackEnd(&tSpc);

    // rasterize SDF/custom rects
    for(uint32_t uRadius = 0; uRadius < uCustomRectCount; uRadius++)
    {
        plFontCustomRect* ptCustomRect = &ptAtlas->_sbtCustomRects[uRadius];
        for(uint32_t uIndex = 0; uIndex < ptCustomRect->uHeight; uIndex++)
        {
            for(uint32_t uRow = 0; uRow < ptCustomRect->uWidth; uRow++)
                ptAtlas->_pucPixelsAsAlpha8[(ptCustomRect->uY + uIndex) * (uint32_t)ptAtlas->tAtlasSize.x + (ptCustomRect->uX + uRow)] = ptCustomRect->pucBytes[uIndex * ptCustomRect->uWidth + uRow];
        }
        stbtt_FreeSDF(ptCustomRect->pucBytes, NULL);
        ptCustomRect->pucBytes = NULL;
    }

    // Store UVs only after packing, using indices instead of pointers across
    // stretchy-buffer growth. Include one transparent texel on either side.
    const plFontCustomRect* ptLines = &ptAtlas->_sbtCustomRects[uLineRectIndex];
    for(uint32_t uWidth = 1; uWidth <= PL_DRAW_LINE_WIDTH_MAX; uWidth++)
    {
        const uint32_t uLeft = (ptLines->uWidth - uWidth) / 2;
        const float fV = ((float)(ptLines->uY + uWidth) + 0.5f) / ptAtlas->tAtlasSize.y;
        ptAtlas->_atLineUv[uWidth] = (plVec4){
            ((float)(ptLines->uX + uLeft) - 0.5f) / ptAtlas->tAtlasSize.x,
            ((float)(ptLines->uX + uLeft + uWidth) + 0.5f) / ptAtlas->tAtlasSize.x,
            fV,
            1.0f / (float)uWidth};
    }
    for(uint32_t uDetail = 0; uDetail < PL_DRAW_LINE_DETAIL_COUNT; uDetail++)
    {
        const uint32_t uRow = PL_DRAW_LINE_WIDTH_MAX + 1 + uDetail;
        ptAtlas->_atLineUv[uRow] = (plVec4){
            ((float)ptLines->uX + 0.5f) / ptAtlas->tAtlasSize.x,
            ((float)(ptLines->uX + 8 + 1 + uDetail) - 0.5f) / ptAtlas->tAtlasSize.x,
            ((float)(ptLines->uY + uRow) + 0.5f) / ptAtlas->tAtlasSize.y,
            1.0f / (1.0f + (float)uDetail * 0.25f)};
    }
    ptAtlas->_bLinesReady = ptRects[uLineRectIndex].was_packed != 0;

    for(uint32_t uRadius = 1; uRadius <= PL_DRAW_CORNER_RADIUS_MAX; uRadius++)
        for(uint32_t uThickness = 0; uThickness <= uRadius; uThickness++)
        {
            uint32_t uIndex = auCornerIndices[uRadius][uThickness];
            const plFontCustomRect* ptCorner = &ptAtlas->_sbtCustomRects[uIndex];
            if(ptRects[uIndex].was_packed)
            {
                ptAtlas->_aatCornerUv[uRadius][uThickness] = (plVec4){
                    (float)ptCorner->uX / ptAtlas->tAtlasSize.x,
                    (float)ptCorner->uY / ptAtlas->tAtlasSize.y,
                    (float)(ptCorner->uX + ptCorner->uWidth) / ptAtlas->tAtlasSize.x,
                    (float)(ptCorner->uY + ptCorner->uHeight) / ptAtlas->tAtlasSize.y};
            }
        }

    // update white point uvs
    ptAtlas->_tWhiteUv.x = (float)(ptAtlas->_ptWhiteRect->uX + ptAtlas->_ptWhiteRect->uWidth / 2) / (float)ptAtlas->tAtlasSize.x;
    ptAtlas->_tWhiteUv.y = (float)(ptAtlas->_ptWhiteRect->uY + ptAtlas->_ptWhiteRect->uHeight / 2) / (float)ptAtlas->tAtlasSize.y;

    // add glyphs
    ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {

        uint32_t uConfigIndex = 0;
        uint32_t uCharIndex = 0;
        float fPixelHeight = 0.0f;

        const uint32_t uRangeCount = pl_sb_size(ptFont->_sbtRanges);
        for(uint32_t uIndex = 0; uIndex < uRangeCount; uIndex++)
        {
            plFontRange* ptRange = &ptFont->_sbtRanges[uIndex];
            if(uConfigIndex != ptRange->_uConfigIndex)
            {
                uCharIndex = 0;
                uConfigIndex = ptRange->_uConfigIndex;
            }
            if(ptFont->_sbtConfigs[ptRange->_uConfigIndex].bSdf)
                fPixelHeight = 0.5f * 1.0f / (float)ptAtlas->tAtlasSize.y; // is this correct?
            else
                fPixelHeight = 0.0f;

            for(uint32_t uRow = 0; uRow < ptRange->uCharCount; uRow++)
            {

                const int iCodePoint = ptRange->iFirstCodePoint + uRow;
                stbtt_aligned_quad tQuad;
                float fUnusedX = 0.0f;
                float fUnusedY = 0.0f;
                stbtt_GetPackedQuad((stbtt_packedchar*)ptFont->_sbtConfigs[ptRange->_uConfigIndex]._sbtCharData,
                    (int)ptAtlas->tAtlasSize.x, (int)ptAtlas->tAtlasSize.y, uCharIndex, &fUnusedX, &fUnusedY, &tQuad, 0);

                int iUnusedAdvanced = 0;
                int iLeftSideBearing = 0;
                stbtt_GetCodepointHMetrics(&ptFont->_sbtPreps[ptRange->_uConfigIndex].tFontInfo, iCodePoint,
                    &iUnusedAdvanced, &iLeftSideBearing);

                plFontGlyph tGlyph = {
                    .x0 = tQuad.x0,
                    .y0 = tQuad.y0 + ptFont->_sbtPreps[ptRange->_uConfigIndex].fAscent,
                    .x1 = tQuad.x1,
                    .y1 = tQuad.y1 + ptFont->_sbtPreps[ptRange->_uConfigIndex].fAscent,
                    .u0 = tQuad.s0,
                    .v0 = tQuad.t0 + fPixelHeight,
                    .u1 = tQuad.s1,
                    .v1 = tQuad.t1 - fPixelHeight,
                    .fXAdvance = ptFont->_sbtConfigs[ptRange->_uConfigIndex]._sbtCharData[uCharIndex].xAdv,
                    .fLeftBearing = (float)iLeftSideBearing * ptFont->_sbtPreps[ptRange->_uConfigIndex].fScale,
                    .iSDF = (int)ptFont->_sbtConfigs[ptRange->_uConfigIndex].bSdf};
                pl_sb_push(ptFont->_sbtGlyphs, tGlyph);
                ptFont->_auCodePoints[iCodePoint] = pl_sb_size(ptFont->_sbtGlyphs) - 1;
                uCharIndex++;
            }
        }

        for(uint32_t uIndex = 0; uIndex < pl_sb_size(ptFont->_sbtPreps); uIndex++)
        {
            PL_FREE(ptFont->_sbtPreps[uIndex].ptRanges);
            PL_FREE(ptFont->_sbtPreps[uIndex].ptRects);
            PL_FREE(ptFont->_sbtPreps[uIndex].tFontInfo.data);
            ptFont->_sbtPreps[uIndex].tFontInfo.data = NULL;
        }
        pl_sb_free(ptFont->_sbtPreps);

        for(uint32_t uIndex = 0; uIndex < pl_sb_size(ptFont->_sbtConfigs); uIndex++)
        {
            pl_sb_free(ptFont->_sbtConfigs[uIndex]._sbtCharData);
        }
        ptFont = ptFont->_ptNextFont;
    }

    // convert to 4 color channels
    const uint32_t uPixelCount = (uint32_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y);
    for(uint32_t uIndex = 0; uIndex < uPixelCount; uIndex++)
    {
        ptAtlas->pucPixelsAsRGBA32[uIndex * 4] = 255;
        ptAtlas->pucPixelsAsRGBA32[uIndex * 4 + 1] = 255;
        ptAtlas->pucPixelsAsRGBA32[uIndex * 4 + 2] = 255;
        ptAtlas->pucPixelsAsRGBA32[uIndex * 4 + 3] = ptAtlas->_pucPixelsAsAlpha8[uIndex];
    }

    PL_FREE(ptRects);

    // create texture
    const plTextureDesc tFontTextureDesc = {
        .tDimensions = {ptAtlas->tAtlasSize.x, ptAtlas->tAtlasSize.y, 1},
        .eFormat = PL_FORMAT_R8G8B8A8_UNORM,
        .uLayers = 1,
        .uMips = 1,
        .eType = PL_TEXTURE_TYPE_2D,
        .eUsage = PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "2D Drawing Font Atlas"};

    plDevice* ptDevice = gptDrawCtx->ptDevice;

    plTexture* ptTexture = NULL;
    plTextureHandle tTexture = gptGfx->create_texture(ptDevice, &tFontTextureDesc, &ptTexture);
    uint64_t ulData = (uint64_t)tTexture.uData;
    ptAtlas->ptUserData = (void*)ulData;

    const plDeviceMemoryAllocation tAllocation = gptGfx->allocate_memory(ptDevice,
        ptTexture->tMemoryRequirements.ulSize,
        PL_MEMORY_FLAGS_DEVICE_LOCAL,
        ptTexture->tMemoryRequirements.uMemoryTypeBits,
        "font texture memory");

    gptGfx->bind_texture_to_memory(ptDevice, tTexture, &tAllocation);

    const plBufferDesc tBufferDesc = {
        .eUsage = PL_BUFFER_USAGE_TRANSFER,
        .szByteSize = (size_t)(ptAtlas->tAtlasSize.x * ptAtlas->tAtlasSize.y * 4),
        .pcDebugName = "font staging buffer"};
    plBufferHandle tStagingBuffer = pl__create_staging_buffer(&tBufferDesc, "font staging buffer", 0);
    plBuffer* ptStagingBuffer = gptGfx->get_buffer(ptDevice, tStagingBuffer);
    memcpy(ptStagingBuffer->tMemoryAllocation.pHostMapped, ptAtlas->pucPixelsAsRGBA32, tBufferDesc.szByteSize);

    // begin recording
    gptGfx->begin_command_recording(ptCommandBuffer);

    const plBufferImageCopy tBufferImageCopy = {
        .uImageWidth = (uint32_t)ptAtlas->tAtlasSize.x,
        .uImageHeight = (uint32_t)ptAtlas->tAtlasSize.y,
        .uImageDepth = 1,
        .uLayerCount = 1};

    // begin blit pass, copy texture, end pass
    gptGfx->begin_compute_pass(ptCommandBuffer, NULL);
    gptGfx->copy_buffer_to_texture(ptCommandBuffer, tStagingBuffer, tTexture, 1, &tBufferImageCopy);
    gptGfx->end_compute_pass(ptCommandBuffer);

    // finish recording
    gptGfx->end_command_recording(ptCommandBuffer);

    // submit command buffer
    gptGfx->submit_command_buffer(ptCommandBuffer, NULL);
    gptGfx->wait_on_command_buffer(ptCommandBuffer);

    ptAtlas->tTexture = pl_draw_create_bind_group_for_texture(tTexture).uData;

    gptGfx->destroy_buffer(ptDevice, tStagingBuffer);
    return true;
}

void
pl_draw_cleanup_font_atlas(plFontAtlas* ptAtlas)
{
    if(ptAtlas == NULL)
        ptAtlas = gptDrawCtx->ptAtlas;

    uint64_t ulData = (uint64_t)ptAtlas->ptUserData;
    plTextureHandle tTexture = {.uData = (uint32_t)ulData};
    gptGfx->destroy_texture(gptDrawCtx->ptDevice, tTexture);

    plFont* ptFont = ptAtlas->_ptFontListHead;
    while(ptFont)
    {

        PL_FREE(ptFont->_auCodePoints);
        pl_sb_free(ptFont->_sbtGlyphs);
        pl_sb_free(ptFont->_sbtRanges);
        const uint32_t uConfigCount = pl_sb_size(ptFont->_sbtConfigs);
        for(uint32_t j = 0; j < uConfigCount; j++)
        {
            pl_sb_free(ptFont->_sbtConfigs[j]._sbtRanges);
        }
        pl_sb_free(ptFont->_sbtConfigs);
        plFont* ptOldFont = ptFont;
        ptFont = ptFont->_ptNextFont;
        PL_FREE(ptOldFont);
    }

    const uint32_t uRectCount = pl_sb_size(ptAtlas->_sbtCustomRects);
    for(uint32_t i = 0; i < uRectCount; i++)
    {
        PL_FREE(ptAtlas->_sbtCustomRects[i].pucBytes);
    }
    pl_sb_free(ptAtlas->_sbtCustomRects);
    PL_FREE(ptAtlas->_pucPixelsAsAlpha8);
    PL_FREE(ptAtlas->pucPixelsAsRGBA32);
    PL_FREE(ptAtlas);
}

void
pl_draw_new_frame(void)
{
    static double* pd2dPipelineCount = NULL;
    static double* pd3dPipelineCount = NULL;

    if(!pd2dPipelineCount)
        pd2dPipelineCount = gptStats->get_counter("Draw 2D Pipelines");

    if(!pd3dPipelineCount)
        pd3dPipelineCount = gptStats->get_counter("Draw 3D Pipelines");

    *pd2dPipelineCount = pl_sb_size(gptDrawCtx->sbt2dPipelineEntries);
    *pd3dPipelineCount = pl_sb_size(gptDrawCtx->sbt3dPipelineEntries);

    // reset 3d drawlists
    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount3D; i++)
    {
        plDrawList3D* ptDrawlist = gptDrawCtx->aptDrawlists3D[i];

        if(!(ptDrawlist->tFlags & PL_DRAW_LIST_3D_FLAG_PERSISTENT))
            pl_draw_clear_3d_drawlist(ptDrawlist);
    }

    // reset 2d drawlists
    for(uint32_t i = 0; i < gptDrawCtx->uDrawlistCount2D; i++)
    {
        plDrawList2D* ptDrawlist = gptDrawCtx->aptDrawlists2D[i];

        ptDrawlist->uIndexBufferByteSize = 0;

        pl_sb_reset(ptDrawlist->sbtDrawCommands);
        pl_sb_reset(ptDrawlist->sbtVertexBuffer);
        pl_sb_reset(ptDrawlist->sbuIndexBuffer);
        for(uint32_t j = 0; j < pl_sb_size(ptDrawlist->_sbtLayersCreated); j++)
        {
            pl_sb_reset(ptDrawlist->_sbtLayersCreated[j]->sbtCommandBuffer);
            pl_sb_reset(ptDrawlist->_sbtLayersCreated[j]->sbuIndexBuffer);   
            pl_sb_reset(ptDrawlist->_sbtLayersCreated[j]->sbtPath);  
            pl_sb_reset(ptDrawlist->_sbtLayersCreated[j]->sbtUserPath);
            ptDrawlist->_sbtLayersCreated[j]->uVertexCount = 0u;
        }
        pl_sb_reset(ptDrawlist->_sbtSubmittedLayers); 
    }

    gptDrawCtx->tCurrentDynamicDataBlock = gptGfx->allocate_dynamic_data_block(gptDrawCtx->ptDevice);

    // reset buffer offsets
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptDrawCtx->atBufferInfo[i].uVertexBufferOffset = 0;
        gptDrawCtx->at3DBufferInfo[i].uVertexBufferOffset = 0;
        gptDrawCtx->atLineBufferInfo[i].uVertexBufferOffset = 0;
        gptDrawCtx->auIndexBufferOffset[i] = 0;
    }
}

static inline void
pl__add_3d_triangles(
        plDrawList3D* ptDrawlist, uint32_t uVertexCount, const plVec3* atPoints,
        uint32_t uTriangleCount, const uint32_t* auIndices, uint32_t uColor)
{

    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtSolidVertexBuffer);
    const uint32_t uIndexStart = pl_sb_size(ptDrawlist->sbtSolidIndexBuffer);

    pl_sb_resize(ptDrawlist->sbtSolidVertexBuffer, pl_sb_size(ptDrawlist->sbtSolidVertexBuffer) + uVertexCount);
    pl_sb_resize(ptDrawlist->sbtSolidIndexBuffer, pl_sb_size(ptDrawlist->sbtSolidIndexBuffer) + 3 * uTriangleCount);

    for(uint32_t i = 0; i < uVertexCount; i++)
    {
        ptDrawlist->sbtSolidVertexBuffer[uVertexStart + i] = ((plDrawVertex3DSolid){ {atPoints[i].x, atPoints[i].y, atPoints[i].z}, uColor});
    }

    for(uint32_t i = 0; i < uTriangleCount; i++)
    {
        ptDrawlist->sbtSolidIndexBuffer[uIndexStart + i * 3]     = uVertexStart + auIndices[i * 3];
        ptDrawlist->sbtSolidIndexBuffer[uIndexStart + i * 3 + 1] = uVertexStart + auIndices[i * 3 + 1];
        ptDrawlist->sbtSolidIndexBuffer[uIndexStart + i * 3 + 2] = uVertexStart + auIndices[i * 3 + 2];
    }
}

void
pl_draw_add_3d_triangle_filled(plDrawList3D* ptDrawlist, plVec3 tP0, plVec3 tP1, plVec3 tP2, plDrawSolidOptions tOptions)
{

    pl_sb_reserve(ptDrawlist->sbtSolidVertexBuffer, pl_sb_size(ptDrawlist->sbtSolidVertexBuffer) + 3);
    pl_sb_reserve(ptDrawlist->sbtSolidIndexBuffer, pl_sb_size(ptDrawlist->sbtSolidIndexBuffer) + 3);

    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtSolidVertexBuffer);

    pl_sb_push(ptDrawlist->sbtSolidVertexBuffer, ((plDrawVertex3DSolid){ {tP0.x, tP0.y, tP0.z}, tOptions.uColor}));
    pl_sb_push(ptDrawlist->sbtSolidVertexBuffer, ((plDrawVertex3DSolid){ {tP1.x, tP1.y, tP1.z}, tOptions.uColor}));
    pl_sb_push(ptDrawlist->sbtSolidVertexBuffer, ((plDrawVertex3DSolid){ {tP2.x, tP2.y, tP2.z}, tOptions.uColor}));

    pl_sb_push(ptDrawlist->sbtSolidIndexBuffer, uVertexStart + 0);
    pl_sb_push(ptDrawlist->sbtSolidIndexBuffer, uVertexStart + 1);
    pl_sb_push(ptDrawlist->sbtSolidIndexBuffer, uVertexStart + 2);
}

void
pl_draw_add_3d_sphere_filled(plDrawList3D* ptDrawlist, plSphere tDesc, uint32_t uLatBands, uint32_t uLongBands, plDrawSolidOptions tOptions)
{
    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtSolidVertexBuffer);
    const uint32_t uIndexStart = pl_sb_size(ptDrawlist->sbtSolidIndexBuffer);

    if(uLatBands == 0)
        uLatBands = 16;
    if(uLongBands == 0)
        uLongBands = 16;

    pl_sb_resize(ptDrawlist->sbtSolidVertexBuffer, pl_sb_size(ptDrawlist->sbtSolidVertexBuffer) + (uLatBands + 1) * (uLongBands + 1));
    pl_sb_resize(ptDrawlist->sbtSolidIndexBuffer, pl_sb_size(ptDrawlist->sbtSolidIndexBuffer) + uLatBands * uLongBands * 6);

    uint32_t uCurrentPoint = 0;

    for(uint32_t uLatNumber = 0; uLatNumber <= uLatBands; uLatNumber++)
    {
        const float fTheta = (float)uLatNumber * PL_PI / (float)uLatBands;
        const float fSinTheta = sinf(fTheta);
        const float fCosTheta = cosf(fTheta);
        for(uint32_t uLongNumber = 0; uLongNumber <= uLongBands; uLongNumber++)
        {
            const float fPhi = (float)uLongNumber * 2 * PL_PI / (float)uLongBands;
            const float fSinPhi = sinf(fPhi);
            const float fCosPhi = cosf(fPhi);

            ptDrawlist->sbtSolidVertexBuffer[uVertexStart + uCurrentPoint] = (plDrawVertex3DSolid){ 
                {
                    fCosPhi * fSinTheta * tDesc.fRadius + tDesc.tCenter.x,
                    fCosTheta * tDesc.fRadius + tDesc.tCenter.y,
                    fSinPhi * fSinTheta * tDesc.fRadius + tDesc.tCenter.z}, 
                tOptions.uColor};
            uCurrentPoint++;
        }
    }

    uCurrentPoint = 0;
    for(uint32_t uLatNumber = 0; uLatNumber < uLatBands; uLatNumber++)
    {

        for(uint32_t uLongNumber = 0; uLongNumber < uLongBands; uLongNumber++)
        {
			const uint32_t uFirst = (uLatNumber * (uLongBands + 1)) + uLongNumber;
			const uint32_t uSecond = uFirst + uLongBands + 1;

            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 0] = uVertexStart + uFirst;
            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 1] = uVertexStart + uSecond;
            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 2] = uVertexStart + uFirst + 1;

            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 3] = uVertexStart + uSecond;
            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 4] = uVertexStart + uSecond + 1;
            ptDrawlist->sbtSolidIndexBuffer[uIndexStart + uCurrentPoint + 5] = uVertexStart + uFirst + 1;

            uCurrentPoint += 6;
        }
    }
}

void
pl_draw_add_3d_circle_xz_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fRadius, uint32_t uSegments, plDrawSolidOptions tOptions)
{
    if(uSegments == 0){ uSegments = 12; }
    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * (uSegments + 2));
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * (uSegments * 3 + 3));
    atPoints[0] = tCenter;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i + 1] = (plVec3){tCenter.x + fRadius * sinf(fTheta + PL_PI_2), tCenter.y, tCenter.z + fRadius * sinf(fTheta)};
        fTheta += fIncrement;
    }
    atPoints[uSegments + 1] = atPoints[1];

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 3] = 0;
        auIndices[i * 3 + 1] = i + 1;
        auIndices[i * 3 + 2] = i;
    }
    auIndices[uSegments * 3] = 0;
    auIndices[uSegments * 3 + 1] = 1;
    auIndices[uSegments * 3 + 2] = uSegments;

    pl__add_3d_triangles(ptDrawlist, uSegments + 2, atPoints, uSegments + 1, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_centered_box_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fWidth, float fHeight, float fDepth, plDrawSolidOptions tOptions)
{

    const float fHalfWidth = fWidth / 2.0f;
    const float fHalfHeight = fHeight / 2.0f;
    const float fHalfDepth = fDepth / 2.0f;

    const plVec3 tWidthVec  = {fHalfWidth, 0.0f, 0.0f};
    const plVec3 tHeightVec = {0.0f, fHalfHeight, 0.0f};
    const plVec3 tDepthVec  = {0.0f, 0.0f, fHalfDepth};

    const plVec3 atVerticies[8] = {
        {  tCenter.x - fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z + fHalfDepth}
    };

    const uint32_t auIndices[] = {
        0, 3, 2,
        0, 2, 1,
        3, 7, 2,
        7, 6, 2,
        7, 4, 6,
        4, 5, 6,
        4, 0, 5,
        0, 1, 5,
        4, 7, 3,
        0, 4, 3,
        5, 1, 2,
        5, 2, 6
    };

    pl__add_3d_triangles(ptDrawlist, 8, atVerticies, 12, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_plane_xz_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fWidth, float fHeight, plDrawSolidOptions tOptions)
{

    const float fHalfWidth = fWidth / 2.0f;
    const float fHalfHeight = fHeight / 2.0f;

    const plVec3 tWidthVec  = {fHalfWidth, 0.0f, 0.0f};
    const plVec3 tHeightVec = {0.0f, fHalfHeight, 0.0f};

    const plVec3 atVerticies[] = {
        {  tCenter.x - fHalfWidth,  tCenter.y, tCenter.z - fHalfHeight},
        {  tCenter.x - fHalfWidth,  tCenter.y, tCenter.z + fHalfHeight},
        {  tCenter.x + fHalfWidth,  tCenter.y, tCenter.z + fHalfHeight},
        {  tCenter.x + fHalfWidth,  tCenter.y, tCenter.z - fHalfHeight}
    };

    const uint32_t auIndices[] = {
        0, 1, 2,
        0, 2, 3
    };

    pl__add_3d_triangles(ptDrawlist, 4, atVerticies, 2, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_plane_xy_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fWidth, float fHeight, plDrawSolidOptions tOptions)
{

    const float fHalfWidth = fWidth / 2.0f;
    const float fHalfHeight = fHeight / 2.0f;

    const plVec3 tWidthVec  = {fHalfWidth, 0.0f, 0.0f};
    const plVec3 tHeightVec = {0.0f, fHalfHeight, 0.0f};

    const plVec3 atVerticies[] = {
        {  tCenter.x - fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z},
        {  tCenter.x - fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z},
        {  tCenter.x + fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z},
        {  tCenter.x + fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z}
    };

    const uint32_t auIndices[] = {
        0, 1, 2,
        0, 2, 3
    };

    pl__add_3d_triangles(ptDrawlist, 4, atVerticies, 2, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_plane_yz_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fWidth, float fHeight, plDrawSolidOptions tOptions)
{
    const float fHalfWidth = fWidth / 2.0f;
    const float fHalfHeight = fHeight / 2.0f;
    const plVec3 atVerticies[] = {
        {  tCenter.x, tCenter.y - fHalfHeight,  tCenter.z - fHalfWidth},
        {  tCenter.x, tCenter.y - fHalfHeight,  tCenter.z + fHalfWidth},
        {  tCenter.x, tCenter.y + fHalfHeight,  tCenter.z + fHalfWidth},
        {  tCenter.x, tCenter.y + fHalfHeight,  tCenter.z - fHalfWidth}
    };

    const uint32_t auIndices[] = {
        0, 1, 2,
        0, 2, 3
    };

    pl__add_3d_triangles(ptDrawlist, 4, atVerticies, 2, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_band_xz_filled(plDrawList3D* ptDrawlist, plVec3 tCenter, float fInnerRadius, float fOuterRadius, uint32_t uSegments, plDrawSolidOptions tOptions)
{
    if(uSegments == 0)
        uSegments = 12;

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uSegments * 2);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uSegments * 2 * 3);
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){
            tCenter.x + fOuterRadius * sinf(fTheta + PL_PI_2),
            tCenter.y, tCenter.z + fOuterRadius * sinf(fTheta)
        };
        atPoints[i + uSegments] = (plVec3){
            tCenter.x + fInnerRadius * sinf(fTheta + PL_PI_2),
            tCenter.y, tCenter.z + fInnerRadius * sinf(fTheta)
        };
        fTheta += fIncrement;
    }

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 6] = i;
        auIndices[i * 6 + 1] = i + uSegments;
        auIndices[i * 6 + 2] = i + uSegments + 1;

        auIndices[i * 6 + 3] = i;
        auIndices[i * 6 + 4] = i + uSegments + 1;
        auIndices[i * 6 + 5] = i + 1;
    }
    auIndices[(uSegments - 1) * 6 + 2] = uSegments;
    auIndices[(uSegments - 1) * 6 + 4] = uSegments;
    auIndices[(uSegments - 1) * 6 + 5] = 0;

    pl__add_3d_triangles(ptDrawlist, uSegments * 2, atPoints, uSegments * 2, auIndices, tOptions.uColor);

    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_band_xy_filled(
    plDrawList3D* ptDrawlist, plVec3 tCenter, float fInnerRadius,
    float fOuterRadius, uint32_t uSegments, plDrawSolidOptions tOptions)
{
    if(uSegments == 0)
        uSegments = 12;

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uSegments * 2);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uSegments * 2 * 3);
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tCenter.x + fOuterRadius * sinf(fTheta + PL_PI_2), tCenter.y + fOuterRadius * sinf(fTheta), tCenter.z};
        atPoints[i + uSegments] = (plVec3){tCenter.x + fInnerRadius * sinf(fTheta + PL_PI_2), tCenter.y + fInnerRadius * sinf(fTheta), tCenter.z};
        fTheta += fIncrement;
    }

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 6] = i;
        auIndices[i * 6 + 1] = i + uSegments;
        auIndices[i * 6 + 2] = i + uSegments + 1;

        auIndices[i * 6 + 3] = i;
        auIndices[i * 6 + 4] = i + uSegments + 1;
        auIndices[i * 6 + 5] = i + 1;
    }
    auIndices[(uSegments - 1) * 6 + 2] = uSegments;
    auIndices[(uSegments - 1) * 6 + 4] = uSegments;
    auIndices[(uSegments - 1) * 6 + 5] = 0;

    pl__add_3d_triangles(ptDrawlist, uSegments * 2, atPoints, uSegments * 2, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_band_yz_filled(
    plDrawList3D* ptDrawlist, plVec3 tCenter, float fInnerRadius,
    float fOuterRadius, uint32_t uSegments, plDrawSolidOptions tOptions)
{
    if(uSegments == 0)
        uSegments = 12;

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uSegments * 2);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uSegments * 2 * 3);
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){
            tCenter.x, tCenter.y + fOuterRadius * sinf(fTheta + PL_PI_2),
            tCenter.z + fOuterRadius * sinf(fTheta)
        };
        atPoints[i + uSegments] = (plVec3){
            tCenter.x, tCenter.y + fInnerRadius * sinf(fTheta + PL_PI_2),
            tCenter.z + fInnerRadius * sinf(fTheta)
        };
        fTheta += fIncrement;
    }

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 6] = i;
        auIndices[i * 6 + 1] = i + uSegments;
        auIndices[i * 6 + 2] = i + uSegments + 1;

        auIndices[i * 6 + 3] = i;
        auIndices[i * 6 + 4] = i + uSegments + 1;
        auIndices[i * 6 + 5] = i + 1;
    }
    auIndices[(uSegments - 1) * 6 + 2] = uSegments;
    auIndices[(uSegments - 1) * 6 + 4] = uSegments;
    auIndices[(uSegments - 1) * 6 + 5] = 0;

    pl__add_3d_triangles(ptDrawlist, uSegments * 2, atPoints, uSegments * 2, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_cylinder_filled(plDrawList3D* ptDrawlist, plCylinder tDesc, uint32_t uSegments, plDrawSolidOptions tOptions)
{

    if(uSegments == 0)
        uSegments = 12;

    plVec3 tDirection = pl_sub_vec3(tDesc.tTipPos, tDesc.tBasePos);
    const float fDistance = pl_length_vec3(tDirection);
    tDirection = pl_norm_vec3(tDirection);
    const float fAngleBetweenVecs = acosf(pl_dot_vec3(tDirection, (plVec3){0.0f, 1.0f, 0.0f}));
    const plVec3 tRotAxis = pl_cross_vec3((plVec3){0.0f, 1.0f, 0.0f}, tDirection);
    const plMat4 tRot = pl_mat4_rotate_vec3(fAngleBetweenVecs, tRotAxis);
    
    const uint32_t uPointCount = uSegments * 2 + 2;
    const uint32_t uIndexCount = (uSegments * 2 * 3) + (2 * 3 * uSegments);
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uPointCount);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uIndexCount);

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tDesc.fRadius * sinf(fTheta + PL_PI_2), 0.0f, tDesc.fRadius * sinf(fTheta)};
        atPoints[i + uSegments] = (plVec3){atPoints[i].x, atPoints[i].y + fDistance, atPoints[i].z};
        atPoints[i] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i]}).xyz;
        atPoints[i + uSegments] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i + uSegments]}).xyz;
        atPoints[i] = pl_add_vec3(atPoints[i], tDesc.tBasePos);
        atPoints[i + uSegments] = pl_add_vec3(atPoints[i + uSegments], tDesc.tBasePos);
        fTheta += fIncrement;
    }
    atPoints[uPointCount - 2] = tDesc.tBasePos;
    atPoints[uPointCount - 1] = tDesc.tTipPos;

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 6] = i;
        auIndices[i * 6 + 1] = i + uSegments;
        auIndices[i * 6 + 2] = i + uSegments + 1;

        auIndices[i * 6 + 3] = i;
        auIndices[i * 6 + 4] = i + uSegments + 1;
        auIndices[i * 6 + 5] = i + 1;
        uCurrentIndex += 6;
    }
    auIndices[(uSegments - 1) * 6 + 2] = uSegments;
    auIndices[(uSegments - 1) * 6 + 4] = uSegments;
    auIndices[(uSegments - 1) * 6 + 5] = 0;

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[uCurrentIndex + i * 6] = uPointCount - 2;
        auIndices[uCurrentIndex + i * 6 + 1] = i + 1;
        auIndices[uCurrentIndex + i * 6 + 2] = i;

        auIndices[uCurrentIndex + i * 6 + 3] = uPointCount - 1;
        auIndices[uCurrentIndex + i * 6 + 4] = i + 1 + uSegments;
        auIndices[uCurrentIndex + i * 6 + 5] = i + uSegments;
    }
    auIndices[uCurrentIndex + (uSegments - 1) * 6 + 1] = 0;
    auIndices[uCurrentIndex + (uSegments - 1) * 6 + 4] = uSegments;

    pl__add_3d_triangles(ptDrawlist, uPointCount, atPoints, uIndexCount / 3, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_cone_filled(plDrawList3D* ptDrawlist, plCone tDesc, uint32_t uSegments, plDrawSolidOptions tOptions)
{

    if(uSegments == 0)
        uSegments = 12;

    plVec3 tDirection = pl_sub_vec3(tDesc.tTipPos, tDesc.tBasePos);
    const float fDistance = pl_length_vec3(tDirection);
    tDirection = pl_norm_vec3(tDirection);
    const float fAngleBetweenVecs = acosf(pl_dot_vec3(tDirection, (plVec3){0.0f, 1.0f, 0.0f}));
    const plVec3 tRotAxis = pl_cross_vec3((plVec3){0.0f, 1.0f, 0.0f}, tDirection);
    const plMat4 tRot = pl_mat4_rotate_vec3(fAngleBetweenVecs, tRotAxis);
    
    const uint32_t uPointCount = uSegments + 2;
    const uint32_t uIndexCount = uSegments * 2 * 3;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uPointCount);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uIndexCount);

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tDesc.fRadius * sinf(fTheta + PL_PI_2), 0.0f, tDesc.fRadius * sinf(fTheta)};
        atPoints[i] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i]}).xyz;
        atPoints[i] = pl_add_vec3(atPoints[i], tDesc.tBasePos);
        fTheta += fIncrement;
    }
    atPoints[uPointCount - 2] = tDesc.tBasePos;
    atPoints[uPointCount - 1] = tDesc.tTipPos;

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 6]     = i;
        auIndices[i * 6 + 1] = i + 1;
        auIndices[i * 6 + 2] = uPointCount - 2;

        auIndices[i * 6 + 3] = i;
        auIndices[i * 6 + 4] = uPointCount - 1;
        auIndices[i * 6 + 5] = i + 1;

        uCurrentIndex+=6;
    }
    uCurrentIndex-=6;
    auIndices[uCurrentIndex + 1] = 0;
    auIndices[uCurrentIndex + 5] = 0;

    pl__add_3d_triangles(ptDrawlist, uPointCount, atPoints, uIndexCount / 3, auIndices, tOptions.uColor);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_line(plDrawList3D* ptDrawlist, plVec3 tP0, plVec3 tP1, plDrawLineOptions tOptions)
{
    pl_sb_reserve(ptDrawlist->sbtLineVertexBuffer, pl_sb_size(ptDrawlist->sbtLineVertexBuffer) + 4);
    pl_sb_reserve(ptDrawlist->sbtLineIndexBuffer, pl_sb_size(ptDrawlist->sbtLineIndexBuffer) + 6);

    plDrawVertex3DLine tNewVertex0 = {
        {tP0.x, tP0.y, tP0.z},
        -1.0f,
        tOptions.fThickness,
        1.0f,
        {tP1.x, tP1.y, tP1.z},
        tOptions.uColor
    };

    plDrawVertex3DLine tNewVertex1 = {
        {tP1.x, tP1.y, tP1.z},
        -1.0f,
        tOptions.fThickness,
        -1.0f,
        {tP0.x, tP0.y, tP0.z},
        tOptions.uColor
    };

    const uint32_t uVertexStart = pl_sb_size(ptDrawlist->sbtLineVertexBuffer);
    pl_sb_push(ptDrawlist->sbtLineVertexBuffer, tNewVertex0);
    pl_sb_push(ptDrawlist->sbtLineVertexBuffer, tNewVertex1);

    tNewVertex0.fDirection = 1.0f;
    tNewVertex1.fDirection = 1.0f;
    pl_sb_push(ptDrawlist->sbtLineVertexBuffer, tNewVertex1);
    pl_sb_push(ptDrawlist->sbtLineVertexBuffer, tNewVertex0);

    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 0);
    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 1);
    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 2);

    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 0);
    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 2);
    pl_sb_push(ptDrawlist->sbtLineIndexBuffer, uVertexStart + 3);
}

void
pl_draw_add_3d_text_va(plDrawList3D* ptDrawlist, plVec3 tP, plDrawTextOptions tOptions, const char* pcFmt, va_list args)
{
    pl_sb_vsprintf(gptDrawCtx->sbcTempTextBuffer, pcFmt, args);

    if(tOptions.pcTextEnd)
    {
        uint64_t uTextLength = (uint64_t)(tOptions.pcTextEnd - pcFmt);
        tOptions.pcTextEnd = gptDrawCtx->sbcTempTextBuffer + uTextLength;
    }
    else
    {
        tOptions.pcTextEnd = gptDrawCtx->sbcTempTextBuffer + pl_sb_size(gptDrawCtx->sbcTempTextBuffer) - 1;
    }

    plDraw3DText tText = {
        .fSize       = tOptions.fSize == 0.0f ? tOptions.ptFont->fSize : tOptions.fSize,
        .fWrap       = tOptions.fWrap,
        .uColor      = tOptions.uColor,
        .ptFont      = tOptions.ptFont,
        .tP          = tP
    };
    strncpy(tText.acText, gptDrawCtx->sbcTempTextBuffer, PL_MAX_NAME_LENGTH);
    pl_sb_push(ptDrawlist->sbtTextEntries, tText);
    pl_sb_reset(gptDrawCtx->sbcTempTextBuffer);
}

void
pl_draw_add_3d_text(plDrawList3D* ptDrawlist, plVec3 tP, plDrawTextOptions tOptions, const char* pcFmt, ...)
{
    va_list argptr;
    va_start(argptr, pcFmt);
    pl_sb_vsprintf(gptDrawCtx->sbcTempTextBuffer, pcFmt, argptr);
    va_end(argptr);

    plDraw3DText tText = {
        .fSize       = tOptions.fSize == 0.0f ? tOptions.ptFont->fSize : tOptions.fSize,
        .fWrap       = tOptions.fWrap,
        .uColor      = tOptions.uColor,
        .ptFont      = tOptions.ptFont,
        .tP          = tP
    };
    strncpy(tText.acText, gptDrawCtx->sbcTempTextBuffer, PL_MAX_NAME_LENGTH);
    pl_sb_push(ptDrawlist->sbtTextEntries, tText);
    pl_sb_reset(gptDrawCtx->sbcTempTextBuffer);
}


void
pl_draw_add_3d_cross(plDrawList3D* ptDrawlist, plVec3 tP, float fLength, plDrawLineOptions tOptions)
{
    const float fHalfLength = fLength / 2.0f;
    const plVec3 aatVerticies[6] = {
        {  tP.x - fHalfLength,  tP.y, tP.z},
        {  tP.x + fHalfLength,  tP.y, tP.z},
        {  tP.x,  tP.y - fHalfLength, tP.z},
        {  tP.x,  tP.y + fHalfLength, tP.z},
        {  tP.x,  tP.y, tP.z - fHalfLength},
        {  tP.x,  tP.y, tP.z + fHalfLength}
    };
    pl_draw_add_3d_lines(ptDrawlist, 3, aatVerticies, tOptions);
}

void
pl_draw_add_3d_transform(plDrawList3D* ptDrawlist, const plMat4* ptTransform, float fLength, plDrawLineOptions tOptions)
{

    const plVec3 tOrigin = pl_mul_mat4_vec3(ptTransform, (plVec3){0.0f, 0.0f, 0.0f});
    const plVec3 tXAxis  = pl_mul_mat4_vec3(ptTransform, (plVec3){fLength, 0.0f, 0.0f});
    const plVec3 tYAxis  = pl_mul_mat4_vec3(ptTransform, (plVec3){0.0f, fLength, 0.0f});
    const plVec3 tZAxis  = pl_mul_mat4_vec3(ptTransform, (plVec3){0.0f, 0.0f, fLength});

    tOptions.uColor = PL_COLOR_32_RGB(1.0f, 0.0f, 0.0f);
    pl_draw_add_3d_line(ptDrawlist, tOrigin, tXAxis, tOptions);
    tOptions.uColor = PL_COLOR_32_RGB(0.0f, 1.0f, 0.0f);
    pl_draw_add_3d_line(ptDrawlist, tOrigin, tYAxis, tOptions);
    tOptions.uColor = PL_COLOR_32_RGB(0.0f, 0.0f, 1.0f);
    pl_draw_add_3d_line(ptDrawlist, tOrigin, tZAxis, tOptions);
}

void
pl_draw_add_3d_frustum(plDrawList3D* ptDrawlist, const plMat4* ptTransform, plDrawFrustumDesc tDesc, plDrawLineOptions tOptions)
{
    const float fSmallHeight = tanf(tDesc.fYFov / 2.0f) * tDesc.fNearZ;
    const float fSmallWidth  = fSmallHeight * tDesc.fAspectRatio;
    const float fBigHeight   = tanf(tDesc.fYFov / 2.0f) * tDesc.fFarZ;
    const float fBigWidth    = fBigHeight * tDesc.fAspectRatio;

    const plVec3 atVerticies[8] = {
        pl_mul_mat4_vec3(ptTransform, (plVec3){  fSmallWidth,  fSmallHeight, tDesc.fNearZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){  fSmallWidth, -fSmallHeight, tDesc.fNearZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){ -fSmallWidth, -fSmallHeight, tDesc.fNearZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){ -fSmallWidth,  fSmallHeight, tDesc.fNearZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){  fBigWidth,    fBigHeight,   tDesc.fFarZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){  fBigWidth,   -fBigHeight,   tDesc.fFarZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){ -fBigWidth,   -fBigHeight,   tDesc.fFarZ}),
        pl_mul_mat4_vec3(ptTransform, (plVec3){ -fBigWidth,    fBigHeight,   tDesc.fFarZ})
    };

    const uint32_t auIndices[] = {
        0, 1,
        1, 2,
        2, 3,
        3, 0,
        0, 4,
        1, 5,
        2, 6,
        3, 7,
        4, 5,
        5, 6,
        6, 7,
        7, 4
    };
    pl__add_3d_indexed_lines(ptDrawlist, 24, atVerticies, auIndices, tOptions);
}

void
pl_draw_add_3d_sphere(plDrawList3D* ptDrawlist, plSphere tSphere, uint32_t uLatBands, uint32_t uLongBands, plDrawLineOptions tOptions)
{
    if(uLatBands == 0)
        uLatBands = 16;
    if(uLongBands == 0)
        uLongBands = 16;
    
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator,
        sizeof(plVec3) * (uLatBands + 1) * (uLongBands + 1));
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator,
        sizeof(uint32_t) * uLatBands * uLongBands * 8);
    uint32_t uCurrentPoint = 0;

    for(uint32_t uLatNumber = 0; uLatNumber <= uLatBands; uLatNumber++)
    {
        const float fTheta = (float)uLatNumber * PL_PI / (float)uLatBands;
        const float fSinTheta = sinf(fTheta);
        const float fCosTheta = cosf(fTheta);
        for(uint32_t uLongNumber = 0; uLongNumber <= uLongBands; uLongNumber++)
        {
            const float fPhi = (float)uLongNumber * 2 * PL_PI / (float)uLongBands;
            const float fSinPhi = sinf(fPhi);
            const float fCosPhi = cosf(fPhi);
            atPoints[uCurrentPoint] = (plVec3){
                fCosPhi * fSinTheta * tSphere.fRadius + tSphere.tCenter.x,
                fCosTheta * tSphere.fRadius + tSphere.tCenter.y,
                fSinPhi * fSinTheta * tSphere.fRadius + tSphere.tCenter.z
            };
            uCurrentPoint++;
        }
    }

    uCurrentPoint = 0;
    for(uint32_t uLatNumber = 0; uLatNumber < uLatBands; uLatNumber++)
    {

        for(uint32_t uLongNumber = 0; uLongNumber < uLongBands; uLongNumber++)
        {
			const uint32_t uFirst = (uLatNumber * (uLongBands + 1)) + uLongNumber;
			const uint32_t uSecond = uFirst + uLongBands + 1;
            auIndices[uCurrentPoint] = uFirst;
            auIndices[uCurrentPoint + 1] = uSecond;

            auIndices[uCurrentPoint + 2] = uSecond;
            auIndices[uCurrentPoint + 3] = uSecond + 1;

            auIndices[uCurrentPoint + 4] = uSecond + 1;
            auIndices[uCurrentPoint + 5] = uFirst + 1;

            auIndices[uCurrentPoint + 6] = uFirst;
            auIndices[uCurrentPoint + 7] = uFirst + 1;

            uCurrentPoint += 8;
        }
    }
    pl__add_3d_indexed_lines(ptDrawlist, uLatBands * uLongBands * 8, atPoints, auIndices, tOptions);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_capsule(plDrawList3D* ptDrawlist, plCapsule tDesc, uint32_t uLatBands, uint32_t uLongBands, plDrawLineOptions tOptions)
{
    if(uLatBands == 0)
        uLatBands = 16;
    if(uLongBands == 0)
        uLongBands = 16;

    float fTipRadius = tDesc.fRadius;
    float fBaseRadius = tDesc.fRadius;
    float fEndOffsetRatio = 0.0f;

    fTipRadius = fTipRadius < 0.0f ? fBaseRadius : fTipRadius;

    plVec3 tDirection = pl_sub_vec3(tDesc.tTipPos, tDesc.tBasePos);
    const float fDistance = pl_length_vec3(tDirection);
    tDirection = pl_norm_vec3(tDirection);
    const float fAngleBetweenVecs = acosf(pl_dot_vec3(tDirection, (plVec3){0.0f, 1.0f, 0.0f}));
    const plVec3 tRotAxis = pl_cross_vec3((plVec3){0.0f, 1.0f, 0.0f}, tDirection);
    const plMat4 tRot = pl_mat4_rotate_vec3(fAngleBetweenVecs, tRotAxis);
    
    const uint32_t uPointCount = (uLatBands + 1) * (uLongBands + 1);
    const uint32_t uIndexCount = uLatBands * uLongBands * 8;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uPointCount);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uIndexCount);
    uint32_t uCurrentPoint = 0;

    for(uint32_t uLatNumber = 0; uLatNumber <= uLatBands / 2; uLatNumber++)
    {
        const float fTheta = (float)uLatNumber * PL_PI_2 / ((float)uLatBands / 2.0f);
        const float fSinTheta = sinf(fTheta);
        const float fCosTheta = cosf(fTheta);
        for(uint32_t uLongNumber = 0; uLongNumber <= uLongBands; uLongNumber++)
        {
            const float fPhi = (float)uLongNumber * 2 * PL_PI / (float)uLongBands;
            const float fSinPhi = sinf(fPhi);
            const float fCosPhi = cosf(fPhi);
            atPoints[uCurrentPoint] = (plVec3){
                fCosPhi * fSinTheta * fTipRadius,
                fCosTheta * fTipRadius + fDistance - fTipRadius * (1.0f - fEndOffsetRatio),
                fSinPhi * fSinTheta * fTipRadius
            };
            atPoints[uCurrentPoint] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[uCurrentPoint]}).xyz;
            atPoints[uCurrentPoint].x += tDesc.tBasePos.x;
            atPoints[uCurrentPoint].y += tDesc.tBasePos.y;
            atPoints[uCurrentPoint].z += tDesc.tBasePos.z;
            uCurrentPoint++;
        }
    }

    for(uint32_t uLatNumber = 1; uLatNumber <= uLatBands / 2; uLatNumber++)
    {
        const float fTheta = PL_PI_2 + (float)uLatNumber * PL_PI_2 / ((float)uLatBands / 2.0f);
        const float fSinTheta = sinf(fTheta);
        const float fCosTheta = cosf(fTheta);
        for(uint32_t uLongNumber = 0; uLongNumber <= uLongBands; uLongNumber++)
        {
            const float fPhi = (float)uLongNumber * 2 * PL_PI / (float)uLongBands;
            const float fSinPhi = sinf(fPhi);
            const float fCosPhi = cosf(fPhi);
            atPoints[uCurrentPoint] = (plVec3){
                fCosPhi * fSinTheta * fBaseRadius,
                fCosTheta * fBaseRadius + fBaseRadius * (1.0f - fEndOffsetRatio),
                fSinPhi * fSinTheta * fBaseRadius
            };
            atPoints[uCurrentPoint] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[uCurrentPoint]}).xyz;
            atPoints[uCurrentPoint].x += tDesc.tBasePos.x;
            atPoints[uCurrentPoint].y += tDesc.tBasePos.y;
            atPoints[uCurrentPoint].z += tDesc.tBasePos.z;
            uCurrentPoint++;
        }
    }

    uCurrentPoint = 0;
    for(uint32_t uLatNumber = 0; uLatNumber < uLatBands; uLatNumber++)
    {

        for(uint32_t uLongNumber = 0; uLongNumber < uLongBands; uLongNumber++)
        {
			const uint32_t uFirst = (uLatNumber * (uLongBands + 1)) + uLongNumber;
			const uint32_t uSecond = uFirst + uLongBands + 1;
            auIndices[uCurrentPoint] = uFirst;
            auIndices[uCurrentPoint + 1] = uSecond;

            auIndices[uCurrentPoint + 2] = uSecond;
            auIndices[uCurrentPoint + 3] = uSecond + 1;

            auIndices[uCurrentPoint + 4] = uSecond + 1;
            auIndices[uCurrentPoint + 5] = uFirst + 1;

            auIndices[uCurrentPoint + 6] = uFirst;
            auIndices[uCurrentPoint + 7] = uFirst + 1;

            uCurrentPoint += 8;
        }
    }
    pl__add_3d_indexed_lines(ptDrawlist, uIndexCount, atPoints, auIndices, tOptions);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_cylinder(plDrawList3D* ptDrawlist, plCylinder tDesc, uint32_t uSegments, plDrawLineOptions tOptions)
{

    if(uSegments == 0)
        uSegments = 12;

    plVec3 tDirection = pl_sub_vec3(tDesc.tTipPos, tDesc.tBasePos);
    const float fDistance = pl_length_vec3(tDirection);
    tDirection = pl_norm_vec3(tDirection);
    const float fAngleBetweenVecs = acosf(pl_dot_vec3(tDirection, (plVec3){0.0f, 1.0f, 0.0f}));
    const plVec3 tRotAxis = pl_cross_vec3((plVec3){0.0f, 1.0f, 0.0f}, tDirection);
    const plMat4 tRot = pl_mat4_rotate_vec3(fAngleBetweenVecs, tRotAxis);
    
    const uint32_t uPointCount = uSegments * 2;
    const uint32_t uIndexCount = uSegments * 6;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uPointCount);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uIndexCount);

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tDesc.fRadius * sinf(fTheta + PL_PI_2), 0.0f, tDesc.fRadius * sinf(fTheta)};
        atPoints[i + uSegments] = (plVec3){atPoints[i].x, atPoints[i].y + fDistance, atPoints[i].z};
        atPoints[i] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i]}).xyz;
        atPoints[i + uSegments] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i + uSegments]}).xyz;
        atPoints[i] = pl_add_vec3(atPoints[i], tDesc.tBasePos);
        atPoints[i + uSegments] = pl_add_vec3(atPoints[i + uSegments], tDesc.tBasePos);
        fTheta += fIncrement;
    }

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        const uint32_t uNext = (i + 1) % uSegments;

        // bottom ring
        auIndices[uCurrentIndex++] = i;
        auIndices[uCurrentIndex++] = uNext;

        // top ring
        auIndices[uCurrentIndex++] = i + uSegments;
        auIndices[uCurrentIndex++] = uNext + uSegments;

        // vertical edge
        auIndices[uCurrentIndex++] = i;
        auIndices[uCurrentIndex++] = i + uSegments;
    }

    uCurrentIndex -= 8;
    auIndices[uCurrentIndex + 1] = 0;
    auIndices[uCurrentIndex + 3] = uSegments;

    pl__add_3d_indexed_lines(ptDrawlist, uIndexCount, atPoints, auIndices, tOptions);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_cone(plDrawList3D* ptDrawlist, plCone tDesc, uint32_t uSegments, plDrawLineOptions tOptions)
{

    if(uSegments == 0)
        uSegments = 12;

    plVec3 tDirection = pl_sub_vec3(tDesc.tTipPos, tDesc.tBasePos);
    const float fDistance = pl_length_vec3(tDirection);
    tDirection = pl_norm_vec3(tDirection);
    const float fAngleBetweenVecs = acosf(pl_dot_vec3(tDirection, (plVec3){0.0f, 1.0f, 0.0f}));
    const plVec3 tRotAxis = pl_cross_vec3((plVec3){0.0f, 1.0f, 0.0f}, tDirection);
    const plMat4 tRot = pl_mat4_rotate_vec3(fAngleBetweenVecs, tRotAxis);
    
    const uint32_t uPointCount = uSegments + 1;
    const uint32_t uIndexCount = uSegments * 2 * 2;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * uPointCount);
    uint32_t* auIndices = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(uint32_t) * uIndexCount);

    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tDesc.fRadius * sinf(fTheta + PL_PI_2), 0.0f, tDesc.fRadius * sinf(fTheta)};
        atPoints[i] = pl_mul_mat4_vec4(&tRot, (plVec4){.xyz = atPoints[i]}).xyz;
        atPoints[i] = pl_add_vec3(atPoints[i], tDesc.tBasePos);
        fTheta += fIncrement;
    }
    atPoints[uPointCount - 1] = tDesc.tTipPos;

    uint32_t uCurrentIndex = 0;
    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[i * 2]     = i;
        auIndices[i * 2 + 1] = i + 1;
        uCurrentIndex+=2;
    }
    uCurrentIndex-=2;
    auIndices[uCurrentIndex + 1] = 0;
    uCurrentIndex+=2;

    for(uint32_t i = 0; i < uSegments; i++)
    {
        auIndices[uCurrentIndex + i * 2]     = i;
        auIndices[uCurrentIndex + i * 2 + 1] = uPointCount - 1;
    }

    pl__add_3d_indexed_lines(ptDrawlist, uIndexCount, atPoints, auIndices, tOptions);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_circle_xz(plDrawList3D* ptDrawlist, plVec3 tCenter, float fRadius, uint32_t uSegments, plDrawLineOptions tOptions)
{
    if(uSegments == 0){ uSegments = 12; }
    const float fIncrement = PL_2PI / uSegments;
    float fTheta = 0.0f;
    plVec3* atPoints = pl_temp_allocator_alloc(&gptDrawCtx->tTempAllocator, sizeof(plVec3) * (uSegments + 1));
    for(uint32_t i = 0; i < uSegments; i++)
    {
        atPoints[i] = (plVec3){tCenter.x + fRadius * sinf(fTheta + PL_PI_2), tCenter.y, tCenter.z + fRadius * sinf(fTheta)};
        fTheta += fIncrement;
    }
    atPoints[uSegments] = atPoints[0];
    pl__add_3d_path(ptDrawlist, uSegments + 1, atPoints, tOptions);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
}

void
pl_draw_add_3d_centered_box(plDrawList3D* ptDrawlist, plVec3 tCenter, float fWidth, float fHeight, float fDepth, plDrawLineOptions tOptions)
{

    const float fHalfWidth = fWidth / 2.0f;
    const float fHalfHeight = fHeight / 2.0f;
    const float fHalfDepth = fDepth / 2.0f;

    const plVec3 tWidthVec  = {fHalfWidth, 0.0f, 0.0f};
    const plVec3 tHeightVec = {0.0f, fHalfHeight, 0.0f};
    const plVec3 tDepthVec  = {0.0f, 0.0f, fHalfDepth};

    const plVec3 atVerticies[8] = {
        {  tCenter.x - fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z - fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x - fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y - fHalfHeight, tCenter.z + fHalfDepth},
        {  tCenter.x + fHalfWidth,  tCenter.y + fHalfHeight, tCenter.z + fHalfDepth}
    };

    const uint32_t auIndices[] = {
        0, 1,
        1, 2,
        2, 3,
        3, 0,
        0, 4,
        1, 5,
        2, 6,
        3, 7,
        4, 5,
        5, 6,
        6, 7,
        7, 4
    };
    pl__add_3d_indexed_lines(ptDrawlist, 24, atVerticies, auIndices, tOptions);
}

void
pl_draw_add_3d_aabb(plDrawList3D* ptDrawlist, plVec3 tMin, plVec3 tMax, plDrawLineOptions tOptions)
{
    const plVec3 atVerticies[] = {
        {  tMin.x, tMin.y, tMin.z },
        {  tMax.x, tMin.y, tMin.z },
        {  tMax.x, tMax.y, tMin.z },
        {  tMin.x, tMax.y, tMin.z },
        {  tMin.x, tMin.y, tMax.z },
        {  tMax.x, tMin.y, tMax.z },
        {  tMax.x, tMax.y, tMax.z },
        {  tMin.x, tMax.y, tMax.z },
    };

    const uint32_t auIndices[] = {
        0, 1,
        1, 2,
        2, 3,
        3, 0,
        0, 4,
        1, 5,
        2, 6,
        3, 7,
        4, 5,
        5, 6,
        6, 7,
        7, 4
    };
    pl__add_3d_indexed_lines(ptDrawlist, 24, atVerticies, auIndices, tOptions);
}

void
pl_draw_add_3d_bezier_quad(plDrawList3D* ptDrawlist, plVec3 tP0, plVec3 tP1, plVec3 tP2, uint32_t uSegments, plDrawLineOptions tOptions)
{

    // order of the bezier curve inputs are 0=start, 1=control, 2=ending

    if(uSegments == 0)
        uSegments = 12;

    // set up first point
    plVec3 atVerticies[2] = {(plVec3){0.0, 0.0, 0.0},tP0};

    for (int i = 1; i < (int)uSegments; i++)
    {
        const float t = i / (float)uSegments;
        const float u = 1.0f - t;
        const float tt = t * t;
        const float uu = u * u;
        
        const plVec3 p0 = pl_mul_vec3_scalarf(tP0, uu);
        const plVec3 p1 = pl_mul_vec3_scalarf(tP1, (2.0f * u * t)); 
        const plVec3 p2 = pl_mul_vec3_scalarf(tP2, tt); 
        const plVec3 p3 = pl_add_vec3(p0,p1);
        const plVec3 p4 = pl_add_vec3(p2,p3);
        
        // shift and add next point
        atVerticies[0] = atVerticies[1];
        atVerticies[1] = p4;

        pl_draw_add_3d_line(ptDrawlist, atVerticies[0], atVerticies[1], tOptions);
    }

    // set up last point
    atVerticies[0] = atVerticies[1];
    atVerticies[1] = tP2;
    pl_draw_add_3d_line(ptDrawlist, atVerticies[0], atVerticies[1], tOptions);
}

void
pl_draw_add_3d_bezier_cubic(
    plDrawList3D* ptDrawlist, plVec3 tP0, plVec3 tP1, plVec3 tP2,
    plVec3 tP3, uint32_t uSegments, plDrawLineOptions tOptions)
{
    // order of the bezier curve inputs are 0=start, 1=control 1, 2=control 2, 3=ending

    if(uSegments == 0)
        uSegments = 12;

    // set up first point
    plVec3 atVerticies[2] = {(plVec3){0.0, 0.0, 0.0},tP0};

    for (int i = 1; i < (int)uSegments; i++)
    {
        const float t = i / (float)uSegments;
        const float u = 1.0f - t;
        const float tt = t * t;
        const float uu = u * u;
        const float uuu = uu * u;
        const float ttt = tt * t;
        
        const plVec3 p0 = pl_mul_vec3_scalarf(tP0, uuu);
        const plVec3 p1 = pl_mul_vec3_scalarf(tP1, (3.0f * uu * t)); 
        const plVec3 p2 = pl_mul_vec3_scalarf(tP2, (3.0f * u * tt)); 
        const plVec3 p3 = pl_mul_vec3_scalarf(tP3, (ttt));
        const plVec3 p5 = pl_add_vec3(p0,p1);
        const plVec3 p6 = pl_add_vec3(p2,p3);
        const plVec3 p7 = pl_add_vec3(p5,p6);
        
        // shift and add next point
        atVerticies[0] = atVerticies[1];
        atVerticies[1] = p7;

        pl_draw_add_3d_line(ptDrawlist, atVerticies[0], atVerticies[1], tOptions);
    }

    // set up last point
    atVerticies[0] = atVerticies[1];
    atVerticies[1] = tP3;
    pl_draw_add_3d_line(ptDrawlist, atVerticies[0], atVerticies[1], tOptions);
}

//-----------------------------------------------------------------------------
// [SECTION] default font stuff
//-----------------------------------------------------------------------------

static uint32_t
pl__draw_decompress_length(const unsigned char* pucInput)
{
    if(pucInput)
        return (pucInput[8] << 24) + (pucInput[9] << 16) + (pucInput[10] << 8) + pucInput[11];
    return 0;
}

static uint32_t
pl__decode85_byte(char c)
{
    return (c >= '\\') ? c - 36 : c -35;
}

static void
pl__decode85(const unsigned char* pucSrc, unsigned char* pucDst)
{
    while (*pucSrc)
    {
        uint32_t uTmp = pl__decode85_byte(pucSrc[0]) + 85 * (pl__decode85_byte(pucSrc[1]) + 85 * (pl__decode85_byte(pucSrc[2]) + 85 * (pl__decode85_byte(pucSrc[3]) + 85 * pl__decode85_byte(pucSrc[4]))));
        pucDst[0] = ((uTmp >> 0) & 0xFF); 
        pucDst[1] = ((uTmp >> 8) & 0xFF); 
        pucDst[2] = ((uTmp >> 16) & 0xFF); 
        pucDst[3] = ((uTmp >> 24) & 0xFF);
        pucSrc += 5;
        pucDst += 4;
    }
}

static void 
pl__draw_match(const unsigned char* pucData, uint32_t uLength)
{
    PL_ASSERT(ptrDOut_ + uLength <= ptrBarrierOutE_);
    if (ptrDOut_ + uLength > ptrBarrierOutE_)
        ptrDOut_ += uLength; 
    else if (pucData < ptrBarrierOutB_)
        ptrDOut_ = ptrBarrierOutE_ + 1;
    else
    {
        while (uLength--)
            *ptrDOut_++ = *pucData++;
    }
}

static void 
pl__draw_lit(const unsigned char* pucData, uint32_t uLength)
{
    PL_ASSERT(ptrDOut_ + uLength <= ptrBarrierOutE_);
    if (ptrDOut_ + uLength > ptrBarrierOutE_)
        ptrDOut_ += uLength;
    else if (pucData < ptrBarrierInB_)
        ptrDOut_ = ptrBarrierOutE_ + 1; 
    else {memcpy(ptrDOut_, pucData, uLength); ptrDOut_ += uLength; }
}

#define MV_IN2_(x) ((pucI[x] << 8) + pucI[(x) + 1])
#define MV_IN3_(x) ((pucI[x] << 16) + MV_IN2_((x) + 1))
#define MV_IN4_(x) ((pucI[x] << 24) + MV_IN3_((x) + 1))

static const unsigned char*
pl__draw_decompress_token(const unsigned char* pucI)
{
    if (*pucI >= 0x20) 
    {
        if(*pucI >= 0x80)
            pl__draw_match(ptrDOut_ - pucI[1] - 1, pucI[0] - 0x80 + 1), pucI += 2;
        else if (*pucI >= 0x40)
            pl__draw_match(ptrDOut_ - (MV_IN2_(0) - 0x4000 + 1), pucI[2] + 1), pucI += 3;
        else /* *pucI >= 0x20 */
            pl__draw_lit(pucI + 1, pucI[0] - 0x20 + 1), pucI += 1 + (pucI[0] - 0x20 + 1);
    } 
    else 
    {
        if(*pucI >= 0x18)
            pl__draw_match(ptrDOut_ - (MV_IN3_(0) - 0x180000 + 1), pucI[3] + 1), pucI += 4;
        else if (*pucI >= 0x10)
            pl__draw_match(ptrDOut_ - (MV_IN3_(0) - 0x100000 + 1), MV_IN2_(3) + 1), pucI += 5;
        else if (*pucI >= 0x08)
            pl__draw_lit(pucI + 2, MV_IN2_(0) - 0x0800 + 1), pucI += 2 + (MV_IN2_(0) - 0x0800 + 1);
        else if (*pucI == 0x07)
            pl__draw_lit(pucI + 3, MV_IN2_(1) + 1), pucI += 3 + (MV_IN2_(1) + 1);
        else if (*pucI == 0x06)
            pl__draw_match(ptrDOut_ - (MV_IN3_(1) + 1), pucI[4] + 1), pucI += 5;
        else if (*pucI == 0x04)
            pl__draw_match(ptrDOut_ - (MV_IN3_(1) + 1), MV_IN2_(4) + 1), pucI += 6;
    }
    return pucI;
}

static uint32_t 
pl__draw_adler32(uint32_t uAdler32, unsigned char* pucBuf, uint32_t uBufLen)
{
    const uint32_t uAdlerMod = 65521;
    uint32_t s1 = uAdler32 & 0xffff;
    uint32_t s2 = uAdler32 >> 16;
    uint32_t uBlocklen = uBufLen % 5552;

    uint32_t i = 0;
    while (uBufLen) 
    {
        for (i = 0; i + 7 < uBlocklen; i += 8) 
        {
            s1 += pucBuf[0], s2 += s1;
            s1 += pucBuf[1], s2 += s1;
            s1 += pucBuf[2], s2 += s1;
            s1 += pucBuf[3], s2 += s1;
            s1 += pucBuf[4], s2 += s1;
            s1 += pucBuf[5], s2 += s1;
            s1 += pucBuf[6], s2 += s1;
            s1 += pucBuf[7], s2 += s1;
            pucBuf += 8;
        }

        for (; i < uBlocklen; ++i)
            s1 += *pucBuf++, s2 += s1;

        s1 %= uAdlerMod;
        s2 %= uAdlerMod;
        uBufLen -= uBlocklen;
        uBlocklen = 5552;
    }
    return (uint32_t)(s2 << 16) + (uint32_t)s1;
}

static uint32_t 
pl__draw_decompress(unsigned char* pucOut, const unsigned char* pucI, uint32_t uLength)
{
    if(pucI == NULL)
        return 0;
    if (MV_IN4_(0) != 0x57bC0000) 
        return 0;
    if (MV_IN4_(4) != 0)
        return 0;

    const uint32_t uOLen = pl__draw_decompress_length(pucI);
    ptrBarrierInB_ = pucI;
    ptrBarrierOutE_ = pucOut + uOLen;
    ptrBarrierOutB_ = pucOut;
    pucI += 16;

    ptrDOut_ = pucOut;
    for (;;) 
    {
        const unsigned char* ptrOldI = pucI;
        pucI = pl__draw_decompress_token(pucI);
        if (pucI == ptrOldI) 
        {
            if (*pucI == 0x05 && pucI[1] == 0xfa) 
            {
                PL_ASSERT(ptrDOut_ == pucOut + uOLen);
                if (ptrDOut_ != pucOut + uOLen) break;
                if (pl__draw_adler32(1, pucOut, uOLen) != (uint32_t) MV_IN4_(2))break;
                return uOLen;
            } 
        }
        PL_ASSERT(ptrDOut_ <= pucOut + uOLen);
        if (ptrDOut_ > pucOut + uOLen)
            break;
    }
    return 0u;
}

// File: 'ProggyClean.ttf' (41208 bytes)
static const char gcPtrDefaultFontCompressed[11980 + 1] =
    "7])#######hV0qs'/###[),##/l:$#Q6>##5[n42>c-TH`->>#/e>11NNV=Bv(*:.F?uu#(gRU.o0XGH`$vhLG1hxt9?W`#,5LsCp#-i>.r$<$6pD>Lb';9Crc6tgXmKVeU2cD4Eo3R/"
    "2*>]b(MC;$jPfY.;h^`IWM9<Lh2TlS+f-s$o6Q<BWH`YiU.xfLq$N;$0iR/GX:U(jcW2p/W*q?-qmnUCI;jHSAiFWM.R*kU@C=GH?a9wp8f$e.-4^Qg1)Q-GL(lf(r/7GrRgwV%MS=C#"
    "`8ND>Qo#t'X#(v#Y9w0#1D$CIf;W'#pWUPXOuxXuU(H9M(1<q-UE31#^-V'8IRUo7Qf./L>=Ke$$'5F%)]0^#0X@U.a<r:QLtFsLcL6##lOj)#.Y5<-R&KgLwqJfLgN&;Q?gI^#DY2uL"
    "i@^rMl9t=cWq6##weg>$FBjVQTSDgEKnIS7EM9>ZY9w0#L;>>#Mx&4Mvt//L[MkA#W@lK.N'[0#7RL_&#w+F%HtG9M#XL`N&.,GM4Pg;-<nLENhvx>-VsM.M0rJfLH2eTM`*oJMHRC`N"
    "kfimM2J,W-jXS:)r0wK#@Fge$U>`w'N7G#$#fB#$E^$#:9:hk+eOe--6x)F7*E%?76%^GMHePW-Z5l'&GiF#$956:rS?dA#fiK:)Yr+`&#0j@'DbG&#^$PG.Ll+DNa<XCMKEV*N)LN/N"
    "*b=%Q6pia-Xg8I$<MR&,VdJe$<(7G;Ckl'&hF;;$<_=X(b.RS%%)###MPBuuE1V:v&cX&#2m#(&cV]`k9OhLMbn%s$G2,B$BfD3X*sp5#l,$R#]x_X1xKX%b5U*[r5iMfUo9U`N99hG)"
    "tm+/Us9pG)XPu`<0s-)WTt(gCRxIg(%6sfh=ktMKn3j)<6<b5Sk_/0(^]AaN#(p/L>&VZ>1i%h1S9u5o@YaaW$e+b<TWFn/Z:Oh(Cx2$lNEoN^e)#CFY@@I;BOQ*sRwZtZxRcU7uW6CX"
    "ow0i(?$Q[cjOd[P4d)]>ROPOpxTO7Stwi1::iB1q)C_=dV26J;2,]7op$]uQr@_V7$q^%lQwtuHY]=DX,n3L#0PHDO4f9>dC@O>HBuKPpP*E,N+b3L#lpR/MrTEH.IAQk.a>D[.e;mc."
    "x]Ip.PH^'/aqUO/$1WxLoW0[iLA<QT;5HKD+@qQ'NQ(3_PLhE48R.qAPSwQ0/WK?Z,[x?-J;jQTWA0X@KJ(_Y8N-:/M74:/-ZpKrUss?d#dZq]DAbkU*JqkL+nwX@@47`5>w=4h(9.`G"
    "CRUxHPeR`5Mjol(dUWxZa(>STrPkrJiWx`5U7F#.g*jrohGg`cg:lSTvEY/EV_7H4Q9[Z%cnv;JQYZ5q.l7Zeas:HOIZOB?G<Nald$qs]@]L<J7bR*>gv:[7MI2k).'2($5FNP&EQ(,)"
    "U]W]+fh18.vsai00);D3@4ku5P?DP8aJt+;qUM]=+b'8@;mViBKx0DE[-auGl8:PJ&Dj+M6OC]O^((##]`0i)drT;-7X`=-H3[igUnPG-NZlo.#k@h#=Ork$m>a>$-?Tm$UV(?#P6YY#"
    "'/###xe7q.73rI3*pP/$1>s9)W,JrM7SN]'/4C#v$U`0#V.[0>xQsH$fEmPMgY2u7Kh(G%siIfLSoS+MK2eTM$=5,M8p`A.;_R%#u[K#$x4AG8.kK/HSB==-'Ie/QTtG?-.*^N-4B/ZM"
    "_3YlQC7(p7q)&](`6_c)$/*JL(L-^(]$wIM`dPtOdGA,U3:w2M-0<q-]L_?^)1vw'.,MRsqVr.L;aN&#/EgJ)PBc[-f>+WomX2u7lqM2iEumMTcsF?-aT=Z-97UEnXglEn1K-bnEO`gu"
    "Ft(c%=;Am_Qs@jLooI&NX;]0#j4#F14;gl8-GQpgwhrq8'=l_f-b49'UOqkLu7-##oDY2L(te+Mch&gLYtJ,MEtJfLh'x'M=$CS-ZZ%P]8bZ>#S?YY#%Q&q'3^Fw&?D)UDNrocM3A76/"
    "/oL?#h7gl85[qW/NDOk%16ij;+:1a'iNIdb-ou8.P*w,v5#EI$TWS>Pot-R*H'-SEpA:g)f+O$%%`kA#G=8RMmG1&O`>to8bC]T&$,n.LoO>29sp3dt-52U%VM#q7'DHpg+#Z9%H[K<L"
    "%a2E-grWVM3@2=-k22tL]4$##6We'8UJCKE[d_=%wI;'6X-GsLX4j^SgJ$##R*w,vP3wK#iiW&#*h^D&R?jp7+/u&#(AP##XU8c$fSYW-J95_-Dp[g9wcO&#M-h1OcJlc-*vpw0xUX&#"
    "OQFKNX@QI'IoPp7nb,QU//MQ&ZDkKP)X<WSVL(68uVl&#c'[0#(s1X&xm$Y%B7*K:eDA323j998GXbA#pwMs-jgD$9QISB-A_(aN4xoFM^@C58D0+Q+q3n0#3U1InDjF682-SjMXJK)("
    "h$hxua_K]ul92%'BOU&#BRRh-slg8KDlr:%L71Ka:.A;%YULjDPmL<LYs8i#XwJOYaKPKc1h:'9Ke,g)b),78=I39B;xiY$bgGw-&.Zi9InXDuYa%G*f2Bq7mn9^#p1vv%#(Wi-;/Z5h"
    "o;#2:;%d&#x9v68C5g?ntX0X)pT`;%pB3q7mgGN)3%(P8nTd5L7GeA-GL@+%J3u2:(Yf>et`e;)f#Km8&+DC$I46>#Kr]]u-[=99tts1.qb#q72g1WJO81q+eN'03'eM>&1XxY-caEnO"
    "j%2n8)),?ILR5^.Ibn<-X-Mq7[a82Lq:F&#ce+S9wsCK*x`569E8ew'He]h:sI[2LM$[guka3ZRd6:t%IG:;$%YiJ:Nq=?eAw;/:nnDq0(CYcMpG)qLN4$##&J<j$UpK<Q4a1]MupW^-"
    "sj_$%[HK%'F####QRZJ::Y3EGl4'@%FkiAOg#p[##O`gukTfBHagL<LHw%q&OV0##F=6/:chIm0@eCP8X]:kFI%hl8hgO@RcBhS-@Qb$%+m=hPDLg*%K8ln(wcf3/'DW-$.lR?n[nCH-"
    "eXOONTJlh:.RYF%3'p6sq:UIMA945&^HFS87@$EP2iG<-lCO$%c`uKGD3rC$x0BL8aFn--`ke%#HMP'vh1/R&O_J9'um,.<tx[@%wsJk&bUT2`0uMv7gg#qp/ij.L56'hl;.s5CUrxjO"
    "M7-##.l+Au'A&O:-T72L]P`&=;ctp'XScX*rU.>-XTt,%OVU4)S1+R-#dg0/Nn?Ku1^0f$B*P:Rowwm-`0PKjYDDM'3]d39VZHEl4,.j']Pk-M.h^&:0FACm$maq-&sgw0t7/6(^xtk%"
    "LuH88Fj-ekm>GA#_>568x6(OFRl-IZp`&b,_P'$M<Jnq79VsJW/mWS*PUiq76;]/NM_>hLbxfc$mj`,O;&%W2m`Zh:/)Uetw:aJ%]K9h:TcF]u_-Sj9,VK3M.*'&0D[Ca]J9gp8,kAW]"
    "%(?A%R$f<->Zts'^kn=-^@c4%-pY6qI%J%1IGxfLU9CP8cbPlXv);C=b),<2mOvP8up,UVf3839acAWAW-W?#ao/^#%KYo8fRULNd2.>%m]UK:n%r$'sw]J;5pAoO_#2mO3n,'=H5(et"
    "Hg*`+RLgv>=4U8guD$I%D:W>-r5V*%j*W:Kvej.Lp$<M-SGZ':+Q_k+uvOSLiEo(<aD/K<CCc`'Lx>'?;++O'>()jLR-^u68PHm8ZFWe+ej8h:9r6L*0//c&iH&R8pRbA#Kjm%upV1g:"
    "a_#Ur7FuA#(tRh#.Y5K+@?3<-8m0$PEn;J:rh6?I6uG<-`wMU'ircp0LaE_OtlMb&1#6T.#FDKu#1Lw%u%+GM+X'e?YLfjM[VO0MbuFp7;>Q&#WIo)0@F%q7c#4XAXN-U&VB<HFF*qL("
    "$/V,;(kXZejWO`<[5?\?ewY(*9=%wDc;,u<'9t3W-(H1th3+G]ucQ]kLs7df($/*JL]@*t7Bu_G3_7mp7<iaQjO@.kLg;x3B0lqp7Hf,^Ze7-##@/c58Mo(3;knp0%)A7?-W+eI'o8)b<"
    "nKnw'Ho8C=Y>pqB>0ie&jhZ[?iLR@@_AvA-iQC(=ksRZRVp7`.=+NpBC%rh&3]R:8XDmE5^V8O(x<<aG/1N$#FX$0V5Y6x'aErI3I$7x%E`v<-BY,)%-?Psf*l?%C3.mM(=/M0:JxG'?"
    "7WhH%o'a<-80g0NBxoO(GH<dM]n.+%q@jH?f.UsJ2Ggs&4<-e47&Kl+f//9@`b+?.TeN_&B8Ss?v;^Trk;f#YvJkl&w$]>-+k?'(<S:68tq*WoDfZu';mM?8X[ma8W%*`-=;D.(nc7/;"
    ")g:T1=^J$&BRV(-lTmNB6xqB[@0*o.erM*<SWF]u2=st-*(6v>^](H.aREZSi,#1:[IXaZFOm<-ui#qUq2$##Ri;u75OK#(RtaW-K-F`S+cF]uN`-KMQ%rP/Xri.LRcB##=YL3BgM/3M"
    "D?@f&1'BW-)Ju<L25gl8uhVm1hL$##*8###'A3/LkKW+(^rWX?5W_8g)a(m&K8P>#bmmWCMkk&#TR`C,5d>g)F;t,4:@_l8G/5h4vUd%&%950:VXD'QdWoY-F$BtUwmfe$YqL'8(PWX("
    "P?^@Po3$##`MSs?DWBZ/S>+4%>fX,VWv/w'KD`LP5IbH;rTV>n3cEK8U#bX]l-/V+^lj3;vlMb&[5YQ8#pekX9JP3XUC72L,,?+Ni&co7ApnO*5NK,((W-i:$,kp'UDAO(G0Sq7MVjJs"
    "bIu)'Z,*[>br5fX^:FPAWr-m2KgL<LUN098kTF&#lvo58=/vjDo;.;)Ka*hLR#/k=rKbxuV`>Q_nN6'8uTG&#1T5g)uLv:873UpTLgH+#FgpH'_o1780Ph8KmxQJ8#H72L4@768@Tm&Q"
    "h4CB/5OvmA&,Q&QbUoi$a_%3M01H)4x7I^&KQVgtFnV+;[Pc>[m4k//,]1?#`VY[Jr*3&&slRfLiVZJ:]?=K3Sw=[$=uRB?3xk48@aeg<Z'<$#4H)6,>e0jT6'N#(q%.O=?2S]u*(m<-"
    "V8J'(1)G][68hW$5'q[GC&5j`TE?m'esFGNRM)j,ffZ?-qx8;->g4t*:CIP/[Qap7/9'#(1sao7w-.qNUdkJ)tCF&#B^;xGvn2r9FEPFFFcL@.iFNkTve$m%#QvQS8U@)2Z+3K:AKM5i"
    "sZ88+dKQ)W6>J%CL<KE>`.d*(B`-n8D9oK<Up]c$X$(,)M8Zt7/[rdkqTgl-0cuGMv'?>-XV1q['-5k'cAZ69e;D_?$ZPP&s^+7])$*$#@QYi9,5P&#9r+$%CE=68>K8r0=dSC%%(@p7"
    ".m7jilQ02'0-VWAg<a/''3u.=4L$Y)6k/K:_[3=&jvL<L0C/2'v:^;-DIBW,B4E68:kZ;%?8(Q8BH=kO65BW?xSG&#@uU,DS*,?.+(o(#1vCS8#CHF>TlGW'b)Tq7VT9q^*^$$.:&N@@"
    "$&)WHtPm*5_rO0&e%K&#-30j(E4#'Zb.o/(Tpm$>K'f@[PvFl,hfINTNU6u'0pao7%XUp9]5.>%h`8_=VYbxuel.NTSsJfLacFu3B'lQSu/m6-Oqem8T+oE--$0a/k]uj9EwsG>%veR*"
    "hv^BFpQj:K'#SJ,sB-'#](j.Lg92rTw-*n%@/;39rrJF,l#qV%OrtBeC6/,;qB3ebNW[?,Hqj2L.1NP&GjUR=1D8QaS3Up&@*9wP?+lo7b?@%'k4`p0Z$22%K3+iCZj?XJN4Nm&+YF]u"
    "@-W$U%VEQ/,,>>#)D<h#`)h0:<Q6909ua+&VU%n2:cG3FJ-%@Bj-DgLr`Hw&HAKjKjseK</xKT*)B,N9X3]krc12t'pgTV(Lv-tL[xg_%=M_q7a^x?7Ubd>#%8cY#YZ?=,`Wdxu/ae&#"
    "w6)R89tI#6@s'(6Bf7a&?S=^ZI_kS&ai`&=tE72L_D,;^R)7[$s<Eh#c&)q.MXI%#v9ROa5FZO%sF7q7Nwb&#ptUJ:aqJe$Sl68%.D###EC><?-aF&#RNQv>o8lKN%5/$(vdfq7+ebA#"
    "u1p]ovUKW&Y%q]'>$1@-[xfn$7ZTp7mM,G,Ko7a&Gu%G[RMxJs[0MM%wci.LFDK)(<c`Q8N)jEIF*+?P2a8g%)$q]o2aH8C&<SibC/q,(e:v;-b#6[$NtDZ84Je2KNvB#$P5?tQ3nt(0"
    "d=j.LQf./Ll33+(;q3L-w=8dX$#WF&uIJ@-bfI>%:_i2B5CsR8&9Z&#=mPEnm0f`<&c)QL5uJ#%u%lJj+D-r;BoF&#4DoS97h5g)E#o:&S4weDF,9^Hoe`h*L+_a*NrLW-1pG_&2UdB8"
    "6e%B/:=>)N4xeW.*wft-;$'58-ESqr<b?UI(_%@[P46>#U`'6AQ]m&6/`Z>#S?YY#Vc;r7U2&326d=w&H####?TZ`*4?&.MK?LP8Vxg>$[QXc%QJv92.(Db*B)gb*BM9dM*hJMAo*c&#"
    "b0v=Pjer]$gG&JXDf->'StvU7505l9$AFvgYRI^&<^b68?j#q9QX4SM'RO#&sL1IM.rJfLUAj221]d##DW=m83u5;'bYx,*Sl0hL(W;;$doB&O/TQ:(Z^xBdLjL<Lni;''X.`$#8+1GD"
    ":k$YUWsbn8ogh6rxZ2Z9]%nd+>V#*8U_72Lh+2Q8Cj0i:6hp&$C/:p(HK>T8Y[gHQ4`4)'$Ab(Nof%V'8hL&#<NEdtg(n'=S1A(Q1/I&4([%dM`,Iu'1:_hL>SfD07&6D<fp8dHM7/g+"
    "tlPN9J*rKaPct&?'uBCem^jn%9_K)<,C5K3s=5g&GmJb*[SYq7K;TRLGCsM-$$;S%:Y@r7AK0pprpL<Lrh,q7e/%KWK:50I^+m'vi`3?%Zp+<-d+$L-Sv:@.o19n$s0&39;kn;S%BSq*"
    "$3WoJSCLweV[aZ'MQIjO<7;X-X;&+dMLvu#^UsGEC9WEc[X(wI7#2.(F0jV*eZf<-Qv3J-c+J5AlrB#$p(H68LvEA'q3n0#m,[`*8Ft)FcYgEud]CWfm68,(aLA$@EFTgLXoBq/UPlp7"
    ":d[/;r_ix=:TF`S5H-b<LI&HY(K=h#)]Lk$K14lVfm:x$H<3^Ql<M`$OhapBnkup'D#L$Pb_`N*g]2e;X/Dtg,bsj&K#2[-:iYr'_wgH)NUIR8a1n#S?Yej'h8^58UbZd+^FKD*T@;6A"
    "7aQC[K8d-(v6GI$x:T<&'Gp5Uf>@M.*J:;$-rv29'M]8qMv-tLp,'886iaC=Hb*YJoKJ,(j%K=H`K.v9HggqBIiZu'QvBT.#=)0ukruV&.)3=(^1`o*Pj4<-<aN((^7('#Z0wK#5GX@7"
    "u][`*S^43933A4rl][`*O4CgLEl]v$1Q3AeF37dbXk,.)vj#x'd`;qgbQR%FW,2(?LO=s%Sc68%NP'##Aotl8x=BE#j1UD([3$M(]UI2LX3RpKN@;/#f'f/&_mt&F)XdF<9t4)Qa.*kT"
    "LwQ'(TTB9.xH'>#MJ+gLq9-##@HuZPN0]u:h7.T..G:;$/Usj(T7`Q8tT72LnYl<-qx8;-HV7Q-&Xdx%1a,hC=0u+HlsV>nuIQL-5<N?)NBS)QN*_I,?&)2'IM%L3I)X((e/dl2&8'<M"
    ":^#M*Q+[T.Xri.LYS3v%fF`68h;b-X[/En'CR.q7E)p'/kle2HM,u;^%OKC-N+Ll%F9CF<Nf'^#t2L,;27W:0O@6##U6W7:$rJfLWHj$#)woqBefIZ.PK<b*t7ed;p*_m;4ExK#h@&]>"
    "_>@kXQtMacfD.m-VAb8;IReM3$wf0''hra*so568'Ip&vRs849'MRYSp%:t:h5qSgwpEr$B>Q,;s(C#$)`svQuF$##-D,##,g68@2[T;.XSdN9Qe)rpt._K-#5wF)sP'##p#C0c%-Gb%"
    "hd+<-j'Ai*x&&HMkT]C'OSl##5RG[JXaHN;d'uA#x._U;.`PU@(Z3dt4r152@:v,'R.Sj'w#0<-;kPI)FfJ&#AYJ&#//)>-k=m=*XnK$>=)72L]0I%>.G690a:$##<,);?;72#?x9+d;"
    "^V'9;jY@;)br#q^YQpx:X#Te$Z^'=-=bGhLf:D6&bNwZ9-ZD#n^9HhLMr5G;']d&6'wYmTFmL<LD)F^%[tC'8;+9E#C$g%#5Y>q9wI>P(9mI[>kC-ekLC/R&CH+s'B;K-M6$EB%is00:"
    "+A4[7xks.LrNk0&E)wILYF@2L'0Nb$+pv<(2.768/FrY&h$^3i&@+G%JT'<-,v`3;_)I9M^AE]CN?Cl2AZg+%4iTpT3<n-&%H%b<FDj2M<hH=&Eh<2Len$b*aTX=-8QxN)k11IM1c^j%"
    "9s<L<NFSo)B?+<-(GxsF,^-Eh@$4dXhN$+#rxK8'je'D7k`e;)2pYwPA'_p9&@^18ml1^[@g4t*[JOa*[=Qp7(qJ_oOL^('7fB&Hq-:sf,sNj8xq^>$U4O]GKx'm9)b@p7YsvK3w^YR-"
    "CdQ*:Ir<($u&)#(&?L9Rg3H)4fiEp^iI9O8KnTj,]H?D*r7'M;PwZ9K0E^k&-cpI;.p/6_vwoFMV<->#%Xi.LxVnrU(4&8/P+:hLSKj$#U%]49t'I:rgMi'FL@a:0Y-uA[39',(vbma*"
    "hU%<-SRF`Tt:542R_VV$p@[p8DV[A,?1839FWdF<TddF<9Ah-6&9tWoDlh]&1SpGMq>Ti1O*H&#(AL8[_P%.M>v^-))qOT*F5Cq0`Ye%+$B6i:7@0IX<N+T+0MlMBPQ*Vj>SsD<U4JHY"
    "8kD2)2fU/M#$e.)T4,_=8hLim[&);?UkK'-x?'(:siIfL<$pFM`i<?%W(mGDHM%>iWP,##P`%/L<eXi:@Z9C.7o=@(pXdAO/NLQ8lPl+HPOQa8wD8=^GlPa8TKI1CjhsCTSLJM'/Wl>-"
    "S(qw%sf/@%#B6;/U7K]uZbi^Oc^2n<bhPmUkMw>%t<)'mEVE''n`WnJra$^TKvX5B>;_aSEK',(hwa0:i4G?.Bci.(X[?b*($,=-n<.Q%`(X=?+@Am*Js0&=3bh8K]mL<LoNs'6,'85`"
    "0?t/'_U59@]ddF<#LdF<eWdF<OuN/45rY<-L@&#+fm>69=Lb,OcZV/);TTm8VI;?%OtJ<(b4mq7M6:u?KRdF<gR@2L=FNU-<b[(9c/ML3m;Z[$oF3g)GAWqpARc=<ROu7cL5l;-[A]%/"
    "+fsd;l#SafT/f*W]0=O'$(Tb<[)*@e775R-:Yob%g*>l*:xP?Yb.5)%w_I?7uk5JC+FS(m#i'k.'a0i)9<7b'fs'59hq$*5Uhv##pi^8+hIEBF`nvo`;'l0.^S1<-wUK2/Coh58KKhLj"
    "M=SO*rfO`+qC`W-On.=AJ56>>i2@2LH6A:&5q`?9I3@@'04&p2/LVa*T-4<-i3;M9UvZd+N7>b*eIwg:CC)c<>nO&#<IGe;__.thjZl<%w(Wk2xmp4Q@I#I9,DF]u7-P=.-_:YJ]aS@V"
    "?6*C()dOp7:WL,b&3Rg/.cmM9&r^>$(>.Z-I&J(Q0Hd5Q%7Co-b`-c<N(6r@ip+AurK<m86QIth*#v;-OBqi+L7wDE-Ir8K['m+DDSLwK&/.?-V%U_%3:qKNu$_b*B-kp7NaD'QdWQPK"
    "Yq[@>P)hI;*_F]u`Rb[.j8_Q/<&>uu+VsH$sM9TA%?)(vmJ80),P7E>)tjD%2L=-t#fK[%`v=Q8<FfNkgg^oIbah*#8/Qt$F&:K*-(N/'+1vMB,u()-a.VUU*#[e%gAAO(S>WlA2);Sa"
    ">gXm8YB`1d@K#n]76-a$U,mF<fX]idqd)<3,]J7JmW4`6]uks=4-72L(jEk+:bJ0M^q-8Dm_Z?0olP1C9Sa&H[d&c$ooQUj]Exd*3ZM@-WGW2%s',B-_M%>%Ul:#/'xoFM9QX-$.QN'>"
    "[%$Z$uF6pA6Ki2O5:8w*vP1<-1`[G,)-m#>0`P&#eb#.3i)rtB61(o'$?X3B</R90;eZ]%Ncq;-Tl]#F>2Qft^ae_5tKL9MUe9b*sLEQ95C&`=G?@Mj=wh*'3E>=-<)Gt*Iw)'QG:`@I"
    "wOf7&]1i'S01B+Ev/Nac#9S;=;YQpg_6U`*kVY39xK,[/6Aj7:'1Bm-_1EYfa1+o&o4hp7KN_Q(OlIo@S%;jVdn0'1<Vc52=u`3^o-n1'g4v58Hj&6_t7$##?M)c<$bgQ_'SY((-xkA#"
    "Y(,p'H9rIVY-b,'%bCPF7.J<Up^,(dU1VY*5#WkTU>h19w,WQhLI)3S#f$2(eb,jr*b;3Vw]*7NH%$c4Vs,eD9>XW8?N]o+(*pgC%/72LV-u<Hp,3@e^9UB1J+ak9-TN/mhKPg+AJYd$"
    "MlvAF_jCK*.O-^(63adMT->W%iewS8W6m2rtCpo'RS1R84=@paTKt)>=%&1[)*vp'u+x,VrwN;&]kuO9JDbg=pO$J*.jVe;u'm0dr9l,<*wMK*Oe=g8lV_KEBFkO'oU]^=[-792#ok,)"
    "i]lR8qQ2oA8wcRCZ^7w/Njh;?.stX?Q1>S1q4Bn$)K1<-rGdO'$Wr.Lc.CG)$/*JL4tNR/,SVO3,aUw'DJN:)Ss;wGn9A32ijw%FL+Z0Fn.U9;reSq)bmI32U==5ALuG&#Vf1398/pVo"
    "1*c-(aY168o<`JsSbk-,1N;$>0:OUas(3:8Z972LSfF8eb=c-;>SPw7.6hn3m`9^Xkn(r.qS[0;T%&Qc=+STRxX'q1BNk3&*eu2;&8q$&x>Q#Q7^Tf+6<(d%ZVmj2bDi%.3L2n+4W'$P"
    "iDDG)g,r%+?,$@?uou5tSe2aN_AQU*<h`e-GI7)?OK2A.d7_c)?wQ5AS@DL3r#7fSkgl6-++D:'A,uq7SvlB$pcpH'q3n0#_%dY#xCpr-l<F0NR@-##FEV6NTF6##$l84N1w?AO>'IAO"
    "URQ##V^Fv-XFbGM7Fl(N<3DhLGF%q.1rC$#:T__&Pi68%0xi_&[qFJ(77j_&JWoF.V735&T,[R*:xFR*K5>>#`bW-?4Ne_&6Ne_&6Ne_&n`kr-#GJcM6X;uM6X;uM(.a..^2TkL%oR(#"
    ";u.T%fAr%4tJ8&><1=GHZ_+m9/#H1F^R#SC#*N=BA9(D?v[UiFY>>^8p,KKF.W]L29uLkLlu/+4T<XoIB&hx=T1PcDaB&;HH+-AFr?(m9HZV)FKS8JCw;SD=6[^/DZUL`EUDf]GGlG&>"
    "w$)F./^n3+rlo+DB;5sIYGNk+i1t-69Jg--0pao7Sm#K)pdHW&;LuDNH@H>#/X-TI(;P>#,Gc>#0Su>#4`1?#8lC?#<xU?#@.i?#D:%@#HF7@#LRI@#P_[@#Tkn@#Xw*A#]-=A#a9OA#"
    "d<F&#*;G##.GY##2Sl##6`($#:l:$#>xL$#B.`$#F:r$#JF.%#NR@%#R_R%#Vke%#Zww%#_-4&#3^Rh%Sflr-k'MS.o?.5/sWel/wpEM0%3'/1)K^f1-d>G21&v(35>V`39V7A4=onx4"
    "A1OY5EI0;6Ibgr6M$HS7Q<)58C5w,;WoA*#[%T*#`1g*#d=#+#hI5+#lUG+#pbY+#tnl+#x$),#&1;,#*=M,#.I`,#2Ur,#6b.-#;w[H#iQtA#m^0B#qjBB#uvTB##-hB#'9$C#+E6C#"
    "/QHC#3^ZC#7jmC#;v)D#?,<D#C8ND#GDaD#KPsD#O]/E#g1A5#KA*1#gC17#MGd;#8(02#L-d3#rWM4#Hga1#,<w0#T.j<#O#'2#CYN1#qa^:#_4m3#o@/=#eG8=#t8J5#`+78#4uI-#"
    "m3B2#SB[8#Q0@8#i[*9#iOn8#1Nm;#^sN9#qh<9#:=x-#P;K2#$%X9#bC+.#Rg;<#mN=.#MTF.#RZO.#2?)4#Y#(/#[)1/#b;L/#dAU/#0Sv;#lY$0#n`-0#sf60#(F24#wrH0#%/e0#"
    "TmD<#%JSMFove:CTBEXI:<eh2g)B,3h2^G3i;#d3jD>)4kMYD4lVu`4m`:&5niUA5@(A5BA1]PBB:xlBCC=2CDLXMCEUtiCf&0g2'tN?PGT4CPGT4CPGT4CPGT4CPGT4CPGT4CPGT4CP"
    "GT4CPGT4CPGT4CPGT4CPGT4CPGT4CP-qekC`.9kEg^+F$kwViFJTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5KTB&5o,^<-28ZI'O?;xp"
    "O?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xpO?;xp;7q-#lLYI:xvD=#";

plFont*
pl_draw_add_default_font(plFontAtlas* ptAtlas)
{

    void* pData = NULL;

    int iCompressedTTFSize = (((int)strlen(gcPtrDefaultFontCompressed) + 4) / 5) * 4;
    void* pCompressedTTF = PL_ALLOC((size_t)iCompressedTTFSize);
    pl__decode85((const unsigned char*)gcPtrDefaultFontCompressed, (unsigned char*)pCompressedTTF);

    const uint32_t uDecompressedSize = pl__draw_decompress_length((const unsigned char*)pCompressedTTF);
    pData = (unsigned char*)PL_ALLOC(uDecompressedSize);
    pl__draw_decompress((unsigned char*)pData, (const unsigned char*)pCompressedTTF, (int)iCompressedTTFSize);

    PL_FREE(pCompressedTTF);

    static const plFontRange tRange = {
        .iFirstCodePoint = 0x0020,
        .uCharCount = 0x00FF - 0x0020
    };

    plFontConfig tFontConfig = {
        .bSdf           = false,
        .fSize          = 13.0f,
        .uHOverSampling = 1,
        .uVOverSampling = 1,
        .ucOnEdgeValue  = 255,
        .iSdfPadding    = 1,
        .ptRanges       = &tRange,
        .uRangeCount    = 1
    };
    
    plFont* ptFont = pl_draw_add_font_from_memory_ttf(ptAtlas, tFontConfig, pData);
    return ptFont;
}

plBindGroupHandle
pl_draw_create_bind_group_for_texture(plTextureHandle tTexture)
{
    const plBindGroupLayoutDesc tDrawingBindGroup = {
        .atTextureBindings = { 
            {.uSlot = 0, .eStages = PL_SHADER_STAGE_FRAGMENT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
        }
    };
    const plBindGroupDesc tSamplerBindGroupDesc = {
        .ptPool      = gptDrawCtx->ptBindGroupPool,
        .tLayout     = gptDrawCtx->tTextureBindGroupLayout,
        .pcDebugName = "draw texture bind group"
    };
    plBindGroupHandle tBindGroup = gptGfx->create_bind_group(gptDrawCtx->ptDevice, &tSamplerBindGroupDesc);

    const plBindGroupUpdateData tBGData = {
            .atTextureBindings = {
            {
                .tTexture = tTexture,
                .uSlot    = 0,
                .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };

    gptGfx->update_bind_group(gptDrawCtx->ptDevice, tBindGroup, &tBGData);

    return tBindGroup;
}

static void
pl__use_nearest_sampler(const plDrawList2D* ptDrawlist, const plDrawCommand* tCmd)
{
    gptDrawCtx->tCurrentSamplerBindGroup = gptDrawCtx->tNearSamplerBindGroup;
}

void
pl_draw_use_nearest_sampler(plDrawLayer2D* ptLayer)
{
    pl_add_2d_callback(ptLayer, pl__use_nearest_sampler, NULL, 0);
}

void
pl_draw_use_linear_sampler(plDrawLayer2D* ptLayer)
{
    pl_add_2d_callback(ptLayer, plDrawCallbackResetRenderState, NULL, 0);
}

void
pl_draw_submit_2d_drawlist(plDrawList2D* ptDrawlist, plCommandBuffer* ptCommandBuffer, float fWidth, float fHeight, uint32_t uMSAASampleCount, const plRenderAttachmentInfo* ptFormatInfo)
{
    gptGfx->set_depth_bias(ptCommandBuffer, 0.0f, 0.0f, 0.0f);

    // prepare drawlist
    uint32_t uGlobalIdxBufferIndexOffset = 0u;
    const uint32_t uLayerCount = pl_sb_size(ptDrawlist->_sbtSubmittedLayers);
    for(uint32_t i = 0; i < uLayerCount; i++)
    {
        plDrawLayer2D* ptLayer = ptDrawlist->_sbtSubmittedLayers[i];

        const uint32_t uCmdCount = pl_sb_size(ptLayer->sbtCommandBuffer);

        for(uint32_t j = 0; j < uCmdCount; j++)
        {
            plDrawCommand tCommand = ptLayer->sbtCommandBuffer[j];

            // Convert layer-local index offset to drawlist-global offset.
            tCommand.uIndexOffset += uGlobalIdxBufferIndexOffset;

            pl__draw_append_draw_command(ptDrawlist, tCommand);
        }

        uGlobalIdxBufferIndexOffset += pl_sb_size(ptLayer->sbuIndexBuffer);
    }

    if(pl_sb_size(ptDrawlist->sbtVertexBuffer) == 0u)
        return;

    PL_DRAW_STAT("draw / 2D lists", 1);
    PL_DRAW_STAT("draw / 2D uploaded vertices", pl_sb_size(ptDrawlist->sbtVertexBuffer));
    gptGfx->push_debug_group(ptCommandBuffer, "2D Draw", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

    plDevice* ptDevice = gptDrawCtx->ptDevice;

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~vertex buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // ensure gpu vertex buffer size is adequate
    const uint32_t uVtxBufSzNeeded = sizeof(plDrawVertex) * pl_sb_size(ptDrawlist->sbtVertexBuffer);

    plBufferInfo* ptBufferInfo = &gptDrawCtx->atBufferInfo[uFrameIdx];

    // space left in vertex buffer
    const uint32_t uAvailableVertexBufferSpace = ptBufferInfo->uVertexBufferSize - ptBufferInfo->uVertexBufferOffset;

    // grow buffer if not enough room
    if(uVtxBufSzNeeded >= uAvailableVertexBufferSpace)
    {

        gptGfx->queue_buffer_for_deletion(ptDevice, ptBufferInfo->tVertexBuffer);

        const plBufferDesc tBufferDesc = {
            .eUsage     = PL_BUFFER_USAGE_VERTEX,
            .szByteSize = pl_max(ptBufferInfo->uVertexBufferSize * 2, uVtxBufSzNeeded + uAvailableVertexBufferSpace),
            .pcDebugName = "2D Draw Vertex Buffer"
        };
        PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, ptBufferInfo->uVertexBufferSize, (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
        ptBufferInfo->uVertexBufferSize = (uint32_t)tBufferDesc.szByteSize;
        ptBufferInfo->uVertexBufferOffset = 0;

        ptBufferInfo->tVertexBuffer = pl__create_staging_buffer(&tBufferDesc, "draw vtx buffer", uFrameIdx);
    }

    // vertex GPU data transfer
    plBuffer* ptVertexBuffer = gptGfx->get_buffer(ptDevice, ptBufferInfo->tVertexBuffer);
    char* pucMappedVertexBufferLocation = ptVertexBuffer->tMemoryAllocation.pHostMapped;
    size_t tVertexCopySize = sizeof(plDrawVertex) * pl_sb_size(ptDrawlist->sbtVertexBuffer);
    memcpy(&pucMappedVertexBufferLocation[ptBufferInfo->uVertexBufferOffset], ptDrawlist->sbtVertexBuffer, tVertexCopySize);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~index buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // ensure gpu index buffer size is adequate
    const uint32_t uIdxBufSzNeeded = ptDrawlist->uIndexBufferByteSize;

    // space left in index buffer
    const uint32_t uAvailableIndexBufferSpace = gptDrawCtx->auIndexBufferSize[uFrameIdx] - gptDrawCtx->auIndexBufferOffset[uFrameIdx];

    if(uIdxBufSzNeeded >= uAvailableIndexBufferSpace)
    {
        gptGfx->queue_buffer_for_deletion(ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);

        const plBufferDesc tBufferDesc = {
            .eUsage     = PL_BUFFER_USAGE_INDEX,
            .szByteSize = pl_max(gptDrawCtx->auIndexBufferSize[uFrameIdx] * 2, uIdxBufSzNeeded + uAvailableIndexBufferSpace),
            .pcDebugName = "Draw Index Buffer"
        };
        PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "(2D) Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, gptDrawCtx->auIndexBufferSize[uFrameIdx], (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
        gptDrawCtx->auIndexBufferSize[uFrameIdx] = (uint32_t)tBufferDesc.szByteSize;

        gptDrawCtx->atIndexBuffer[uFrameIdx] = pl__create_staging_buffer(&tBufferDesc, "draw idx buffer", uFrameIdx);
        gptDrawCtx->auIndexBufferOffset[uFrameIdx] = 0;
    }

    // index GPU data transfer
    plBuffer* ptIndexBuffer = gptGfx->get_buffer(ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);
    char* pucMappedIndexBufferLocation = ptIndexBuffer->tMemoryAllocation.pHostMapped;
    memcpy(&pucMappedIndexBufferLocation[gptDrawCtx->auIndexBufferOffset[uFrameIdx]], ptDrawlist->sbuIndexBuffer, uIdxBufSzNeeded);

    const int32_t iVertexOffset = ptBufferInfo->uVertexBufferOffset / sizeof(plDrawVertex);
    const int32_t iIndexOffset = gptDrawCtx->auIndexBufferOffset[uFrameIdx] / sizeof(uint32_t);

    const plPipelineEntry* ptEntry = pl__get_2d_pipeline(uMSAASampleCount, ptFormatInfo);

    const plVec2 tClipScale = gptIOI->get_io()->tMainFramebufferScale;

    const float fScale[] = { 2.0f / fWidth, 2.0f / fHeight};

    fWidth = fWidth * tClipScale.x;
    fHeight = fHeight * tClipScale.y;
    
    // const plVec2 tClipScale = {1.0f, 1.0f};
    // const plVec2 tClipScale = ptCtx->tFrameBufferScale;
    
    const float fTranslate[] = {-1.0f, -1.0f};
    plShaderHandle tCurrentShader = ptEntry->tRegularPipeline;

    typedef struct _plDrawDynamicData
    {
        plVec2 uScale;
        plVec2 uTranslate;
    } plDrawDynamicData;

    plDynamicBinding tDynamicBinding = pl_allocate_dynamic_data(gptGfx, ptDevice, &gptDrawCtx->tCurrentDynamicDataBlock, sizeof(plDrawDynamicData));

    plDrawDynamicData* ptDynamicData = (plDrawDynamicData*)tDynamicBinding.pcData;
    ptDynamicData->uScale.x = fScale[0];
    ptDynamicData->uScale.y = fScale[1];
    ptDynamicData->uTranslate.x = -1.0f;
    ptDynamicData->uTranslate.y = -1.0f;

    bool bSdf = false;

    plRenderViewport tViewport = {
        .fWidth  = fWidth,
        .fHeight = fHeight,
        .fMaxDepth = 1.0f
    };

    gptGfx->set_viewport(ptCommandBuffer, &tViewport);
    gptGfx->bind_vertex_buffer(ptCommandBuffer, ptBufferInfo->tVertexBuffer);
    gptGfx->bind_shader(ptCommandBuffer, tCurrentShader);

    const uint32_t uCmdCount = pl_sb_size(ptDrawlist->sbtDrawCommands);
    for(uint32_t i = 0u; i < uCmdCount; i++)
    {
        plDrawCommand cmd = ptDrawlist->sbtDrawCommands[i];

        if(cmd.bSdf && !bSdf)
        {
            gptGfx->bind_shader(ptCommandBuffer, ptEntry->tSecondaryPipeline);
            tCurrentShader = ptEntry->tSecondaryPipeline;
            bSdf = true;
        }
        else if(!cmd.bSdf && bSdf)
        {
            gptGfx->bind_shader(ptCommandBuffer, ptEntry->tRegularPipeline);
            tCurrentShader = ptEntry->tRegularPipeline;
            bSdf = false;
        }

        if(cmd.tUserCallback != NULL)
        {
            if(cmd.tUserCallback == plDrawCallbackResetRenderState)
            {
                gptGfx->set_viewport(ptCommandBuffer, &tViewport);
                gptGfx->bind_vertex_buffer(ptCommandBuffer, ptBufferInfo->tVertexBuffer);
                gptGfx->bind_shader(ptCommandBuffer, tCurrentShader);
                gptDrawCtx->tCurrentSamplerBindGroup = gptDrawCtx->tFontSamplerBindGroup;
                
            }
            else
                cmd.tUserCallback(ptDrawlist, &cmd);
        }
        else
        {

            if(pl_rect_width(&cmd.tClip) == 0)
            {
                const plScissor tScissor = {
                    .uWidth = (uint32_t)(fWidth),
                    .uHeight = (uint32_t)(fHeight),
                };
                gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
            }
            else
            {

                cmd.tClip.tMin.x = tClipScale.x * cmd.tClip.tMin.x;
                cmd.tClip.tMax.x = tClipScale.x * cmd.tClip.tMax.x;
                cmd.tClip.tMin.y = tClipScale.y * cmd.tClip.tMin.y;
                cmd.tClip.tMax.y = tClipScale.y * cmd.tClip.tMax.y;

                // clamp to viewport
                if (cmd.tClip.tMin.x < 0.0f)   { cmd.tClip.tMin.x = 0.0f; }
                if (cmd.tClip.tMin.y < 0.0f)   { cmd.tClip.tMin.y = 0.0f; }
                if (cmd.tClip.tMax.x > fWidth)  { cmd.tClip.tMax.x = (float)fWidth; }
                if (cmd.tClip.tMax.y > fHeight) { cmd.tClip.tMax.y = (float)fHeight; }
                if (cmd.tClip.tMax.x <= cmd.tClip.tMin.x || cmd.tClip.tMax.y <= cmd.tClip.tMin.y)
                    continue;

                const plScissor tScissor = {
                    .iOffsetX  = (uint32_t) (cmd.tClip.tMin.x < 0 ? 0 : cmd.tClip.tMin.x),
                    .iOffsetY  = (uint32_t) (cmd.tClip.tMin.y < 0 ? 0 : cmd.tClip.tMin.y),
                    .uWidth    = (uint32_t)pl_rect_width(&cmd.tClip),
                    .uHeight   = (uint32_t)pl_rect_height(&cmd.tClip)
                };
                gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
            }

            plBindGroupHandle tTexture = {.uData = cmd.tTextureId};
            plBindGroupHandle atBindGroups[] = {
                cmd.bLinearSampler ? gptDrawCtx->tFontSamplerBindGroup : gptDrawCtx->tCurrentSamplerBindGroup,
                tTexture
            };
            gptGfx->bind_graphics_bind_groups(ptCommandBuffer, tCurrentShader, 0, 2, atBindGroups, 1, &tDynamicBinding);

            const plDrawIndex tDraw = {
                .tIndexBuffer   = gptDrawCtx->atIndexBuffer[uFrameIdx],
                .uIndexCount    = cmd.uElementCount,
                .uIndexStart    = cmd.uIndexOffset + iIndexOffset,
                .uInstance      = 0,
                .uInstanceCount = 1,
                .uVertexStart   = iVertexOffset
            };
            PL_DRAW_STAT("draw / 2D draw calls", 1);
            PL_DRAW_STAT("draw / 2D submitted triangles", cmd.uElementCount / 3);
            gptGfx->draw_indexed(ptCommandBuffer, 1, &tDraw);
        }
    }

    PL_DRAW_STAT("draw / uploaded bytes", (double)uVtxBufSzNeeded + uIdxBufSzNeeded);

    // bump vertex & index buffer offset
    ptBufferInfo->uVertexBufferOffset += uVtxBufSzNeeded;
    gptDrawCtx->auIndexBufferOffset[uFrameIdx] += uIdxBufSzNeeded;

    gptGfx->pop_debug_group(ptCommandBuffer);
}

// Geometry is append-only between resets, so byte counts identify changes.
// Replace submitted buffers instead of overwriting data used by in-flight draws.
static void
pl__submit_persistent_3d_geometry(plDrawList3D* ptDrawlist, plCommandBuffer* ptCommandBuffer, const plPipelineEntry* ptEntry, const plDraw3DData* ptData)
{
    plDevice* ptDevice = gptDrawCtx->ptDevice;
    for(uint32_t i = 0; i < 2; i++)
    {
        const void* pVertices = i ? (void*)ptDrawlist->sbtLineVertexBuffer : (void*)ptDrawlist->sbtSolidVertexBuffer;
        const uint32_t* puIndices = i ? ptDrawlist->sbtLineIndexBuffer : ptDrawlist->sbtSolidIndexBuffer;
        const uint32_t uVertexBytes = i ? sizeof(plDrawVertex3DLine) * pl_sb_size(ptDrawlist->sbtLineVertexBuffer) : sizeof(plDrawVertex3DSolid) * pl_sb_size(ptDrawlist->sbtSolidVertexBuffer);
        const uint32_t uIndexBytes = sizeof(uint32_t) * pl_sb_size(puIndices);
        if(!uVertexBytes || !uIndexBytes)
            continue;
        plDraw3DBufferCache* ptCache = &ptDrawlist->atBufferCache[i];
        if(ptCache->uVertexBytes != uVertexBytes || ptCache->uIndexBytes != uIndexBytes)
        {
            if(ptCache->uVertexBytes)
                gptGfx->queue_buffer_for_deletion(ptDevice, ptCache->tVertexBuffer);
            if(ptCache->uIndexBytes)
                gptGfx->queue_buffer_for_deletion(ptDevice, ptCache->tIndexBuffer);
            const plBufferDesc tVertexDesc = {
                .eUsage      = PL_BUFFER_USAGE_VERTEX,
                .szByteSize  = uVertexBytes,
                .pcDebugName = "Persistent 3D Draw Vertices"
            };
            const plBufferDesc tIndexDesc = {
                .eUsage      = PL_BUFFER_USAGE_INDEX,
                .szByteSize  = uIndexBytes,
                .pcDebugName = "Persistent 3D Draw Indices"
            };
            ptCache->tVertexBuffer = pl__create_staging_buffer(&tVertexDesc, tVertexDesc.pcDebugName, i);
            ptCache->tIndexBuffer = pl__create_staging_buffer(&tIndexDesc, tIndexDesc.pcDebugName, i);
            memcpy(gptGfx->get_buffer(ptDevice, ptCache->tVertexBuffer)->tMemoryAllocation.pHostMapped, pVertices, uVertexBytes);
            memcpy(gptGfx->get_buffer(ptDevice, ptCache->tIndexBuffer)->tMemoryAllocation.pHostMapped, puIndices, uIndexBytes);
            ptCache->uVertexBytes = uVertexBytes;
            ptCache->uIndexBytes = uIndexBytes;
            PL_DRAW_STAT("draw / uploaded bytes", (double)uVertexBytes + uIndexBytes);
        }
        plDynamicBinding tDynamic = pl_allocate_dynamic_data(gptGfx, ptDevice, &gptDrawCtx->tCurrentDynamicDataBlock, sizeof(*ptData));
        memcpy(tDynamic.pcData, ptData, sizeof(*ptData));
        const plShaderHandle tShader = i ? ptEntry->tSecondaryPipeline : ptEntry->tRegularPipeline;
        gptGfx->bind_vertex_buffer(ptCommandBuffer, ptCache->tVertexBuffer);
        gptGfx->bind_shader(ptCommandBuffer, tShader);
        gptGfx->bind_graphics_bind_groups(ptCommandBuffer, tShader, 0, 0, NULL, 1, &tDynamic);
        const plDrawIndex tDrawIndex = {
            .tIndexBuffer   = ptCache->tIndexBuffer,
            .uIndexCount    = uIndexBytes / sizeof(uint32_t),
            .uInstanceCount = 1
        };
        PL_DRAW_STAT("draw / 3D draw calls", 1);
        PL_DRAW_STAT("draw / 3D submitted triangles", tDrawIndex.uIndexCount / 3);
        gptGfx->draw_indexed(ptCommandBuffer, 1, &tDrawIndex);
    }
}

void
pl_draw_submit_3d_drawlist_relative(plDrawList3D* ptDrawlist, plCommandBuffer* ptCommandBuffer, float fWidth, float fHeight, const plMat4* ptMVP, plVec3d tOrigin, plDrawFlags tFlags, uint32_t uMSAASampleCount, const plRenderAttachmentInfo* ptFormatInfo)
{
    gptGfx->push_debug_group(ptCommandBuffer, "3D Draw", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

    plDevice* ptDevice = gptDrawCtx->ptDevice;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    const plPipelineEntry* ptEntry = pl__get_3d_pipeline(uMSAASampleCount, tFlags, ptFormatInfo);

    plDraw3DData tData = {
        .tMVP    = *ptMVP,
        .fAspect = fWidth / fHeight
    };

    for(uint32_t i = 0; i < 3; i++)
    {
        tData.tOriginHigh.d[i] = (float)tOrigin.d[i];
        tData.tOriginLow.d[i] = (float)(tOrigin.d[i] - tData.tOriginHigh.d[i]);
    }

    const plScissor tScissor = {
        .uWidth  = (uint32_t)fWidth,
        .uHeight = (uint32_t)fHeight
    };

    const plRenderViewport tViewport = {
        .fWidth    = fWidth,
        .fHeight   = fHeight,
        .fMaxDepth = 1.0f
    };

    gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
    gptGfx->set_viewport(ptCommandBuffer, &tViewport);

    // regular 3D
    if(ptDrawlist->tFlags & PL_DRAW_LIST_3D_FLAG_PERSISTENT)
        pl__submit_persistent_3d_geometry(ptDrawlist, ptCommandBuffer, ptEntry, &tData);

    if(!(ptDrawlist->tFlags & PL_DRAW_LIST_3D_FLAG_PERSISTENT) && pl_sb_size(ptDrawlist->sbtSolidVertexBuffer) > 0)
    {
        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~vertex buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        // ensure gpu vertex buffer size is adequate
        const uint32_t uVtxBufSzNeeded = sizeof(plDrawVertex3DSolid) * pl_sb_size(ptDrawlist->sbtSolidVertexBuffer);

        plBufferInfo* ptBufferInfo = &gptDrawCtx->at3DBufferInfo[uFrameIdx];

        // space left in vertex buffer
        const uint32_t uAvailableVertexBufferSpace = ptBufferInfo->uVertexBufferSize - ptBufferInfo->uVertexBufferOffset;

        // grow buffer if not enough room
        if(uVtxBufSzNeeded >= uAvailableVertexBufferSpace)
        {

            gptGfx->queue_buffer_for_deletion(ptDevice, ptBufferInfo->tVertexBuffer);

            const plBufferDesc tBufferDesc = {
                .eUsage     = PL_BUFFER_USAGE_VERTEX,
                .szByteSize = pl_max(ptBufferInfo->uVertexBufferSize * 2, uVtxBufSzNeeded + uAvailableVertexBufferSpace),
                .pcDebugName = "3D Draw Vertex Buffer"
            };
            PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, ptBufferInfo->uVertexBufferSize, (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
            ptBufferInfo->uVertexBufferSize = (uint32_t)tBufferDesc.szByteSize;
            ptBufferInfo->uVertexBufferOffset = 0;

            ptBufferInfo->tVertexBuffer = pl__create_staging_buffer(&tBufferDesc, "3d draw vtx buffer", uFrameIdx);
        }

        // vertex GPU data transfer
        plBuffer* ptVertexBuffer = gptGfx->get_buffer(ptDevice, ptBufferInfo->tVertexBuffer);
        char* pucMappedVertexBufferLocation = ptVertexBuffer->tMemoryAllocation.pHostMapped;
        memcpy(&pucMappedVertexBufferLocation[ptBufferInfo->uVertexBufferOffset], ptDrawlist->sbtSolidVertexBuffer, sizeof(plDrawVertex3DSolid) * pl_sb_size(ptDrawlist->sbtSolidVertexBuffer));

        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~index buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        // ensure gpu index buffer size is adequate
        const uint32_t uIdxBufSzNeeded = sizeof(uint32_t) * pl_sb_size(ptDrawlist->sbtSolidIndexBuffer);

        // space left in index buffer
        const uint32_t uAvailableIndexBufferSpace = gptDrawCtx->auIndexBufferSize[uFrameIdx] - gptDrawCtx->auIndexBufferOffset[uFrameIdx];

        if(uIdxBufSzNeeded >= uAvailableIndexBufferSpace)
        {
            gptGfx->queue_buffer_for_deletion(gptDrawCtx->ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);

            const plBufferDesc tBufferDesc = {
                .eUsage     = PL_BUFFER_USAGE_INDEX,
                .szByteSize = pl_max(gptDrawCtx->auIndexBufferSize[uFrameIdx] * 2, uIdxBufSzNeeded + uAvailableIndexBufferSpace),
                .pcDebugName = "Draw Index Buffer"
            };
            PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "(3D) Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, gptDrawCtx->auIndexBufferSize[uFrameIdx], (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
            gptDrawCtx->auIndexBufferSize[uFrameIdx] = (uint32_t)tBufferDesc.szByteSize;

            gptDrawCtx->atIndexBuffer[uFrameIdx] = pl__create_staging_buffer(&tBufferDesc, "3d draw idx buffer", uFrameIdx);
            gptDrawCtx->auIndexBufferOffset[uFrameIdx] = 0;
        }

        // index GPU data transfer
        plBuffer* ptIndexBuffer = gptGfx->get_buffer(ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);
        char* pucMappedIndexBufferLocation = ptIndexBuffer->tMemoryAllocation.pHostMapped;
        memcpy(&pucMappedIndexBufferLocation[gptDrawCtx->auIndexBufferOffset[uFrameIdx]], ptDrawlist->sbtSolidIndexBuffer, sizeof(uint32_t) * pl_sb_size(ptDrawlist->sbtSolidIndexBuffer));

        plDynamicBinding tSolidDynamicData = pl_allocate_dynamic_data(gptGfx, ptDevice, &gptDrawCtx->tCurrentDynamicDataBlock, sizeof(tData));
        memcpy(tSolidDynamicData.pcData, &tData, sizeof(tData));

        gptGfx->bind_vertex_buffer(ptCommandBuffer, ptBufferInfo->tVertexBuffer);
        gptGfx->bind_shader(ptCommandBuffer, ptEntry->tRegularPipeline);
        gptGfx->bind_graphics_bind_groups(ptCommandBuffer, ptEntry->tRegularPipeline, 0, 0, NULL, 1, &tSolidDynamicData);

        const int32_t iVertexOffset = ptBufferInfo->uVertexBufferOffset / sizeof(plDrawVertex3DSolid);
        const int32_t iIndexOffset = gptDrawCtx->auIndexBufferOffset[uFrameIdx] / sizeof(uint32_t);

        const plDrawIndex tDrawIndex = {
            .tIndexBuffer = gptDrawCtx->atIndexBuffer[uFrameIdx],
            .uIndexCount = pl_sb_size(ptDrawlist->sbtSolidIndexBuffer),
            .uIndexStart = iIndexOffset,
            .uInstance = 0,
            .uInstanceCount = 1,
            .uVertexStart = iVertexOffset
        };

        PL_DRAW_STAT("draw / 3D draw calls", 1);
        PL_DRAW_STAT("draw / 3D submitted triangles", tDrawIndex.uIndexCount / 3);
        PL_DRAW_STAT("draw / uploaded bytes", (double)uVtxBufSzNeeded + uIdxBufSzNeeded);
        gptGfx->draw_indexed(ptCommandBuffer, 1, &tDrawIndex);
        
        // bump vertex & index buffer offset
        ptBufferInfo->uVertexBufferOffset += uVtxBufSzNeeded;
        gptDrawCtx->auIndexBufferOffset[uFrameIdx] += uIdxBufSzNeeded;
    }

    // 3D lines
    if(!(ptDrawlist->tFlags & PL_DRAW_LIST_3D_FLAG_PERSISTENT) && pl_sb_size(ptDrawlist->sbtLineVertexBuffer) > 0u)
    {
        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~vertex buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        // ensure gpu vertex buffer size is adequate
        const uint32_t uVtxBufSzNeeded = sizeof(plDrawVertex3DLine) * pl_sb_size(ptDrawlist->sbtLineVertexBuffer);

        plBufferInfo* ptBufferInfo = &gptDrawCtx->atLineBufferInfo[uFrameIdx];

        // space left in vertex buffer
        const uint32_t uAvailableVertexBufferSpace = ptBufferInfo->uVertexBufferSize - ptBufferInfo->uVertexBufferOffset;

        // grow buffer if not enough room
        if(uVtxBufSzNeeded >= uAvailableVertexBufferSpace)
        {
            gptGfx->queue_buffer_for_deletion(ptDevice, ptBufferInfo->tVertexBuffer);

            const plBufferDesc tBufferDesc = {
                .eUsage     = PL_BUFFER_USAGE_VERTEX,
                .szByteSize = pl_max(ptBufferInfo->uVertexBufferSize * 2, uVtxBufSzNeeded + uAvailableVertexBufferSpace),
                .pcDebugName = "3D Lines Vertex Buffer"
            };
            PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, ptBufferInfo->uVertexBufferSize, (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
            ptBufferInfo->uVertexBufferSize = (uint32_t)tBufferDesc.szByteSize;
            ptBufferInfo->uVertexBufferOffset = 0;
            ptBufferInfo->tVertexBuffer = pl__create_staging_buffer(&tBufferDesc, "draw vtx buffer", uFrameIdx);
        }

        // vertex GPU data transfer
        plBuffer* ptVertexBuffer = gptGfx->get_buffer(ptDevice, ptBufferInfo->tVertexBuffer);
        char* pucMappedVertexBufferLocation = ptVertexBuffer->tMemoryAllocation.pHostMapped;
        memcpy(&pucMappedVertexBufferLocation[ptBufferInfo->uVertexBufferOffset], ptDrawlist->sbtLineVertexBuffer, sizeof(plDrawVertex3DLine) * pl_sb_size(ptDrawlist->sbtLineVertexBuffer));

        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~index buffer prep~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        // ensure gpu index buffer size is adequate
        const uint32_t uIdxBufSzNeeded = sizeof(uint32_t) * pl_sb_size(ptDrawlist->sbtLineIndexBuffer);

        // space left in index buffer
        const uint32_t uAvailableIndexBufferSpace = gptDrawCtx->auIndexBufferSize[uFrameIdx] - gptDrawCtx->auIndexBufferOffset[uFrameIdx];

        if(uIdxBufSzNeeded >= uAvailableIndexBufferSpace)
        {

            gptGfx->queue_buffer_for_deletion(ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);

            const plBufferDesc tBufferDesc = {
                .eUsage     = PL_BUFFER_USAGE_INDEX,
                .szByteSize = pl_max(gptDrawCtx->auIndexBufferSize[uFrameIdx] * 2, uIdxBufSzNeeded + uAvailableIndexBufferSpace),
                .pcDebugName = "Draw Index Buffer"
            };
            PL_LOG_DEBUG_F(gptLog, uLogChannelDrawBackend, "(3D) Grow \"%s\" %u to %u frame %llu", tBufferDesc.pcDebugName, gptDrawCtx->auIndexBufferSize[uFrameIdx], (uint32_t)tBufferDesc.szByteSize, gptIO->ulFrameCount);
            gptDrawCtx->auIndexBufferSize[uFrameIdx] = (uint32_t)tBufferDesc.szByteSize;

            gptDrawCtx->atIndexBuffer[uFrameIdx] = pl__create_staging_buffer(&tBufferDesc, "draw idx buffer", uFrameIdx);
            gptDrawCtx->auIndexBufferOffset[uFrameIdx] = 0;
        }

        // index GPU data transfer
        plBuffer* ptIndexBuffer = gptGfx->get_buffer(ptDevice, gptDrawCtx->atIndexBuffer[uFrameIdx]);
        char* pucMappedIndexBufferLocation = ptIndexBuffer->tMemoryAllocation.pHostMapped;
        memcpy(&pucMappedIndexBufferLocation[gptDrawCtx->auIndexBufferOffset[uFrameIdx]], ptDrawlist->sbtLineIndexBuffer, sizeof(uint32_t) * pl_sb_size(ptDrawlist->sbtLineIndexBuffer));

        plDynamicBinding tLineDynamicData = pl_allocate_dynamic_data(gptGfx, ptDevice, &gptDrawCtx->tCurrentDynamicDataBlock, sizeof(tData));
        memcpy(tLineDynamicData.pcData, &tData, sizeof(tData));

        gptGfx->bind_vertex_buffer(ptCommandBuffer, ptBufferInfo->tVertexBuffer);
        gptGfx->bind_shader(ptCommandBuffer, ptEntry->tSecondaryPipeline);
        gptGfx->bind_graphics_bind_groups(ptCommandBuffer, ptEntry->tSecondaryPipeline, 0, 0, NULL, 1, &tLineDynamicData);

        const int32_t iVertexOffset = ptBufferInfo->uVertexBufferOffset / sizeof(plDrawVertex3DLine);
        const int32_t iIndexOffset = gptDrawCtx->auIndexBufferOffset[uFrameIdx] / sizeof(uint32_t);

        const plDrawIndex tDrawIndex = {
            .tIndexBuffer = gptDrawCtx->atIndexBuffer[uFrameIdx],
            .uIndexCount = pl_sb_size(ptDrawlist->sbtLineIndexBuffer),
            .uIndexStart = iIndexOffset,
            .uInstance = 0,
            .uInstanceCount = 1,
            .uVertexStart = iVertexOffset
        };

        PL_DRAW_STAT("draw / 3D draw calls", 1);
        PL_DRAW_STAT("draw / 3D submitted triangles", tDrawIndex.uIndexCount / 3);
        PL_DRAW_STAT("draw / uploaded bytes", (double)uVtxBufSzNeeded + uIdxBufSzNeeded);
        gptGfx->draw_indexed(ptCommandBuffer, 1, &tDrawIndex);
        
        // bump vertex & index buffer offset
        ptBufferInfo->uVertexBufferOffset += uVtxBufSzNeeded;
        gptDrawCtx->auIndexBufferOffset[uFrameIdx] += uIdxBufSzNeeded;
    }

    // Reproject text per submission, including multiple cameras in one frame.
    plDrawList2D* ptTextDrawlist = ptDrawlist->pt2dDrawlist;
    ptTextDrawlist->uIndexBufferByteSize = 0;
    pl_sb_reset(ptTextDrawlist->sbtDrawCommands);
    pl_sb_reset(ptTextDrawlist->sbtVertexBuffer);
    pl_sb_reset(ptTextDrawlist->sbuIndexBuffer);
    pl_sb_reset(ptTextDrawlist->_sbtSubmittedLayers);
    pl_sb_reset(ptDrawlist->ptLayer->sbtCommandBuffer);
    pl_sb_reset(ptDrawlist->ptLayer->sbuIndexBuffer);
    ptDrawlist->ptLayer->uVertexCount = 0;

    const uint32_t uTextCount = pl_sb_size(ptDrawlist->sbtTextEntries);
    for(uint32_t i = 0; i < uTextCount; i++)
    {
        const plDraw3DText* ptText = &ptDrawlist->sbtTextEntries[i];
        plVec3 tRelative = pl_sub_vec3(pl_sub_vec3(ptText->tP, tData.tOriginHigh.xyz), tData.tOriginLow.xyz);
        plVec4 tPos = pl_mul_mat4_vec4(ptMVP, (plVec4){.xyz = tRelative, .w = 1});
        tPos = pl_div_vec4_scalarf(tPos, tPos.w);
        if(!(tPos.z < 0.0f || tPos.z > 1.0f))
        {
            tPos.x = fWidth * 0.5f * (1.0f + tPos.x);
            tPos.y = fHeight * 0.5f * (1.0f + tPos.y);
            pl__draw_add_text(ptDrawlist->ptLayer,
                (plVec2){roundf(tPos.x + 0.5f), roundf(tPos.y + 0.5f)},
                ptText->acText,
                (plDrawTextOptions){
                    .fSize = ptText->fSize,
                    .ptFont = ptText->ptFont,
                    .fWrap = ptText->fWrap,
                    .uColor = ptText->uColor});
        }
    }

    pl_draw_submit_2d_layer(ptDrawlist->ptLayer);
    pl_draw_submit_2d_drawlist(ptDrawlist->pt2dDrawlist, ptCommandBuffer, fWidth, fHeight, uMSAASampleCount, ptFormatInfo);
    gptGfx->pop_debug_group(ptCommandBuffer);
}

void
pl_draw_submit_3d_drawlist(plDrawList3D* ptDrawlist, plCommandBuffer* ptCommandBuffer, float fWidth, float fHeight, const plMat4* ptMVP, plDrawFlags tFlags, uint32_t uMSAASampleCount, const plRenderAttachmentInfo* ptFormatInfo)
{
    pl_draw_submit_3d_drawlist_relative(ptDrawlist, ptCommandBuffer, fWidth, fHeight, ptMVP, (plVec3d){0}, tFlags, uMSAASampleCount, ptFormatInfo);
}

plBindGroupPool*
pl_draw_get_bind_group_pool(void)
{
    return gptDrawCtx->ptBindGroupPool;
}

//-----------------------------------------------------------------------------
// [SECTION] internal api implementation
//-----------------------------------------------------------------------------

// Bound the sagitta (radius * (1 - cos(pi / segments))) to 0.25 framebuffer pixels.
// Multiples of four keep automatic circles symmetric at the cardinal axes.
static uint32_t
pl__circle_segments(float fRadius, uint32_t uRequestedSegments)
{
    if(uRequestedSegments != 0)
        return pl_max(3u, pl_min(uRequestedSegments, 512u));
    const double dError = 0.25 / (double)pl__draw_framebuffer_scale();
    const double dAngle = acos(1.0 - fmin(dError / (double)fRadius, 1.0));
    const double dSegmentCount = dAngle > 0.0 ? ceil(3.14159265358979323846 / dAngle) : 512.0;
    const uint32_t uSegments = (uint32_t)fmin(512.0, fmax(12.0, dSegmentCount));
    return (uSegments + 3u) & ~3u;
}

// Convex perimeter with an inset opaque ring and an outset transparent ring.
// RGB is preserved at alpha zero to avoid dark fringes with straight-alpha blending.
static void
pl__convex_fill_aa_ex(plDrawLayer2D* ptLayer, const plVec2* ptPoints, uint32_t uPointCount, uint32_t uColor, float fHalfFringe, plTextureID tTexture, plVec2 tUv)
{
    if(uPointCount < 3 || (uColor >> 24) == 0)
        return;
    if(ptPoints[0].x == ptPoints[uPointCount - 1].x && ptPoints[0].y == ptPoints[uPointCount - 1].y)
        uPointCount--;
    if(uPointCount < 3)
        return;
    double dArea = 0.0;
    for(uint32_t uIndex = 0; uIndex < uPointCount; uIndex++)
    {
        const plVec2 tEdgeStart = pl__subtract_vec2(ptPoints[uIndex], ptPoints[0]);
        const plVec2 tEdgeEnd = pl__subtract_vec2(ptPoints[(uIndex + 1) % uPointCount], ptPoints[0]);
        dArea += (double)tEdgeStart.x * tEdgeEnd.y - (double)tEdgeStart.y * tEdgeEnd.x;
    }
    if(dArea == 0.0)
        return;
    const float fWinding = dArea > 0.0 ? 1.0f : -1.0f;
    pl__prepare_draw_command(ptLayer, tTexture, false);
    pl__reserve_triangles(ptLayer, (uPointCount - 2) * 3 + uPointCount * 6, uPointCount * 2);
    const uint32_t uStart = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer);
    for(uint32_t uIndex = 0; uIndex < uPointCount; uIndex++)
    {
        const uint32_t uPrevious = uIndex ? uIndex - 1 : uPointCount - 1;
        const uint32_t uNext = (uIndex + 1) % uPointCount;
        plVec2 tBefore = pl__subtract_vec2(ptPoints[uIndex], ptPoints[uPrevious]);
        plVec2 tAfter = pl__subtract_vec2(ptPoints[uNext], ptPoints[uIndex]);
        PL_NORMALIZE2F_OVER_ZERO(tBefore.x, tBefore.y);
        PL_NORMALIZE2F_OVER_ZERO(tAfter.x, tAfter.y);
        if(tBefore.x == 0.0f && tBefore.y == 0.0f)
            tBefore = tAfter;
        if(tAfter.x == 0.0f && tAfter.y == 0.0f)
            tAfter = tBefore;
        plVec2 tOffset = {(tBefore.y + tAfter.y) * 0.5f, -(tBefore.x + tAfter.x) * 0.5f};
        const float fLengthSquared = tOffset.x * tOffset.x + tOffset.y * tOffset.y;
        if(fLengthSquared > 0.000001f)
            tOffset = pl__mul_vec2_f(tOffset, pl_min(1.0f / fLengthSquared, 100.0f));
        tOffset = pl__mul_vec2_f(tOffset, fHalfFringe * fWinding);
        pl__add_vertex(ptLayer, pl__subtract_vec2(ptPoints[uIndex], tOffset), uColor, tUv);
        pl__add_vertex(ptLayer, pl__add_vec2(ptPoints[uIndex], tOffset), uColor & 0x00ffffffu, tUv);
    }
    for(uint32_t uIndex = 1; uIndex + 1 < uPointCount; uIndex++)
        pl__add_index(ptLayer, uStart, 0, uIndex * 2, (uIndex + 1) * 2);
    for(uint32_t uIndex = 0; uIndex < uPointCount; uIndex++)
    {
        const uint32_t uNext = (uIndex + 1) % uPointCount;
        pl__add_index(ptLayer, uStart, uIndex * 2, uIndex * 2 + 1, uNext * 2 + 1);
        pl__add_index(ptLayer, uStart, uIndex * 2, uNext * 2 + 1, uNext * 2);
    }
}

static void
pl__convex_fill_aa(plDrawLayer2D* ptLayer, const plVec2* ptPoints, uint32_t uPointCount, uint32_t uColor, float fHalfFringe)
{
    pl__convex_fill_aa_ex(ptLayer, ptPoints, uPointCount, uColor, fHalfFringe, gptDrawCtx->ptAtlas->tTexture, gptDrawCtx->ptAtlas->_tWhiteUv);
}

static bool
pl__draw_can_merge_commands(const plDrawCommand* ptFirstCommand, const plDrawCommand* ptSecondCommand)
{
    if(ptFirstCommand->tUserCallback || ptSecondCommand->tUserCallback)
        return false;

    if(ptFirstCommand->tTextureId != ptSecondCommand->tTextureId || ptFirstCommand->bSdf != ptSecondCommand->bSdf || ptFirstCommand->bLinearSampler != ptSecondCommand->bLinearSampler)
        return false;

    if(ptFirstCommand->tClip.tMin.x != ptSecondCommand->tClip.tMin.x ||
        ptFirstCommand->tClip.tMin.y != ptSecondCommand->tClip.tMin.y ||
        ptFirstCommand->tClip.tMax.x != ptSecondCommand->tClip.tMax.x ||
        ptFirstCommand->tClip.tMax.y != ptSecondCommand->tClip.tMax.y)
        return false;

    // Index ranges must be contiguous.
    return ptFirstCommand->uIndexOffset + ptFirstCommand->uElementCount == ptSecondCommand->uIndexOffset;
}

static void
pl__draw_append_draw_command(plDrawList2D* ptDrawlist, plDrawCommand tCommand)
{
    if(tCommand.uElementCount == 0 && !tCommand.tUserCallback)
        return;

    const uint32_t uCount = pl_sb_size(ptDrawlist->sbtDrawCommands);

    if(uCount > 0)
    {
        plDrawCommand* ptLast = &pl_sb_back(ptDrawlist->sbtDrawCommands);

        if(pl__draw_can_merge_commands(ptLast, &tCommand))
        {
            ptLast->uElementCount += tCommand.uElementCount;
            return;
        }
    }

    pl_sb_push(ptDrawlist->sbtDrawCommands, tCommand);
}

static void
pl__prepare_draw_command(plDrawLayer2D* ptLayer, plTextureID tTextureID, bool bSdf)
{
    pl__prepare_draw_command_ex(ptLayer, tTextureID, bSdf, false);
}

static void
pl__prepare_draw_command_ex(plDrawLayer2D* ptLayer, plTextureID tTextureID, bool bSdf, bool bLinearSampler)
{
    bool bCreateNewCommand = true;

    const plRect tCurrentClip = pl_sb_size(ptLayer->ptDrawlist->_sbtClipStack) > 0 ? pl_sb_top(ptLayer->ptDrawlist->_sbtClipStack) : (plRect){0};

    plDrawCommand* ptLastCommand = NULL;

    if(pl_sb_size(ptLayer->sbtCommandBuffer) > 0)
    {
        ptLastCommand = &pl_sb_back(ptLayer->sbtCommandBuffer);
    }

    if(ptLastCommand)
    {
        // check if last command has same texture
        if(!ptLastCommand->tUserCallback && ptLastCommand->tTextureId == tTextureID && ptLastCommand->bSdf == bSdf && ptLastCommand->bLinearSampler == bLinearSampler)
        {
            bCreateNewCommand = false;
        }

        // check if last command has same clipping
        if(ptLastCommand->tClip.tMax.x != tCurrentClip.tMax.x ||
            ptLastCommand->tClip.tMax.y != tCurrentClip.tMax.y ||
            ptLastCommand->tClip.tMin.x != tCurrentClip.tMin.x ||
            ptLastCommand->tClip.tMin.y != tCurrentClip.tMin.y)
        {
            bCreateNewCommand = true;
        }
    }

    // new command needed
    if(bCreateNewCommand)
    {
        plDrawCommand tNewdrawCommand = 
        {
            .uVertexOffset  = pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer),
            .uIndexOffset   = pl_sb_size(ptLayer->sbuIndexBuffer),
            .uElementCount  = 0,
            .tTextureId     = tTextureID,
            .bSdf           = bSdf,
            .bLinearSampler = bLinearSampler,
            .tClip          = tCurrentClip
        };
        pl_sb_push(ptLayer->sbtCommandBuffer, tNewdrawCommand);
        
    }
    ptLastCommand = &pl_sb_top(ptLayer->sbtCommandBuffer);
    ptLastCommand->tTextureId = tTextureID;
}

static void
pl__reserve_triangles(plDrawLayer2D* ptLayer, uint32_t uIndexCount, uint32_t uVertexCount)
{
    pl_sb_reserve(ptLayer->ptDrawlist->sbtVertexBuffer, pl_sb_size(ptLayer->ptDrawlist->sbtVertexBuffer) + uVertexCount);
    pl_sb_reserve(ptLayer->sbuIndexBuffer, pl_sb_size(ptLayer->sbuIndexBuffer) + uIndexCount);
    pl_sb_back(ptLayer->sbtCommandBuffer).uElementCount += uIndexCount; 
    ptLayer->uVertexCount += uVertexCount;
}

static void
pl__add_vertex(plDrawLayer2D* ptLayer, plVec2 tPos, uint32_t uColor, plVec2 tUv)
{

    pl_sb_push(ptLayer->ptDrawlist->sbtVertexBuffer,
        ((plDrawVertex){
            .afPos[0] = tPos.x,
            .afPos[1] = tPos.y,
            .afUv[0]  = tUv.u,
            .afUv[1]  = tUv.v,
            .uColor   = uColor
        })
    );
}

static void
pl__add_index(plDrawLayer2D* ptLayer, uint32_t uVertexStart, uint32_t i0, uint32_t i1, uint32_t i2)
{
    pl_sb_push(ptLayer->sbuIndexBuffer, uVertexStart + i0);
    pl_sb_push(ptLayer->sbuIndexBuffer, uVertexStart + i1);
    pl_sb_push(ptLayer->sbuIndexBuffer, uVertexStart + i2);
}

static const plFontGlyph*
pl__find_glyph(plFont* ptFont, uint32_t c)
{
    const uint32_t uRangeCount = pl_sb_size(ptFont->_sbtRanges);
    for(uint32_t i = 0; i < uRangeCount; i++)
    {
        const plFontRange* ptRange = &ptFont->_sbtRanges[i];
        if (c >= (uint32_t)ptRange->iFirstCodePoint && c < (uint32_t)ptRange->iFirstCodePoint + (uint32_t)ptRange->uCharCount) 
        {
            const plFontGlyph* ptGlyph = &ptFont->_sbtGlyphs[ptFont->_auCodePoints[c]];
            return ptGlyph;
        }
    }

    if(ptFont->_ptFallbackGlyph)
        return ptFont->_ptFallbackGlyph;

    const plUiWChar atFallbackCharacters[] = { (plUiWChar)PL_UNICODE_CODEPOINT_INVALID, (plUiWChar)'?', (plUiWChar)' ' };

    for(uint32_t j = 0; j < 3; j++)
    {
        for(uint32_t i = 0; i < uRangeCount; i++)
        {
            const plFontRange* ptRange = &ptFont->_sbtRanges[i];
            if (atFallbackCharacters[j] >= (uint32_t)ptRange->iFirstCodePoint && atFallbackCharacters[j] < (uint32_t)ptRange->iFirstCodePoint + (uint32_t)ptRange->uCharCount) 
            {
                ptFont->_ptFallbackGlyph = &ptFont->_sbtGlyphs[ptFont->_auCodePoints[atFallbackCharacters[j]]];
                return ptFont->_ptFallbackGlyph;
            }
        }
    }
    return NULL;
}

static plBufferHandle
pl__create_staging_buffer(const plBufferDesc* ptDesc, const char* pcName, uint32_t uIdentifier)
{
    // for convenience
    plDevice* ptDevice = gptDrawCtx->ptDevice;

    // create buffer
    plBuffer* ptBuffer = NULL;
    const plBufferHandle tHandle = gptGfx->create_buffer(ptDevice, ptDesc, &ptBuffer);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);

    // allocate memory
    const plDeviceMemoryAllocation tAllocation = gptGfx->allocate_memory(ptDevice,
        ptBuffer->tMemoryRequirements.ulSize,
        PL_MEMORY_FLAGS_HOST_VISIBLE | PL_MEMORY_FLAGS_HOST_COHERENT,
        ptBuffer->tMemoryRequirements.uMemoryTypeBits,
        pl_temp_allocator_sprintf(&gptDrawCtx->tTempAllocator, "%s: %u", pcName, uIdentifier));

    // bind memory
    gptGfx->bind_buffer_to_memory(ptDevice, tHandle, &tAllocation);
    return tHandle;
}

static const plPipelineEntry*
pl__get_3d_pipeline(uint32_t uMSAASampleCount, plDrawFlags tFlags, const plRenderAttachmentInfo* ptFormatInfo)
{
    // check if pipeline exists
    for(uint32_t i = 0; i < pl_sb_size(gptDrawCtx->sbt3dPipelineEntries); i++)
    {
        const plPipelineEntry* ptEntry = &gptDrawCtx->sbt3dPipelineEntries[i];
        if(ptEntry->uMSAASampleCount == uMSAASampleCount && ptEntry->tFlags == tFlags && pl__format_info_equal(&ptEntry->tFormatInfo, ptFormatInfo))
        {
                return ptEntry;
        }
    }

    plDevice* ptDevice = gptDrawCtx->ptDevice;

    pl_sb_add(gptDrawCtx->sbt3dPipelineEntries);
    plPipelineEntry* ptEntry = &gptDrawCtx->sbt3dPipelineEntries[pl_sb_size(gptDrawCtx->sbt3dPipelineEntries) - 1];
    ptEntry->tFlags = tFlags;
    ptEntry->tFormatInfo = *ptFormatInfo;
    ptEntry->uMSAASampleCount = uMSAASampleCount;

    uint64_t ulCullMode = PL_CULL_MODE_NONE;
    if(tFlags & PL_DRAW_FLAG_CULL_FRONT)
        ulCullMode |= PL_CULL_MODE_CULL_FRONT;
    if(tFlags & PL_DRAW_FLAG_CULL_BACK)
        ulCullMode |= PL_CULL_MODE_CULL_BACK;

    {
        plShaderDesc t3DShaderDesc = {
            .tFragmentShader = gptShader->load_glsl("pl_draw_3d.frag", "main", NULL, NULL),
            .tVertexShader   = gptShader->load_glsl("pl_draw_3d.vert", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = tFlags & PL_DRAW_FLAG_DEPTH_WRITE ? 1 : 0,
                .eDepthMode          = tFlags & PL_DRAW_FLAG_DEPTH_TEST ? (tFlags & PL_DRAW_FLAG_REVERSE_Z_DEPTH ? PL_COMPARE_MODE_GREATER : PL_COMPARE_MODE_LESS) : PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = ulCullMode,
                .bWireframe          = 0,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .uByteStride = sizeof(float) * 4,
                    .atAttributes = {
                        {.uByteOffset = 0,                 .eFormat = PL_VERTEX_FORMAT_FLOAT3},
                        {.uByteOffset = sizeof(float) * 3, .eFormat = PL_VERTEX_FORMAT_UINT},
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp        = PL_BLEND_OP_ADD
                }
            },
            .eMSAASampleCount = uMSAASampleCount,
            .tRenderAttachmentInfo = *ptFormatInfo
        };
        ptEntry->tRegularPipeline = gptGfx->create_shader(ptDevice, &t3DShaderDesc);
        pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
    }

    {
        plShaderDesc t3DLineShaderDesc = {
            .tFragmentShader = gptShader->load_glsl("pl_draw_3d.frag", "main", NULL, NULL),
            .tVertexShader   = gptShader->load_glsl("pl_draw_3d_line.vert", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = tFlags & PL_DRAW_FLAG_DEPTH_WRITE ? 1 : 0,
                .eDepthMode          = tFlags & PL_DRAW_FLAG_DEPTH_TEST ? (tFlags & PL_DRAW_FLAG_REVERSE_Z_DEPTH ? PL_COMPARE_MODE_GREATER : PL_COMPARE_MODE_LESS) : PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = ulCullMode,
                .bWireframe          = 0,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .uByteStride = sizeof(float) * 10,
                    .atAttributes = {
                        {.uByteOffset = 0,                 .eFormat = PL_VERTEX_FORMAT_FLOAT3},
                        {.uByteOffset = sizeof(float) * 3, .eFormat = PL_VERTEX_FORMAT_FLOAT3},
                        {.uByteOffset = sizeof(float) * 6, .eFormat = PL_VERTEX_FORMAT_FLOAT3},
                        {.uByteOffset = sizeof(float) * 9, .eFormat = PL_VERTEX_FORMAT_UINT},
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp        = PL_BLEND_OP_ADD
                }
            },
            .eMSAASampleCount = uMSAASampleCount,
            .tRenderAttachmentInfo = *ptFormatInfo
        };
        ptEntry->tSecondaryPipeline = gptGfx->create_shader(ptDevice, &t3DLineShaderDesc);
        pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
    }
    return ptEntry;
}

static const plPipelineEntry*
pl__get_2d_pipeline(uint32_t uMSAASampleCount, const plRenderAttachmentInfo* ptFormatInfo)
{
    // check if pipeline exists
    for(uint32_t i = 0; i < pl_sb_size(gptDrawCtx->sbt2dPipelineEntries); i++)
    {
        const plPipelineEntry* ptEntry = &gptDrawCtx->sbt2dPipelineEntries[i];
        if(ptEntry->uMSAASampleCount == uMSAASampleCount && pl__format_info_equal(&ptEntry->tFormatInfo, ptFormatInfo))
        {
                return ptEntry;
        }
    }

    plDevice* ptDevice = gptDrawCtx->ptDevice;

    pl_sb_add(gptDrawCtx->sbt2dPipelineEntries);
    plPipelineEntry* ptEntry = &gptDrawCtx->sbt2dPipelineEntries[pl_sb_size(gptDrawCtx->sbt2dPipelineEntries) - 1];
    ptEntry->tFlags = 0;
    ptEntry->tFormatInfo = *ptFormatInfo;
    ptEntry->uMSAASampleCount = uMSAASampleCount;


    plShaderDesc tRegularShaderDesc = {
        .tFragmentShader  = gptShader->load_glsl("pl_draw_2d.frag", "main", NULL, NULL),
        .tVertexShader    = gptShader->load_glsl("pl_draw_2d.vert", "main", NULL, NULL),
        .tGraphicsState = {
            .bDepthWriteEnabled  = 0,
            .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
            .eCullMode           = PL_CULL_MODE_NONE,
            .bWireframe          = 0,
            .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
            .uStencilRef         = 0xff,
            .uStencilMask        = 0xff,
            .eStencilOpFail      = PL_STENCIL_OP_KEEP,
            .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
            .eStencilOpPass      = PL_STENCIL_OP_KEEP
        },
        .atVertexBufferLayouts = {
            {
                .uByteStride = sizeof(float) * 5,
                .atAttributes = {
                    {.uByteOffset = 0,                 .eFormat = PL_VERTEX_FORMAT_FLOAT2},
                    {.uByteOffset = sizeof(float) * 2, .eFormat = PL_VERTEX_FORMAT_FLOAT2},
                    {.uByteOffset = sizeof(float) * 4, .eFormat = PL_VERTEX_FORMAT_UINT},
                }
            }
        },
        .atBlendStates = {
            {
                .bBlendEnabled   = true,
                .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL,
                .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .eColorOp        = PL_BLEND_OP_ADD,
                .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .eAlphaOp        = PL_BLEND_OP_ADD
            }
        },
        .atBindGroupLayouts = {
            {
                .atSamplerBindings = {
                    {.uSlot =  0, .eStages = PL_SHADER_STAGE_FRAGMENT}
                }
            },
            {
                .atTextureBindings = {
                    {.uSlot = 0, .eStages = PL_SHADER_STAGE_FRAGMENT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
                }
            }
        },
        .eMSAASampleCount = uMSAASampleCount,
        .tRenderAttachmentInfo = *ptFormatInfo
    };
    ptEntry->tRegularPipeline = gptGfx->create_shader(ptDevice, &tRegularShaderDesc);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);

    plShaderDesc tSecondaryShaderDesc = {
        .tFragmentShader  = gptShader->load_glsl("pl_draw_2d_sdf.frag", "main", NULL, NULL),
        .tVertexShader    = gptShader->load_glsl("pl_draw_2d.vert", "main", NULL, NULL),
        .tGraphicsState = {
            .bDepthWriteEnabled  = 0,
            .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
            .eCullMode           = PL_CULL_MODE_NONE,
            .bWireframe          = 0,
            .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
            .uStencilRef         = 0xff,
            .uStencilMask        = 0xff,
            .eStencilOpFail      = PL_STENCIL_OP_KEEP,
            .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
            .eStencilOpPass      = PL_STENCIL_OP_KEEP
        },
        .atVertexBufferLayouts = {
            {
                .uByteStride = sizeof(float) * 5,
                .atAttributes = {
                    {.uByteOffset = 0,                 .eFormat = PL_VERTEX_FORMAT_FLOAT2},
                    {.uByteOffset = sizeof(float) * 2, .eFormat = PL_VERTEX_FORMAT_FLOAT2},
                    {.uByteOffset = sizeof(float) * 4, .eFormat = PL_VERTEX_FORMAT_UINT},
                }
            }
        },
        .atBlendStates = {
            {
                .bBlendEnabled   = true,
                .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL,
                .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .eColorOp        = PL_BLEND_OP_ADD,
                .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                .eAlphaOp        = PL_BLEND_OP_ADD
            }
        },
        .atBindGroupLayouts = {
            {
                .atSamplerBindings = {
                    {.uSlot =  0, .eStages = PL_SHADER_STAGE_FRAGMENT}
                }
            },
            {
                .atTextureBindings = {
                    {.uSlot = 0, .eStages = PL_SHADER_STAGE_FRAGMENT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
                }
            }
        },
        .eMSAASampleCount = uMSAASampleCount,
        .tRenderAttachmentInfo = *ptFormatInfo
    };
    ptEntry->tSecondaryPipeline = gptGfx->create_shader(ptDevice, &tSecondaryShaderDesc);
    pl_temp_allocator_reset(&gptDrawCtx->tTempAllocator);
    return ptEntry;
}

//-----------------------------------------------------------------------------
// [SECTION] extension loading
//-----------------------------------------------------------------------------

void
pl_load_draw_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{
    const plDrawI tApi = {
        .initialize                    = pl_draw_initialize,
        .cleanup                       = pl_draw_cleanup,
        .request_3d_drawlist           = pl_draw_request_3d_drawlist,
        .return_3d_drawlist            = pl_draw_return_3d_drawlist,
        .new_frame                     = pl_draw_new_frame,
        .clear_3d_drawlist             = pl_draw_clear_3d_drawlist,
        .add_3d_triangle_filled        = pl_draw_add_3d_triangle_filled,
        .add_3d_circle_xz_filled       = pl_draw_add_3d_circle_xz_filled,
        .add_3d_band_xz_filled         = pl_draw_add_3d_band_xz_filled,
        .add_3d_band_xy_filled         = pl_draw_add_3d_band_xy_filled,
        .add_3d_band_yz_filled         = pl_draw_add_3d_band_yz_filled,
        .add_3d_sphere_filled          = pl_draw_add_3d_sphere_filled,
        .add_3d_cylinder_filled        = pl_draw_add_3d_cylinder_filled,
        .add_3d_cone_filled            = pl_draw_add_3d_cone_filled,
        .add_3d_centered_box_filled    = pl_draw_add_3d_centered_box_filled,
        .add_3d_plane_xz_filled        = pl_draw_add_3d_plane_xz_filled,
        .add_3d_plane_xy_filled        = pl_draw_add_3d_plane_xy_filled,
        .add_3d_plane_yz_filled        = pl_draw_add_3d_plane_yz_filled,
        .add_3d_line                   = pl_draw_add_3d_line,
        .add_3d_cross                  = pl_draw_add_3d_cross,
        .add_3d_transform              = pl_draw_add_3d_transform,
        .add_3d_frustum                = pl_draw_add_3d_frustum,
        .add_3d_sphere                 = pl_draw_add_3d_sphere,
        .add_3d_capsule                = pl_draw_add_3d_capsule,
        .add_3d_cylinder               = pl_draw_add_3d_cylinder,
        .add_3d_cone                   = pl_draw_add_3d_cone,
        .add_3d_centered_box           = pl_draw_add_3d_centered_box,
        .add_3d_bezier_quad            = pl_draw_add_3d_bezier_quad,
        .add_3d_bezier_cubic           = pl_draw_add_3d_bezier_cubic,
        .add_3d_aabb                   = pl_draw_add_3d_aabb,
        .add_3d_circle_xz              = pl_draw_add_3d_circle_xz,
        .add_3d_text                   = pl_draw_add_3d_text,
        .add_3d_text_va                = pl_draw_add_3d_text_va,
        .request_2d_drawlist           = pl_draw_request_2d_drawlist,
        .return_2d_drawlist            = pl_draw_return_2d_drawlist,
        .request_2d_layer              = pl_draw_request_2d_layer,
        .return_2d_layer               = pl_draw_return_2d_layer,
        .submit_2d_layer               = pl_draw_submit_2d_layer,
        .build_font_atlas              = pl_draw_build_font_atlas,
        .create_font_atlas             = pl_draw_create_font_atlas,
        .set_font_atlas                = pl_draw_set_font_atlas,
        .get_current_font_atlas        = pl_draw_get_current_font_atlas,
        .get_first_font                = pl_draw_get_first_font,
        .cleanup_font_atlas            = pl_draw_cleanup_font_atlas,
        .add_default_font              = pl_draw_add_default_font,
        .add_font_from_file_ttf        = pl_draw_add_font_from_file_ttf,
        .add_font_from_memory_ttf      = pl_draw_add_font_from_memory_ttf,
        .calculate_text_size           = pl_draw_calculate_text_size,
        .calculate_text_bb             = pl_draw_calculate_text_bb,
        .push_clip_rect_pt             = pl_draw_push_clip_rect_pt,
        .push_clip_rect                = pl_draw_push_clip_rect,
        .pop_clip_rect                 = pl_draw_pop_clip_rect,
        .get_clip_rect                 = pl_draw_get_clip_rect,
        .path_clear                    = pl_draw_path_clear,
        .path_line_to                  = pl_draw_path_line_to,
        .path_arc_to                   = pl_draw_path_arc_to,
        .path_ellipse_to               = pl_draw_path_ellipse_to,
        .path_bezier_quad_to           = pl_draw_path_bezier_quad_to,
        .path_bezier_cubic_to          = pl_draw_path_bezier_cubic_to,
        .path_rect                     = pl_draw_path_rect,
        .path_stroke                   = pl_draw_path_stroke,
        .path_fill_convex              = pl_draw_path_fill_convex,
        .add_line_h                    = pl_draw_add_line_h,
        .add_line_v                    = pl_draw_add_line_v,
        .add_line                      = pl_draw_add_line,
        .add_lines                     = pl_draw_add_lines,
        .add_text                      = pl_draw_add_text,
        .add_text_va                   = pl_draw_add_text_va,
        .add_triangle                  = pl_draw_add_triangle,
        .add_triangle_filled           = pl_draw_add_triangle_filled,
        .add_triangle_filled_gradient  = pl_draw_add_triangle_filled_gradient,
        .add_triangles_filled          = pl_draw_add_triangles_filled,
        .add_rect_rounded              = pl_draw_add_rect_rounded,
        .add_rect_rounded_filled       = pl_draw_add_rect_rounded_filled,
        .add_rect                      = pl_draw_add_rect,
        .add_rect_filled               = pl_draw_add_rect_filled,
        .add_rect_filled_gradient      = pl_draw_add_rect_filled_gradient,
        .add_quad                      = pl_draw_add_quad,
        .add_quad_filled               = pl_draw_add_quad_filled,
        .add_circle                    = pl_draw_add_circle,
        .add_circle_filled             = pl_draw_add_circle_filled,
        .add_polygon                   = pl_draw_add_polygon,
        .add_convex_polygon_filled     = pl_draw_add_convex_polygon_filled,
        .add_image                     = pl_draw_add_image,
        .add_image_ex                  = pl_draw_add_image_ex,
        .add_image_rounded             = pl_draw_add_image_rounded,
        .add_image_rounded_ex          = pl_draw_add_image_rounded_ex,
        .add_image_quad                = pl_draw_add_image_quad,
        .add_image_quad_ex             = pl_draw_add_image_quad_ex,
        .add_bezier_quad               = pl_draw_add_bezier_quad,
        .add_bezier_cubic              = pl_draw_add_bezier_cubic,
        .submit_2d_drawlist            = pl_draw_submit_2d_drawlist,
        .submit_3d_drawlist            = pl_draw_submit_3d_drawlist,
        .submit_3d_drawlist_relative   = pl_draw_submit_3d_drawlist_relative,
        .create_bind_group_for_texture = pl_draw_create_bind_group_for_texture,
        .get_bind_group_pool           = pl_draw_get_bind_group_pool,
        .use_nearest_sampler           = pl_draw_use_nearest_sampler,
        .use_linear_sampler            = pl_draw_use_linear_sampler,
        .primitive_reserve             = pl_draw_primitive_reserve,
        .primitive_vertex              = pl_draw_primitive_vertex,
        .primitive_write_vertex        = pl_draw_primitive_write_vertex,
        .primitive_write_index         = pl_draw_primitive_write_index,
        .primitive_get_next_index      = pl_draw_primitive_get_next_index
    };
    pl_set_api(ptApiRegistry, plDrawI, &tApi);


    #ifndef PL_UNITY_BUILD
        gptMemory = pl_get_api_latest(ptApiRegistry, plMemoryI);
        gptVfs    = pl_get_api_latest(ptApiRegistry, plVfsI);
        gptMemory = pl_get_api_latest(ptApiRegistry, plMemoryI);
        gptStats  = pl_get_api_latest(ptApiRegistry, plStatsI);
        gptGfx    = pl_get_api_latest(ptApiRegistry, plGraphicsI);
        gptShader = pl_get_api_latest(ptApiRegistry, plShaderI);
        gptLog    = pl_get_api_latest(ptApiRegistry, plLogI);
        gptIOI    = pl_get_api_latest(ptApiRegistry, plIOI);
    #endif
    gptIO = gptIOI->get_io();

    const plDataRegistryI* ptDataRegistry = pl_get_api_latest(ptApiRegistry, plDataRegistryI);

    if(bReload)
    {
        gptDrawCtx = ptDataRegistry->get_data("plDrawContext");
        uLogChannelDrawBackend = gptLog->get_channel_id("Draw Backend");
    }
    else  // first load
    {
        static plDrawContext tCtx = {0};
        gptDrawCtx = &tCtx;
        ptDataRegistry->set_data("plDrawContext", gptDrawCtx);

        plLogExtChannelInit tLogInit = {
            .tType       = PL_LOG_CHANNEL_TYPE_BUFFER | PL_LOG_CHANNEL_TYPE_CONSOLE,
            .uEntryCount = 256
        };
        uLogChannelDrawBackend = gptLog->add_channel("Draw Backend", tLogInit);
    }
}

void
pl_unload_draw_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{
    if(bReload)
        return;
        
    const plDrawI* ptApi = pl_get_api_latest(ptApiRegistry, plDrawI);
    ptApiRegistry->remove_api(ptApi);
}

//-----------------------------------------------------------------------------
// [SECTION] unity build
//-----------------------------------------------------------------------------

#ifndef PL_UNITY_BUILD

    #define PL_MEMORY_IMPLEMENTATION
    #include "pl_memory.h"
    #undef PL_MEMORY_IMPLEMENTATION

    #define PL_STRING_IMPLEMENTATION
    #include "pl_string.h"
    #undef PL_STRING_IMPLEMENTATION

    #define STB_RECT_PACK_IMPLEMENTATION
    #include "stb_rect_pack.h"
    #undef STB_RECT_PACK_IMPLEMENTATION

    #ifdef PL_USE_STB_SPRINTF
        #define STB_SPRINTF_IMPLEMENTATION
        #include "stb_sprintf.h"
        #undef STB_SPRINTF_IMPLEMENTATION
    #endif

    #define STB_TRUETYPE_IMPLEMENTATION
    #include "stb_truetype.h"
    #undef STB_TRUETYPE_IMPLEMENTATION

#endif