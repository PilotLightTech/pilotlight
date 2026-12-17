/*
   pl_draw_ext.h
     * a simple 2D & 3D drawing API (mostly for debug drawing)
*/

/*
Index of this file:
// [SECTION] implementation notes
// [SECTION] header mess
// [SECTION] defines
// [SECTION] apis
// [SECTION] includes
// [SECTION] forward declarations & basic types
// [SECTION] public api
// [SECTION] public api struct
// [SECTION] enums
// [SECTION] structs
*/

//-----------------------------------------------------------------------------
// [SECTION] implementation notes
//-----------------------------------------------------------------------------

/*
    Implementation:
        The provided implementation retrieves the following APIs. Core services
        are included; this lists direct dependencies, not their dependencies.

        * plDataRegistryI (v1.x)
        * plGraphicsI (v3.x)
        * plIOI (v1.x)
        * plLogI (v2.x)
        * plMemoryI (v1.x)
        * plShaderI (v3.x)
        * plStatsI (v1.x)
        * plVfsI (v3.x)
*/

//-----------------------------------------------------------------------------
// [SECTION] header mess
//-----------------------------------------------------------------------------

#ifndef PL_DRAW_EXT_H
#define PL_DRAW_EXT_H

#ifdef __cplusplus
extern "C" {
#endif

//-----------------------------------------------------------------------------
// [SECTION] defines
//-----------------------------------------------------------------------------

#define PL_UNICODE_CODEPOINT_INVALID 0xFFFD // invalid Unicode code point (standard value).
#define PL_UNICODE_CODEPOINT_MAX     0xFFFF // maximum Unicode code point supported by this build.

//-----------------------------------------------------------------------------
// [SECTION] apis
//-----------------------------------------------------------------------------

#define plDrawI_version {4, 0, 0}

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl.inc"
#include <stdint.h>  // uint*_t
#include <stdarg.h>  // va list
#include "pl_math.h"

//-----------------------------------------------------------------------------
// [SECTION] forward declarations & basic types
//-----------------------------------------------------------------------------

// basic types
typedef struct _plDrawInit    plDrawInit;    // initialization options (reserved for future use)
typedef struct _plFontAtlas   plFontAtlas;   // font atlas data
typedef struct _plDrawList2D  plDrawList2D;  // drawlist data for 2D
typedef struct _plDrawList3D  plDrawList3D;  // drawlist data for 3D
typedef struct _plDrawLayer2D plDrawLayer2D; // opaque type for 2D draw layers
typedef struct _plDrawCommand plDrawCommand; // opaque type for draw commands

// vertex buffer types
typedef struct _plDrawVertex        plDrawVertex;        // vertex type (LAYOUT & PADDING MATTERS)
typedef struct _plDrawVertex3DSolid plDrawVertex3DSolid; // vertex type (LAYOUT & PADDING MATTERS)
typedef struct _plDrawVertex3DLine  plDrawVertex3DLine;  // vertex type (LAYOUT & PADDING MATTERS)
typedef struct _plDraw3DText        plDraw3DText;

// primitive options
typedef struct _plDrawLineOptions  plDrawLineOptions;  // options for lines
typedef struct _plDrawSolidOptions plDrawSolidOptions; // options for solids
typedef struct _plDrawTextOptions  plDrawTextOptions;  // options for text
typedef struct _plDrawFrustumDesc  plDrawFrustumDesc;  // description for drawing frustums 

// font types
typedef struct _plFontRange      plFontRange;      // a range of characters
typedef struct _plFont           plFont;           // a single font with a specific size and config
typedef struct _plFontConfig     plFontConfig;     // configuration for loading a single font
typedef struct _plFontChar       plFontChar;       // internal type
typedef struct _plFontGlyph      plFontGlyph;      // internal type
typedef struct _plFontCustomRect plFontCustomRect; // internal type

// character types
typedef uint16_t plUiWChar;

// enums
typedef int plDrawFlags;       // -> enum _plDrawFlags
typedef int plDrawList3DFlags; // -> enum _plDrawList3DFlags
typedef int plDrawStrokeFlags; // -> enum _plDrawStrokeFlags
typedef int plDrawRectFlags;   // -> enum _plDrawRectFlags

// backend texture type
#ifndef plTextureID
    typedef uint32_t plTextureID;
#endif

// external
typedef struct _plDevice               plDevice;               // pl_graphics_ext.h
typedef struct _plCommandBuffer        plCommandBuffer;        // pl_graphics_ext.h
typedef struct _plBindGroupPool        plBindGroupPool;        // pl_graphics_ext.h
typedef union plBindGroupHandle        plBindGroupHandle;      // pl_graphics_ext.h
typedef union plTextureHandle          plTextureHandle;        // pl_graphics_ext.h
typedef struct _plRenderAttachmentInfo plRenderAttachmentInfo; // pl_graphics_ext.h

//-----------------------------------------------------------------------------
// [SECTION] public api
//-----------------------------------------------------------------------------

// extension loading
PL_API void pl_load_draw_ext  (plApiRegistryI*, bool reload);
PL_API void pl_unload_draw_ext(plApiRegistryI*, bool reload);

//-----------------------------------------------------------------------------
// [SECTION] public api struct
//-----------------------------------------------------------------------------

typedef struct _plDrawI
{
    // init/cleanup
    void (*initialize)(const plDrawInit*);
    void (*cleanup)   (void); // usually called by backend "cleanup" func.

    // per frame
    void (*new_frame)                  (void);
    void (*submit_2d_drawlist)         (plDrawList2D*, plCommandBuffer*, float fWidth, float fHeight, uint32_t sampleCount, const plRenderAttachmentInfo*);
    void (*submit_3d_drawlist)         (plDrawList3D*, plCommandBuffer*, float fWidth, float fHeight, const plMat4* ptMVP, plDrawFlags, uint32_t sampleCount, const plRenderAttachmentInfo*);
    void (*submit_3d_drawlist_relative)(plDrawList3D*, plCommandBuffer*, float fWidth, float fHeight, const plMat4* ptMVP, plVec3d tOrigin, plDrawFlags, uint32_t sampleCount, const plRenderAttachmentInfo*); // subtract the origin before applying the translation-free view projection

    // misc.
    void (*use_nearest_sampler)(plDrawLayer2D*);
    void (*use_linear_sampler) (plDrawLayer2D*);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~fonts~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // font atlas
    plFontAtlas* (*create_font_atlas)     (void);
    bool         (*build_font_atlas)      (plCommandBuffer*, plFontAtlas*);
    void         (*cleanup_font_atlas)    (plFontAtlas*);
    void         (*set_font_atlas)        (plFontAtlas*);
    plFontAtlas* (*get_current_font_atlas)(void);

    plFont* (*get_first_font)          (plFontAtlas*);
    plFont* (*add_default_font)        (plFontAtlas*);
    plFont* (*add_font_from_file_ttf)  (plFontAtlas*, plFontConfig, const char* file);
    plFont* (*add_font_from_memory_ttf)(plFontAtlas*, plFontConfig, void* data);
    plVec2  (*calculate_text_size)     (const char* text, plDrawTextOptions);
    plRect  (*calculate_text_bb)       (plVec2 p, const char* text, plDrawTextOptions);

    // bind group stuff
    plBindGroupHandle (*create_bind_group_for_texture)(plTextureHandle);
    plBindGroupPool*  (*get_bind_group_pool)(void);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~2D~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // drawlists
    plDrawList2D* (*request_2d_drawlist)(void);
    void          (*return_2d_drawlist) (plDrawList2D*);

    // layers
    plDrawLayer2D* (*request_2d_layer)(plDrawList2D*);
    void           (*return_2d_layer) (plDrawLayer2D*);
    void           (*submit_2d_layer) (plDrawLayer2D*);

    // drawing (lines)
    //   Circles: segments=0 selects adaptive tessellation (0.25 draw-unit error, 12..512).
    //   Explicit circle segment counts are clamped to 3..512.
    void (*add_line)          (plDrawLayer2D*, plVec2 p0, plVec2 p1, plDrawLineOptions);
    void (*add_lines)         (plDrawLayer2D*, plVec2* points, uint32_t count, plDrawLineOptions);
    void (*add_triangle)      (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, plDrawLineOptions);
    void (*add_rect)          (plDrawLayer2D*, plVec2 pMin, plVec2 pMax, plDrawLineOptions);
    void (*add_rect_rounded)  (plDrawLayer2D*, plVec2 pMin, plVec2 pMax, float radius, uint32_t segments, plDrawRectFlags, plDrawLineOptions);
    void (*add_quad)          (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, plVec2 p3, plDrawLineOptions);
    void (*add_circle)        (plDrawLayer2D*, plVec2 p, float radius, uint32_t segments, plDrawLineOptions);
    void (*add_polygon)       (plDrawLayer2D*, plVec2* points, uint32_t count, plDrawLineOptions);
    void (*add_bezier_quad)   (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, uint32_t segments, plDrawLineOptions);
    void (*add_bezier_cubic)  (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, plVec2 p3, uint32_t segments, plDrawLineOptions);

    // paths
    //   Stateful paths belong to the layer. Stroke/fill consumes the path.
    //   Convenience add_* calls do not alter a pending public path. Angles are radians.
    //   segments=0 uses adaptive curves/arcs; path_rect appends a clockwise outline.
    //   Filled circles and convex polygons have a coverage fringe for use without MSAA.
    //   Convex polygons accept either winding; other filled primitives keep their existing paths.
    void (*path_clear)         (plDrawLayer2D*);
    void (*path_line_to)       (plDrawLayer2D*, plVec2);
    void (*path_arc_to)        (plDrawLayer2D*, plVec2 center, float radius, float angleMin, float angleMax, uint32_t segments);
    void (*path_ellipse_to)    (plDrawLayer2D*, plVec2 center, plVec2 radii, float rotation, float angleMin, float angleMax, uint32_t segments);
    void (*path_bezier_quad_to)(plDrawLayer2D*, plVec2 control, plVec2 end, uint32_t segments);
    void (*path_bezier_cubic_to)(plDrawLayer2D*, plVec2 control0, plVec2 control1, plVec2 end, uint32_t segments);
    void (*path_rect)          (plDrawLayer2D*, plVec2 min, plVec2 max, float radius, uint32_t cornerSegments, plDrawRectFlags);
    void (*path_stroke)        (plDrawLayer2D*, plDrawLineOptions);
    void (*path_fill_convex)   (plDrawLayer2D*, plDrawSolidOptions); // convex only, either winding
    void (*add_line_h)         (plDrawLayer2D*, float x0, float x1, float y, plDrawLineOptions);
    void (*add_line_v)         (plDrawLayer2D*, float x, float y0, float y1, plDrawLineOptions);

    // drawing (solids)
    void (*add_triangle_filled)         (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, plDrawSolidOptions);
    void (*add_triangle_filled_gradient)(plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, uint32_t uColor0, uint32_t uColor1, uint32_t uColor2);
    void (*add_triangles_filled)        (plDrawLayer2D*, plVec2* points, uint32_t count, plDrawSolidOptions);
    void (*add_rect_filled)             (plDrawLayer2D*, plVec2 minP, plVec2 maxP, plDrawSolidOptions);
    void (*add_rect_filled_gradient)    (plDrawLayer2D*, plVec2 minP, plVec2 maxP, uint32_t topLeftColor, uint32_t topRightColor, uint32_t bottomLeftColor, uint32_t bottomRightColor);
    void (*add_rect_rounded_filled)     (plDrawLayer2D*, plVec2 minP, plVec2 maxP, float radius, uint32_t segments, plDrawRectFlags, plDrawSolidOptions);
    void (*add_quad_filled)             (plDrawLayer2D*, plVec2 p0, plVec2 p1, plVec2 p2, plVec2 p3, plDrawSolidOptions);
    void (*add_circle_filled)           (plDrawLayer2D*, plVec2 p, float radius, uint32_t segments, plDrawSolidOptions);
    void (*add_convex_polygon_filled)   (plDrawLayer2D*, plVec2* points, uint32_t count, plDrawSolidOptions);
    void (*add_image)                   (plDrawLayer2D*, plTextureID, plVec2 minP, plVec2 maxP);
    void (*add_image_ex)                (plDrawLayer2D*, plTextureID, plVec2 minP, plVec2 maxP, plVec2 minUV, plVec2 maxUV, uint32_t color);
    void (*add_image_quad)              (plDrawLayer2D*, plTextureID, plVec2 p0, plVec2 p1, plVec2 p2, plVec2 p3);
    void (*add_image_quad_ex)           (plDrawLayer2D*, plTextureID, plVec2 p0, plVec2 p1, plVec2 p2, plVec2 p3, plVec2 p0UV, plVec2 p1UV, plVec2 p2UV, plVec2 p3UV, uint32_t color);

    // Rounded images: segments=0 is adaptive; flags=0 rounds every corner.
    // The _ex variant supports UV cropping/flipping and tint. Respects the image sampler.
    void (*add_image_rounded)   (plDrawLayer2D*, plTextureID, plVec2 tMin, plVec2 tMax, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags);
    void (*add_image_rounded_ex)(plDrawLayer2D*, plTextureID, plVec2 tMin, plVec2 tMax, plVec2 tUvMin, plVec2 tUvMax, uint32_t uColor, float fRadius, uint32_t uSegments, plDrawRectFlags eFlags);

    // drawing (text)
    void (*add_text)   (plDrawLayer2D*, plVec2 p, plDrawTextOptions, const char* fmt, ...);
    void (*add_text_va)(plDrawLayer2D*, plVec2 p, plDrawTextOptions, const char* fmt, va_list args);

    // clipping
    void          (*push_clip_rect_pt)(plDrawList2D*, const plRect*, bool bAccumulate);
    void          (*push_clip_rect)   (plDrawList2D*, plRect, bool bAccumulate);
    void          (*pop_clip_rect)    (plDrawList2D*);
    const plRect* (*get_clip_rect)    (plDrawList2D*);

    // primitives (advanced)
    void     (*primitive_reserve)       (plDrawLayer2D*, uint32_t indexCount, uint32_t vertexCount);
    void     (*primitive_vertex)        (plDrawLayer2D*, plVec2 pos, uint32_t color, plVec2 uv);
    void     (*primitive_write_vertex)  (plDrawLayer2D*, plVec2 pos, uint32_t color, plVec2 uv);
    void     (*primitive_write_index)   (plDrawLayer2D*, uint32_t index);
    uint32_t (*primitive_get_next_index)(plDrawLayer2D*);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~3D~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // drawlists
    // Persistent lists retain geometry/text across new_frame(). Add calls append.
    // Clear before rebuilding. Unchanged solid/line geometry uploads only once.
    // Text is retained but projected/uploaded on each submission.
    plDrawList3D* (*request_3d_drawlist)(plDrawList3DFlags);
    void          (*return_3d_drawlist) (plDrawList3D*);
    void          (*clear_3d_drawlist)  (plDrawList3D*); // clears contents, preserves flags

    // text
    void (*add_3d_text)   (plDrawList3D*, plVec3 p, plDrawTextOptions, const char* fmt, ...);
    void (*add_3d_text_va)(plDrawList3D*, plVec3 p, plDrawTextOptions, const char* fmt, va_list args);

    // solid
    void (*add_3d_triangle_filled)    (plDrawList3D*, plVec3 p0, plVec3 p1, plVec3 p2, plDrawSolidOptions);
    void (*add_3d_circle_xz_filled)   (plDrawList3D*, plVec3 center, float radius, uint32_t segments, plDrawSolidOptions);
    void (*add_3d_band_xz_filled)     (plDrawList3D*, plVec3 center, float innerRadius, float outerRadius, uint32_t segments, plDrawSolidOptions);
    void (*add_3d_band_xy_filled)     (plDrawList3D*, plVec3 center, float innerRadius, float outerRadius, uint32_t segments, plDrawSolidOptions);
    void (*add_3d_band_yz_filled)     (plDrawList3D*, plVec3 center, float innerRadius, float outerRadius, uint32_t segments, plDrawSolidOptions);
    void (*add_3d_centered_box_filled)(plDrawList3D*, plVec3 center, float width, float height, float depth, plDrawSolidOptions);
    void (*add_3d_plane_xz_filled)    (plDrawList3D*, plVec3 center, float width, float height, plDrawSolidOptions);
    void (*add_3d_plane_xy_filled)    (plDrawList3D*, plVec3 center, float width, float height, plDrawSolidOptions);
    void (*add_3d_plane_yz_filled)    (plDrawList3D*, plVec3 center, float width, float height, plDrawSolidOptions);
    void (*add_3d_sphere_filled)      (plDrawList3D*, plSphere, uint32_t latBands, uint32_t longBands, plDrawSolidOptions);
    void (*add_3d_cylinder_filled)    (plDrawList3D*, plCylinder, uint32_t segments, plDrawSolidOptions);
    void (*add_3d_cone_filled)        (plDrawList3D*, plCone, uint32_t segments, plDrawSolidOptions);

    // wireframe
    void (*add_3d_line)        (plDrawList3D*, plVec3 p0, plVec3 p1, plDrawLineOptions);
    void (*add_3d_cross)       (plDrawList3D*, plVec3 p, float length, plDrawLineOptions);
    void (*add_3d_transform)   (plDrawList3D*, const plMat4* transform, float length, plDrawLineOptions);
    void (*add_3d_frustum)     (plDrawList3D*, const plMat4* transform, plDrawFrustumDesc, plDrawLineOptions);
    void (*add_3d_centered_box)(plDrawList3D*, plVec3 center, float width, float height, float depth, plDrawLineOptions);
    void (*add_3d_aabb)        (plDrawList3D*, plVec3 minP, plVec3 maxP, plDrawLineOptions);
    void (*add_3d_bezier_quad) (plDrawList3D*, plVec3 p0, plVec3 p1, plVec3 p2, uint32_t segments, plDrawLineOptions);
    void (*add_3d_bezier_cubic)(plDrawList3D*, plVec3 p0, plVec3 p1, plVec3 p2, plVec3 tP3, uint32_t segments, plDrawLineOptions);
    void (*add_3d_circle_xz)   (plDrawList3D*, plVec3 center, float radius, uint32_t segments, plDrawLineOptions);
    void (*add_3d_sphere)      (plDrawList3D*, plSphere, uint32_t latBands, uint32_t longBands, plDrawLineOptions);
    void (*add_3d_capsule)     (plDrawList3D*, plCapsule, uint32_t latBands, uint32_t longBands, plDrawLineOptions);
    void (*add_3d_cylinder)    (plDrawList3D*, plCylinder, uint32_t segments, plDrawLineOptions);
    void (*add_3d_cone)        (plDrawList3D*, plCone, uint32_t segments, plDrawLineOptions);

} plDrawI;

//-----------------------------------------------------------------------------
// [SECTION] enums
//-----------------------------------------------------------------------------

enum _plDrawList3DFlags
{
    PL_DRAW_LIST_3D_FLAG_NONE       = 0,
    PL_DRAW_LIST_3D_FLAG_PERSISTENT = 1 << 0,
};

enum _plDrawFlags
{
    PL_DRAW_FLAG_NONE            = 0,
    PL_DRAW_FLAG_DEPTH_TEST      = 1 << 0,
    PL_DRAW_FLAG_DEPTH_WRITE     = 1 << 1,
    PL_DRAW_FLAG_CULL_FRONT      = 1 << 2,
    PL_DRAW_FLAG_CULL_BACK       = 1 << 3,
    PL_DRAW_FLAG_FRONT_FACE_CW   = 1 << 4,
    PL_DRAW_FLAG_REVERSE_Z_DEPTH = 1 << 5,
};

// Inside is right along the path; use clockwise closed shapes.
// Zero flags: centered stroke, automatic bevels at miter limit 4, AA butt caps.
enum _plDrawStrokeFlags
{
    PL_DRAW_STROKE_NONE          = 0,
    PL_DRAW_STROKE_CLOSED        = 1 << 0,
    PL_DRAW_STROKE_INSIDE        = 1 << 1,
    PL_DRAW_STROKE_OUTSIDE       = 1 << 2,
    PL_DRAW_STROKE_CENTER_BIASED = 1 << 3,
    PL_DRAW_STROKE_CAP_SQUARE    = 1 << 4,
    PL_DRAW_STROKE_JOIN_MITER    = 1 << 5,
    PL_DRAW_STROKE_NO_AA         = 1 << 6,
    PL_DRAW_STROKE_NO_AA_CAPS    = 1 << 7
};

enum _plDrawRectFlags
{
    PL_DRAW_RECT_FLAG_NONE                       = 0, // default: PL_DRAW_RECT_FLAG_ROUND_CORNERS_ALL
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_LEFT     = 1 << 0,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_RIGHT    = 1 << 1,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_LEFT  = 1 << 2,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_RIGHT = 1 << 4,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_NONE         = 1 << 5,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP          = PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_LEFT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_RIGHT,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM       = PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_LEFT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_RIGHT,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_LEFT         = PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_LEFT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_LEFT,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_RIGHT        = PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_RIGHT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_RIGHT,
    PL_DRAW_RECT_FLAG_ROUND_CORNERS_ALL          = PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_LEFT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_TOP_RIGHT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_LEFT | PL_DRAW_RECT_FLAG_ROUND_CORNERS_BOTTOM_RIGHT,
};

//-----------------------------------------------------------------------------
// [SECTION] structs
//-----------------------------------------------------------------------------

typedef struct _plDrawInit
{
    plDevice* ptDevice;
} plDrawInit;

typedef struct _plDrawFrustumDesc
{
    float fYFov;
    float fAspectRatio;
    float fNearZ;
    float fFarZ;
} plDrawFrustumDesc;

typedef struct _plDrawLineOptions
{
    uint32_t          uColor;
    float             fThickness;
    plDrawStrokeFlags tFlags; // 2D only; zero preserves centered strokes.
} plDrawLineOptions;

typedef struct _plDrawSolidOptions
{
    uint32_t uColor;
} plDrawSolidOptions;

typedef struct _plDrawTextOptions
{
    plFont*     ptFont;
    float       fSize;      // if zero, will use loaded size
    uint32_t    uColor;
    float       fWrap;      // 0.0f, no wrap
    const char* pcTextEnd;  // if null terminated or using variable args, set to NULL
    plMat3      tTransform; // default: identity
    plVec2      tClipMin;
    plVec2      tClipMax;
} plDrawTextOptions;

typedef struct _plFontGlyph
{
    float x0;
    float y0;
    float u0;
    float v0;
    float x1;
    float y1;
    float u1;
    float v1;
    float fXAdvance;
    float fLeftBearing;  
    int   iSDF : 1;
} plFontGlyph;

typedef struct _plFontRange
{
    int         iFirstCodePoint;
    uint32_t    uCharCount;

    // [INTERNAL]
    uint32_t _uConfigIndex;
} plFontRange;

typedef struct _plFontConfig
{
    float              fSize;
    const plFontRange* ptRanges;
    uint32_t           uRangeCount;
    const int*         piIndividualChars;
    uint32_t           uIndividualCharCount;
    plFont*            ptMergeFont;

    // BITMAP ONLY
    uint32_t uVOverSampling;
    uint32_t uHOverSampling;

    // SDF ONLY (ttf only)
    bool          bSdf;
    int           iSdfPadding;
    unsigned char ucOnEdgeValue;
    
    // [INTERNAL]
    plFontRange* _sbtRanges;
    plFontChar* _sbtCharData;
    float       _fSdfPixelDistScale;
    uint32_t    _uSdfRectOffset;
} plFontConfig;

typedef struct _plFont
{
    float fSize; // loaded size
    
    // [INTERNAL]
    float                   _fLineSpacing;
    plFontRange*            _sbtRanges;
    uint32_t                _uCodePointCount;
    uint32_t*               _auCodePoints; // glyph index lookup based on codepoint
    plFontGlyph*            _sbtGlyphs;     // glyphs
    plFontConfig*           _sbtConfigs;
    struct _plFontPrepData* _sbtPreps;
    plFont*                 _ptNextFont;
    plFontGlyph*            _ptFallbackGlyph;
} plFont;

#ifdef __cplusplus
}
#endif

#endif // PL_DRAW_EXT_H
