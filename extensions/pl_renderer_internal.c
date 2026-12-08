/*
   pl_renderer_internal.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] probe sample helpers & shader options
// [SECTION] celestial lighting
// [SECTION] math & culling helpers
// [SECTION] culling support & job callbacks
// [SECTION] skinning
// [SECTION] buffer growth & suballocation
// [SECTION] shadow atlas packing
// [SECTION] point & spot shadows
// [SECTION] directional shadows
// [SECTION] sun cascades
// [SECTION] probe capture G-buffer packs
// [SECTION] drawable slots & geometry uploads
// [SECTION] bindless texture indices
// [SECTION] probe visibility, SH projection & reflection filtering
// [SECTION] drawable classification & render bins
// [SECTION] shared geometry & lighting passes
// [SECTION] view debug geometry
// [SECTION] picking & outline passes
// [SECTION] screen-space depth, AO & indirect lighting
// [SECTION] bloom
// [SECTION] clouds
// [SECTION] aerial perspective, tonemapping & FXAA
// [SECTION] probe capture workspaces & recording
// [SECTION] probe scheduling & GPU records
// [SECTION] scene bindings & atmosphere resources
// [SECTION] shader layouts & pipeline creation
// [SECTION] scene textures, buffers & BRDF LUT
// [SECTION] view resources & bindings
// [SECTION] probe output & capture resources
// [SECTION] skybox conversion
// [SECTION] shared renderer resource initialization
// [SECTION] scene membership & instance updates
// [SECTION] material shader variants
// [SECTION] debug drawlist population
// [SECTION] global sky probe capture
// [SECTION] probe selection
// [SECTION] ocean resource lifecycle & FFT simulation
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_renderer_internal.h"

//-----------------------------------------------------------------------------
// [SECTION] probe sample helpers & shader options
//-----------------------------------------------------------------------------

static plVec3 pl__renderer_probe_position(plScene*, const plEnvironmentProbeData*, uint32_t uSample);

static inline plProbeSample*
pl__probe_active_sample(plEnvironmentProbeData* ptProbe)
{
    return &ptProbe->sbtSamples[ptProbe->uActiveSample];
}


// Starts a capture when an idle sample needs one; returns true if the sample has work.
static bool
pl__probe_sample_has_work(plProbeSample* ptSample, bool bRealtime)
{
    if(!ptSample->bFiltering && ptSample->uDirtyFaces == 0 && (ptSample->bRefreshPending || bRealtime))
    {
        ptSample->uCurrentFace = 0;
        ptSample->uDirtyFaces = 6;
        ptSample->bRefreshPending = false;
    }
    return ptSample->bFiltering || ptSample->uDirtyFaces > 0;
}

static bool
pl__probe_all_initialized(const plEnvironmentProbeData* ptProbe)
{
    const uint32_t uCount = pl_sb_size(ptProbe->sbtSamples);
    for(uint32_t i = 0; i < uCount; i++)
    {
        if(!ptProbe->sbtSamples[i].bInitialized)
            return false;
    }
    return uCount > 0;
}

// Keep development shaders unoptimized; optimize all renderer stages in release.
#ifdef PL_CONFIG_RELEASE
    #define PL_RENDERER_SHADER_OPTIMIZATION PL_SHADER_OPTIMIZATION_PERFORMANCE
#else
    #define PL_RENDERER_SHADER_OPTIMIZATION PL_SHADER_OPTIMIZATION_NONE
#endif

//-----------------------------------------------------------------------------
// [SECTION] celestial lighting
//-----------------------------------------------------------------------------

static float
pl__renderer_light_fade(float fLow, float fHigh, float fValue)
{
    float fT = pl_clampf(0.0f, (fValue - fLow) / (fHigh - fLow), 1.0f);
    return fT * fT * (3.0f - 2.0f * fT);
}

static void
pl__renderer_update_celestial_lighting(plGpuSceneData* ptData, const plRenderEnvironment* ptEnvironment)
{
    bool bNightSky = ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC && (ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_NIGHT_SKY);
    ptData->tNightSky = (plVec4){
        bNightSky ? pl_maxf(0.0f, ptEnvironment->fStarIntensity) : 0.0f,
        ptEnvironment->fStarRotation,
        bNightSky ? pl_maxf(0.0f, ptEnvironment->fMoonIntensity) : 0.0f,
        pl_clampf(0.0001f, ptEnvironment->fMoonRadius, 0.1f)
    };
    // A simple orbit tied to the authored sun, not a date/location ephemeris.
    // Waxing quarters are above the evening horizon; a full moon opposes the sun.
    float fMoonAngle = 2.0f * PL_PI * pl_clampf(0.0f, ptEnvironment->fMoonPhase, 1.0f);
    plVec3 tToSun = pl_mul_vec3_scalarf(ptEnvironment->tSunDirection, -1.0f);
    if(pl_dot_vec3(tToSun, tToSun) < 1e-12f)
        tToSun = (plVec3){0.0f, 1.0f, 0.0f};
    tToSun = pl_norm_vec3(tToSun);
    plVec3 tOrbitAxis = pl_cross_vec3(tToSun, (plVec3){0.0f, 1.0f, 0.0f});
    if(pl_dot_vec3(tOrbitAxis, tOrbitAxis) < 1e-8f)
        tOrbitAxis = (plVec3){1.0f, 0.0f, 0.0f};
    tOrbitAxis = pl_norm_vec3(tOrbitAxis);
    plVec3 tToMoon = pl_add_vec3(pl_mul_vec3_scalarf(tToSun, cosf(fMoonAngle)), pl_mul_vec3_scalarf(pl_cross_vec3(tOrbitAxis, tToSun), sinf(fMoonAngle)));
    ptData->tMoonDirection = (plVec4){tToMoon.x, tToMoon.y, tToMoon.z, 0.5f * (1.0f - cosf(fMoonAngle))};

    ptData->tSunDirection = (plVec4){-tToSun.x, -tToSun.y, -tToSun.z, 0.0f};
    ptData->tSunRadiance = (plVec4){.rgb = pl_mul_vec3_scalarf(ptEnvironment->tSunColor, pl_maxf(0.0f, ptEnvironment->fSunIntensity))};
    ptData->tDirection = ptData->tSunDirection.xyz;
    ptData->tColor = ptEnvironment->tSunColor;
    ptData->fIntensity = ptEnvironment->fSunIntensity;
    ptData->tMoonlight = (plVec4){0};
    if(ptEnvironment->eMode != PL_RENDERER_SKY_MODE_REALISTIC)
        return;

    // The sun reaches zero before changing shadow direction. Moonlight ramps
    // up after that point; never rotate a lit shadow map across the sky.
    float fSunVisibility = pl__renderer_light_fade(-0.01f, 0.035f, tToSun.y);
    float fNight = 1.0f - pl__renderer_light_fade(-0.105f, -0.01f, tToSun.y);
    float fMoonVisibility = pl__renderer_light_fade(0.0f, 0.05f, tToMoon.y);
    float fPhase = ptData->tMoonDirection.w;
    bool bMoonlight = bNightSky && (ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_MOONLIGHT);
    float fMoonIntensity = bMoonlight ? pl_maxf(0.0f, ptEnvironment->fMoonlightIntensity) * fPhase * fPhase * fMoonVisibility * fNight : 0.0f;
    plVec3 tMoonColor = {pl_maxf(0.0f, ptEnvironment->tMoonlightColor.r), pl_maxf(0.0f, ptEnvironment->tMoonlightColor.g), pl_maxf(0.0f, ptEnvironment->tMoonlightColor.b)};
    ptData->tMoonlight = (plVec4){.rgb = pl_mul_vec3_scalarf(tMoonColor, fMoonIntensity), .a = bMoonlight ? 1.0f : 0.0f};
    ptData->fIntensity *= fSunVisibility;
    if(bMoonlight && tToSun.y <= -0.01f)
    {
        ptData->tDirection = pl_mul_vec3_scalarf(tToMoon, -1.0f);
        ptData->tColor = tMoonColor;
        ptData->fIntensity = fMoonIntensity;
        ptData->tSunDirection.w = 1.0f;
    }
}

//-----------------------------------------------------------------------------
// [SECTION] math & culling helpers
//-----------------------------------------------------------------------------

static inline plCloudShadowGrid
pl__cloud_shadow_grid(plVec3 tDesiredCenter, plVec3 tHalfSize, const plVec3 atAxes[3], uint32_t uResolution, uint32_t uSlices)
{
    plCloudShadowGrid tGrid = {0};
    for(uint32_t i = 0; i < 3; i++)
    {
        const plVec3 tAxis = atAxes[i];
        const float fCount = (float)(i == 2 ? uSlices : uResolution);
        const float fRequired = fabsf(tAxis.x) * tHalfSize.x + fabsf(tAxis.y) * tHalfSize.y + fabsf(tAxis.z) * tHalfSize.z;
        // Stable size buckets prevent curvature adjustments from continuously
        // changing texel pitch. Reserve half a cell for center rounding.
        const float fExtent = exp2f(ceilf(log2f(fmaxf(fRequired, 0.001f) / (1.0f - 1.0f / fCount))));
        const float fPitch = 2.0f * fExtent / fCount;
        const float fProjected = tDesiredCenter.x * tAxis.x + tDesiredCenter.y * tAxis.y + tDesiredCenter.z * tAxis.z;
        const float fSnapped = floorf(fProjected / fPitch + 0.5f) * fPitch;
        tGrid.tCenter.x += tAxis.x * fSnapped;
        tGrid.tCenter.y += tAxis.y * fSnapped;
        tGrid.tCenter.z += tAxis.z * fSnapped;
        tGrid.atAxes[i].xyz = tAxis;
        tGrid.atAxes[i].w = fExtent;
    }
    return tGrid;
}

static inline plVec3d
pl__to_double_vec(plVec3 tVec)
{
    return (plVec3d){(double)tVec.x, (double)tVec.y, (double)tVec.z};
}

static plPlane
pl__make_plane_from_point_normal(plVec3 tPoint, plVec3 tNormal)
{
    tNormal = pl_norm_vec3(tNormal);

    plPlane tPlane = {0};
    tPlane.tDirection = tNormal;
    tPlane.fOffset = pl_dot_vec3(tNormal, tPoint);
    return tPlane;
}

static void
pl__camera_build_orthographic_frustum(const plCamera* ptCamera, plFrustum* ptFrustum)
{
    plVec3 tCenter = ptCamera->tPositionF;
    plVec3 tForward = pl_norm_vec3(ptCamera->tForwardVec);
    plVec3 tRight = pl_norm_vec3(ptCamera->tRightVec);
    plVec3 tUp = pl_norm_vec3(ptCamera->tUpVec);

    float fHalfWidth  = ptCamera->fWidth  * 0.5f;
    float fHalfHeight = ptCamera->fHeight * 0.5f;

    plVec3 tLeftPoint   = pl_sub_vec3(tCenter, pl_mul_vec3_scalarf(tRight, fHalfWidth));
    plVec3 tRightPoint  = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tRight, fHalfWidth));
    plVec3 tTopPoint    = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tUp, fHalfHeight));
    plVec3 tBottomPoint = pl_sub_vec3(tCenter, pl_mul_vec3_scalarf(tUp, fHalfHeight));

    plVec3 tNearPoint = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tForward, ptCamera->fNearZ));
    plVec3 tFarPoint  = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tForward, ptCamera->fFarZ));

    // inward-facing normals (same convention as the perspective frustum)
    plVec3 tLeftNormal   = tRight;
    plVec3 tRightNormal  = pl_mul_vec3_scalarf(tRight, -1.0f);
    plVec3 tTopNormal    = pl_mul_vec3_scalarf(tUp, -1.0f);
    plVec3 tBottomNormal = tUp;

    plVec3 tNearNormal = tForward;
    plVec3 tFarNormal  = pl_mul_vec3_scalarf(tForward, -1.0f);

    ptFrustum->atPlanes[0] = pl__make_plane_from_point_normal(tLeftPoint,   tLeftNormal);
    ptFrustum->atPlanes[1] = pl__make_plane_from_point_normal(tRightPoint,  tRightNormal);
    ptFrustum->atPlanes[2] = pl__make_plane_from_point_normal(tTopPoint,    tTopNormal);
    ptFrustum->atPlanes[3] = pl__make_plane_from_point_normal(tBottomPoint, tBottomNormal);
    ptFrustum->atPlanes[4] = pl__make_plane_from_point_normal(tNearPoint,   tNearNormal);
    ptFrustum->atPlanes[5] = pl__make_plane_from_point_normal(tFarPoint,    tFarNormal);
}

static void
pl__camera_build_perspective_frustum(const plCamera* ptCamera, plFrustum* ptFrustum)
{
    plVec3 tCenter = ptCamera->tPositionF;
    plVec3 tForward = pl_norm_vec3(ptCamera->tForwardVec);
    plVec3 tRight = pl_norm_vec3(ptCamera->tRightVec);
    plVec3 tUp = pl_norm_vec3(ptCamera->tUpVec);

    float fTanY = tanf(ptCamera->fYFov * 0.5f);
    float fTanX = fTanY * ptCamera->fAspectRatio;

    // Direction to frustum edge centers.
    plVec3 tLeftDir = pl_norm_vec3(pl_sub_vec3(tForward, pl_mul_vec3_scalarf(tRight, fTanX)));
    plVec3 tRightDir = pl_norm_vec3(pl_add_vec3(tForward, pl_mul_vec3_scalarf(tRight, fTanX)));
    plVec3 tTopDir = pl_norm_vec3(pl_add_vec3(tForward, pl_mul_vec3_scalarf(tUp, fTanY)));
    plVec3 tBottomDir = pl_norm_vec3(pl_sub_vec3(tForward, pl_mul_vec3_scalarf(tUp, fTanY)));

    // Inward-facing normals: inside is dot(normal, point) >= offset.
    plVec3 tLeftNormal   = pl_norm_vec3(pl_cross_vec3(tUp, tLeftDir));
    plVec3 tRightNormal  = pl_norm_vec3(pl_cross_vec3(tRightDir, tUp));
    plVec3 tTopNormal    = pl_norm_vec3(pl_cross_vec3(tRight, tTopDir));
    plVec3 tBottomNormal = pl_norm_vec3(pl_cross_vec3(tBottomDir, tRight));

    plVec3 tNearPoint = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tForward, ptCamera->fNearZ));
    plVec3 tFarPoint  = pl_add_vec3(tCenter, pl_mul_vec3_scalarf(tForward, ptCamera->fFarZ));

    plVec3 tNearNormal = tForward;
    plVec3 tFarNormal  = pl_mul_vec3_scalarf(tForward, -1.0f);

    ptFrustum->atPlanes[0] = pl__make_plane_from_point_normal(tCenter,         tLeftNormal);
    ptFrustum->atPlanes[1] = pl__make_plane_from_point_normal(tCenter,         tRightNormal);
    ptFrustum->atPlanes[2] = pl__make_plane_from_point_normal(tCenter,         tTopNormal);
    ptFrustum->atPlanes[3] = pl__make_plane_from_point_normal(tCenter,         tBottomNormal);
    ptFrustum->atPlanes[4] = pl__make_plane_from_point_normal(tNearPoint, tNearNormal);
    ptFrustum->atPlanes[5] = pl__make_plane_from_point_normal(tFarPoint,  tFarNormal);
}

//-----------------------------------------------------------------------------
// [SECTION] culling support & job callbacks
//-----------------------------------------------------------------------------

// Cache the same plane intersections and corner order used by GJK support.
static void
pl__renderer_prepare_cull_frustum(plCullData* ptData)
{
    const plFrustum* ptFrustum = &ptData->tFrustum;
    static const int aiCornerPlanes[8][3] = {
        {0, 3, 4}, {1, 3, 4}, {1, 2, 4}, {0, 2, 4},
        {0, 3, 5}, {1, 3, 5}, {1, 2, 5}, {0, 2, 5},
    };
    ptData->uFrustumCornerCount = 0;
    for (int ii = 0; ii < 8; ii++)
    {
        const plPlane* ptP0 = &ptFrustum->atPlanes[aiCornerPlanes[ii][0]];
        const plPlane* ptP1 = &ptFrustum->atPlanes[aiCornerPlanes[ii][1]];
        const plPlane* ptP2 = &ptFrustum->atPlanes[aiCornerPlanes[ii][2]];
        plVec3 tCross = pl_cross_vec3(ptP1->tDirection, ptP2->tDirection);
        float fDenom = pl_dot_vec3(ptP0->tDirection, tCross);
        if (fabsf(fDenom) < 1e-8f)
            continue;
        plVec3 tPoint = pl_mul_vec3_scalarf(pl_add_vec3(pl_add_vec3(pl_mul_vec3_scalarf(tCross, ptP0->fOffset), pl_mul_vec3_scalarf(pl_cross_vec3(ptP2->tDirection, ptP0->tDirection), ptP1->fOffset)), pl_mul_vec3_scalarf(pl_cross_vec3(ptP0->tDirection, ptP1->tDirection), ptP2->fOffset)), 1.0f / fDenom);
        ptData->atFrustumCorners[ptData->uFrustumCornerCount++] = tPoint;
    }
}

static plVec3
pl__renderer_support_cull_frustum(const void* pShape, plVec3 tDir)
{
    const plCullData* ptData = pShape;
    float fMaxDot = -FLT_MAX;
    plVec3 tBest = {0};
    for(uint32_t i = 0; i < ptData->uFrustumCornerCount; i++)
    {
        const float fDot = pl_dot_vec3(ptData->atFrustumCorners[i], tDir);
        if(fDot > fMaxDot)
        {
            fMaxDot = fDot;
            tBest = ptData->atFrustumCorners[i];
        }
    }
    return tBest;
}

static bool
pl__renderer_aabb_intersects_cull_frustum(const plAABB* ptBox, const plCullData* ptData)
{
    if(ptData->uFrustumCornerCount == 8)
    {
        // Double intermediates avoid losing small extents far from the origin.
        const double dCenterX = ((double)ptBox->tMin.x + ptBox->tMax.x) * 0.5;
        const double dCenterY = ((double)ptBox->tMin.y + ptBox->tMax.y) * 0.5;
        const double dCenterZ = ((double)ptBox->tMin.z + ptBox->tMax.z) * 0.5;
        const double dExtentX = ((double)ptBox->tMax.x - ptBox->tMin.x) * 0.5;
        const double dExtentY = ((double)ptBox->tMax.y - ptBox->tMin.y) * 0.5;
        const double dExtentZ = ((double)ptBox->tMax.z - ptBox->tMin.z) * 0.5;
        bool bInside = true;
        for(uint32_t i = 0; i < 6; i++)
        {
            const plPlane* ptPlane = &ptData->tFrustum.atPlanes[i];
            const double dX = ptPlane->tDirection.x * dCenterX;
            const double dY = ptPlane->tDirection.y * dCenterY;
            const double dZ = ptPlane->tDirection.z * dCenterZ;
            const double dDistance = dX + dY + dZ - ptPlane->fOffset;
            const double dRadius = fabs(ptPlane->tDirection.x) * dExtentX + fabs(ptPlane->tDirection.y) * dExtentY + fabs(ptPlane->tDirection.z) * dExtentZ;
            // Float planes/corners can disagree slightly near a boundary.
            const double dTolerance = 1e-4 + 8.0 * FLT_EPSILON * (fabs(dX) + fabs(dY) + fabs(dZ) + fabs(ptPlane->fOffset) + dRadius);
            if(dDistance + dRadius < -dTolerance)
                return false;
            if(!(dDistance - dRadius > dTolerance))
                bInside = false;
        }
        if(bInside)
            return true;
    }

    // Retain the tight intersection test for boundary and degenerate cases.
    return gptGjk->pen(pl_gjk_support_aabb, ptBox, pl__renderer_support_cull_frustum, ptData, NULL);
}

static bool
pl__renderer_aabb_intersects_sphere(const plAABB* ptBox, const plSphere* ptSphere)
{
    // Closest point distance; touching bounds remain visible.
    double dDistanceSquared = 0.0;
    for(uint32_t i = 0; i < 3; i++)
    {
        const double dCenter = ptSphere->tCenter.d[i];
        const double dDelta = dCenter < ptBox->tMin.d[i] ? (double)ptBox->tMin.d[i] - dCenter : dCenter > ptBox->tMax.d[i] ? dCenter - (double)ptBox->tMax.d[i] : 0.0;
        dDistanceSquared += dDelta * dDelta;
    }
    return dDistanceSquared <= (double)ptSphere->fRadius * ptSphere->fRadius;
}

static void
pl__renderer_cull_job(plInvocationData tInvoData, void* pData, void* pGroupSharedMemory)
{
    plCullData* ptCullData = pData;
    plScene* ptScene = ptCullData->ptScene;
    uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[tInvoData.uGlobalIndex];
    plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
    plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
    plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
    ptDrawable->bCulled = true;

    if(ptObject->tFlags & PL_OBJECT_FLAGS_RENDERABLE)
    {
        if(ptDrawable->uInstanceCount == 1) // ignore instanced
        {
            if(pl__renderer_aabb_intersects_cull_frustum(&ptObject->tAABB, ptCullData))
            {
                ptDrawable->bCulled = false;
            }
        }
        else
        {
            ptDrawable->bCulled = false;
        }
    }
}

static void
pl__renderer_cull_point_light_job(plInvocationData tInvoData, void* pData, void* pGroupSharedMemory)
{
    plCullData* ptCullData = pData;
    plScene* ptScene = ptCullData->ptScene;
    uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[tInvoData.uGlobalIndex];
    plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
    plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
    plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
    ptDrawable->bCulled = true;

    if(ptObject->tFlags & PL_OBJECT_FLAGS_RENDERABLE)
    {
        if(ptDrawable->uInstanceCount == 1) // ignore instanced
        {
            if(pl__renderer_aabb_intersects_sphere(&ptObject->tAABB, &ptCullData->tSphere))
            {
                ptDrawable->bCulled = false;
            }
        }
        else
        {
            ptDrawable->bCulled = false;
        }
    }
}

static void
pl__renderer_cull_spot_light_job(plInvocationData tInvoData, void* pData, void* pGroupSharedMemory)
{
    plCullData* ptCullData = pData;
    plScene* ptScene = ptCullData->ptScene;
    uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[tInvoData.uGlobalIndex];
    plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
    plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
    plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
    ptDrawable->bCulled = true;

    if(ptObject->tFlags & PL_OBJECT_FLAGS_RENDERABLE)
    {
        if(ptDrawable->uInstanceCount == 1) // ignore instanced
        {
            if(gptGjk->pen(pl_gjk_support_aabb, &ptObject->tAABB, pl_gjk_support_cone, &ptCullData->tCone, NULL))
            {
                ptDrawable->bCulled = false;
            }
        }
        else
        {
            ptDrawable->bCulled = false;
        }
    }
}

//-----------------------------------------------------------------------------
// [SECTION] skinning
//-----------------------------------------------------------------------------

static void
pl__renderer_perform_skinning(plCommandBuffer* ptCommandBuffer, plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    plDevice* ptDevice = gptData->ptDevice;

    // update skin textures
    const uint32_t uSkinCount = pl_sb_size(ptScene->sbtSkinData);

    if(uSkinCount)
    {

        const plPassResources tPassResources = {
            .atBuffers = {
                { .tHandle = ptScene->tStorageBuffer, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->tVertexBuffer,  .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atDynamicSkinBuffer[gptGfx->get_current_frame_index()], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE }
            }
        };

        gptGfx->begin_compute_pass(ptCommandBuffer, &tPassResources);
        gptGfx->push_debug_group(ptCommandBuffer, "Skinning Compute", (plVec4){1.0f, 0.0f, 1.0f, 1.0f});
        for(uint32_t i = 0; i < uSkinCount; i++)
        {
            if(!ptScene->sbtSkinData[i].bActive)
                continue;

            PL_RENDERER_STAT("renderer / skinning dispatches", 1);
            PL_RENDERER_STAT("renderer / skinned vertices", ptScene->sbtSkinData[i].uVertexCount);
                
            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynSkinData));
            plGpuDynSkinData* ptDynamicData = (plGpuDynSkinData*)tDynamicBinding.pcData;
            ptDynamicData->iSourceDataOffset = ptScene->sbtSkinData[i].iSourceDataOffset;
            ptDynamicData->iDestDataOffset = ptScene->sbtSkinData[i].iDestDataOffset;
            ptDynamicData->iDestVertexOffset = ptScene->sbtSkinData[i].iDestVertexOffset;
            ptDynamicData->uMaxSize = ptScene->sbtSkinData[i].uVertexCount;
            ptDynamicData->uMatrixOffset = (uint32_t)ptScene->sbtSkinData[i].ptFreeListNode->uOffset / sizeof(plMat4);

            const plDispatch tDispach = {
                .uGroupCountX     = (uint32_t)ceilf((float)ptScene->sbtSkinData[i].uVertexCount / 64.0f),
                .uGroupCountY     = 1,
                .uGroupCountZ     = 1,
                .uThreadPerGroupX = 64,
                .uThreadPerGroupY = 1,
                .uThreadPerGroupZ = 1
            };
            const plBindGroupHandle atBindGroups[] = {
                ptScene->tSkinBindGroup0,
                ptScene->atSkinBindGroup1[gptGfx->get_current_frame_index()]
            };
            gptGfx->bind_compute_bind_groups(ptCommandBuffer, ptScene->tSkinningShader, 0, 2, atBindGroups, 1, &tDynamicBinding);
            gptGfx->bind_compute_shader(ptCommandBuffer, ptScene->tSkinningShader);
            gptGfx->dispatch(ptCommandBuffer, 1, &tDispach);
        }
        gptGfx->pop_debug_group(ptCommandBuffer);
        gptGfx->end_compute_pass(ptCommandBuffer);
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] buffer growth & suballocation
//-----------------------------------------------------------------------------

static bool
pl__renderer_grow_buffer(plScene* ptScene, plBufferHandle* ptHandle, uint64_t uCapacity)
{
    const plBufferDesc tDesc = gptGfx->get_buffer(gptData->ptDevice, *ptHandle)->tDesc;
    if(!gptStage->grow_buffer(ptHandle, uCapacity))
        return false;
    if(uCapacity > tDesc.szByteSize)
    {
        ptScene->uResourceGrowthCount++;
        gptScreenLog->add_message_ex(0, 5.0, PL_COLOR_32_CYAN, 1.0f, "Renderer grew %s: %llu -> %llu bytes", tDesc.pcDebugName ? tDesc.pcDebugName : "buffer", (unsigned long long)tDesc.szByteSize, (unsigned long long)uCapacity);
    }
    return true;
}

// Allocation is deliberately synchronous. It must run before
// recording draws. Handles and descriptors are replaced only after all queued
// work using the old resources has completed; offsets and live nodes are stable.
static plFreeListNode*
pl__renderer_allocate_node(plScene* ptScene, plFreeList* ptList, uint64_t uSize)
{
    plFreeListNode* ptNode = gptFreeList->get_node(ptList, uSize);
    if(ptNode)
        return ptNode;

    const uint64_t uQuantum = ptList->_uMinNodeSize;
    uSize = pl_max(uSize, uQuantum);
    if(uSize > UINT32_MAX || ptList->uSize > UINT32_MAX - uSize)
        return NULL;
    uint64_t uCapacity = pl_max(ptList->uSize * 2, ptList->uSize + uSize);
    uCapacity = ((uCapacity + uQuantum - 1) / uQuantum) * uQuantum;
    if(uCapacity > UINT32_MAX)
        return NULL;

    plBufferHandle* ptHandles = NULL;
    uint32_t uCount = 1;
    uint64_t uElementSize = 1;
    if(ptList == &ptScene->tIndexBufferFreeList)         ptHandles = &ptScene->tIndexBuffer;
    else if(ptList == &ptScene->tVertexBufferFreeList)   ptHandles = &ptScene->tVertexBuffer;
    else if(ptList == &ptScene->tStorageBufferFreeList)  ptHandles = &ptScene->tStorageBuffer;
    else if(ptList == &ptScene->tMaterialFreeList)       ptHandles = &ptScene->tMaterialDataBuffer;
    else if(ptList == &ptScene->tInstanceFreelist)
    {
        ptHandles = &ptScene->tInstanceBuffer;
        uElementSize = sizeof(plShadowInstanceBufferData);
    }
    else if(ptList == &ptScene->tTransformFreelist)
    {
        ptHandles = ptScene->atTransformBuffer;
        uElementSize = sizeof(plGpuTransform);
        uCount = gptGfx->get_frames_in_flight();
    }
    else if(ptList == &ptScene->tSkinBufferFreeList)
    {
        ptHandles = ptScene->atDynamicSkinBuffer;
        uCount = gptGfx->get_frames_in_flight();
    }
    else if(ptList == &ptScene->tShadowCameraFreeList)
    {
        ptHandles = ptScene->atShadowCameraBuffers;
        uCount = gptGfx->get_frames_in_flight();
    }
    if(!ptHandles || uCapacity > SIZE_MAX / uElementSize)
        return NULL;

    bool bGrown = true;
    for(uint32_t i = 0; i < uCount; i++)
    {
        if(!pl__renderer_grow_buffer(ptScene, &ptHandles[i], uCapacity * uElementSize))
        {
            bGrown = false;
            break;
        }
    }
    if(bGrown)
        bGrown = gptFreeList->grow(ptList, uCapacity);
    if(bGrown)
    {
        if(ptList == &ptScene->tIndexBufferFreeList)         ptScene->tInit.szIndexBufferSize = (size_t)uCapacity;
        else if(ptList == &ptScene->tVertexBufferFreeList)   ptScene->tInit.szVertexBufferSize = (size_t)uCapacity;
        else if(ptList == &ptScene->tStorageBufferFreeList)  ptScene->tInit.szDataBufferSize = (size_t)uCapacity;
        else if(ptList == &ptScene->tMaterialFreeList)       ptScene->tInit.szMaterialBufferSize = (size_t)uCapacity;
        else if(ptList == &ptScene->tSkinBufferFreeList)     ptScene->tInit.szSkinBufferSize = (size_t)uCapacity;
        else if(ptList == &ptScene->tTransformFreelist)      ptScene->uTransformCapacity = (uint32_t)uCapacity;
        else if(ptList == &ptScene->tInstanceFreelist)       ptScene->uShadowInstanceCapacity = (uint32_t)uCapacity;
    }
    // Even a partial multi-buffer replacement must rebind the handles it changed.
    pl__renderer_scene_update_bindgroups(ptScene);
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbptViews); i++)
        pl__renderer_view_update_bindgroups(ptScene->sbptViews[i]);
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeData); i++)
        pl__renderer_probe_update_bindgroups(ptScene, &ptScene->sbtProbeData[i]);
    pl__renderer_probe_update_capture_bindgroups(ptScene);
    return bGrown ? gptFreeList->get_node(ptList, uSize) : NULL;
}

static bool
pl__renderer_reserve_buffer(plScene* ptScene, plBufferHandle* ptHandle, uint64_t uBytes, bool* pbChanged)
{
    const uint64_t uCapacity = gptGfx->get_buffer(gptData->ptDevice, *ptHandle)->tDesc.szByteSize;
    if(uBytes <= uCapacity)
        return true;
    if(uBytes > SIZE_MAX / 2 || uCapacity > SIZE_MAX / 2)
        return false;
    if(!pl__renderer_grow_buffer(ptScene, ptHandle, pl_max(uBytes, uCapacity * 2)))
        return false;
    *pbChanged = true;
    return true;
}

// Reserve before any CPU writes or command recording.
static bool
pl__renderer_reserve_lighting_buffers(plScene* ptScene)
{
    bool bChanged = false;
    bool bOkay = true;
    const uint64_t uPoints = pl_sb_size(ptScene->sbtPointLightData);
    const uint64_t uSpots = pl_sb_size(ptScene->sbtSpotLightData);
    const uint64_t uDirections = pl_sb_size(ptScene->sbtDirectionLightData);
    bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->tGPUProbeDataBuffers, (uint64_t)pl_sb_size(ptScene->sbtProbeData) * sizeof(plGpuProbe), &bChanged);
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->atPointLightBuffer[i], uPoints * sizeof(plGpuPointLight), &bChanged);
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->atSpotLightBuffer[i], uSpots * sizeof(plGpuSpotLight), &bChanged);
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->atDirectionLightBuffer[i], uDirections * sizeof(plGpuDirectionLight), &bChanged);
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->atPointLightShadowDataBuffer[i], uPoints * sizeof(plGpuPointLightShadow), &bChanged);
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptScene->atSpotLightShadowDataBuffer[i], uSpots * sizeof(plGpuSpotLightShadow), &bChanged);
        for(uint32_t j = 0; j < pl_sb_size(ptScene->sbptViews); j++)
        {
            plView* ptView = ptScene->sbptViews[j];
            bOkay &= pl__renderer_reserve_buffer(ptScene, &ptView->tShadows.atDirectionalCameraBuffers[i], uDirections * sizeof(plMat4), &bChanged);
            bOkay &= pl__renderer_reserve_buffer(ptScene, &ptView->tShadows.atDirectionalDataBuffers[i], uDirections * sizeof(plGpuDirectionLightShadow), &bChanged);
        }
    }
    // Index 0 is the sky probe's own capture; the rest are the shared per-resolution workspaces.
    for(uint32_t i = 0; i <= pl_sb_size(ptScene->sbtProbeCaptures); i++)
    {
        plEnvironmentProbeData* ptProbe = i == 0 ? &ptScene->sbtProbeData[0] : &ptScene->sbtProbeCaptures[i - 1];
        if(!gptGfx->is_buffer_valid(gptData->ptDevice, ptProbe->tViewBuffer))
            continue;
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptProbe->tDShadowCameraBuffers, uDirections * sizeof(plMat4), &bChanged);
        bOkay &= pl__renderer_reserve_buffer(ptScene, &ptProbe->tDLightShadowDataBuffer, uDirections * 6 * sizeof(plGpuDirectionLightShadow), &bChanged);
        if(i == 0)
        {
            ptScene->tDefaultProbeData.tDShadowCameraBuffers = ptProbe->tDShadowCameraBuffers;
            ptScene->tDefaultProbeData.tDLightShadowDataBuffer = ptProbe->tDLightShadowDataBuffer;
        }
    }
    if(bChanged)
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbptViews); i++)
            pl__renderer_view_update_bindgroups(ptScene->sbptViews[i]);
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeData); i++)
            pl__renderer_probe_update_bindgroups(ptScene, &ptScene->sbtProbeData[i]);
        pl__renderer_probe_update_capture_bindgroups(ptScene);
    }
    return bOkay;
}

//-----------------------------------------------------------------------------
// [SECTION] shadow atlas packing
//-----------------------------------------------------------------------------

static bool
pl__renderer_fit_shadow_atlas(plScene* ptScene, bool bSun, plPackRect* ptRects, uint32_t uCount)
{
    uint32_t* puResolution = bSun ? &ptScene->uSunShadowAtlasResolution : &ptScene->uShadowAtlasResolution;
    plTextureHandle* ptHandle = bSun ? &ptScene->tSunShadowTexture : &ptScene->tShadowTexture;
    uint32_t* puIndex = bSun ? &ptScene->uSunShadowAtlasIndex : &ptScene->uShadowAtlasIndex;
    const uint32_t uMaxSize = gptGfx->get_device_info(gptData->ptDevice)->tLimits.uMaxTextureSize;
    uint32_t uResolution = *puResolution;
    for(;;)
    {
        gptRect->pack(uResolution, uResolution, ptRects, uCount);
        bool bPacked = true;
        for(uint32_t i = 0; i < uCount; i++)
            bPacked &= ptRects[i].iWasPacked != 0;
        if(bPacked)
            break;
        if(uResolution >= uMaxSize)
        {
            PL_LOG_ERROR(gptLog, gptData->uLogChannel, "Shadow atlas exceeds device texture limit; reduce shadow resolutions or light count");
            return false;
        }
        uResolution = uResolution > uMaxSize / 2 ? uMaxSize : uResolution * 2;
    }
    if(uResolution == *puResolution)
        return true;

    // Shadow content is regenerated this frame; no texture copy is necessary.
    // Fence the shared graphics queue explicitly. Metal's legacy flush_device
    // implementation only sleeps, so it is not a resource-lifetime guarantee.
    plCommandBuffer* ptFence = gptGfx->request_command_buffer(gptStarter->get_current_command_pool(), "grow shadow atlas");
    gptGfx->begin_command_recording(ptFence);
    gptGfx->end_command_recording(ptFence);
    gptGfx->submit_command_buffer(ptFence, NULL);
    gptGfx->wait_on_command_buffer(ptFence);
    gptGfx->return_command_buffer(ptFence);
    plTextureDesc tDesc = gptGfx->get_texture(gptData->ptDevice, *ptHandle)->tDesc;
    tDesc.tDimensions.x = tDesc.tDimensions.y = (float)uResolution;
    plTextureHandle tNew = {0};
    gptStarter->create_texture(&tDesc, NULL, 0, &tNew);
    if(!gptGfx->is_texture_valid(gptData->ptDevice, tNew))
        return false;
    // The just-returned slot is reused immediately, retaining the bindless index.
    pl__renderer_return_bindless_texture_index(ptScene, *ptHandle);
    *puIndex = pl__renderer_get_bindless_texture_index(ptScene, tNew);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, *ptHandle);
    *ptHandle = tNew;
    ptScene->uResourceGrowthCount++;
    gptScreenLog->add_message_ex(0, 5.0, PL_COLOR_32_CYAN, 1.0f, "Renderer grew %s shadow atlas: %u x %u -> %u x %u", bSun ? "sun" : "general", *puResolution, *puResolution, uResolution, uResolution);
    *puResolution = uResolution;
    return true;
}

static bool
pl__renderer_pack_shadow_atlas(plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    
    pl_sb_reset(ptScene->sbtShadowRects);
    pl_sb_reset(ptScene->sbtShadowRectData);

    uint32_t uLightCount = pl_sb_size(ptScene->sbtPointLights);

    for(uint32_t uLightIndex = 0; uLightIndex < uLightCount; uLightIndex++)
    {
        const plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtPointLights[uLightIndex].tEntity);

        // skip light if it doesn't cast shadows
        if(!(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW))
        {
            continue;
        }

        const plPackRect tPackRect = {
            .iWidth  = (int)(ptLight->uShadowResolution * 2),
            .iHeight = (int)(ptLight->uShadowResolution * 3),
            .iId     = (int)pl_sb_size(ptScene->sbtShadowRectData)
        };
        pl_sb_push(ptScene->sbtShadowRects, tPackRect);

        plShadowPackData tPackData = {
            .uLightIndex = uLightIndex,
            .tType       = ptLight->tType
        };
        pl_sb_push(ptScene->sbtShadowRectData, tPackData);

    }

    uLightCount = pl_sb_size(ptScene->sbtSpotLights);
    for(uint32_t uLightIndex = 0; uLightIndex < uLightCount; uLightIndex++)
    {
        const plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtSpotLights[uLightIndex].tEntity);

        // skip light if it doesn't cast shadows
        if(!(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW))
        {
            continue;
        }

        const plPackRect tPackRect = {
            .iWidth  = (int)ptLight->uShadowResolution,
            .iHeight = (int)ptLight->uShadowResolution,
            .iId     = (int)pl_sb_size(ptScene->sbtShadowRectData)
        };
        pl_sb_push(ptScene->sbtShadowRects, tPackRect);

        plShadowPackData tPackData = {
            .uLightIndex = uLightIndex,
            .tType       = ptLight->tType
        };
        pl_sb_push(ptScene->sbtShadowRectData, tPackData);
    }

    const uint32_t uRectCount = pl_sb_size(ptScene->sbtShadowRects);
    const bool bPacked = pl__renderer_fit_shadow_atlas(ptScene, false, ptScene->sbtShadowRects, uRectCount);


    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return bPacked;
}

static bool
pl__renderer_pack_view_shadow_atlas(plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    
    pl_sb_reset(ptScene->sbtShadowViewRects);

    uint32_t uLightCount = pl_sb_size(ptScene->sbtDirectionLights);

    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    const plPackRect tSunPackRect = {
        .iWidth  = (int)ptSettings->tShadows.uShadowResolution * (int)ptSettings->tShadows.uShadowCascadeCount,
        .iHeight = (int)ptSettings->tShadows.uShadowResolution,
        .iId     = 0
    };
    pl_sb_push(ptScene->sbtShadowViewRects, tSunPackRect);

    for(uint32_t uLightIndex = 0; uLightIndex < uLightCount; uLightIndex++)
    {
        const plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtDirectionLights[uLightIndex].tEntity);

        // skip light if it doesn't cast shadows
        if(!(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW))
        {
            continue;
        }
        const plPackRect tPackRect = {
            .iWidth  = (int)(ptLight->uShadowResolution),
            .iHeight = (int)ptLight->uShadowResolution,
            .iId     = (int)uLightIndex
        };
        pl_sb_push(ptScene->sbtShadowViewRects, tPackRect);
    }

    // pack rects
    const uint32_t uRectCount = pl_sb_size(ptScene->sbtShadowViewRects);
    const bool bPacked = pl__renderer_fit_shadow_atlas(ptScene, true, ptScene->sbtShadowViewRects, uRectCount);


    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return bPacked;
}

//-----------------------------------------------------------------------------
// [SECTION] point & spot shadows
//-----------------------------------------------------------------------------

// Use the already packed atlas rectangles to upload light view/projection data
// (6 cube faces for point lights), then cull and draw casters for each light.
static void
pl__renderer_generate_shadow_maps(plCommandBuffer* ptCommandBuffer, plScene* ptScene, const plCamera** atCameras, uint32_t uCameraCount)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    // for convenience
    plDevice*     ptDevice   = gptData->ptDevice;
    plDrawStream* ptStream   = &gptData->tDrawStream;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    // pass 1: atlas placement & light cameras
    const uint32_t uLightCount = pl_sb_size(ptScene->sbtShadowRects);
    for(uint32_t uLightIndex = 0; uLightIndex < uLightCount; uLightIndex++)
    {
        const plPackRect* ptRect = &ptScene->sbtShadowRects[uLightIndex];

        const plShadowPackData* ptData = &ptScene->sbtShadowRectData[ptRect->iId];

        plLightComponent* ptLight = NULL;
        if(ptData->tType == PL_LIGHT_TYPE_POINT)     ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtPointLights[ptData->uLightIndex].tEntity);
        else if(ptData->tType == PL_LIGHT_TYPE_SPOT) ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtSpotLights[ptData->uLightIndex].tEntity);

        if(ptData->tType == PL_LIGHT_TYPE_DIRECTIONAL)
            continue;

        if(ptLight->tType == PL_LIGHT_TYPE_POINT)
        {

            plGpuPointLightShadow* ptShadowData = &ptScene->sbtPointLightShadowData[ptScene->sbtPointLightData[ptData->uLightIndex].iShadowIndex];
            ptShadowData->iShadowMapTexIdx = ptScene->uShadowAtlasIndex;
            ptShadowData->fFactor = (float)ptLight->uShadowResolution / (float)ptScene->uShadowAtlasResolution;
            ptShadowData->fXOffset = (float)ptRect->iX / (float)ptScene->uShadowAtlasResolution;
            ptShadowData->fYOffset = (float)ptRect->iY / (float)ptScene->uShadowAtlasResolution;

            plMat4 atCamViewProjs[6] = {0};

            plCamera tShadowCamera = {0};
            gptCamera->init(&tShadowCamera);
            tShadowCamera.eProjectionType = PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE;
            tShadowCamera.eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
            tShadowCamera.tPosition   = (plVec3d){(double)ptLight->tPosition.x, (double)ptLight->tPosition.y, (double)ptLight->tPosition.z};
            tShadowCamera.fNearZ       = ptLight->fRadius;
            tShadowCamera.fFarZ        = ptLight->fRange;
            tShadowCamera.fYFov        = PL_PI_2;
            tShadowCamera.fAspectRatio = 1.0f;

            const plVec2 atPitchYaw[6] = {
                {0.0, 0.0},
                {0.0, PL_PI},
                {0.0, PL_PI_2},
                {0.0, -PL_PI_2},
                {PL_PI_2, 0.0},
                {-PL_PI_2, 0.0}
            };

            for(uint32_t i = 0; i < 6; i++)
            {

                gptCamera->set_euler(&tShadowCamera, atPitchYaw[i].x, atPitchYaw[i].y, 0.0f);
                gptCamera->update(&tShadowCamera);
                atCamViewProjs[i] = pl_mul_mat4(&tShadowCamera.tProjMat, &tShadowCamera.tViewMat);
                ptShadowData->viewProjMat[i] = atCamViewProjs[i];
            }

            char* pcBufferStart = gptGfx->get_buffer(ptDevice, ptScene->atShadowCameraBuffers[uFrameIdx])->tMemoryAllocation.pHostMapped;
            memcpy(&pcBufferStart[ptScene->sbtPointLights[ptData->uLightIndex].ptShadowBufferOffset->uOffset], atCamViewProjs, sizeof(plMat4) * 6);
        }

        else if(ptLight->tType == PL_LIGHT_TYPE_SPOT)
        {
            plGpuSpotLightShadow* ptShadowData = &ptScene->sbtSpotLightShadowData[ptScene->sbtSpotLightData[ptData->uLightIndex].iShadowIndex];
            ptShadowData->iShadowMapTexIdx = ptScene->uShadowAtlasIndex;
            ptShadowData->fFactor = (float)ptLight->uShadowResolution / (float)ptScene->uShadowAtlasResolution;
            ptShadowData->fXOffset = (float)ptRect->iX / (float)ptScene->uShadowAtlasResolution;
            ptShadowData->fYOffset = (float)ptRect->iY / (float)ptScene->uShadowAtlasResolution;

            plMat4 tCamViewProjs = {0};

            plCamera tShadowCamera = {0};
            gptCamera->init(&tShadowCamera);
            tShadowCamera.eProjectionType = PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE;
            tShadowCamera.eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
            tShadowCamera.tPosition   = (plVec3d){(double)ptLight->tPosition.x, (double)ptLight->tPosition.y, (double)ptLight->tPosition.z};
            tShadowCamera.fNearZ       = ptLight->fRadius;
            tShadowCamera.fFarZ        = ptLight->fRange;
            tShadowCamera.fYFov        = ptLight->fOuterConeAngle * 2.0f;
            tShadowCamera.fAspectRatio = 1.0f;

            plVec3 tDirection = pl_norm_vec3(ptLight->tDirection);
            gptCamera->look_at(&tShadowCamera, pl__to_double_vec(ptLight->tPosition), pl__to_double_vec(pl_add_vec3(ptLight->tPosition, tDirection)), (plVec3){0.0f, 1.0f, 0.0f});
            gptCamera->update(&tShadowCamera);
            tCamViewProjs = pl_mul_mat4(&tShadowCamera.tProjMat, &tShadowCamera.tViewMat);
            ptShadowData->viewProjMat = tCamViewProjs;
            
            char* pcBufferStart = gptGfx->get_buffer(ptDevice, ptScene->atShadowCameraBuffers[uFrameIdx])->tMemoryAllocation.pHostMapped;
            memcpy(&pcBufferStart[ptScene->sbtSpotLights[ptData->uLightIndex].ptShadowBufferOffset->uOffset], &tCamViewProjs, sizeof(plMat4));
        }    
    }

    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);

    // pass 2: cull & draw casters (lights outside every camera are skipped)
    for(uint32_t uLightIndex = 0; uLightIndex < uLightCount; uLightIndex++)
    {
        const plPackRect* ptRect = &ptScene->sbtShadowRects[uLightIndex];

        const plShadowPackData* ptData = &ptScene->sbtShadowRectData[ptRect->iId];


        plLightComponent* ptLight = NULL;
        if(ptData->tType == PL_LIGHT_TYPE_POINT)     ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtPointLights[ptData->uLightIndex].tEntity);
        else if(ptData->tType == PL_LIGHT_TYPE_SPOT) ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtSpotLights[ptData->uLightIndex].tEntity);

        if(ptData->tType == PL_LIGHT_TYPE_DIRECTIONAL)
            continue;

        bool bVisibleToAnyCamera = false;

        for(uint32_t uCameraIndex = 0; uCameraIndex < uCameraCount; uCameraIndex++)
        {
            const plCamera* ptCamera = atCameras[uCameraIndex];

            if(ptLight->tType == PL_LIGHT_TYPE_POINT)
            {
                plSphere tSphere = {
                    .fRadius = ptLight->fRange,
                    .tCenter = ptLight->tPosition
                };

                plFrustum tFrustum = {0};
                if(ptCamera->eProjectionType == PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE)
                    pl__camera_build_perspective_frustum(ptCamera, &tFrustum);
                else
                    pl__camera_build_orthographic_frustum(ptCamera, &tFrustum);

                if(gptGjk->pen(pl_gjk_support_frustum, &tFrustum, pl_gjk_support_sphere, &tSphere, NULL))
                {
                    bVisibleToAnyCamera = true;
                }
            }

            else if(ptLight->tType == PL_LIGHT_TYPE_SPOT)
            {
                plCone tCone = {
                    .tTipPos = ptLight->tPosition,
                    .fRadius = tanf(ptLight->fOuterConeAngle) * ptLight->fRange,
                    .tBasePos = pl_add_vec3(ptLight->tPosition, pl_mul_vec3_scalarf(ptLight->tDirection, ptLight->fRange))
                };

                plFrustum tFrustum = {0};
                if(ptCamera->eProjectionType == PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE)
                    pl__camera_build_perspective_frustum(ptCamera, &tFrustum);
                else
                    pl__camera_build_orthographic_frustum(ptCamera, &tFrustum);

                if(gptGjk->pen(pl_gjk_support_frustum, &tFrustum, pl_gjk_support_cone, &tCone, NULL))
                {
                    bVisibleToAnyCamera = true;
                }
            }
        }

        if(!bVisibleToAnyCamera)
            continue;

        plAtomicCounter* ptCullCounter = NULL;
        pl_sb_reset(ptScene->sbtVisibleDrawables0);
        pl_sb_reset(ptScene->sbtVisibleDrawables1);

        plCullData tCullData = {
            .ptScene      = ptScene,
            .tSphere      = {
                .fRadius = ptLight->fRange,
                .tCenter = ptLight->tPosition
            },
            .tCone = {
                .tTipPos = ptLight->tPosition,
                .fRadius = tanf(ptLight->fOuterConeAngle) * ptLight->fRange,
                .tBasePos = pl_add_vec3(ptLight->tPosition, pl_mul_vec3_scalarf(ptLight->tDirection, ptLight->fRange))
            }
        };

        plJobDesc tJobDesc = {
            .pData = &tCullData
        };
        if(ptLight->tType == PL_LIGHT_TYPE_POINT)
            tJobDesc.task = pl__renderer_cull_point_light_job;
        else if(ptLight->tType == PL_LIGHT_TYPE_SPOT)
            tJobDesc.task = pl__renderer_cull_spot_light_job;

        gptJob->dispatch_batch(uDrawableCount, 0, tJobDesc, &ptCullCounter);
        gptJob->wait_for_counter(ptCullCounter);

        pl_sb_reserve(ptScene->sbtVisibleDrawables0, uDrawableCount);
        pl_sb_reserve(ptScene->sbtVisibleDrawables1, uDrawableCount);
        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
            if(!ptDrawable->bCulled)
            {
                plVisibleDrawable tVisibleDrawable = {
                    .uDrawableIndex = uDrawableIndex
                };
                if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_CASTS_SHADOW)
                {
                    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_HAS_ALPHA)
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables1, tVisibleDrawable);
                    }
                    else
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables0, tVisibleDrawable);
                    }
                }
            }
        }

        const uint32_t uVisibleOpaqueDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables0);
        const uint32_t uVisibleTransparentDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables1);

        if(ptLight->tType == PL_LIGHT_TYPE_POINT)
        {

            const uint32_t uCameraBufferIndex = (uint32_t)ptScene->sbtPointLights[ptData->uLightIndex].ptShadowBufferOffset->uOffset / sizeof(plMat4);

            // multi-viewport: one instanced draw covers all 6 cube faces (the
            // shadow instance buffer carries each instance's viewport index);
            // otherwise each face is drawn separately into its own viewport
            if(ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT)
            {

                gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
                gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
                *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
                PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
                for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
                {
                    plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
                    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                    plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                    ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                    ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                    ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                    ptDynamicData->iIndex = (int)uCameraBufferIndex;

                    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                    {
                        .tShader         = ptScene->tShadowShader,
                        .auDynamicBuffers = {
                            tDynamicBinding.uBufferHandle
                        },
                        .atVertexBuffers = {
                            ptScene->tVertexBuffer,
                        },
                        .tIndexBuffer         = ptScene->tIndexBuffer,
                        .uIndexOffset         = ptDrawable->uIndexOffset,
                        .uTriangleCount       = ptDrawable->uTriangleCount,
                        .uVertexOffset        = 0,
                        .atBindGroups = {
                            ptScene->atSceneBindGroups[uFrameIdx],
                            ptScene->atShadowBG[uFrameIdx]
                        },
                        .auDynamicBufferOffsets = {
                            tDynamicBinding.uByteOffset
                        },
                        .uInstanceOffset = ptDrawable->uInstanceIndex,
                        .uInstanceCount = 6 * ptDrawable->uInstanceCount
                    });
                }

                *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
                PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
                for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
                {
                    plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
                    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                    plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                    ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                    ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                    ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                    ptDynamicData->iIndex = (int)uCameraBufferIndex;

                    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                    {
                        .tShader        = ptScene->tShadowAlphaShader,
                        .auDynamicBuffers = {
                            tDynamicBinding.uBufferHandle
                        },
                        .atVertexBuffers = {
                            ptScene->tVertexBuffer,
                        },
                        .tIndexBuffer         = ptScene->tIndexBuffer,
                        .uIndexOffset         = ptDrawable->uIndexOffset,
                        .uTriangleCount       = ptDrawable->uTriangleCount,
                        .uVertexOffset        = 0,
                        .atBindGroups = {
                            ptScene->atSceneBindGroups[uFrameIdx],
                            ptScene->atShadowBG[uFrameIdx]
                        },
                        .auDynamicBufferOffsets = {
                            tDynamicBinding.uByteOffset
                        },
                        .uInstanceOffset = ptDrawable->uInstanceIndex,
                        .uInstanceCount = 6 * ptDrawable->uInstanceCount
                    });
                };

                plDrawArea tArea = 
                {
                    .ptDrawStream = ptStream,
                    .atScissors = {
                        {
                            .iOffsetX = (int)(ptRect->iX),
                            .iOffsetY = ptRect->iY,
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                        {
                            .iOffsetX = (int)(ptRect->iX + ptLight->uShadowResolution),
                            .iOffsetY = ptRect->iY,
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                        {
                            .iOffsetX = ptRect->iX,
                            .iOffsetY = (int)(ptRect->iY + ptLight->uShadowResolution),
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                        {
                            .iOffsetX = (int)(ptRect->iX + ptLight->uShadowResolution),
                            .iOffsetY = (int)(ptRect->iY + ptLight->uShadowResolution),
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                        {
                            .iOffsetX = ptRect->iX,
                            .iOffsetY = (int)(ptRect->iY + 2 * ptLight->uShadowResolution),
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                        {
                            .iOffsetX = (int)(ptRect->iX + ptLight->uShadowResolution),
                            .iOffsetY = (int)(ptRect->iY + 2 * ptLight->uShadowResolution),
                            .uWidth  = ptLight->uShadowResolution,
                            .uHeight = ptLight->uShadowResolution,
                        },
                    },
                    .atViewports = {
                        {
                            .fX = (float)(ptRect->iX),
                            .fY = (float)ptRect->iY,
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        },
                        {
                            .fX = (float)(ptRect->iX + ptLight->uShadowResolution),
                            .fY = (float)ptRect->iY,
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        },
                        {
                            .fX = (float)ptRect->iX,
                            .fY = (float)(ptRect->iY + ptLight->uShadowResolution),
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        },
                        {
                            .fX = (float)(ptRect->iX + ptLight->uShadowResolution),
                            .fY = (float)(ptRect->iY + ptLight->uShadowResolution),
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        },
                        {
                            .fX = (float)ptRect->iX,
                            .fY = (float)(ptRect->iY + 2 * ptLight->uShadowResolution),
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        },
                        {
                            .fX = (float)(ptRect->iX + ptLight->uShadowResolution),
                            .fY = (float)(ptRect->iY + 2 * ptLight->uShadowResolution),
                            .fWidth  = (float)ptLight->uShadowResolution,
                            .fHeight = (float)ptLight->uShadowResolution,
                            .fMaxDepth = 1.0f
                        }
                    }
                };

                gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
            }
            else
            {
                for(uint32_t uFaceIndex = 0; uFaceIndex < 6; uFaceIndex++)
                {

                    gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
                    gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
                    *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
                    PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
                    for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
                    {
                        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
                        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                        plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                        ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                        ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                        ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                        ptDynamicData->iIndex = (int)uCameraBufferIndex + uFaceIndex;

                        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                        {
                            .tShader         = ptScene->tShadowShader,
                            .auDynamicBuffers = {
                                tDynamicBinding.uBufferHandle
                            },
                            .atVertexBuffers = {
                                ptScene->tVertexBuffer,
                            },
                            .tIndexBuffer         = ptScene->tIndexBuffer,
                            .uIndexOffset         = ptDrawable->uIndexOffset,
                            .uTriangleCount       = ptDrawable->uTriangleCount,
                            .uVertexOffset        = 0,
                            .atBindGroups = {
                                ptScene->atSceneBindGroups[uFrameIdx],
                                ptScene->atShadowBG[uFrameIdx]
                            },
                            .auDynamicBufferOffsets = {
                                tDynamicBinding.uByteOffset
                            },
                            .uInstanceOffset = ptDrawable->uInstanceIndex,
                            .uInstanceCount = ptDrawable->uInstanceCount
                        });
                    }

                    *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
                    PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
                    for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
                    {
                        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
                        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                        plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                        ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                        ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                        ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                        ptDynamicData->iIndex = (int)uCameraBufferIndex + uFaceIndex;

                        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                        {
                            .tShader        = ptScene->tShadowAlphaShader,
                            .auDynamicBuffers = {
                                tDynamicBinding.uBufferHandle
                            },
                            .atVertexBuffers = {
                                ptScene->tVertexBuffer,
                            },
                            .tIndexBuffer   = ptScene->tIndexBuffer,
                            .uIndexOffset   = ptDrawable->uIndexOffset,
                            .uTriangleCount = ptDrawable->uTriangleCount,
                            .uVertexOffset  = 0,
                            .atBindGroups = {
                                ptScene->atSceneBindGroups[uFrameIdx],
                                ptScene->atShadowBG[uFrameIdx]
                            },
                            .auDynamicBufferOffsets = {
                                tDynamicBinding.uByteOffset
                            },
                            .uInstanceOffset = ptDrawable->uInstanceIndex,
                            .uInstanceCount = ptDrawable->uInstanceCount
                        });

                    };

                    uint32_t uXIndex = uFaceIndex % 2;

                    const uint32_t auYIndices[] = {
                        0, 0,
                        1, 1,
                        2, 2,
                    };

                    plDrawArea tArea = 
                    {
                        .ptDrawStream = ptStream,
                        .atScissors = {
                            {
                                .iOffsetX = (int)(ptRect->iX + uXIndex * ptLight->uShadowResolution),
                                .iOffsetY = (int)(ptRect->iY + auYIndices[uFaceIndex] * ptLight->uShadowResolution),
                                .uWidth  = ptLight->uShadowResolution,
                                .uHeight = ptLight->uShadowResolution,
                            },
                        },
                        .atViewports = {
                            {
                                .fX = (float)(ptRect->iX + uXIndex * ptLight->uShadowResolution),
                                .fY = (float)(ptRect->iY + auYIndices[uFaceIndex] * ptLight->uShadowResolution),
                                .fWidth  = (float)ptLight->uShadowResolution,
                                .fHeight = (float)ptLight->uShadowResolution,
                                .fMaxDepth = 1.0f
                            }
                        }
                    };

                    gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
                }
            }
        }

        else if(ptLight->tType == PL_LIGHT_TYPE_SPOT)
        {

            const uint32_t uCameraBufferIndex = (uint32_t)ptScene->sbtSpotLights[ptData->uLightIndex].ptShadowBufferOffset->uOffset / sizeof(plMat4);

            gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
            gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
            *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
            PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
            for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
            {
                plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                ptDynamicData->iIndex = (int)uCameraBufferIndex;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader         = ptScene->tShadowShader,
                    .auDynamicBuffers = {
                        tDynamicBinding.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptDrawable->uIndexOffset,
                    .uTriangleCount = ptDrawable->uTriangleCount,
                    .uVertexOffset  = 0,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        ptScene->atShadowBG[uFrameIdx]
                    },
                    .auDynamicBufferOffsets = {
                        tDynamicBinding.uByteOffset
                    },
                    .uInstanceOffset = ptDrawable->uInstanceIndex,
                    .uInstanceCount = ptDrawable->uInstanceCount
                });
            }

            *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
            PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
            for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
            {
                plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                ptDynamicData->iIndex = (int)uCameraBufferIndex;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader        = ptScene->tShadowAlphaShader,
                    .auDynamicBuffers = {
                        tDynamicBinding.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptDrawable->uIndexOffset,
                    .uTriangleCount = ptDrawable->uTriangleCount,
                    .uVertexOffset  = 0,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        ptScene->atShadowBG[uFrameIdx]
                    },
                    .auDynamicBufferOffsets = {
                        tDynamicBinding.uByteOffset
                    },
                    .uInstanceOffset = ptDrawable->uInstanceIndex,
                    .uInstanceCount = ptDrawable->uInstanceCount
                });
            };

            plDrawArea tArea = 
            {
                .ptDrawStream = ptStream,
                .atScissors = {
                    {
                        .iOffsetX = ptRect->iX,
                        .iOffsetY = ptRect->iY,
                        .uWidth  = ptLight->uShadowResolution,
                        .uHeight = ptLight->uShadowResolution,
                    },
                },
                .atViewports = {
                    {
                        .fX = (float)ptRect->iX,
                        .fY = (float)ptRect->iY,
                        .fWidth  = (float)ptLight->uShadowResolution,
                        .fHeight = (float)ptLight->uShadowResolution,
                        .fMaxDepth = 1.0f
                    }
                }
            };

            gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
        }
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] directional shadows
//-----------------------------------------------------------------------------

// Each probe capture-recorder invocation shares shadow maps across its faces.
// Fit the cube enclosing all six face frusta, including faces captured on later
// scheduler turns, rather than fitting only the current face.
static inline void
pl__renderer_probe_shadow_cube(const plCamera* ptCamera, float fExtent, plVec3 atCorners[8])
{
    const plVec3 tEye = ptCamera->tPositionF;
    for(uint32_t i = 0; i < 8; i++)
    {
        atCorners[i] = (plVec3){
            tEye.x + ((i & 1) ? fExtent : -fExtent),
            tEye.y + ((i & 2) ? fExtent : -fExtent),
            tEye.z + ((i & 4) ? fExtent : -fExtent)
        };
    }
}

static void
pl__renderer_generate_direction_view_map(plCommandBuffer* ptCommandBuffer, plScene* ptScene, const plCamera* ptSceneCamera, plCSMInfo tInfo)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    // for convenience
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    const float fProjScaleY = 1.0f / tanf(ptSceneCamera->fYFov / 2.0f);
    const float fAspect = ptSceneCamera->fAspectRatio;

    float fShadowFarZ = pl_min(ptSceneCamera->fFarZ, ptSettings->tShadows.fMaxShadowRange);

    // TODO: we shouldn't have to check all rects, optimize this

    const uint32_t uAtlasRectCount = pl_sb_size(ptScene->sbtShadowViewRects);
    for(uint32_t uRectIndex = 1; uRectIndex < uAtlasRectCount; uRectIndex++)
    {
        const plPackRect* ptRect = &ptScene->sbtShadowViewRects[uRectIndex];

        plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtDirectionLights[ptRect->iId].tEntity);

        int iShadowIndex = ptScene->sbtDirectionLightData[ptRect->iId].iShadowIndex;
        plGpuDirectionLightShadow* ptShadowData = &tInfo.sbtDLightShadowData[iShadowIndex];

        ptShadowData->iShadowMapTexIdx = ptScene->uSunShadowAtlasIndex;
        ptShadowData->fFactor          = (float)ptLight->uShadowResolution / (float)ptScene->uSunShadowAtlasResolution;
        ptShadowData->fXOffset         = (float)ptRect->iX / (float)ptScene->uSunShadowAtlasResolution;
        ptShadowData->fYOffset         = (float)ptRect->iY / (float)ptScene->uSunShadowAtlasResolution;

        plMat4 tCamViewProj = {0};
        float fLastSplitDist = ptSceneCamera->fNearZ;
        const plVec3 tDirection = pl_norm_vec3(ptLight->tDirection);

        //-------------------------------------------------------------------------
        // stable light basis from direction only
        //-------------------------------------------------------------------------
        plVec3 tLightForward = tDirection;
        plVec3 tWorldUp = {0.0f, 1.0f, 0.0f};

        if(fabsf(pl_dot_vec3(tLightForward, tWorldUp)) > 0.99f)
            tWorldUp = (plVec3){1.0f, 0.0f, 0.0f};

        plVec3 tLightRight = pl_norm_vec3(pl_cross_vec3(tWorldUp, tLightForward));
        plVec3 tLightUp    = pl_cross_vec3(tLightForward, tLightRight);

        // world -> light rotation only
        plMat4 tStableLightView = pl_identity_mat4();
        tStableLightView.col[0].x = tLightRight.x;
        tStableLightView.col[1].x = tLightRight.y;
        tStableLightView.col[2].x = tLightRight.z;
        tStableLightView.col[3].x = 0.0f;

        tStableLightView.col[0].y = tLightUp.x;
        tStableLightView.col[1].y = tLightUp.y;
        tStableLightView.col[2].y = tLightUp.z;
        tStableLightView.col[3].y = 0.0f;

        tStableLightView.col[0].z = tLightForward.x;
        tStableLightView.col[1].z = tLightForward.y;
        tStableLightView.col[2].z = tLightForward.z;
        tStableLightView.col[3].z = 0.0f;

        tStableLightView.col[0].w = 0.0f;
        tStableLightView.col[1].w = 0.0f;
        tStableLightView.col[2].w = 0.0f;
        tStableLightView.col[3].w = 1.0f;

        // inverse of rotation-only matrix = transpose for orthonormal basis
        plMat4 tStableLightViewInv = pl_identity_mat4();
        tStableLightViewInv.col[0].x = tLightRight.x;
        tStableLightViewInv.col[0].y = tLightRight.y;
        tStableLightViewInv.col[0].z = tLightRight.z;
        tStableLightViewInv.col[0].w = 0.0f;

        tStableLightViewInv.col[1].x = tLightUp.x;
        tStableLightViewInv.col[1].y = tLightUp.y;
        tStableLightViewInv.col[1].z = tLightUp.z;
        tStableLightViewInv.col[1].w = 0.0f;

        tStableLightViewInv.col[2].x = tLightForward.x;
        tStableLightViewInv.col[2].y = tLightForward.y;
        tStableLightViewInv.col[2].z = tLightForward.z;
        tStableLightViewInv.col[2].w = 0.0f;

        tStableLightViewInv.col[3].x = 0.0f;
        tStableLightViewInv.col[3].y = 0.0f;
        tStableLightViewInv.col[3].z = 0.0f;
        tStableLightViewInv.col[3].w = 1.0f;

        float fSplitDist = ptSceneCamera->fNearZ + (fShadowFarZ - ptSceneCamera->fNearZ);

        // scene camera space
        plVec3 atCameraCorners2[] = {
            {  fLastSplitDist * fAspect / fProjScaleY, -fLastSplitDist / fProjScaleY, fLastSplitDist },
            {  fLastSplitDist * fAspect / fProjScaleY,  fLastSplitDist / fProjScaleY, fLastSplitDist },
            { -fLastSplitDist * fAspect / fProjScaleY,  fLastSplitDist / fProjScaleY, fLastSplitDist },
            { -fLastSplitDist * fAspect / fProjScaleY, -fLastSplitDist / fProjScaleY, fLastSplitDist },
            {  fSplitDist * fAspect / fProjScaleY, -fSplitDist / fProjScaleY, fSplitDist },
            {  fSplitDist * fAspect / fProjScaleY,  fSplitDist / fProjScaleY, fSplitDist },
            { -fSplitDist * fAspect / fProjScaleY,  fSplitDist / fProjScaleY, fSplitDist },
            { -fSplitDist * fAspect / fProjScaleY, -fSplitDist / fProjScaleY, fSplitDist },
        };

        // convert to world space
        plVec3 atWorldSpaceCorners[8] = {0};
        const plMat4 tCameraInversion = pl_mat4_invert(&ptSceneCamera->tViewMat);
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec4 tInvCorner = pl_mul_mat4_vec4(&tCameraInversion, (plVec4){ .xyz = atCameraCorners2[i], .w = 1.0f });
            atWorldSpaceCorners[i] = tInvCorner.xyz;
        }
        if(tInfo.bProbe)
            pl__renderer_probe_shadow_cube(ptSceneCamera, fSplitDist, atWorldSpaceCorners);

        // find frustum slice center in world space
        plVec3 tFrustumCenter = {0};
        for(uint32_t i = 0; i < 8; i++)
            tFrustumCenter = pl_add_vec3(tFrustumCenter, atWorldSpaceCorners[i]);
        tFrustumCenter = pl_mul_vec3_scalarf(tFrustumCenter, 1.0f / 8.0f);

        // transform frustum center into stable light space
        plVec4 tFrustumCenterLS4 = pl_mul_mat4_vec4(&tStableLightView, (plVec4){ .xyz = tFrustumCenter, .w = 1.0f });
        plVec3 tFrustumCenterLS = tFrustumCenterLS4.xyz;

        // transform slice corners into stable light space
        float fZMin =  FLT_MAX;
        float fZMax = -FLT_MAX;
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec4 tCornerLS = pl_mul_mat4_vec4(&tStableLightView, (plVec4){ .xyz = atWorldSpaceCorners[i], .w = 1.0f });
            atCameraCorners2[i] = tCornerLS.xyz;

            fZMin = pl_min(fZMin, atCameraCorners2[i].z);
            fZMax = pl_max(fZMax, atCameraCorners2[i].z);
        }

        // stable radius from world-space slice sphere
        float fRadius = 0.0f;
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec3 tDiff = pl_sub_vec3(atWorldSpaceCorners[i], tFrustumCenter);
            float fDist = pl_length_vec3(tDiff);
            fRadius = pl_max(fRadius, fDist);
        }

        // quantize radius a bit to reduce tiny fluctuations
        fRadius = ceilf(fRadius * 16.0f) / 16.0f;

        // final stable ortho dimension
        const float fDim = fRadius * 2.0f;

        // texel snapping in stable light space
        const float fUnitPerTexel = fDim / (float)ptLight->uShadowResolution;
        const float fCenterX = fUnitPerTexel * roundf(tFrustumCenterLS.x / fUnitPerTexel);
        const float fCenterY = fUnitPerTexel * roundf(tFrustumCenterLS.y / fUnitPerTexel);
        const float fCenterZ = 0.5f * (fZMin + fZMax);

        // optional z padding for off-frustum casters
        const float fDepthPadding = 500.0f; // TODO: make option
        const float fNearZ = fZMin - fDepthPadding;
        const float fFarZ  = fZMax + fDepthPadding;

        // reconstruct snapped world-space center from stable light space
        plVec3 tSnappedCenterLS = {
            fCenterX,
            fCenterY,
            fCenterZ
        };

        plVec4 tSnappedCenterWS4 = pl_mul_mat4_vec4(&tStableLightViewInv, (plVec4){ .xyz = tSnappedCenterLS, .w = 1.0f });
        plVec3 tSnappedCenterWS = tSnappedCenterWS4.xyz;

        // final shadow camera
        plCamera tShadowCamera = {0};
        gptCamera->init(&tShadowCamera);
        tShadowCamera.eProjectionType = PL_CAMERA_PROJECTION_TYPE_ORTHOGRAPHIC;
        tShadowCamera.eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
        tShadowCamera.tPosition = pl__to_double_vec(tSnappedCenterWS);
        tShadowCamera.tPositionF = tSnappedCenterWS;
        tShadowCamera.fWidth  = fDim;
        tShadowCamera.fHeight = fDim;
        tShadowCamera.fNearZ  = fNearZ;
        tShadowCamera.fFarZ   = fFarZ;

        gptCamera->update(&tShadowCamera);

        // stable view matrix built directly (no look_at); assigned after
        // update() so it isn't overwritten, then the view-projection is rebuilt
        tShadowCamera.tViewMat = tStableLightView;
        tShadowCamera.tViewMat.col[3].x = -pl_dot_vec3(tLightRight,   tSnappedCenterWS);
        tShadowCamera.tViewMat.col[3].y = -pl_dot_vec3(tLightUp,      tSnappedCenterWS);
        tShadowCamera.tViewMat.col[3].z = -pl_dot_vec3(tLightForward, tSnappedCenterWS);

        tCamViewProj = pl_mul_mat4(&tShadowCamera.tProjMat, &tShadowCamera.tViewMat);
        tShadowCamera.tViewProjMat = tCamViewProj;
        ptShadowData->viewProjMat = tCamViewProj;
        fLastSplitDist = fSplitDist;

        // copy data to GPU buffer
        char* pcBufferStart = gptGfx->get_buffer(ptDevice, tInfo.tDShadowCameraBuffer)->tMemoryAllocation.pHostMapped;
        memcpy(&pcBufferStart[iShadowIndex * sizeof(plMat4)], &tCamViewProj, sizeof(plMat4));

        if(ptScene->ptTerrain)
        {

            plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptScene->tTerrain);

            plScissor tScissor = {
                    .iOffsetX = (int)(ptRect->iX),
                    .iOffsetY = ptRect->iY,
                    .uWidth  = ptLight->uShadowResolution,
                    .uHeight = ptLight->uShadowResolution,
                };
            
            plRenderViewport tViewport = {
                .fX = (float)(ptRect->iX),
                .fY = (float)ptRect->iY,
                .fWidth  = (float)ptLight->uShadowResolution,
                .fHeight = (float)ptLight->uShadowResolution,
                .fMaxDepth = 1.0f
            };
            gptGfx->set_viewport(ptCommandBuffer, &tViewport);
            gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
            gptGfx->set_depth_bias(ptCommandBuffer, ptTerrainComp->fTerrainShadowConstantDepthBias, 0.0f, ptTerrainComp->fTerrainShadowSlopeDepthBias);
            gptGfx->bind_shader(ptCommandBuffer, ptScene->tTerrainShadowShader);
            gptGfx->bind_vertex_buffer(ptCommandBuffer, ptScene->ptTerrain->tVertexBuffer);
            plBindGroupHandle atBindGroups[] = {ptScene->atSceneBindGroups[uFrameIdx], tInfo.tBindGroup};

            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));

            plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
            ptDynamicData->iIndex = (int)iShadowIndex;

            gptGfx->bind_graphics_bind_groups(
                ptCommandBuffer,
                ptScene->tTerrainShadowShader,
                0, 2,
                atBindGroups,
                1, &tDynamicBinding
            );


            for(uint32_t i = 0; i < pl_sb_size(ptScene->ptTerrain->sbtChunkFiles); i++)
                pl__render_chunk_shadow(ptScene, ptScene->ptTerrain, &tShadowCamera, ptCommandBuffer, &ptScene->ptTerrain->sbtChunkFiles[i].tFile.atChunks[0], &ptScene->ptTerrain->sbtChunkFiles[i].tFile, 0, (float)ptLight->uShadowResolution, (float)ptLight->uShadowResolution);
        }

        plBuffer* ptDShadowDataBuffer = gptGfx->get_buffer(ptDevice, tInfo.tDLightShadowDataBuffer);
        memcpy(&ptDShadowDataBuffer->tMemoryAllocation.pHostMapped[iShadowIndex * sizeof(plGpuDirectionLightShadow)], ptShadowData, sizeof(plGpuDirectionLightShadow));
    }

    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);


    for(uint32_t uRectIndex = 1; uRectIndex < uAtlasRectCount; uRectIndex++)
    {
        const plPackRect* ptRect = &ptScene->sbtShadowViewRects[uRectIndex];

        const plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtDirectionLights[ptRect->iId].tEntity);


        int iShadowIndex = ptScene->sbtDirectionLightData[ptRect->iId].iShadowIndex;

        plAtomicCounter* ptCullCounter = NULL;
        pl_sb_reset(ptScene->sbtVisibleDrawables0);
        pl_sb_reset(ptScene->sbtVisibleDrawables1);
        plCullData tCullData = {
            .ptScene      = ptScene,
            .tSphere = {
                .fRadius = ptSceneCamera->fFarZ - ptSceneCamera->fNearZ,
                .tCenter = pl_add_vec3(pl_mul_vec3_scalarf(ptSceneCamera->tForwardVec, 0.6f * (ptSceneCamera->fFarZ - ptSceneCamera->fNearZ)), ptSceneCamera->tPositionF),
            }
        };

        plJobDesc tJobDesc = {
            .pData = &tCullData,
            .task = pl__renderer_cull_point_light_job,
        };

        gptJob->dispatch_batch(uDrawableCount, 0, tJobDesc, &ptCullCounter);
        gptJob->wait_for_counter(ptCullCounter);

        pl_sb_reserve(ptScene->sbtVisibleDrawables0, uDrawableCount);
        pl_sb_reserve(ptScene->sbtVisibleDrawables1, uDrawableCount);

        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
            if(!ptDrawable->bCulled)
            {
                plVisibleDrawable tVisibleDrawable = {
                    .uDrawableIndex = uDrawableIndex
                };
                if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_CASTS_SHADOW)
                {
                    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_HAS_ALPHA)
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables1, tVisibleDrawable);
                    }
                    else
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables0, tVisibleDrawable);
                    }
                }
            }
        }

        const uint32_t uVisibleOpaqueDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables0);
        const uint32_t uVisibleTransparentDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables1);

        gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
        gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
        *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
        PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
        for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
        {
            plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
            plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
            ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
            ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
            ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
            ptDynamicData->iIndex = (int)iShadowIndex;

            pl_add_to_draw_stream(ptStream, (plDrawStreamData)
            {
                .tShader         = ptScene->tShadowShader,
                .auDynamicBuffers = {
                    tDynamicBinding.uBufferHandle
                },
                .atVertexBuffers = {
                    ptScene->tVertexBuffer,
                },
                .tIndexBuffer   = ptScene->tIndexBuffer,
                .uIndexOffset   = ptDrawable->uIndexOffset,
                .uTriangleCount = ptDrawable->uTriangleCount,
                .uVertexOffset  = 0,
                .atBindGroups = {
                    ptScene->atSceneBindGroups[uFrameIdx],
                    tInfo.tBindGroup
                },
                .auDynamicBufferOffsets = {
                    tDynamicBinding.uByteOffset
                },
                .uInstanceOffset = ptDrawable->uInstanceIndex,
                .uInstanceCount = ptDrawable->uInstanceCount
            });
        }

        *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
        PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
        for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
        {
            plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
            plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
            ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
            ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
            ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
            ptDynamicData->iIndex = (int)iShadowIndex;

            pl_add_to_draw_stream(ptStream, (plDrawStreamData)
            {
                .tShader        = ptScene->tShadowAlphaShader,
                .auDynamicBuffers = {
                    tDynamicBinding.uBufferHandle
                },
                .atVertexBuffers = {
                    ptScene->tVertexBuffer,
                },
                .tIndexBuffer   = ptScene->tIndexBuffer,
                .uIndexOffset   = ptDrawable->uIndexOffset,
                .uTriangleCount = ptDrawable->uTriangleCount,
                .uVertexOffset  = 0,
                .atBindGroups = {
                    ptScene->atSceneBindGroups[uFrameIdx],
                    tInfo.tBindGroup
                },
                .auDynamicBufferOffsets = {
                    tDynamicBinding.uByteOffset
                },
                .uInstanceOffset = ptDrawable->uInstanceIndex,
                .uInstanceCount = ptDrawable->uInstanceCount
            });
        };

        plDrawArea tArea = 
        {
            .ptDrawStream = ptStream,
            .atScissors = {
                {
                    .iOffsetX = (int)(ptRect->iX),
                    .iOffsetY = ptRect->iY,
                    .uWidth  = ptLight->uShadowResolution,
                    .uHeight = ptLight->uShadowResolution,
                }
            },
            .atViewports = {
                {
                    .fX = (float)(ptRect->iX),
                    .fY = (float)ptRect->iY,
                    .fWidth  = (float)ptLight->uShadowResolution,
                    .fHeight = (float)ptLight->uShadowResolution,
                    .fMaxDepth = 1.0f
                }
            }
        };

        gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] sun cascades
//-----------------------------------------------------------------------------

static void
pl__renderer_generate_sun_shadow_map(plCommandBuffer* ptCommandBuffer, plScene* ptScene, plGpuViewData* ptViewData, plBufferHandle tViewBuffer, plBufferHandle tSunCameraBuffer, const plCamera* ptSceneCamera, plBindGroupHandle tBindGroup, bool bProbe)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    // More resolution for nearby receivers (the last cascade still reaches fShadowFarZ).
    const float fShadowLambda = 0.95f;
    uint32_t uShadowResolution = (uint32_t)ptScene->sbtShadowViewRects[0].iHeight;
    int iX = ptScene->sbtShadowViewRects[0].iX;
    int iY = ptScene->sbtShadowViewRects[0].iY;
    const uint32_t uCascadeCount = bProbe ? 1 : ptScene->tSceneData.iCascadeCount;

    // for convenience
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    const float fProjScaleY = 1.0f / tanf(ptSceneCamera->fYFov / 2.0f);
    const float fAspect = ptSceneCamera->fAspectRatio;

    // This distance limits RECEIVERS. Off-camera casters are covered separately below.
    const float fShadowFarZ = pl_max(ptSceneCamera->fNearZ + 0.01f, pl_min(ptSceneCamera->fFarZ, ptSettings->tShadows.fMaxShadowRange));

    // Conservative broad-phase bounds for all four directional-light cascades.
    // This replaces the camera-centered sphere later used to cull drawables.
    plSphere tSunCasterCullSphere = {0};


    plMat4 atCamViewProjs[4] = {0};
    float fLastSplitDist = ptSceneCamera->fNearZ;
    const plMat4 tCameraInversion = pl_mat4_invert(&ptSceneCamera->tViewMat);
    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);

    plVec3 tCullMinLS = { FLT_MAX, FLT_MAX, FLT_MAX };
    plVec3 tCullMaxLS = {-FLT_MAX,-FLT_MAX,-FLT_MAX };
    const plVec3 tDirection = pl_norm_vec3(ptScene->tSceneData.tDirection);

    float afCascadeSplits[4] = {
        bProbe ? 1.0f : ptViewData->afCascadeSplits.d[0],
        ptViewData->afCascadeSplits.d[1],
        ptViewData->afCascadeSplits.d[2],
        ptViewData->afCascadeSplits.d[3]
    };


    if(bProbe)
    {
        ptViewData->afCascadeSplits.d[0] = 1.0f;
    }
    else
    {
        for(uint32_t i = 1; i <= uCascadeCount; ++i)
        {
            float fFraction = (float)i / (float)uCascadeCount;
            float fLogSplit = ptSceneCamera->fNearZ * powf(fShadowFarZ / ptSceneCamera->fNearZ, fFraction);
            float fLinearSplit = ptSceneCamera->fNearZ + (fShadowFarZ - ptSceneCamera->fNearZ) * fFraction;
            float fSplitDistance = fShadowLambda * fLogSplit + (1.0f - fShadowLambda) * fLinearSplit;

            // Four-cascade terrain preset: preserve close-up resolution even
            // when the last cascade reaches many kilometers. Distances are
            // world units (meters in the terrain setup). For other counts,
            // retain the practical split scheme above.
            if(uCascadeCount == 4)
            {
                const float afPreferred[4] = {50.0f, 250.0f, 1500.0f, fShadowFarZ};
                const float afMaxFraction[4] = {0.25f, 0.50f, 0.80f, 1.0f};
                fSplitDistance = pl_min(afPreferred[i - 1], ptSceneCamera->fNearZ + (fShadowFarZ - ptSceneCamera->fNearZ) * afMaxFraction[i - 1]);
                fSplitDistance = pl_max(fSplitDistance, ptSceneCamera->fNearZ);
            }

            afCascadeSplits[i - 1] = (fSplitDistance - ptSceneCamera->fNearZ)/(ptSceneCamera->fFarZ - ptSceneCamera->fNearZ);
            ptViewData->afCascadeSplits.d[i - 1] = afCascadeSplits[i - 1];
        }
    }

    //-------------------------------------------------------------------------
    // stable light basis from direction only
    //-------------------------------------------------------------------------
    plVec3 tLightForward = tDirection;
    plVec3 tWorldUp = {0.0f, 1.0f, 0.0f};

    if(fabsf(pl_dot_vec3(tLightForward, tWorldUp)) > 0.99f)
        tWorldUp = (plVec3){1.0f, 0.0f, 0.0f};

    plVec3 tLightRight = pl_norm_vec3(pl_cross_vec3(tWorldUp, tLightForward));
    plVec3 tLightUp    = pl_cross_vec3(tLightForward, tLightRight);

    // world -> light rotation only
    plMat4 tStableLightView = pl_identity_mat4();
    tStableLightView.col[0].x = tLightRight.x;
    tStableLightView.col[1].x = tLightRight.y;
    tStableLightView.col[2].x = tLightRight.z;
    tStableLightView.col[3].x = 0.0f;

    tStableLightView.col[0].y = tLightUp.x;
    tStableLightView.col[1].y = tLightUp.y;
    tStableLightView.col[2].y = tLightUp.z;
    tStableLightView.col[3].y = 0.0f;

    tStableLightView.col[0].z = tLightForward.x;
    tStableLightView.col[1].z = tLightForward.y;
    tStableLightView.col[2].z = tLightForward.z;
    tStableLightView.col[3].z = 0.0f;

    tStableLightView.col[0].w = 0.0f;
    tStableLightView.col[1].w = 0.0f;
    tStableLightView.col[2].w = 0.0f;
    tStableLightView.col[3].w = 1.0f;

    // inverse of rotation-only matrix = transpose for orthonormal basis
    plMat4 tStableLightViewInv = pl_identity_mat4();
    tStableLightViewInv.col[0].x = tLightRight.x;
    tStableLightViewInv.col[0].y = tLightRight.y;
    tStableLightViewInv.col[0].z = tLightRight.z;
    tStableLightViewInv.col[0].w = 0.0f;

    tStableLightViewInv.col[1].x = tLightUp.x;
    tStableLightViewInv.col[1].y = tLightUp.y;
    tStableLightViewInv.col[1].z = tLightUp.z;
    tStableLightViewInv.col[1].w = 0.0f;

    tStableLightViewInv.col[2].x = tLightForward.x;
    tStableLightViewInv.col[2].y = tLightForward.y;
    tStableLightViewInv.col[2].z = tLightForward.z;
    tStableLightViewInv.col[2].w = 0.0f;

    tStableLightViewInv.col[3].x = 0.0f;
    tStableLightViewInv.col[3].y = 0.0f;
    tStableLightViewInv.col[3].z = 0.0f;
    tStableLightViewInv.col[3].w = 1.0f;

    // Gather instance bounds and project to the shared light basis once per update.
    // Reuse storage across views/frames; each update refreshes all moving casters.
    pl_sb_reset(ptScene->sbtSunCasterBoundsLS);
    const uint32_t uTerrainFileCount = ptScene->ptTerrain ? pl_sb_size(ptScene->ptTerrain->sbtChunkFiles) : 0;

    for(uint32_t i = 0; i < uTerrainFileCount + uDrawableCount; i++)
    {
        plVec3 tMinBound = {0};
        plVec3 tMaxBound = {0};

        if(i < uTerrainFileCount)
        {
            plTerrainChunkFile* ptFile = &ptScene->ptTerrain->sbtChunkFiles[i].tFile;
            if(ptFile->uChunkCount == 0 || !ptFile->atChunks)
                continue;
            // Conservative: one AABB for the whole file. The chunk tree
            // may be used later for tighter bounds if needed.
            tMinBound = ptFile->atChunks[0].tMinBound;
            tMaxBound = ptFile->atChunks[0].tMaxBound;
        }
        else
        {
            const uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i - uTerrainFileCount];
            const plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
            if(!(ptDrawable->tFlags & PL_DRAWABLE_FLAG_CASTS_SHADOW))
                continue;

            const plDrawableResources* ptResources = &ptScene->sbtDrawableResources[uDrawableIndex];
            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptResources->tEntity);
            if(!ptObject || !(ptObject->tFlags & PL_OBJECT_FLAGS_RENDERABLE))
                continue;

            // Requires a conservative world-space AABB, including all
            // instances for instanced drawables.
            tMinBound = ptObject->tAABB.tMin;
            tMaxBound = ptObject->tAABB.tMax;

            uint32_t uInstances = pl_sb_size(ptResources->sbtEntities);
            for(uint32_t j = 0; j < uInstances; j++)
            {

                plEntity tInstancedEntity = ptResources->sbtEntities[j];
                plObjectComponent* ptInstancedObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tInstancedEntity);

                if(ptInstancedObject->tAABB.tMin.x < tMinBound.x) tMinBound.x = ptInstancedObject->tAABB.tMin.x;
                if(ptInstancedObject->tAABB.tMin.y < tMinBound.y) tMinBound.y = ptInstancedObject->tAABB.tMin.y;
                if(ptInstancedObject->tAABB.tMin.z < tMinBound.z) tMinBound.z = ptInstancedObject->tAABB.tMin.z;
                if(ptInstancedObject->tAABB.tMax.x > tMaxBound.x) tMaxBound.x = ptInstancedObject->tAABB.tMax.x;
                if(ptInstancedObject->tAABB.tMax.y > tMaxBound.y) tMaxBound.y = ptInstancedObject->tAABB.tMax.y;
                if(ptInstancedObject->tAABB.tMax.z > tMaxBound.z) tMaxBound.z = ptInstancedObject->tAABB.tMax.z;

            }
        }

        const plVec3 tBoxCenter = pl_mul_vec3_scalarf(pl_add_vec3(tMinBound, tMaxBound), 0.5f);
        const plVec3 tBoxExtent = pl_mul_vec3_scalarf(pl_sub_vec3(tMaxBound, tMinBound), 0.5f);
        const plVec4 tBoxCenterLS4 = pl_mul_mat4_vec4(&tStableLightView, (plVec4){ .xyz = tBoxCenter, .w = 1.0f });
        const plVec3 tBoxCenterLS = tBoxCenterLS4.xyz;

        // Project the AABB half-extents onto the light-space axes.
        const float fExtentX = fabsf(tLightRight.x) * tBoxExtent.x + fabsf(tLightRight.y) * tBoxExtent.y + fabsf(tLightRight.z) * tBoxExtent.z;
        const float fExtentY = fabsf(tLightUp.x) * tBoxExtent.x + fabsf(tLightUp.y) * tBoxExtent.y + fabsf(tLightUp.z) * tBoxExtent.z;
        const float fExtentZ = fabsf(tLightForward.x) * tBoxExtent.x + fabsf(tLightForward.y) * tBoxExtent.y + fabsf(tLightForward.z) * tBoxExtent.z;

        pl_sb_push(ptScene->sbtSunCasterBoundsLS, ((plAABB){
            .tMin = {tBoxCenterLS.x - fExtentX, tBoxCenterLS.y - fExtentY, tBoxCenterLS.z - fExtentZ},
            .tMax = {tBoxCenterLS.x + fExtentX, tBoxCenterLS.y + fExtentY, tBoxCenterLS.z + fExtentZ}
        }));
    }

    for(uint32_t uCascade = 0; uCascade < uCascadeCount; uCascade++)
    {
        float fSplitDist = ptSceneCamera->fNearZ + afCascadeSplits[uCascade] * (ptSceneCamera->fFarZ - ptSceneCamera->fNearZ);

        // The shader blends into this cascade over the final 10% of the previous slice.
        const float fPreviousStart = uCascade > 1 ? ptSceneCamera->fNearZ + afCascadeSplits[uCascade - 2] * (ptSceneCamera->fFarZ - ptSceneCamera->fNearZ) : ptSceneCamera->fNearZ;
        const float fSliceNear = fLastSplitDist - (uCascade ? 0.1f * (fLastSplitDist - fPreviousStart) : 0.0f);

        // scene camera space
        plVec3 atCameraCorners2[] = {
            {  fSliceNear * fAspect / fProjScaleY, -fSliceNear / fProjScaleY, fSliceNear },
            {  fSliceNear * fAspect / fProjScaleY,  fSliceNear / fProjScaleY, fSliceNear },
            { -fSliceNear * fAspect / fProjScaleY,  fSliceNear / fProjScaleY, fSliceNear },
            { -fSliceNear * fAspect / fProjScaleY, -fSliceNear / fProjScaleY, fSliceNear },
            {  fSplitDist * fAspect / fProjScaleY, -fSplitDist / fProjScaleY, fSplitDist },
            {  fSplitDist * fAspect / fProjScaleY,  fSplitDist / fProjScaleY, fSplitDist },
            { -fSplitDist * fAspect / fProjScaleY,  fSplitDist / fProjScaleY, fSplitDist },
            { -fSplitDist * fAspect / fProjScaleY, -fSplitDist / fProjScaleY, fSplitDist },
        };

        // convert to world space
        plVec3 atWorldSpaceCorners[8] = {0};
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec4 tInvCorner = pl_mul_mat4_vec4(&tCameraInversion, (plVec4){ .xyz = atCameraCorners2[i], .w = 1.0f });
            atWorldSpaceCorners[i] = tInvCorner.xyz;
        }
        if(bProbe)
            pl__renderer_probe_shadow_cube(ptSceneCamera, fSplitDist, atWorldSpaceCorners);

        // find frustum slice center in world space
        plVec3 tFrustumCenter = {0};
        for(uint32_t i = 0; i < 8; i++)
            tFrustumCenter = pl_add_vec3(tFrustumCenter, atWorldSpaceCorners[i]);
        tFrustumCenter = pl_mul_vec3_scalarf(tFrustumCenter, 1.0f / 8.0f);

        // transform frustum center into stable light space
        plVec4 tFrustumCenterLS4 = pl_mul_mat4_vec4(&tStableLightView, (plVec4){ .xyz = tFrustumCenter, .w = 1.0f });
        plVec3 tFrustumCenterLS = tFrustumCenterLS4.xyz;

        // transform slice corners into stable light space
        float fZMin =  FLT_MAX;
        float fZMax = -FLT_MAX;
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec4 tCornerLS = pl_mul_mat4_vec4(&tStableLightView, (plVec4){ .xyz = atWorldSpaceCorners[i], .w = 1.0f });
            atCameraCorners2[i] = tCornerLS.xyz;

            fZMin = pl_min(fZMin, atCameraCorners2[i].z);
            fZMax = pl_max(fZMax, atCameraCorners2[i].z);
        }

        // stable radius from world-space slice sphere
        float fRadius = 0.0f;
        for(uint32_t i = 0; i < 8; i++)
        {
            plVec3 tDiff = pl_sub_vec3(atWorldSpaceCorners[i], tFrustumCenter);
            float fDist = pl_length_vec3(tDiff);
            fRadius = pl_max(fRadius, fDist);
        }

        // quantize radius a bit to reduce tiny fluctuations
        fRadius = ceilf(fRadius * 16.0f) / 16.0f;

        // final stable ortho dimension
        const float fDim = fRadius * 2.0f;

        // texel snapping in stable light space
        const float fUnitPerTexel = fDim / (float)uShadowResolution;
        const float fCenterX = fUnitPerTexel * roundf(tFrustumCenterLS.x / fUnitPerTexel);
        const float fCenterY = fUnitPerTexel * roundf(tFrustumCenterLS.y / fUnitPerTexel);
        const float fCenterZ = 0.5f * (fZMin + fZMax);

        //-------------------------------------------------------------------------
        // Find off-camera shadow casters by LIGHT-SPACE X/Y overlap, not by
        // the camera'fAspect viewing distance. Each terrain file root has an AABB.
        // Also include ordinary shadow-casting drawable world AABBs.
        // tDirection is assumed to be the direction the light travels (+Z),
        // so relevant casters extend toward SMALLER light-space Z.
        //-------------------------------------------------------------------------
        float fCasterMinZ = fZMin;
        const float fMinX = fCenterX - fRadius;
        const float fMaxX = fCenterX + fRadius;
        const float fMinY = fCenterY - fRadius;
        const float fMaxY = fCenterY + fRadius;

        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtSunCasterBoundsLS); i++)
        {
            const plAABB* ptBounds = &ptScene->sbtSunCasterBoundsLS[i];
            if(ptBounds->tMax.x < fMinX || ptBounds->tMin.x > fMaxX || ptBounds->tMax.y < fMinY || ptBounds->tMin.y > fMaxY || ptBounds->tMin.z > fZMax)
                continue;
            fCasterMinZ = pl_min(fCasterMinZ, ptBounds->tMin.z);
        }

        // Keep the receiver'fAspect far side and extend only toward casters.
        // Small safety pad replaces the fixed 500-unit blanket padding.
        const float fDepthPadding = 10.0f;
        const float fNearZ = pl_min(fZMin, fCasterMinZ) - fCenterZ - fDepthPadding;
        const float fFarZ  = fZMax - fCenterZ + fDepthPadding;

        // Union of all cascade volumes for subsequent drawable broad-phase.
        tCullMinLS.x = pl_min(tCullMinLS.x, fMinX);
        tCullMinLS.y = pl_min(tCullMinLS.y, fMinY);
        tCullMinLS.z = pl_min(tCullMinLS.z, fCenterZ + fNearZ);
        tCullMaxLS.x = pl_max(tCullMaxLS.x, fMaxX);
        tCullMaxLS.y = pl_max(tCullMaxLS.y, fMaxY);
        tCullMaxLS.z = pl_max(tCullMaxLS.z, fCenterZ + fFarZ);

        // reconstruct snapped world-space center from stable light space
        plVec3 tSnappedCenterLS = { fCenterX, fCenterY, fCenterZ};

        plVec4 tSnappedCenterWS4 = pl_mul_mat4_vec4(&tStableLightViewInv, (plVec4){ .xyz = tSnappedCenterLS, .w = 1.0f });
        plVec3 tSnappedCenterWS = tSnappedCenterWS4.xyz;

        // final shadow camera
        plCamera tShadowCamera = {0};
        gptCamera->init(&tShadowCamera);
        tShadowCamera.eProjectionType = PL_CAMERA_PROJECTION_TYPE_ORTHOGRAPHIC;
        tShadowCamera.eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
        tShadowCamera.tPosition = pl__to_double_vec(tSnappedCenterWS);
        tShadowCamera.tPositionF = tSnappedCenterWS;
        tShadowCamera.fWidth  = fDim;
        tShadowCamera.fHeight = fDim;
        tShadowCamera.fNearZ  = fNearZ;
        tShadowCamera.fFarZ   = fFarZ;
        tShadowCamera.fAspectRatio = 1.0f;

        // IMPORTANT: set the actual camera orientation before update(),
        // so the view matrix and the forward/right/up vectors used by
        // pl__render_chunk_shadow() agree. Using a double target also
        // avoids loss of the direction at large world coordinates.
        const plVec3d tEye = pl__to_double_vec(tSnappedCenterWS);
        const plVec3d tTarget = {
            tEye.x + 100.0 * (double)tLightForward.x,
            tEye.y + 100.0 * (double)tLightForward.y,
            tEye.z + 100.0 * (double)tLightForward.z
        };
        gptCamera->look_at(&tShadowCamera, tEye, tTarget, tLightUp);
        gptCamera->update(&tShadowCamera);

        atCamViewProjs[uCascade] = tShadowCamera.tViewProjMat;
        ptViewData->viewProjMat[uCascade] = atCamViewProjs[uCascade];
        fLastSplitDist = fSplitDist;

        char* pcBufferStart = gptGfx->get_buffer(ptDevice, tSunCameraBuffer)->tMemoryAllocation.pHostMapped;
        memcpy(&pcBufferStart[uCascade * sizeof(plMat4)], &atCamViewProjs[uCascade], sizeof(plMat4));

        if(ptScene->ptTerrain)
        {
            plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptScene->tTerrain);
   
            plScissor tScissor = {
                    .iOffsetX = (int)(iX + uCascade * uShadowResolution),
                    .iOffsetY = iY,
                    .uWidth  = uShadowResolution,
                    .uHeight = uShadowResolution,
                };
            
            plRenderViewport tViewport = {
                .fX = (float)(iX + uCascade * uShadowResolution),
                .fY = (float)iY,
                .fWidth  = (float)uShadowResolution,
                .fHeight = (float)uShadowResolution,
                .fMaxDepth = 1.0f
            };
            gptGfx->set_viewport(ptCommandBuffer, &tViewport);
            gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
            gptGfx->set_depth_bias(ptCommandBuffer, ptTerrainComp->fTerrainShadowConstantDepthBias, 0.0f, ptTerrainComp->fTerrainShadowSlopeDepthBias);
            gptGfx->bind_shader(ptCommandBuffer, ptScene->tTerrainShadowShader);
            gptGfx->bind_vertex_buffer(ptCommandBuffer, ptScene->ptTerrain->tVertexBuffer);
            plBindGroupHandle atBindGroups[] = {ptScene->atSceneBindGroups[uFrameIdx], tBindGroup};

            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));

            plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
            ptDynamicData->iIndex = (int)uCascade;

            gptGfx->bind_graphics_bind_groups(
                ptCommandBuffer,
                ptScene->tTerrainShadowShader,
                0, 2,
                atBindGroups,
                1, &tDynamicBinding
            );

            for(uint32_t i = 0; i < pl_sb_size(ptScene->ptTerrain->sbtChunkFiles); i++)
                pl__render_chunk_shadow(ptScene, ptScene->ptTerrain, &tShadowCamera, ptCommandBuffer, &ptScene->ptTerrain->sbtChunkFiles[i].tFile.atChunks[0], &ptScene->ptTerrain->sbtChunkFiles[i].tFile, 0, (float)uShadowResolution, (float)uShadowResolution);
        }
    }

    // Enclose the union of cascade light-space AABBs in one conservative
    // sphere. This includes upstream casters the camera-centered sphere
    // previously discarded. The broad-phase job can stay unchanged.
    const plVec3 tCullCenterLS = pl_mul_vec3_scalarf(pl_add_vec3(tCullMinLS, tCullMaxLS), 0.5f);
    const plVec3 tCullExtentLS = pl_mul_vec3_scalarf(pl_sub_vec3(tCullMaxLS, tCullMinLS), 0.5f);
    const plVec4 tCullCenterWS4 = pl_mul_mat4_vec4(&tStableLightViewInv, (plVec4){ .xyz = tCullCenterLS, .w = 1.0f });
    tSunCasterCullSphere.tCenter = tCullCenterWS4.xyz;
    tSunCasterCullSphere.fRadius = pl_length_vec3(tCullExtentLS) + 1.0f;

    plBuffer* ptViewBuffer = gptGfx->get_buffer(ptDevice, tViewBuffer);
    memcpy(ptViewBuffer->tMemoryAllocation.pHostMapped, ptViewData, sizeof(plGpuViewData));

    {

        plAtomicCounter* ptCullCounter = NULL;
        pl_sb_reset(ptScene->sbtVisibleDrawables0);
        pl_sb_reset(ptScene->sbtVisibleDrawables1);
        plCullData tCullData = {
            .ptScene      = ptScene,
            .tSphere = tSunCasterCullSphere
        };

        plJobDesc tJobDesc = {
            .pData = &tCullData,
            .task = pl__renderer_cull_point_light_job,
        };

        gptJob->dispatch_batch(uDrawableCount, 0, tJobDesc, &ptCullCounter);
        gptJob->wait_for_counter(ptCullCounter);

        pl_sb_reserve(ptScene->sbtVisibleDrawables0, uDrawableCount);
        pl_sb_reserve(ptScene->sbtVisibleDrawables1, uDrawableCount);

        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
            if(!ptDrawable->bCulled)
            {
                plVisibleDrawable tVisibleDrawable = {
                    .uDrawableIndex = uDrawableIndex
                };

                if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_CASTS_SHADOW)
                {
                    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_HAS_ALPHA)
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables1, tVisibleDrawable);
                    }
                    else
                    {
                        pl_sb_push(ptScene->sbtVisibleDrawables0, tVisibleDrawable);
                    }
                }
            }
        }

        const uint32_t uVisibleOpaqueDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables0);
        const uint32_t uVisibleTransparentDrawCount = pl_sb_size(ptScene->sbtVisibleDrawables1);


        if(ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT)
        {
            gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
            gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
            *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
            PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
            for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
            {
                plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                ptDynamicData->iIndex = 0;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader         = ptScene->tShadowShader,
                    .auDynamicBuffers = {
                        tDynamicBinding.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptDrawable->uIndexOffset,
                    .uTriangleCount = ptDrawable->uTriangleCount,
                    .uVertexOffset  = 0,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        tBindGroup
                    },
                    .auDynamicBufferOffsets = {
                        tDynamicBinding.uByteOffset
                    },
                    .uInstanceOffset = ptDrawable->uInstanceIndex,
                    .uInstanceCount = uCascadeCount * ptDrawable->uInstanceCount
                });
            }

            *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
            PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
            for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
            {
                plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                ptDynamicData->iIndex = 0;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader = ptScene->tShadowAlphaShader,
                    .auDynamicBuffers = {
                        tDynamicBinding.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptDrawable->uIndexOffset,
                    .uTriangleCount = ptDrawable->uTriangleCount,
                    .uVertexOffset  = 0,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        tBindGroup
                    },
                    .auDynamicBufferOffsets = {
                        tDynamicBinding.uByteOffset
                    },
                    .uInstanceOffset = ptDrawable->uInstanceIndex,
                    .uInstanceCount = uCascadeCount * ptDrawable->uInstanceCount
                });
            };
  
            plDrawArea tArea = 
            {
                .ptDrawStream = ptStream,
                .atScissors = {
                    {
                        .iOffsetX = (int)(iX + 0 * uShadowResolution),
                        .iOffsetY = iY,
                        .uWidth  = uShadowResolution,
                        .uHeight = uShadowResolution,
                    },
                    {
                        .iOffsetX = (int)(iX + 1 * uShadowResolution),
                        .iOffsetY = iY,
                        .uWidth  = uShadowResolution,
                        .uHeight = uShadowResolution,
                    },
                    {
                        .iOffsetX = (int)(iX + 2 * uShadowResolution),
                        .iOffsetY = iY,
                        .uWidth  = uShadowResolution,
                        .uHeight = uShadowResolution,
                    },
                    {
                        .iOffsetX = (int)(iX + 3 * uShadowResolution),
                        .iOffsetY = iY,
                        .uWidth  = uShadowResolution,
                        .uHeight = uShadowResolution,
                    }
                },
                .atViewports = {
                    {
                        .fX = (float)(iX + 0 * uShadowResolution),
                        .fY = (float)iY,
                        .fWidth  = (float)uShadowResolution,
                        .fHeight = (float)uShadowResolution,
                        .fMaxDepth = 1.0f
                    },
                    {
                        .fX = (float)(iX + 1 * uShadowResolution),
                        .fY = (float)iY,
                        .fWidth  = uCascadeCount > 1 ? (float)uShadowResolution : 0.0f,
                        .fHeight = (float)uShadowResolution,
                        .fMaxDepth = 1.0f
                    },
                    {
                        .fX = (float)(iX + 2 * uShadowResolution),
                        .fY = (float)iY,
                        .fWidth  = uCascadeCount > 2 ? (float)uShadowResolution : 0.0f,
                        .fHeight = (float)uShadowResolution,
                        .fMaxDepth = 1.0f
                    },
                    {
                        .fX = (float)(iX + 3 * uShadowResolution),
                        .fY = (float)iY,
                        .fWidth  = uCascadeCount > 3 ? (float)uShadowResolution : 0.0f,
                        .fHeight = (float)uShadowResolution,
                        .fMaxDepth = 1.0f
                    },
                }
            };

            gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
        }
        else
        {
            for(uint32_t uCascade = 0; uCascade < uCascadeCount; uCascade++)
            {

                gptGfx->reset_draw_stream(ptStream, uVisibleOpaqueDrawCount + uVisibleTransparentDrawCount);
                gptGfx->set_depth_bias(ptCommandBuffer, ptSettings->tShadows.fConstantDepthBias, 0.0f, ptSettings->tShadows.fSlopeDepthBias);
                *gptData->pdDrawCalls += (double)uVisibleOpaqueDrawCount;
                PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleOpaqueDrawCount);
                for(uint32_t i = 0; i < uVisibleOpaqueDrawCount; i++)
                {
                    plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables0[i].uDrawableIndex];
                    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                    plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                    ptDynamicData->iDataOffset    = ptDrawable->uDataOffset;
                    ptDynamicData->iVertexOffset  = ptDrawable->uVertexOffset;
                    ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                    ptDynamicData->iIndex = (int)uCascade;

                    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                    {
                        .tShader         = ptScene->tShadowShader,
                        .auDynamicBuffers = {
                            tDynamicBinding.uBufferHandle
                        },
                        .atVertexBuffers = {
                            ptScene->tVertexBuffer,
                        },
                        .tIndexBuffer   = ptScene->tIndexBuffer,
                        .uIndexOffset   = ptDrawable->uIndexOffset,
                        .uTriangleCount = ptDrawable->uTriangleCount,
                        .uVertexOffset  = 0,
                        .atBindGroups = {
                            ptScene->atSceneBindGroups[uFrameIdx],
                            tBindGroup
                        },
                        .auDynamicBufferOffsets = {
                            tDynamicBinding.uByteOffset
                        },
                        .uInstanceOffset = ptDrawable->uInstanceIndex,
                        .uInstanceCount = ptDrawable->uInstanceCount
                    });
                }

                *gptData->pdDrawCalls += (double)uVisibleTransparentDrawCount;
                PL_RENDERER_STAT("renderer / shadow drawable submissions", uVisibleTransparentDrawCount);
                for(uint32_t i = 0; i < uVisibleTransparentDrawCount; i++)
                {
                    plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbtVisibleDrawables1[i].uDrawableIndex];
                    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynShadow));
                    plGpuDynShadow* ptDynamicData = (plGpuDynShadow*)tDynamicBinding.pcData;
                    ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
                    ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
                    ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
                    ptDynamicData->iIndex = (int)uCascade;

                    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                    {
                        .tShader        = ptScene->tShadowAlphaShader,
                        .auDynamicBuffers = {
                            tDynamicBinding.uBufferHandle
                        },
                        .atVertexBuffers = {
                            ptScene->tVertexBuffer,
                        },
                        .tIndexBuffer   = ptScene->tIndexBuffer,
                        .uIndexOffset   = ptDrawable->uIndexOffset,
                        .uTriangleCount = ptDrawable->uTriangleCount,
                        .uVertexOffset  = 0,
                        .atBindGroups = {
                            ptScene->atSceneBindGroups[uFrameIdx],
                            tBindGroup
                        },
                        .auDynamicBufferOffsets = {
                            tDynamicBinding.uByteOffset
                        },
                        .uInstanceOffset = ptDrawable->uInstanceIndex,
                        .uInstanceCount = ptDrawable->uInstanceCount
                    });
                };

                plDrawArea tArea = 
                {
                    .ptDrawStream = ptStream,
                    .atScissors = {
                        {
                            .iOffsetX = (int)(iX + uCascade * uShadowResolution),
                            .iOffsetY = iY,
                            .uWidth  = uShadowResolution,
                            .uHeight = uShadowResolution,
                        }
                    },
                    .atViewports = {
                        {
                            .fX = (float)(iX + uCascade * uShadowResolution),
                            .fY = (float)iY,
                            .fWidth  = (float)uShadowResolution,
                            .fHeight = (float)uShadowResolution,
                            .fMaxDepth = 1.0f
                        }
                    }
                };

                gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
            } 
        }
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] probe capture G-buffer packs
//-----------------------------------------------------------------------------

// Probes of the same resolution share one set of cube g-buffer textures (a
// "data pack"); returns the pack for uResolution, creating it on first use.
static uint32_t
pl__renderer_probe_data_pack_index(plScene* ptScene, uint32_t uResolution)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeDataPacks); i++)
    {
        if(ptScene->sbtProbeDataPacks[i].uResolution == uResolution)
            return i;
    }

    plEnvironmentProbeDataPack tPack = {.uResolution = uResolution};

    const plTextureDesc tAlbedoTextureDesc = {
        .tDimensions   = {(float)uResolution, (float)uResolution, 1},
        .eFormat       = PL_FORMAT_R8G8B8A8_UNORM,
        .uLayers       = 6,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_CUBE,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
        .pcDebugName   = "albedo texture"
    };

    const plTextureDesc tNormalTextureDesc = {
        .tDimensions   = {(float)uResolution, (float)uResolution, 1},
        .eFormat       = PL_FORMAT_R16G16_FLOAT,
        .uLayers       = 6,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_CUBE,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
        .pcDebugName   = "g-buffer normal"
    };

    const plTextureDesc tAOMetalRoughnessTextureDesc = {
        .tDimensions   = {(float)uResolution, (float)uResolution, 1},
        .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
        .uLayers       = 6,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_CUBE,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
        .pcDebugName   = "probe ORM"
    };

    const plTextureDesc tDepthTextureDesc = {
        .tDimensions   = {(float)uResolution, (float)uResolution, 1},
        .eFormat       = PL_FORMAT_D32_FLOAT_S8_UINT,
        .uLayers       = 6,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_CUBE,
        .eUsage        = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
        .pcDebugName   = "offscreen depth texture probe"
    };

    gptStarter->create_texture(&tAlbedoTextureDesc, NULL, 0, &tPack.tAlbedoTexture);
    gptStarter->create_texture(&tNormalTextureDesc, NULL, 0, &tPack.tNormalTexture);
    gptStarter->create_texture(&tAOMetalRoughnessTextureDesc, NULL, 0, &tPack.tAOMetalRoughnessTexture);
    gptStarter->create_texture(&tDepthTextureDesc, NULL, 0, &tPack.tDepthTexture);

    plTextureViewDesc tAlbedoTextureViewDesc = {
        .eFormat     = tAlbedoTextureDesc.eFormat,
        .uBaseMip    = 0,
        .uMips       = 1,
        .uBaseLayer  = 0,
        .uLayerCount = 1,
        .tTexture    = tPack.tAlbedoTexture,
        .eType       = PL_TEXTURE_TYPE_2D
    };

    plTextureViewDesc tNormalTextureViewDesc = {
        .eFormat     = tNormalTextureDesc.eFormat,
        .uBaseMip    = 0,
        .uMips       = 1,
        .uBaseLayer  = 0,
        .uLayerCount = 1,
        .tTexture    = tPack.tNormalTexture,
        .eType       = PL_TEXTURE_TYPE_2D,
        .pcDebugName = "gbuffer probe"
    };

    plTextureViewDesc tAOMetalRoughnessTextureViewDesc = {
        .eFormat     = tAOMetalRoughnessTextureDesc.eFormat,
        .uBaseMip    = 0,
        .uMips       = 1,
        .uBaseLayer  = 0,
        .uLayerCount = 1,
        .tTexture    = tPack.tAOMetalRoughnessTexture,
        .eType       = PL_TEXTURE_TYPE_2D
    };

    plTextureViewDesc tDepthTextureViewDesc = {
        .eFormat     = tDepthTextureDesc.eFormat,
        .uBaseMip    = 0,
        .uMips       = 1,
        .uBaseLayer  = 0,
        .uLayerCount = 1,
        .tTexture    = tPack.tDepthTexture,
        .eType       = PL_TEXTURE_TYPE_2D
    };


    for(uint32_t uFace = 0; uFace < 6; uFace++)
    {

        tAlbedoTextureViewDesc.uBaseLayer = uFace;
        tNormalTextureViewDesc.uBaseLayer = uFace;
        tAOMetalRoughnessTextureViewDesc.uBaseLayer = uFace;
        tDepthTextureViewDesc.uBaseLayer = uFace;

        tPack.atAlbedoTextureViews[uFace] = gptGfx->create_texture_view(gptData->ptDevice, &tAlbedoTextureViewDesc);
        tPack.atNormalTextureViews[uFace] = gptGfx->create_texture_view(gptData->ptDevice, &tNormalTextureViewDesc);
        tPack.atAOMetalRoughnessTextureViews[uFace] = gptGfx->create_texture_view(gptData->ptDevice, &tAOMetalRoughnessTextureViewDesc);
        tPack.atDepthTextureViews[uFace] = gptGfx->create_texture_view(gptData->ptDevice, &tDepthTextureViewDesc);
    }


    // lighting bind group
    const plBindGroupDesc tLightingBindGroupDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"),
        .pcDebugName = "lighting bind group"
    };
    
    for(uint32_t uFace = 0; uFace < 6; uFace++)
    {
        const plBindGroupUpdateData tBGData = {
            .atTextureBindings = {
                {
                    .tTexture = tPack.atAlbedoTextureViews[uFace],
                    .uSlot    = 0,
                    .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
                },
                {
                    .tTexture = tPack.atNormalTextureViews[uFace],
                    .uSlot    = 1,
                    .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
                },
                {
                    .tTexture = tPack.atAOMetalRoughnessTextureViews[uFace],
                    .uSlot    = 2,
                    .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
                },
                {
                    .tTexture = tPack.atDepthTextureViews[uFace],
                    .uSlot    = 3,
                    .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
                }
            }
        };
        tPack.atLightingBindGroup[uFace] = gptGfx->create_bind_group(gptData->ptDevice, &tLightingBindGroupDesc);
        gptGfx->update_bind_group(gptData->ptDevice, tPack.atLightingBindGroup[uFace], &tBGData);
    }

    pl_sb_push(ptScene->sbtProbeDataPacks, tPack);
    return pl_sb_size(ptScene->sbtProbeDataPacks) - 1;
}

//-----------------------------------------------------------------------------
// [SECTION] drawable slots & geometry uploads
//-----------------------------------------------------------------------------

static uint32_t
pl__renderer_get_or_create_material_slot(plScene* ptScene, plAssetHandle tMaterial)
{
    if(!pl_hm_has_key(&ptScene->tMaterialHashmap, tMaterial.uData))
    {
        uint64_t uMaterialIndex = pl_hm_get_free_index(&ptScene->tMaterialHashmap);
        if(uMaterialIndex == PL_DS_HASH_INVALID)
        {
            uMaterialIndex = pl_sb_size(ptScene->sbptMaterialNodes);
            pl_sb_add(ptScene->sbptMaterialNodes);
        }
        pl_hm_insert(&ptScene->tMaterialHashmap, tMaterial.uData, uMaterialIndex);
        ptScene->sbptMaterialNodes[uMaterialIndex] = pl__renderer_allocate_node(ptScene, &ptScene->tMaterialFreeList, sizeof(plGpuMaterial));
    }
    return (uint32_t)pl_hm_lookup(&ptScene->tMaterialHashmap, tMaterial.uData);
}

static uint32_t
pl__renderer_get_skin_slot(plScene* ptScene)
{
    uint32_t uNewIndex = UINT32_MAX;
    if(pl_sb_size(ptScene->sbuFreeSkinSlots) > 0)
    {
        uNewIndex = pl_sb_pop(ptScene->sbuFreeSkinSlots);
    }
    else
    {
        uNewIndex = pl_sb_size(ptScene->sbtSkinData);
        pl_sb_add(ptScene->sbtSkinData);
    }

    ptScene->sbtSkinData[uNewIndex].bActive = true;
    return uNewIndex;
}

static void
pl__renderer_return_skin_slot(plScene* ptScene, uint32_t uSlot)
{
    if(uSlot != UINT32_MAX)
    {
        ptScene->sbtSkinData[uSlot].bActive = false;
        pl_sb_push(ptScene->sbuFreeSkinSlots, uSlot);
    }
}

static uint32_t
pl__renderer_get_drawable_slot(plScene* ptScene)
{
    if(pl_sb_size(ptScene->sbuFreeDrawableSlots) > 0)
    {
        uint32_t uNewIndex = pl_sb_pop(ptScene->sbuFreeDrawableSlots);
        pl_sb_push(ptScene->sbuActiveDrawables, uNewIndex);
        memset(&ptScene->sbtDrawables[uNewIndex], 0, sizeof(plDrawable));
        memset(&ptScene->sbtDrawableResources[uNewIndex], 0, sizeof(plDrawableResources));
        return uNewIndex;
    }

    uint32_t uNewIndex = pl_sb_size(ptScene->sbtDrawables);

    pl_sb_add(ptScene->sbtDrawables);
    pl_sb_add(ptScene->sbtDrawableResources);

    pl_sb_push(ptScene->sbuActiveDrawables, uNewIndex);

    memset(&ptScene->sbtDrawables[uNewIndex], 0, sizeof(plDrawable));
    memset(&ptScene->sbtDrawableResources[uNewIndex], 0, sizeof(plDrawableResources));
    return uNewIndex;
}

static void
pl__renderer_return_drawable_slot(plScene* ptScene, uint32_t uSlot)
{
    uint32_t uActiveDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
    for(uint32_t i = 0; i < uActiveDrawableCount; i++)
    {
        if(ptScene->sbuActiveDrawables[i] == uSlot)
        {
            pl_sb_del_swap(ptScene->sbuActiveDrawables, i);
            pl_sb_push(ptScene->sbuFreeDrawableSlots, uSlot);
            return;
        }
    }
    
}

static bool
pl__renderer_add_drawable_data_to_global_buffer(plScene* ptScene, uint32_t uDrawableIndex, uint32_t uSubmeshIndex)
{

    pl_sb_reset(ptScene->sbuIndexBuffer);
    pl_sb_reset(ptScene->sbtVertexPosBuffer);
    pl_sb_reset(ptScene->sbtVertexDataBuffer);
    pl_sb_reset(ptScene->sbtSkinVertexDataBuffer);

    plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
    plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
    plEntity tEntity = ptDrawableResources->tEntity;
    

    // get actual components
    plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tEntity);
    plMesh* ptMainMesh = gptAsset->get_data(ptObject->tMesh);
    plSubmesh* ptMesh = &ptMainMesh->atSubmeshes[uSubmeshIndex];

    const uint32_t uIndexCount = (uint32_t)ptMesh->szIndexCount;
    const uint32_t uVertexCount = (uint32_t)ptMesh->szVertexCount;

    // stride within storage buffer
    uint32_t uStride = 0;
    uint32_t uSkinStride = 0;

    // calculate vertex stream mask based on provided data
    if(ptMesh->ptVertexNormals)               { uStride += 1; }
    if(ptMesh->ptVertexTangents)              { uStride += 1; }
    if(ptMesh->ptVertexColors)                { uStride += 1; }
    if(ptMesh->ptVertexTextureCoordinates[0]) { uStride += 1; }

    uint64_t uVertexStreamMask = 0;

    // calculate vertex stream mask based on provided data
    uSkinStride += 1;
    if(ptMesh->ptVertexNormals)    { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_NORMAL; }
    if(ptMesh->ptVertexTangents)   { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_TANGENT; }
    if(ptMesh->ptVertexWeights[0]) { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_WEIGHTS_0; }
    if(ptMesh->ptVertexWeights[1]) { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_WEIGHTS_1; }
    if(ptMesh->ptVertexJoints[0])  { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_JOINTS_0; }
    if(ptMesh->ptVertexJoints[1])  { uSkinStride += 1; uVertexStreamMask |= PL_MESH_FORMAT_FLAG_HAS_JOINTS_1; }

    plFreeListNode* ptIndexBufferNode = pl__renderer_allocate_node(ptScene, &ptScene->tIndexBufferFreeList, uIndexCount * sizeof(uint32_t));
    plFreeListNode* ptVertexBufferNode = pl__renderer_allocate_node(ptScene, &ptScene->tVertexBufferFreeList, uVertexCount * sizeof(plVec3));
    plFreeListNode* ptVertexDataBufferNode = NULL;
    if(uStride * uVertexCount > 0)
        ptVertexDataBufferNode = pl__renderer_allocate_node(ptScene, &ptScene->tStorageBufferFreeList, uStride * uVertexCount * sizeof(plVec4));
    plFreeListNode* ptSkinVertexDataBufferNode = NULL;
    if(gptEcs->has_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), tEntity))
        ptSkinVertexDataBufferNode = pl__renderer_allocate_node(ptScene, &ptScene->tStorageBufferFreeList, uSkinStride * uVertexCount * sizeof(plVec4));

    bool bResizeNeeded = false;
    if(ptIndexBufferNode == NULL)
    {
        bResizeNeeded = true;
    }
    if(ptVertexBufferNode == NULL)
    {
        bResizeNeeded = true;
    }
    if(uStride * uVertexCount > 0 && ptVertexDataBufferNode == NULL)
    {
        bResizeNeeded = true;
    }
    if(ptSkinVertexDataBufferNode == NULL && gptEcs->has_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), tEntity))
    {
        bResizeNeeded = true;
    }

    if(bResizeNeeded)
    {
        if(ptIndexBufferNode)          gptFreeList->return_node(&ptScene->tIndexBufferFreeList, ptIndexBufferNode);
        if(ptVertexBufferNode)         gptFreeList->return_node(&ptScene->tVertexBufferFreeList, ptVertexBufferNode);
        if(ptVertexDataBufferNode)     gptFreeList->return_node(&ptScene->tStorageBufferFreeList, ptVertexDataBufferNode);
        if(ptSkinVertexDataBufferNode) gptFreeList->return_node(&ptScene->tStorageBufferFreeList, ptSkinVertexDataBufferNode);
        return false;
    }

    pl_sb_add_n(ptScene->sbtVertexDataBuffer, uStride * uVertexCount);

    // current attribute offsetM
    uint32_t uOffset = 0;

    // normals
    const uint32_t uVertexNormalCount = ptMesh->ptVertexNormals ? uVertexCount : 0;
    for(uint32_t i = 0; i < uVertexNormalCount; i++)
    {
        ptMesh->ptVertexNormals[i] = pl_norm_vec3(ptMesh->ptVertexNormals[i]);
        const plVec3* ptNormal = &ptMesh->ptVertexNormals[i];
        ptScene->sbtVertexDataBuffer[i * uStride].x = ptNormal->x;
        ptScene->sbtVertexDataBuffer[i * uStride].y = ptNormal->y;
        ptScene->sbtVertexDataBuffer[i * uStride].z = ptNormal->z;
        ptScene->sbtVertexDataBuffer[i * uStride].w = 0.0f;
    }

    if(uVertexNormalCount > 0)
        uOffset += 1;

    // tangents
    const uint32_t uVertexTangentCount = ptMesh->ptVertexTangents ? uVertexCount : 0;
    for(uint32_t i = 0; i < uVertexTangentCount; i++)
    {
        const plVec4* ptTangent = &ptMesh->ptVertexTangents[i];
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].x = ptTangent->x;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].y = ptTangent->y;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].z = ptTangent->z;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].w = ptTangent->w;
    }

    if(uVertexTangentCount > 0)
        uOffset += 1;

    // texture coordinates 0
    for(uint32_t i = 0; i < 2; i+=2)
    {
        const uint32_t uVertexTexCount0 = ptMesh->ptVertexTextureCoordinates[i] ? uVertexCount : 0;
        const uint32_t uVertexTexCount1 = ptMesh->ptVertexTextureCoordinates[i + 1] ? uVertexCount : 0;

        if(uVertexTexCount1 > 0)
        {
            for(uint32_t j = 0; j < uVertexTexCount0; j++)
            {
                const plVec2* ptTextureCoordinates0 = &(ptMesh->ptVertexTextureCoordinates[i])[j];
                const plVec2* ptTextureCoordinates1 = &(ptMesh->ptVertexTextureCoordinates[i + 1])[j];
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].x = ptTextureCoordinates0->u;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].y = ptTextureCoordinates0->v;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].z = ptTextureCoordinates1->u;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].w = ptTextureCoordinates1->v;
            }
        }
        else
        {
            for(uint32_t j = 0; j < uVertexTexCount0; j++)
            {
                const plVec2* ptTextureCoordinates = &(ptMesh->ptVertexTextureCoordinates[i])[j];
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].x = ptTextureCoordinates->u;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].y = ptTextureCoordinates->v;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].z = 0.0f;
                ptScene->sbtVertexDataBuffer[j * uStride + uOffset].w = 0.0f;
            } 
        }

        if(uVertexTexCount0 > 0)
            uOffset += 1;
    }

    // color 0
    const uint32_t uVertexColorCount0 = ptMesh->ptVertexColors ? uVertexCount : 0;
    for(uint32_t i = 0; i < uVertexColorCount0; i++)
    {
        const plVec4* ptColor = &ptMesh->ptVertexColors[i];
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].x = ptColor->r;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].y = ptColor->g;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].z = ptColor->b;
        ptScene->sbtVertexDataBuffer[i * uStride + uOffset].w = ptColor->a;
    }

    if(uVertexColorCount0 > 0)
        uOffset += 1;

    PL_ASSERT(uOffset == uStride && "sanity check");

    const uint32_t uVertexPosStartIndex  = (uint32_t)(ptVertexBufferNode->uOffset / sizeof(plVec3));

    // add index buffer data
    pl_sb_add_n(ptScene->sbuIndexBuffer, uIndexCount);
    for(uint32_t j = 0; j < uIndexCount; j++)
        ptScene->sbuIndexBuffer[j] = uVertexPosStartIndex + ptMesh->puIndices[j];

    gptStage->stage_buffer_upload(ptScene->tIndexBuffer, ptIndexBufferNode->uOffset, ptScene->sbuIndexBuffer, uIndexCount * sizeof(uint32_t));
    gptStage->stage_buffer_upload(ptScene->tVertexBuffer, ptVertexBufferNode->uOffset, ptMesh->ptVertexPositions, sizeof(plVec3) * uVertexCount);
    if(ptVertexDataBufferNode)
        gptStage->stage_buffer_upload(ptScene->tStorageBuffer, ptVertexDataBufferNode->uOffset, ptScene->sbtVertexDataBuffer, sizeof(plVec4) * uVertexCount * uStride);
    
    ptDrawable->uIndexOffset  = (uint32_t)(ptIndexBufferNode->uOffset / sizeof(uint32_t));
    ptDrawable->uVertexOffset = uVertexPosStartIndex;

    if(ptVertexDataBufferNode)
        ptDrawable->uDataOffset = (uint32_t)(ptVertexDataBufferNode->uOffset / sizeof(plVec4));

    if(gptEcs->has_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), tEntity))
    {
        // current attribute offset
        uOffset = 0;

        pl_sb_add_n(ptScene->sbtSkinVertexDataBuffer, uSkinStride * uVertexCount);

        // positions
        const uint32_t uVertexPositionCount = uVertexCount;
        for(uint32_t i = 0; i < uVertexPositionCount; i++)
        {
            const plVec3* ptPosition = &ptMesh->ptVertexPositions[i];
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride].x = ptPosition->x;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride].y = ptPosition->y;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride].z = ptPosition->z;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride].w = 1.0f;
        }

        if(uVertexPositionCount > 0)
            uOffset += 1;

        // normals
        for(uint32_t i = 0; i < uVertexNormalCount; i++)
        {
            ptMesh->ptVertexNormals[i] = pl_norm_vec3(ptMesh->ptVertexNormals[i]);
            const plVec3* ptNormal = &ptMesh->ptVertexNormals[i];
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].x = ptNormal->x;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].y = ptNormal->y;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].z = ptNormal->z;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].w = 0.0f;
        }

        if(uVertexNormalCount > 0)
            uOffset += 1;

        // tangents
        for(uint32_t i = 0; i < uVertexTangentCount; i++)
        {
            const plVec4* ptTangent = &ptMesh->ptVertexTangents[i];
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].x = ptTangent->x;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].y = ptTangent->y;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].z = ptTangent->z;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].w = ptTangent->w;
        }

        if(uVertexTangentCount > 0)
            uOffset += 1;

        // joints 0
        const uint32_t uVertexJoint0Count = ptMesh->ptVertexJoints[0] ? uVertexCount : 0;
        for(uint32_t i = 0; i < uVertexJoint0Count; i++)
        {
            const plVec4* ptJoint = &ptMesh->ptVertexJoints[0][i];
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].x = ptJoint->x;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].y = ptJoint->y;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].z = ptJoint->z;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].w = ptJoint->w;
        }

        if(uVertexJoint0Count > 0)
            uOffset += 1;

        // weights 0
        const uint32_t uVertexWeights0Count = ptMesh->ptVertexWeights[0] ? uVertexCount : 0;
        for(uint32_t i = 0; i < uVertexWeights0Count; i++)
        {
            const plVec4* ptWeight = &ptMesh->ptVertexWeights[0][i];
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].x = ptWeight->x;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].y = ptWeight->y;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].z = ptWeight->z;
            ptScene->sbtSkinVertexDataBuffer[i * uSkinStride + uOffset].w = ptWeight->w;
        }

        if(uVertexWeights0Count > 0)
            uOffset += 1;

        PL_ASSERT(uOffset == uSkinStride && "sanity check");

        // stride within storage buffer
        uint32_t uDestStride = 0;

        // calculate vertex stream mask based on provided data
        if(ptMesh->ptVertexNormals)               { uDestStride += 1; }
        if(ptMesh->ptVertexTangents)              { uDestStride += 1; }
        if(ptMesh->ptVertexColors)                { uDestStride += 1; }
        if(ptMesh->ptVertexTextureCoordinates[0]) { uDestStride += 1; }


        gptStage->stage_buffer_upload(ptScene->tStorageBuffer, ptSkinVertexDataBufferNode->uOffset, ptScene->sbtSkinVertexDataBuffer, sizeof(plVec4) * uVertexCount * uSkinStride);

        plSkinData tSkinData = {
            .tEntity           = tEntity,
            .uVertexCount      = uVertexCount,
            .iSourceDataOffset = (int)(ptSkinVertexDataBufferNode->uOffset / sizeof(plVec4)),
            .iDestDataOffset   = ptDrawable->uDataOffset,
            .iDestVertexOffset = ptDrawable->uVertexOffset
        };

        plSkinComponent* ptSkinComponent = gptEcs->get_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), tEntity);
        plSkin* ptSkin = gptAsset->get_data(ptSkinComponent->tSkin);
        tSkinData.ptFreeListNode = pl__renderer_allocate_node(ptScene, &ptScene->tSkinBufferFreeList, ptSkin->uJointCount * 2 * sizeof(plMat4));

        tSkinData.bActive = true;
        pl_temp_allocator_reset(&gptData->tTempAllocator);
        ptDrawableResources->uSkinIndex = pl__renderer_get_skin_slot(ptScene);
        ptScene->sbtSkinData[ptDrawableResources->uSkinIndex] = tSkinData;
        ptDrawableResources->ptSkinBufferNode = ptSkinVertexDataBufferNode;
    }
    ptDrawableResources->ptIndexBufferNode = ptIndexBufferNode;
    ptDrawableResources->ptVertexBufferNode = ptVertexBufferNode;
    ptDrawableResources->ptDataBufferNode = ptVertexDataBufferNode;
    gptStage->flush();

    ptDrawable->uTriangleCount = uIndexCount / 3;

    return true;
}

//-----------------------------------------------------------------------------
// [SECTION] bindless texture indices
//-----------------------------------------------------------------------------

static uint32_t
pl__renderer_get_bindless_texture_index(plScene* ptScene, plTextureHandle tTexture)
{

    uint64_t uIndex = 0;
    if(pl_hm_has_key_ex(&ptScene->tTextureIndexHashmap, tTexture.uData, &uIndex))
        return (uint32_t)uIndex;

    uint64_t ulValue = pl_hm_get_free_index(&ptScene->tTextureIndexHashmap);
    if(ulValue == PL_DS_HASH_INVALID)
    {
        PL_ASSERT(ptScene->uTextureIndexCount < PL_MAX_BINDLESS_TEXTURES);
        ulValue = ptScene->uTextureIndexCount++;

        // TODO: handle when greater than 4096
    }
    pl_hm_insert(&ptScene->tTextureIndexHashmap, tTexture.uData, ulValue);

    const plBindGroupUpdateData tGlobalBindGroupData = {
        .atTextureBindings = {
            {
                .tTexture = tTexture,
                .uSlot    = PL_MAX_BINDLESS_TEXTURE_SLOT,
                .uIndex   = (uint32_t)ulValue,
                .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSceneBindGroups[i], &tGlobalBindGroupData);

    return (uint32_t)ulValue;
}

static uint32_t
pl__renderer_get_bindless_cube_texture_index(plScene* ptScene, plTextureHandle tTexture)
{
    uint64_t uIndex = 0;
    if(pl_hm_has_key_ex(&ptScene->tCubeTextureIndexHashmap, tTexture.uData, &uIndex))
        return (uint32_t)uIndex;

    uint64_t ulValue = pl_hm_get_free_index(&ptScene->tCubeTextureIndexHashmap);
    if(ulValue == PL_DS_HASH_INVALID)
    {
        ulValue = ptScene->uCubeTextureIndexCount++;

        // TODO: handle when greater than 4096
    }
    pl_hm_insert(&ptScene->tCubeTextureIndexHashmap, tTexture.uData, ulValue);

    const plBindGroupUpdateData tGlobalBindGroupData = {
        .atTextureBindings = {
            {
                .tTexture = tTexture,
                .uSlot    = PL_MAX_BINDLESS_CUBE_TEXTURE_SLOT,
                .uIndex   = (uint32_t)ulValue,
                .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSceneBindGroups[i], &tGlobalBindGroupData);

    return (uint32_t)ulValue;
}

static void
pl__renderer_return_bindless_texture_index(plScene* ptScene, plTextureHandle tTexture)
{
    uint64_t uIndex = 0;
    if(pl_hm_has_key_ex(&ptScene->tTextureIndexHashmap, tTexture.uData, &uIndex))
    {
        pl_hm_remove(&ptScene->tTextureIndexHashmap, tTexture.uData);
    }
}

static void
pl__renderer_return_bindless_cube_texture_index(plScene* ptScene, plTextureHandle tTexture)
{
    uint64_t uIndex = 0;
    if(pl_hm_has_key_ex(&ptScene->tCubeTextureIndexHashmap, tTexture.uData, &uIndex))
    {
        pl_hm_remove(&ptScene->tCubeTextureIndexHashmap, tTexture.uData);
    }
}

//-----------------------------------------------------------------------------
// [SECTION] probe visibility, SH projection & reflection filtering
//-----------------------------------------------------------------------------

// Convert each captured depth face before the shared depth texture is reused.
// Once all faces are captured, filter the radial distances into a bordered octahedral tile.
static void
pl__renderer_probe_visibility(plScene* ptScene, plEnvironmentProbeData* ptProbe, plCommandBuffer* ptCmd, int iFace)
{
    if(!ptProbe->bVisibility)
        return;
    plDevice* ptDevice = gptData->ptDevice;
    plTextureHandle tSource = iFace < 0 ? ptProbe->tRawDistanceTexture : ptScene->sbtProbeDataPacks[ptProbe->uDataPackIndex].tDepthTexture;
    const uint32_t uWidth = iFace < 0 ? PL_PROBE_VISIBILITY_TILE : (uint32_t)ptProbe->tTargetSize.x;
    const plBindGroupDesc tSourceDesc = {
        .ptPool = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"),
        .pcDebugName = "probe visibility source"
    };
    plBindGroupHandle tSourceBG = gptGfx->create_bind_group(ptDevice, &tSourceDesc);
    const plBindGroupUpdateData tSourceData = {
        .atSamplerBindings = {{.uSlot = 0, .tSampler = gptData->tSamplerNearestClamp}},
        .atTextureBindings = {{.uSlot = 1, .tTexture = tSource, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}}
    };
    gptGfx->update_bind_group(ptDevice, tSourceBG, &tSourceData);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tSourceBG);
    const plBindGroupDesc tOutputDesc = {
        .ptPool = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"),
        .pcDebugName = "probe visibility output"
    };
    plBindGroupHandle tOutputBG = gptGfx->create_bind_group(ptDevice, &tOutputDesc);
    plBindGroupUpdateData tOutputData = {0};
    for(uint32_t i = 0; i < 6; i++)
        tOutputData.atBufferBindings[i] = (plBindGroupUpdateBufferData){.uSlot = i, .tBuffer = ptScene->atFilterWorkingBuffers[i], .szBufferRange = uWidth * uWidth * 4};
    gptGfx->update_bind_group(ptDevice, tOutputBG, &tOutputData);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tOutputBG);
    const plPassResources tResources = {
        .atTextures = {{.tHandle = tSource, .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}},
        .atBuffers = {{.tHandle = ptScene->atFilterWorkingBuffers[0], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE}}
    };
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, &tResources);
    plDynamicBinding tDynamic = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynProbeVisibility));
    *(plGpuDynProbeVisibility*)tDynamic.pcData = (plGpuDynProbeVisibility){
        .iWidth       = (int)uWidth,
        .iFace        = iFace,
        .fFarZ        = ptProbe->tViewData.fCameraRange + ptProbe->tViewData.fCameraNearZ,
        .fMaxDistance = 2.0f * pl_maxf(1.0f, pl_length_vec3(ptProbe->tSpacing)) // matches plGpuProbe tMin.w
    };
    plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "probe_visibility", NULL);
    plBindGroupHandle atGroups[] = {tSourceBG, tOutputBG};
    gptGfx->bind_compute_shader(ptCmd, tShader);
    gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 2, atGroups, 1, &tDynamic);
    const plDispatch tDispatch = {.uGroupCountX = (uWidth + 7) / 8, .uGroupCountY = (uWidth + 7) / 8, .uGroupCountZ = 1, .uThreadPerGroupX = 8, .uThreadPerGroupY = 8, .uThreadPerGroupZ = 1};
    gptGfx->dispatch(ptCmd, 1, &tDispatch);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_BUFFERS);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->begin_compute_pass(ptCmd, NULL);
    plBufferImageCopy tCopy = {.uImageWidth = uWidth, .uImageHeight = uWidth, .uImageDepth = 1, .uLayerCount = 1};
    if(iFace < 0)
    {
        const uint32_t uCount = ptProbe->auProbeCount[0] * ptProbe->auProbeCount[1] * ptProbe->auProbeCount[2];
        const uint32_t uColumns = pl_min(uCount, PL_PROBE_VISIBILITY_COLUMNS);
        tCopy.iImageOffsetX = (int)(ptProbe->uActiveSample % uColumns) * PL_PROBE_VISIBILITY_TILE;
        tCopy.iImageOffsetY = (int)(ptProbe->uActiveSample / uColumns) * PL_PROBE_VISIBILITY_TILE;
    }
    else
        tCopy.uBaseArrayLayer = (uint32_t)iFace;
    gptGfx->copy_buffer_to_texture(ptCmd, ptScene->atFilterWorkingBuffers[0], iFace < 0 ? ptProbe->tVisibilityTexture : ptProbe->tRawDistanceTexture, 1, &tCopy);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_TEXTURES);
}

static void
pl__renderer_probe_create_environment_map(plScene* ptScene, plEnvironmentProbeData* ptProbe, uint32_t uSampleCount, bool bIncremental, plCommandBuffer* ptBatchCmd)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    plProbeSample* ptSample = pl__probe_active_sample(ptProbe);

    // Diffuse-only probes need no source mips or incremental steps: project SH in one go.
    // ptBatchCmd (diffuse-only) records that work into the caller's command buffer.
    if(!ptProbe->bReflection)
        bIncremental = false;
    if(ptProbe->bReflection)
        ptBatchCmd = NULL;

    plDevice* ptDevice = gptData->ptDevice;
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plTimelineSemaphore* ptSemaphore = gptStarter->get_current_timeline_semaphore();

    plComputeShaderHandle tCubeFilterSpecularShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cube_filter_specular", NULL);
    plComputeShaderHandle tCubeFilterDiffuseShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cube_filter_diffuse", NULL);
    plComputeShaderHandle tCubeFilterSheenShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cube_filter_sheen", NULL);

    plTexture* ptTexture = gptGfx->get_texture(ptDevice, ptProbe->tRawOutputTexture);
    const int iResolution = (int)(ptTexture->tDesc.tDimensions.x);
    const size_t uFilterWidth = pl_max((size_t)32, (size_t)iResolution);
    const size_t uFaceSize = uFilterWidth * uFilterWidth * 4 * sizeof(uint16_t);

    // Step 0 builds reflection source mips; step 1 projects diffuse SH when needed.
    // Reflection filtering then visits one GGX/sheen face per mip per turn.
    const uint32_t uMipCount = ptProbe->bReflection ? gptGfx->get_texture(ptDevice, ptProbe->tGGXEnvTexture)->tDesc.uMips : 0;
    const uint32_t uStep = ptSample->uFilterStep;
    const uint32_t uSpecularStart = ptProbe->bDiffuse ? 2 : 1;
    const uint32_t uFaceStart = bIncremental && uStep >= uSpecularStart ? (uStep - uSpecularStart) % 6 : 0;
    const uint32_t uFaceCount = bIncremental ? 1 : 6;
    const uint32_t uSheenStart = uSpecularStart + 6 * uMipCount;
    const uint32_t uSheenMips = ptProbe->bReflection && (ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED) ? gptGfx->get_texture(ptDevice, ptProbe->tSheenEnvTexture)->tDesc.uMips : 0;

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~common bind groups~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // source sampler & cube map
    const plBindGroupDesc tCubeFilterBGSet0Desc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"),
        .pcDebugName = "cube_filter_set_0"
    };
    plBindGroupHandle tCubeFilterBGSet0 = gptGfx->create_bind_group(ptDevice, &tCubeFilterBGSet0Desc);
    
    const plBindGroupUpdateData tCubeFilterBGSet0Data = {
        .atSamplerBindings = {
            {
                .tSampler = gptData->tSamplerLinearRepeat,
                .uSlot    = 0
            }
        },
        .atTextureBindings = {
            {
                .tTexture = ptProbe->tRawOutputTexture,
                .uSlot    = 1,
                .eType    = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };
    gptGfx->update_bind_group(ptDevice, tCubeFilterBGSet0, &tCubeFilterBGSet0Data);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tCubeFilterBGSet0);

    // specular & diffuse output buffers

    const plBindGroupDesc tCubeFilterBGSet1Desc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"),
        .pcDebugName = "cube_filter_set_1"
    };
    plBindGroupHandle tCubeFilterBGSet1 = gptGfx->create_bind_group(ptDevice, &tCubeFilterBGSet1Desc);

    const plBindGroupUpdateData tCubeFilterBGSet1Data = {
        .atBufferBindings = {
            { .uSlot = 0, .tBuffer = ptScene->atFilterWorkingBuffers[0], .szBufferRange = uFaceSize},
            { .uSlot = 1, .tBuffer = ptScene->atFilterWorkingBuffers[1], .szBufferRange = uFaceSize},
            { .uSlot = 2, .tBuffer = ptScene->atFilterWorkingBuffers[2], .szBufferRange = uFaceSize},
            { .uSlot = 3, .tBuffer = ptScene->atFilterWorkingBuffers[3], .szBufferRange = uFaceSize},
            { .uSlot = 4, .tBuffer = ptScene->atFilterWorkingBuffers[4], .szBufferRange = uFaceSize},
            { .uSlot = 5, .tBuffer = ptScene->atFilterWorkingBuffers[5], .szBufferRange = uFaceSize}
        }
    };
    gptGfx->update_bind_group(ptDevice, tCubeFilterBGSet1, &tCubeFilterBGSet1Data);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tCubeFilterBGSet1);

    // Match the CPU per-face box filter without readback or native mip generation.
    // Metal 4's native RGBA16F cube mip generation has produced incorrect values.
    if(ptProbe->bReflection && (!bIncremental || uStep == 0))
    {
        const uint32_t uSourceMipCount = ptTexture->tDesc.uMips;
        const plTextureHandle tSource = ptProbe->tRawOutputMipView; // owned by the capture workspace
        plBindGroupHandle tMipBG = gptGfx->create_bind_group(ptDevice, &tCubeFilterBGSet0Desc);
        const plBindGroupUpdateData tMipBGData = {
            .atSamplerBindings = {
                {.uSlot = 0, .tSampler = gptData->tSamplerNearestClamp}
            },
            .atTextureBindings = {
                {.uSlot = 1, .tTexture = tSource, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
            }
        };
        gptGfx->update_bind_group(ptDevice, tMipBG, &tMipBGData);
        gptGfx->queue_bind_group_for_deletion(ptDevice, tMipBG);
        plBindGroupHandle atMipBGs[] = {tMipBG, tCubeFilterBGSet1};
        plComputeShaderHandle tMipShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cube_mip", NULL);
        plCommandBuffer* ptCmd = gptGfx->request_command_buffer(ptCmdPool, "probe mip chain");
        gptGfx->begin_command_recording(ptCmd);
        for(uint32_t uMip = 1; uMip < uSourceMipCount; uMip++)
        {
            const uint32_t uWidth = pl_max(1u, (uint32_t)iResolution >> uMip);
            plPassResources tResources = {
                .atTextures = {
                    {.tHandle = tSource, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}
                }
            };
            for(uint32_t uFace = 0; uFace < 6; uFace++)
            {
                tResources.atBuffers[uFace] = (plPassBufferResource){
                    .tHandle = ptScene->atFilterWorkingBuffers[uFace],
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                    .eUsage  = PL_BUFFER_USAGE_STORAGE
                };
            }
            gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
            gptGfx->begin_compute_pass(ptCmd, &tResources);
            plDynamicBinding tDynamic = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynFilterSpec));
            *(plGpuDynFilterSpec*)tDynamic.pcData = (plGpuDynFilterSpec){.iWidth = (int)uWidth, .iCurrentMipLevel = (int)uMip - 1};
            gptGfx->bind_compute_shader(ptCmd, tMipShader);
            gptGfx->bind_compute_bind_groups(ptCmd, tMipShader, 0, 2, atMipBGs, 1, &tDynamic);
            const plDispatch tDispatch = {
                .uGroupCountX     = (uWidth + 7) / 8,
                .uGroupCountY     = (uWidth + 7) / 8,
                .uGroupCountZ     = 6,
                .uThreadPerGroupX = 8,
                .uThreadPerGroupY = 8,
                .uThreadPerGroupZ = 1
            };
            gptGfx->dispatch(ptCmd, 1, &tDispatch);
            gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_BUFFERS);
            gptGfx->end_compute_pass(ptCmd);
            gptGfx->begin_compute_pass(ptCmd, NULL);
            for(uint32_t uFace = 0; uFace < 6; uFace++)
            {
                const plBufferImageCopy tCopy = {
                    .uImageWidth     = uWidth,
                    .uImageHeight    = uWidth,
                    .uImageDepth     = 1,
                    .uLayerCount     = 1,
                    .uBaseArrayLayer = uFace,
                    .uMipLevel       = uMip
                };
                gptGfx->copy_buffer_to_texture(ptCmd, ptScene->atFilterWorkingBuffers[uFace], ptProbe->tRawOutputTexture, 1, &tCopy);
            }
            gptGfx->end_compute_pass(ptCmd);
        }
        gptGfx->end_command_recording(ptCmd);
        const plSubmitInfo tSubmit = {
            .uWaitSemaphoreCount     = 1,
            .atWaitSemaphores        = {ptSemaphore},
            .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {ptSemaphore},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
        };
        gptGfx->submit_command_buffer(ptCmd, &tSubmit);
        gptGfx->return_command_buffer(ptCmd);
        if(bIncremental)
        {
            ptSample->uFilterStep++;
            PL_PROFILE_END_SAMPLE(gptProfile, 0);
            return;
        }
    }

    // brdf lut
    
    plBindGroupHandle atFullBindGroupHandles[2] = {tCubeFilterBGSet0, tCubeFilterBGSet1};

    if(ptProbe->bDiffuse && (!bIncremental || uStep == 1))
    {
        plCommandBuffer* ptCommandBuffer = ptBatchCmd ? ptBatchCmd : gptGfx->request_command_buffer(ptCmdPool, "probe diffuse SH");
        if(!ptBatchCmd)
            gptGfx->begin_command_recording(ptCommandBuffer);
        const plPassResources tPassResources = {
            .atTextures = {
                {.tHandle = ptProbe->tRawOutputTexture, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}
            },
            .atBuffers = {
                {.tHandle = ptScene->atFilterWorkingBuffers[0], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE}
            }
        };
        gptGfx->consumer_barrier(ptCommandBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_compute_pass(ptCommandBuffer, &tPassResources);
        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynFilterSpec));
        *(plGpuDynFilterSpec*)tDynamicBinding.pcData = (plGpuDynFilterSpec){.iResolution = pl_min(iResolution, 64)};
        gptGfx->bind_compute_bind_groups(ptCommandBuffer, tCubeFilterDiffuseShader, 0, 2, atFullBindGroupHandles, 1, &tDynamicBinding);
        gptGfx->bind_compute_shader(ptCommandBuffer, tCubeFilterDiffuseShader);
        const plDispatch tDispatch = {
            .uGroupCountX     = 1,
            .uGroupCountY     = 1,
            .uGroupCountZ     = 1, // all nine coefficients in one group
            .uThreadPerGroupX = 64,
            .uThreadPerGroupY = 1,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptCommandBuffer, 1, &tDispatch);
        gptGfx->producer_barrier(ptCommandBuffer, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_BUFFERS);
        gptGfx->end_compute_pass(ptCommandBuffer);
        gptGfx->begin_compute_pass(ptCommandBuffer, NULL);
        const plBufferImageCopy tCopy = {
            .iImageOffsetY = (int)ptProbe->uActiveSample,
            .uImageWidth   = 9,
            .uImageHeight  = 1,
            .uImageDepth   = 1,
            .uLayerCount   = 1
        };
        gptGfx->copy_buffer_to_texture(ptCommandBuffer, ptScene->atFilterWorkingBuffers[0], ptProbe->tDiffuseSHTexture, 1, &tCopy);
        gptGfx->end_compute_pass(ptCommandBuffer);
        gptGfx->consumer_barrier(ptCommandBuffer, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_TEXTURES);
        pl__renderer_probe_visibility(ptScene, ptProbe, ptCommandBuffer, -1);
        if(!ptBatchCmd)
        {
            gptGfx->end_command_recording(ptCommandBuffer);
            const plSubmitInfo tSubmitInfo = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo);
            gptGfx->return_command_buffer(ptCommandBuffer);
        }
    }

    if(ptProbe->bReflection && (!bIncremental || (uStep >= uSpecularStart && uStep < uSheenStart)))
    {


        const plPassResources tInnerPassResources = {
            .atBuffers = {
                { .tHandle = ptScene->atFilterWorkingBuffers[0], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[1], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[2], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[3], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[4], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[5], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
            }
        };

        plTexture* ptEnvTexture = gptGfx->get_texture(ptDevice, ptProbe->tGGXEnvTexture);
        for(int i = ptEnvTexture->tDesc.uMips - 1; i != -1; i--)
        {
            if(bIncremental && i != (int)ptEnvTexture->tDesc.uMips - 1 - (int)((uStep - uSpecularStart) / 6))
                continue;
            int iCurrentWidth = iResolution >> i;

            if(iCurrentWidth < 16)
                continue;

            const plDispatch tDispach = {
                .uGroupCountX     = (uint32_t)iCurrentWidth / 16,
                .uGroupCountY     = (uint32_t)iCurrentWidth / 16,
                .uGroupCountZ     = (uFaceCount + 1) / 2,
                .uThreadPerGroupX = 16,
                .uThreadPerGroupY = 16,
                .uThreadPerGroupZ = 2
            };

            plCommandBuffer* ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "reflection GGX filtering");
            gptGfx->begin_command_recording(ptCommandBuffer);

            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynFilterSpec));
            plGpuDynFilterSpec* ptDynamicData = (plGpuDynFilterSpec*)tDynamicBinding.pcData;
            ptDynamicData->iResolution = iResolution;
            ptDynamicData->fRoughness = (float)i / (float)(ptEnvTexture->tDesc.uMips - 1);
            ptDynamicData->iSampleCount = i == 0 ? 1 : (int)uSampleCount;
            ptDynamicData->iWidth = iCurrentWidth;
            ptDynamicData->fLodBias = 0.0f;
            ptDynamicData->iCurrentMipLevel = i;
            ptDynamicData->iFaceOffset = (int)uFaceStart;
            ptDynamicData->iFaceCount = (int)uFaceCount;

            gptGfx->begin_compute_pass(ptCommandBuffer, &tInnerPassResources);
            gptGfx->bind_compute_bind_groups(ptCommandBuffer, tCubeFilterSpecularShader, 0, 2, atFullBindGroupHandles, 1, &tDynamicBinding);
            gptGfx->bind_compute_shader(ptCommandBuffer, tCubeFilterSpecularShader);
            gptGfx->dispatch(ptCommandBuffer, 1, &tDispach);
            gptGfx->end_compute_pass(ptCommandBuffer);
            gptGfx->end_command_recording(ptCommandBuffer);
            const plSubmitInfo tSubmitInfo = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo);
            gptGfx->return_command_buffer(ptCommandBuffer);

            ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "reflection GGX texture upload");
            gptGfx->begin_command_recording(ptCommandBuffer);
            gptGfx->begin_compute_pass(ptCommandBuffer, NULL);

            for(uint32_t j = uFaceStart; j < uFaceStart + uFaceCount; j++)
            {
                const plBufferImageCopy tBufferImageCopy = {
                    .uImageWidth = iCurrentWidth,
                    .uImageHeight = iCurrentWidth,
                    .uImageDepth = 1,
                    .uLayerCount     = 1,
                    .szBufferOffset  = 0,
                    .uBaseArrayLayer = j,
                    .uMipLevel       = i
                };
                gptGfx->copy_buffer_to_texture(ptCommandBuffer, ptScene->atFilterWorkingBuffers[j], ptProbe->tGGXEnvTexture, 1, &tBufferImageCopy);
            }
            gptGfx->end_compute_pass(ptCommandBuffer);
            gptGfx->end_command_recording(ptCommandBuffer);
            const plSubmitInfo tSubmitInfo0 = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo0);
            gptGfx->return_command_buffer(ptCommandBuffer);

        }
    }

    // sheen
    if(uSheenMips > 0 && (!bIncremental || uStep >= uSheenStart))
    {


        const plPassResources tInnerPassResources = {
            .atBuffers = {
                { .tHandle = ptScene->atFilterWorkingBuffers[0], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[1], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[2], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[3], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[4], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = ptScene->atFilterWorkingBuffers[5], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
            }
        };

        plTexture* ptEnvTexture = gptGfx->get_texture(ptDevice, ptProbe->tSheenEnvTexture);
        for(int i = ptEnvTexture->tDesc.uMips - 1; i != -1; i--)
        {
            if(bIncremental && i != (int)ptEnvTexture->tDesc.uMips - 1 - (int)((uStep - uSheenStart) / 6))
                continue;
            int iCurrentWidth = iResolution >> i;

            if(iCurrentWidth < 16)
                continue;

            const plDispatch tDispach = {
                .uGroupCountX     = (uint32_t)iCurrentWidth / 16,
                .uGroupCountY     = (uint32_t)iCurrentWidth / 16,
                .uGroupCountZ     = (uFaceCount + 1) / 2,
                .uThreadPerGroupX = 16,
                .uThreadPerGroupY = 16,
                .uThreadPerGroupZ = 2
            };

            plCommandBuffer* ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "reflection sheen filtering");
            gptGfx->begin_command_recording(ptCommandBuffer);

            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynFilterSpec));
            plGpuDynFilterSpec* ptDynamicData = (plGpuDynFilterSpec*)tDynamicBinding.pcData;
            ptDynamicData->iResolution = iResolution;
            ptDynamicData->fRoughness = (float)i / (float)(ptEnvTexture->tDesc.uMips - 1);
            ptDynamicData->iSampleCount = i == 0 ? 1 : (int)uSampleCount;
            ptDynamicData->iWidth = iCurrentWidth;
            ptDynamicData->fLodBias = 0.0f;
            ptDynamicData->iCurrentMipLevel = i;
            ptDynamicData->iFaceOffset = (int)uFaceStart;
            ptDynamicData->iFaceCount = (int)uFaceCount;

            gptGfx->begin_compute_pass(ptCommandBuffer, &tInnerPassResources);
            gptGfx->bind_compute_bind_groups(ptCommandBuffer, tCubeFilterSheenShader, 0, 2, atFullBindGroupHandles, 1, &tDynamicBinding);
            gptGfx->bind_compute_shader(ptCommandBuffer, tCubeFilterSheenShader);
            gptGfx->dispatch(ptCommandBuffer, 1, &tDispach);
            gptGfx->end_compute_pass(ptCommandBuffer);
            gptGfx->end_command_recording(ptCommandBuffer);
            const plSubmitInfo tSubmitInfo = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo);
            gptGfx->return_command_buffer(ptCommandBuffer);

            ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "reflection sheen texture upload");
            gptGfx->begin_command_recording(ptCommandBuffer);
            gptGfx->begin_compute_pass(ptCommandBuffer, NULL);

            for(uint32_t j = uFaceStart; j < uFaceStart + uFaceCount; j++)
            {
                const plBufferImageCopy tBufferImageCopy = {
                    .uImageWidth = iCurrentWidth,
                    .uImageHeight = iCurrentWidth,
                    .uImageDepth = 1,
                    .uLayerCount     = 1,
                    .szBufferOffset  = 0,
                    .uBaseArrayLayer = j,
                    .uMipLevel       = i
                };
                gptGfx->copy_buffer_to_texture(ptCommandBuffer, ptScene->atFilterWorkingBuffers[j], ptProbe->tSheenEnvTexture, 1, &tBufferImageCopy);
            }
            gptGfx->end_compute_pass(ptCommandBuffer);
            gptGfx->end_command_recording(ptCommandBuffer);
            const plSubmitInfo tSubmitInfo0 = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo0);
            gptGfx->return_command_buffer(ptCommandBuffer);
        }
    }

    if(!bIncremental || ++ptSample->uFilterStep >= uSheenStart + 6 * uSheenMips)
    {
        ptSample->bFiltering = false;
        ptSample->bInitialized = true;
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] drawable classification & render bins
//-----------------------------------------------------------------------------

static plRenderBucket
pl__renderer_classify_drawable(const plDrawable* ptDrawable, const plMaterial* ptMaterial, bool bOutline, bool bProbe)
{
    // prepare_scene derives path flags from the material. Here we select one bucket,
    // preserving outline priority for views and the water fallback used by captures.
    const bool bDoubleSided = (ptMaterial->eFlags & PL_MATERIAL_FLAG_DOUBLE_SIDED) != 0;
    if(bOutline && !bProbe)
    {
        if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FOLIAGE)
            return PL_RENDER_BUCKET_FOLIAGE_OUTLINE;
        if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_TRANSMISSION)
            return PL_RENDER_BUCKET_OUTLINE_TRANSMISSION;
        return bDoubleSided ? PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED : PL_RENDER_BUCKET_OUTLINE;
    }

    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FOLIAGE)
        return PL_RENDER_BUCKET_FOLIAGE;
    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_DEFERRED)
        return bDoubleSided ? PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED : PL_RENDER_BUCKET_DEFERRED;
    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FORWARD)
    {
        // HAS_ALPHA includes MASK as well as BLEND; retain the existing routing.
        if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_HAS_ALPHA)
            return bDoubleSided ? PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED : PL_RENDER_BUCKET_FORWARD_TRANSPARENT;
        return bDoubleSided ? PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED : PL_RENDER_BUCKET_FORWARD;
    }

    // Captures have no screen-space transmission snapshot; water uses its tinted,
    // reflective forward fallback. Keep this before the generic transmission case.
    if(bProbe && ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER)
        return PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED;
    if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_TRANSMISSION)
        return PL_RENDER_BUCKET_TRANSMISSION;

    return PL_RENDER_BUCKET_COUNT; // no matching route; do not append to any list
}

static void
pl__renderer_reset_render_bins(plRenderBins* ptBins)
{
    pl_sb_reset(ptBins->sbuVisibleDrawables);
    for(uint32_t i = 0; i < PL_RENDER_BUCKET_COUNT; i++)
        pl_sb_reset(ptBins->asbuDrawables[i]);
}

//-----------------------------------------------------------------------------
// [SECTION] shared geometry & lighting passes
//-----------------------------------------------------------------------------

static void
pl__render_view_gbuffer_fill_pass(plScene* ptScene, plCommandBuffer* ptCommandBuffer, plGbufferFillPassInfo* ptInfo, const plRenderBins* ptBins)
{
    // for convenience
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;


    gptGfx->push_debug_group(ptCommandBuffer, "G-Buffer Fill", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});
    gptGfx->set_depth_bias(ptCommandBuffer, 0.0f, 0.0f, 0.0f);

    const uint32_t uVisibleDeferredDoubleSidedDrawCount = pl_sb_size(ptBins->asbuDrawables[ptInfo->tBucket]);
    gptGfx->reset_draw_stream(ptStream, uVisibleDeferredDoubleSidedDrawCount);

    for(uint32_t i = 0; i < uVisibleDeferredDoubleSidedDrawCount; i++)
    {
        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptBins->asbuDrawables[ptInfo->tBucket][i]];
        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynData));
        plGpuDynData* ptDynamicData = (plGpuDynData*)tDynamicBinding.pcData;
        ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
        ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
        ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
        ptDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;

        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
        {
            .tShader        = ptInfo->tShader,
            .auDynamicBuffers = {
                tDynamicBinding.uBufferHandle
            },
            .atVertexBuffers = {
                ptScene->tVertexBuffer,
            },
            .tIndexBuffer   = ptScene->tIndexBuffer,
            .uIndexOffset   = ptDrawable->uIndexOffset,
            .uTriangleCount = ptDrawable->uTriangleCount,
            .uVertexOffset  = 0,
            .atBindGroups = {
                ptScene->atSceneBindGroups[uFrameIdx],
                ptInfo->tBG2
            },
            .auDynamicBufferOffsets = {
                tDynamicBinding.uByteOffset
            },
            .uInstanceOffset = ptDrawable->uTransformIndex,
            .uInstanceCount  = ptDrawable->uInstanceCount
        });
    }

    gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
    gptGfx->pop_debug_group(ptCommandBuffer);
}

static void
pl__render_view_deferred_lighting_pass(plScene* ptScene, plCommandBuffer* ptCommandBuffer, plBindGroupHandle tViewBG, plDeferredLightingPassInfo* ptInfo)
{
    gptGfx->push_debug_group(ptCommandBuffer, "Deferred Lighting", (plVec4){0.33f, 0.02f, 0.20f, 1.0f});

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    gptGfx->push_debug_group(ptCommandBuffer, "Lights", (plVec4){0.33f, 0.02f, 0.20f, 1.0f});

    const uint32_t uPointLightCount = pl_sb_size(ptScene->sbtPointLightData);
    const uint32_t uSpotLightCount = pl_sb_size(ptScene->sbtSpotLightData);
    const uint32_t uDirectionLightCount = pl_sb_size(ptScene->sbtDirectionLightData);

    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS)
    {
        if(!ptInfo->bProbe)
        {
            if(uPointLightCount + uSpotLightCount > 0)
            {
                gptGfx->reset_draw_stream(ptStream, 1);
                plDynamicBinding tBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
                plGpuDynDeferredLighting* ptData = (plGpuDynDeferredLighting*)tBinding.pcData;
                *ptData = (plGpuDynDeferredLighting){
                    .uGlobalIndex       = ptInfo->uGlobalIndex,
                    .iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS
                };
                pl_add_to_draw_stream(ptStream, (plDrawStreamData){
                    .tShader = ptScene->tClusteredLightingShader,
                    .auDynamicBuffers = {tBinding.uBufferHandle},
                    .auDynamicBufferOffsets = {tBinding.uByteOffset},
                    .atBindGroups = {ptScene->atSceneBindGroups[uFrameIdx], tViewBG, ptInfo->tBG2},
                    .uTriangleCount = 1,
                    .uInstanceCount = 1
                });
                gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
            }
        }
        else
        {
            // Probe faces have no cluster lists; retain light-volume draws for captures.
            gptGfx->reset_draw_stream(ptStream, uPointLightCount + uSpotLightCount);
            for(uint32_t uLightIndex = 0; uLightIndex < uPointLightCount; uLightIndex++)
            {
                plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
                plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
                ptLightingDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;
                ptLightingDynamicData->iLightIndex = (int)uLightIndex;
                ptLightingDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
                if(ptInfo->bProbe)
                    ptLightingDynamicData->iObjectShaderFlags |= PL_OBJECT_SHADER_FLAG_PROBE;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader = ptScene->tPointLightingShader,
                    .auDynamicBuffers = {
                        tLightingDynamicData.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptScene->tUnitSphereDrawable.uIndexOffset,
                    .uTriangleCount = ptScene->tUnitSphereDrawable.uTriangleCount,
                    .uVertexOffset  = ptScene->tUnitSphereDrawable.uVertexOffset,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        tViewBG,
                        ptInfo->tBG2
                    },
                    .auDynamicBufferOffsets = {
                        tLightingDynamicData.uByteOffset
                    },
                    .uInstanceOffset = 0,
                    .uInstanceCount  = 1
                });
            }

            for(uint32_t uLightIndex = 0; uLightIndex < uSpotLightCount; uLightIndex++)
            {

                plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
                plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
                ptLightingDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;
                ptLightingDynamicData->iLightIndex = (int)uLightIndex;
                ptLightingDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
                if(ptInfo->bProbe)
                    ptLightingDynamicData->iObjectShaderFlags |= PL_OBJECT_SHADER_FLAG_PROBE;

                pl_add_to_draw_stream(ptStream, (plDrawStreamData)
                {
                    .tShader = ptScene->tSpotLightingShader,
                    .auDynamicBuffers = {
                        tLightingDynamicData.uBufferHandle
                    },
                    .atVertexBuffers = {
                        ptScene->tVertexBuffer,
                    },
                    .tIndexBuffer   = ptScene->tIndexBuffer,
                    .uIndexOffset   = ptScene->tUnitSphereDrawable.uIndexOffset,
                    .uTriangleCount = ptScene->tUnitSphereDrawable.uTriangleCount,
                    .uVertexOffset  = ptScene->tUnitSphereDrawable.uVertexOffset,
                    .atBindGroups = {
                        ptScene->atSceneBindGroups[uFrameIdx],
                        tViewBG,
                        ptInfo->tBG2
                    },
                    .auDynamicBufferOffsets = {
                        tLightingDynamicData.uByteOffset
                    },
                    .uInstanceOffset = 0,
                    .uInstanceCount  = 1
                });
            }
            gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
        }

        gptGfx->reset_draw_stream(ptStream, uDirectionLightCount);
        for(uint32_t uLightIndex = 0; uLightIndex < uDirectionLightCount; uLightIndex++)
        {

            plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
            plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
            ptLightingDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;
            ptLightingDynamicData->iLightIndex = (int)uLightIndex;
            ptLightingDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
            if(ptInfo->bProbe)
                ptLightingDynamicData->iObjectShaderFlags |= PL_OBJECT_SHADER_FLAG_PROBE;
            pl_add_to_draw_stream(ptStream, (plDrawStreamData)
            {
                .tShader = ptScene->tDirectionalLightingShader,
                .auDynamicBuffers = {
                    tLightingDynamicData.uBufferHandle
                },
                .uIndexOffset   = 0,
                .uTriangleCount = 1,
                .atBindGroups = {
                    ptScene->atSceneBindGroups[uFrameIdx],
                    tViewBG,
                    ptInfo->tBG2
                },
                .auDynamicBufferOffsets = {
                    tLightingDynamicData.uByteOffset
                },
                .uInstanceOffset = 0,
                .uInstanceCount  = 1
            });
        }
        gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);

        // sun
        gptGfx->reset_draw_stream(ptStream, 1);
        {

            plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
            plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
            ptLightingDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;
            ptLightingDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
            if(ptInfo->bProbe)
                ptLightingDynamicData->iObjectShaderFlags |= PL_OBJECT_SHADER_FLAG_PROBE;
            pl_add_to_draw_stream(ptStream, (plDrawStreamData)
            {
                .tShader = ptScene->tSunShader,
                .auDynamicBuffers = {
                    tLightingDynamicData.uBufferHandle
                },
                .uIndexOffset   = 0,
                .uTriangleCount = 1,
                .atBindGroups = {
                    ptScene->atSceneBindGroups[uFrameIdx],
                    tViewBG,
                    ptInfo->tBG2
                },
                .auDynamicBufferOffsets = {
                    tLightingDynamicData.uByteOffset
                },
                .uInstanceOffset = 0,
                .uInstanceCount  = 1
            });
        }
        gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
    }
    
    gptGfx->pop_debug_group(ptCommandBuffer);

    const uint32_t uProbeCount = pl_sb_size(ptScene->sbtProbeData);

    if(uProbeCount > 0 && !ptInfo->bProbe && ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED)
    {
        gptGfx->push_debug_group(ptCommandBuffer, "Probes", (plVec4){0.33f, 0.02f, 0.20f, 1.0f});
        gptGfx->reset_draw_stream(ptStream, 1);
        plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
        plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
        ptLightingDynamicData->uGlobalIndex = 0;
        ptLightingDynamicData->iLightIndex = -1;

        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
        {
            .tShader = ptScene->tProbeLightingShader,
            .auDynamicBuffers = {
                tLightingDynamicData.uBufferHandle
            },
            .uIndexOffset   = 0,
            .uTriangleCount = 1,
            .atBindGroups = {
                ptScene->atSceneBindGroups[uFrameIdx],
                tViewBG,
                ptInfo->tBG2
            },
            .auDynamicBufferOffsets = {
                tLightingDynamicData.uByteOffset
            },
            .uInstanceOffset = 0,
            .uInstanceCount  = 1
        });
        gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
        gptGfx->pop_debug_group(ptCommandBuffer);
    }
    gptGfx->pop_debug_group(ptCommandBuffer);
}

static void
pl__render_view_deferred_lighting_debug_pass(plView* ptView, plCommandBuffer* ptCommandBuffer, plBindGroupHandle tViewBG)
{
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    plScene*       ptScene   = ptView->ptParentScene;

    const plVec2 tDimensions = ptView->tTargetSize;

    plDrawArea tArea = {
        .ptDrawStream = ptStream,
        .atScissors = 
        {
            {
                .uWidth  = (uint32_t)tDimensions.x,
                .uHeight = (uint32_t)tDimensions.y,
            }
        },
        .atViewports =
        {
            {
                .fWidth  = tDimensions.x,
                .fHeight = tDimensions.y,
                .fMaxDepth = 1.0f
            }
        }
    };

    gptGfx->reset_draw_stream(ptStream, 1);
    plDynamicBinding tLightingDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynDeferredLighting));
    plGpuDynDeferredLighting* ptLightingDynamicData = (plGpuDynDeferredLighting*)tLightingDynamicData.pcData;
    ptLightingDynamicData->uGlobalIndex = 0;
    ptLightingDynamicData->iLightIndex = -1;

    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
    {
        .tShader = ptScene->tDirectionalLightingShader,
        .auDynamicBuffers = {
            tLightingDynamicData.uBufferHandle
        },
        .uIndexOffset   = 0,
        .uTriangleCount = 1,
        .atBindGroups = {
            ptScene->atSceneBindGroups[uFrameIdx],
            tViewBG,
            ptView->tLightingBindGroup
        },
        .auDynamicBufferOffsets = {
            tLightingDynamicData.uByteOffset
        },
        .uInstanceOffset = 0,
        .uInstanceCount  = 1
    });
    gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
}

static void
pl__render_view_skybox_pass(plScene* ptScene, plCommandBuffer* ptCommandBuffer, plBindGroupHandle tViewBG, plMat4* ptTransform, plDrawArea* ptArea, uint32_t uFace)
{
    gptGfx->push_debug_group(ptCommandBuffer, "Skybox", (plVec4){0.33f, 0.02f, 0.80f, 1.0f});

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;

    plDynamicBinding tSkyboxDynamicData = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynSkybox));
    plGpuDynSkybox* ptSkyboxDynamicData = (plGpuDynSkybox*)tSkyboxDynamicData.pcData;
    ptSkyboxDynamicData->tModel = *ptTransform;
    ptSkyboxDynamicData->uGlobalIndex = uFace;

    plShaderVariantDesc tSkyboxVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo
    };

    plShaderHandle tSkyboxShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "skybox", &tSkyboxVariant);

    gptGfx->reset_draw_stream(ptStream, 1);
    pl_add_to_draw_stream(ptStream, (plDrawStreamData)
    {
        .tShader        = tSkyboxShader,
        .auDynamicBuffers = {
            tSkyboxDynamicData.uBufferHandle
        },
        .uIndexOffset   = 0,
        .uTriangleCount = 1,
        .atBindGroups = {
            ptScene->atSceneBindGroups[uFrameIdx],
            tViewBG,
            ptScene->tSkyboxBindGroup
        },
        .auDynamicBufferOffsets = {
            tSkyboxDynamicData.uByteOffset
        },
        .uInstanceOffset = 0,
        .uInstanceCount  = 1
    });
    gptGfx->draw_stream(ptCommandBuffer, 1, ptArea);

    gptGfx->pop_debug_group(ptCommandBuffer);
}

static void
pl__render_view_forward_pass(plScene* ptScene, plCommandBuffer* ptCommandBuffer, plBindGroupHandle tViewBG, plForwardPassInfo* ptInfo, const plRenderBins* ptBins)
{
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;

    const uint32_t uVisibleForwardDoubleSidedDrawCount = pl_sb_size(ptBins->asbuDrawables[ptInfo->tBucket]);
    gptGfx->reset_draw_stream(ptStream, uVisibleForwardDoubleSidedDrawCount);

    for(uint32_t i = 0; i < uVisibleForwardDoubleSidedDrawCount; i++)
    {
        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptBins->asbuDrawables[ptInfo->tBucket][i]];
        if(ptInfo->iAlphaFilter != 0)
        {
            plDrawableResources* ptResources = &ptScene->sbtDrawableResources[ptBins->asbuDrawables[ptInfo->tBucket][i]];
            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptResources->tEntity);
            plMesh* ptMesh = gptAsset->get_data(ptObject->tMesh);
            plAssetHandle tMaterial = ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[ptResources->uSubmeshIndex - ptObject->uFirstSubmesh] : ptMesh->atSubmeshes[ptResources->uSubmeshIndex].tMaterial;
            const plMaterial* ptMaterial = gptAsset->get_data(tMaterial);
            const bool bBlend = ptMaterial->eAlphaMode == PL_MATERIAL_ALPHA_MODE_BLEND;
            if((ptInfo->iAlphaFilter == 1 && bBlend) || (ptInfo->iAlphaFilter == 2 && !bBlend))
                continue;
        }
        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynForwardData));
        plGpuDynForwardData* ptDynamicData = (plGpuDynForwardData*)tDynamicBinding.pcData;
        ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
        ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
        ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
        ptDynamicData->uGlobalIndex = ptInfo->uGlobalIndex;
        ptDynamicData->iPointLightCount = pl_sb_size(ptScene->sbtPointLights);
        ptDynamicData->iSpotLightCount = pl_sb_size(ptScene->sbtSpotLights);
        ptDynamicData->iDirectionLightCount = pl_sb_size(ptScene->sbtDirectionLights);
        ptDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
        if(ptInfo->bProbe)
            ptDynamicData->iObjectShaderFlags |= PL_OBJECT_SHADER_FLAG_PROBE;

        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
        {
            .tShader        = ptInfo->tShader,
            .auDynamicBuffers = {
                tDynamicBinding.uBufferHandle
            },
            .atVertexBuffers = {
                ptScene->tVertexBuffer,
            },
            .tIndexBuffer   = ptScene->tIndexBuffer,
            .uIndexOffset   = ptDrawable->uIndexOffset,
            .uTriangleCount = ptDrawable->uTriangleCount,
            .uVertexOffset  = 0,
            .atBindGroups = {
                ptScene->atSceneBindGroups[uFrameIdx],
                tViewBG
            },
            .auDynamicBufferOffsets = {
                tDynamicBinding.uByteOffset
            },
            .uInstanceOffset = ptDrawable->uTransformIndex,
            .uInstanceCount  = ptDrawable->uInstanceCount
        });
    }
    gptGfx->draw_stream(ptCommandBuffer, 1, ptInfo->ptArea);
}

static void
pl__render_gbuffer_stage(plScene* ptScene, plCommandBuffer* ptCmd, const plGeometryTarget* ptTarget, const plRenderBins* ptBins)
{
    plShaderHandle tShader = ptScene->bWireframe ? ptScene->tGBufferFillWireframeShader : ptScene->tGBufferFillShader;
    if(ptTarget->bProbe && ptTarget->bVisibility)
        tShader = ptScene->tGBufferFillNoCullShader;

    plGbufferFillPassInfo tInfo = {
        .uGlobalIndex = ptTarget->uGlobalIndex,
        .tBG2         = ptTarget->tGBufferBG,
        .ptArea       = ptTarget->ptArea,
        .tBucket      = PL_RENDER_BUCKET_DEFERRED,
        .tShader      = tShader
    };
    pl__render_view_gbuffer_fill_pass(ptScene, ptCmd, &tInfo, ptBins);

    // Retain the double-sided bucket's wireframe behavior even for visibility captures.
    tInfo.tBucket = PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED;
    tInfo.tShader = ptScene->bWireframe ? ptScene->tGBufferFillNoCullWireframeShader : ptScene->tGBufferFillNoCullShader;
    pl__render_view_gbuffer_fill_pass(ptScene, ptCmd, &tInfo, ptBins);
}

static void
pl__render_forward_opaque_stage(plScene* ptScene, plCommandBuffer* ptCmd, const plGeometryTarget* ptTarget, const plRenderBins* ptBins)
{
    plShaderHandle tShader = ptScene->tForwardShader;
    plShaderHandle tDoubleSidedShader = ptScene->tForwardNoCullShader;
    if(ptTarget->bProbe)
    {
        // Captures use solid forward shaders even when the editor view is wireframe.
        if(ptTarget->bVisibility)
            tShader = ptScene->tForwardNoCullShader;
    }
    else if(ptScene->bWireframe)
    {
        tShader = ptScene->tForwardWireframeShader;
        tDoubleSidedShader = ptScene->tForwardNoCullWireframeShader;
    }

    plForwardPassInfo tInfo = {
        .tBucket      = PL_RENDER_BUCKET_FORWARD,
        .tShader      = tShader,
        .ptArea       = ptTarget->ptArea,
        .uGlobalIndex = ptTarget->uGlobalIndex,
        .bProbe       = ptTarget->bProbe
    };
    pl__render_view_forward_pass(ptScene, ptCmd, ptTarget->tViewBG, &tInfo, ptBins);

    tInfo.tBucket = PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED;
    tInfo.tShader = tDoubleSidedShader;
    pl__render_view_forward_pass(ptScene, ptCmd, ptTarget->tViewBG, &tInfo, ptBins);
}

static void
pl__render_forward_blended_stage(plScene* ptScene, plCommandBuffer* ptCmd, const plGeometryTarget* ptTarget, const plRenderBins* ptBins)
{
    plShaderHandle tShader = ptScene->tForwardTransparent;
    plShaderHandle tDoubleSidedShader = ptScene->tForwardNoCullTransparent;
    if(!ptTarget->bProbe && ptScene->bWireframe)
    {
        tShader = ptScene->tForwardWireframeTransparent;
        tDoubleSidedShader = ptScene->tForwardNoCullWireframeTransparent;
    }

    plForwardPassInfo tInfo = {
        .tBucket      = PL_RENDER_BUCKET_FORWARD_TRANSPARENT,
        .tShader      = tShader,
        .ptArea       = ptTarget->ptArea,
        .uGlobalIndex = ptTarget->uGlobalIndex,
        .bProbe       = ptTarget->bProbe
    };
    pl__render_view_forward_pass(ptScene, ptCmd, ptTarget->tViewBG, &tInfo, ptBins);

    tInfo.tBucket = PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED;
    tInfo.tShader = tDoubleSidedShader;
    pl__render_view_forward_pass(ptScene, ptCmd, ptTarget->tViewBG, &tInfo, ptBins);
}

static plCommandBuffer*
pl__render_view_full_screen_blit(plView* ptView)
{
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();

    plCommandBuffer* ptSceneCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "transmission snapshots and color mipmaps");
    gptGfx->begin_command_recording(ptSceneCmdBuffer);

    // Metal 4 does not implicitly order passes, even on the same queue.
    // Finish scene writes and previous snapshot readers before overwriting it.
    gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptSceneCmdBuffer, NULL);
    gptGfx->push_debug_group(ptSceneCmdBuffer, "Transmission snapshot copies", (plVec4){0.33f, 0.20f, 0.10f, 1.0f});

    plImageCopy tFrameCopy = {
        .uSourceExtentX = (uint32_t)ptView->tTargetSize.x,
        .uSourceExtentY = (uint32_t)ptView->tTargetSize.y,
        .uSourceExtentZ = 1,
        .uSourceLayerCount = 1,
        .uDestinationLayerCount = 1,
    };
    gptGfx->copy_texture(ptSceneCmdBuffer, ptView->tRawOutputTexture, ptView->tTransmissionTexture, 1, &tFrameCopy);
    gptGfx->copy_texture(ptSceneCmdBuffer, ptView->tDepthTexture, ptView->tTransmissionDepthTexture, 1, &tFrameCopy);
    gptGfx->pop_debug_group(ptSceneCmdBuffer);
    gptGfx->push_debug_group(ptSceneCmdBuffer, "Transmission snapshot mipmaps", (plVec4){0.33f, 0.20f, 0.10f, 1.0f});
    // Mipmap generation reads the level zero written by the color copy.
    gptGfx->intra_pass_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_ALL, NULL);
    gptGfx->generate_mipmaps(ptSceneCmdBuffer, ptView->tTransmissionTexture);
    // Publish both snapshots and all color mips before water samples them.
    gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptSceneCmdBuffer);
    gptGfx->end_compute_pass(ptSceneCmdBuffer);
    return ptSceneCmdBuffer;
}

static void
pl__render_view_transmission_pass(plView* ptView, plCommandBuffer* ptCommandBuffer, plBindGroupHandle tViewBG, const plRenderBins* ptBins)
{
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    plScene*       ptScene   = ptView->ptParentScene;

    const plVec2 tDimensions = ptView->tTargetSize;

    plDrawArea tArea = {
        .ptDrawStream = ptStream,
        .atScissors = 
        {
            {
                .uWidth  = (uint32_t)tDimensions.x,
                .uHeight = (uint32_t)tDimensions.y,
            }
        },
        .atViewports =
        {
            {
                .fWidth  = tDimensions.x,
                .fHeight = tDimensions.y,
                .fMaxDepth = 1.0f
            }
        }
    };


    gptGfx->push_debug_group(ptCommandBuffer, "Transmission Pass", (plVec4){0.33f, 0.20f, 0.10f, 1.0f});

    plShaderHandle tTransmissionShader = ptScene->bWireframe ? ptScene->tTransmissionWireframeShader : ptScene->tTransmissionShader;

    const uint32_t uVisibleTransmissionDrawCount = pl_sb_size(ptBins->asbuDrawables[PL_RENDER_BUCKET_TRANSMISSION]);
    gptGfx->reset_draw_stream(ptStream, uVisibleTransmissionDrawCount);
    for(uint32_t i = 0; i < uVisibleTransmissionDrawCount; i++)
    {
        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptBins->asbuDrawables[PL_RENDER_BUCKET_TRANSMISSION][i]];
        plShaderHandle tDrawShader = tTransmissionShader;
        if(ptScene->tShaderDebugMode == PL_SHADER_DEBUG_MODE_NONE)
        {
            plDrawableResources* ptResources = &ptScene->sbtDrawableResources[ptBins->asbuDrawables[PL_RENDER_BUCKET_TRANSMISSION][i]];
            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptResources->tEntity);
            plMesh* ptMesh = gptAsset->get_data(ptObject->tMesh);
            plAssetHandle tMaterial = ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[ptResources->uSubmeshIndex - ptObject->uFirstSubmesh] : ptMesh->atSubmeshes[ptResources->uSubmeshIndex].tMaterial;
            const plMaterial* ptMaterial = gptAsset->get_data(tMaterial);
            if(ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER)
            {
                PL_RENDERER_STAT("renderer / water drawables", 1);
                PL_RENDERER_STAT("renderer / water instances", ptDrawable->uInstanceCount);
                PL_RENDERER_STAT("renderer / water triangles", (double)ptDrawable->uTriangleCount * ptDrawable->uInstanceCount);
                const plMaterial tSanitized = gptMaterial->sanitize(*ptMaterial);
                int aiWaterConstants[] = {
                    tSanitized.eFlags | PL_MATERIAL_SHADER_FLAG_WATER,
                    tSanitized.tWater.iWaveMode,
                    (pl_sb_size(ptScene->sbtPointLights) > 0 ? 1 : 0) |
                    (pl_sb_size(ptScene->sbtSpotLights) > 0 ? 2 : 0) |
                    (pl_sb_size(ptScene->sbtDirectionLights) > 0 ? 4 : 0),
                    ptScene->tSceneData.tCloudLayer.x > 0.0f && ptScene->tSceneData.tCloudLayer.w > 0.0f,
                    tSanitized.eAlphaMode,
                    ptScene->tSceneData.iSceneFlags
                };
                // The shader library caches by constants and render state. Changes
                // to material features, lights, clouds or wireframe pick a new variant.
                plShaderVariantDesc tVariant = {
                    .ptGraphicsState = &gptGfx->get_shader(ptDevice, tTransmissionShader)->tDesc.tGraphicsState,
                    .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo,
                    .pFragmentConstants = aiWaterConstants
                };
                tDrawShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "water", &tVariant);
            }
        }
        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynForwardData));
        plGpuDynForwardData* ptDynamicData = (plGpuDynForwardData*)tDynamicBinding.pcData;
        ptDynamicData->iDataOffset = ptDrawable->uDataOffset;
        ptDynamicData->iVertexOffset = ptDrawable->uVertexOffset;
        ptDynamicData->iMaterialIndex = ptDrawable->uMaterialIndex;
        ptDynamicData->uGlobalIndex = 0;
        ptDynamicData->iPointLightCount = pl_sb_size(ptScene->sbtPointLights);
        ptDynamicData->iSpotLightCount = pl_sb_size(ptScene->sbtSpotLights);
        ptDynamicData->iDirectionLightCount = pl_sb_size(ptScene->sbtDirectionLights);

        ptDynamicData->iObjectShaderFlags = PL_OBJECT_SHADER_FLAG_SHADOWS;
        pl_add_to_draw_stream(ptStream, (plDrawStreamData)
        {
            .tShader        = tDrawShader,
            .auDynamicBuffers = {
                tDynamicBinding.uBufferHandle
            },
            .atVertexBuffers = {
                ptScene->tVertexBuffer,
            },
            .tIndexBuffer   = ptScene->tIndexBuffer,
            .uIndexOffset   = ptDrawable->uIndexOffset,
            .uTriangleCount = ptDrawable->uTriangleCount,
            .uVertexOffset  = 0,
            .atBindGroups = {
                ptScene->atSceneBindGroups[uFrameIdx],
                tViewBG
            },
            .auDynamicBufferOffsets = {
                tDynamicBinding.uByteOffset
            },
            .uInstanceOffset = ptDrawable->uTransformIndex,
            .uInstanceCount  = ptDrawable->uInstanceCount
        });
    }
    gptGfx->draw_stream(ptCommandBuffer, 1, &tArea);
    gptGfx->pop_debug_group(ptCommandBuffer);
}

//-----------------------------------------------------------------------------
// [SECTION] view debug geometry
//-----------------------------------------------------------------------------

static void
pl__render_view_probe_debug_pass(plView* ptView, plCommandBuffer* ptCommandBuffer, const plCamera* ptCamera)
{
    plScene* ptScene = ptView->ptParentScene;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    const plShaderVariantDesc tVariant = {.ptAttachmentInfo = &gptData->tTransparentAttachmentInfo};
    const plShaderHandle tShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "probe_debug", &tVariant);
    gptGfx->bind_shader(ptCommandBuffer, tShader);
    const plScissor tScissor = {
        .uWidth  = (uint32_t)ptView->tTargetSize.x,
        .uHeight = (uint32_t)ptView->tTargetSize.y
    };
    const plRenderViewport tViewport = {
        .fWidth    = ptView->tTargetSize.x,
        .fHeight   = ptView->tTargetSize.y,
        .fMaxDepth = 1.0f
    };
    gptGfx->set_scissor_region(ptCommandBuffer, &tScissor);
    gptGfx->set_viewport(ptCommandBuffer, &tViewport);

    for(uint32_t i = 1; i < pl_sb_size(ptScene->sbtProbeData); i++)
    {
        const plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
        if(!ptProbe->auProbeCount[0])
            continue;
        const uint32_t uCount = pl_sb_size(ptProbe->sbtSamples);
        const plVec3 tOrigin = pl__renderer_probe_position(ptScene, ptProbe, 0);
        for(uint32_t j = 0; j < uCount;)
        {
            // Batch both ready samples and amber position markers.
            const bool bLighting = ptScene->bShowProbeLighting && ptProbe->sbtSamples[j].bInitialized;
            const uint32_t uFirst = j;
            while(j < uCount && (ptScene->bShowProbeLighting && ptProbe->sbtSamples[j].bInitialized) == bLighting)
                j++;
            plDynamicBinding tBinding = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(plGpuDynProbeDebug));
            plGpuDynProbeDebug* ptData = (plGpuDynProbeDebug*)tBinding.pcData;
            *ptData = (plGpuDynProbeDebug){
                .tCameraViewProjection = ptCamera->tViewProjMat,
                .tOriginRadius         = {tOrigin.x, tOrigin.y, tOrigin.z, ptScene->fProbeDisplayRadius},
                .tSpacing              = {ptProbe->tSpacing.x, ptProbe->tSpacing.y, ptProbe->tSpacing.z, 0.0f},
                .iGridX                = (int)ptProbe->auProbeCount[0],
                .iGridY                = (int)ptProbe->auProbeCount[1],
                .iFirstSample          = (int)uFirst,
                .uDiffuseSHSampler     = bLighting ? ptProbe->uDiffuseSHSampler : UINT32_MAX
            };
            gptGfx->bind_graphics_bind_groups(ptCommandBuffer, tShader, 0, 1, &ptScene->atSceneBindGroups[uFrameIdx], 1, &tBinding);
            const plDraw tDraw = {
                .uVertexCount   = 16 * 8 * 6,
                .uInstanceCount = j - uFirst
            };
            gptGfx->draw(ptCommandBuffer, 1, &tDraw);
            *gptData->pdDrawCalls += 1.0;
        }
    }
}

static void
pl__render_view_grid_pass(plView* ptView, plCommandBuffer* ptCommandBuffer, const plCamera* ptCamera)
{
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    plScene* ptScene = ptView->ptParentScene;

    const plVec2 tDimensions = ptView->tTargetSize;
    plDrawArea tArea = {
        .ptDrawStream = ptStream,
        .atScissors = 
        {
            {
                .uWidth  = (uint32_t)tDimensions.x,
                .uHeight = (uint32_t)tDimensions.y,
            }
        },
        .atViewports =
        {
            {
                .fWidth  = tDimensions.x,
                .fHeight = tDimensions.y,
                .fMaxDepth = 1.0f
            }
        }
    };

    plShaderVariantDesc tGridVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo
    };

    plShaderHandle tGridShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "grid", &tGridVariant);
    gptGfx->bind_shader(ptCommandBuffer, tGridShader);

    plDynamicBinding tGridDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynGrid));
    plGpuDynGrid* ptGridDynamicData = (plGpuDynGrid*)tGridDynamicBinding.pcData;
    const float fGridFactor = pl_squaref(ptCamera->fFarZ) - pl_squaref(ptCamera->tPositionF.y);
    ptGridDynamicData->fGridSize = fGridFactor > 0.0f ? sqrtf(fGridFactor) : 100.0f;
    ptGridDynamicData->fGridCellSize = ptView->fGridCellSize;
    ptGridDynamicData->fGridMinPixelsBetweenCells = ptView->fGridMinPixelsBetweenCells;
    ptGridDynamicData->tGridColorThin = ptView->tGridColorThin;
    ptGridDynamicData->tGridColorThick = ptView->tGridColorThick;
    ptGridDynamicData->tViewDirection.xyz = ptCamera->tForwardVec;
    ptGridDynamicData->fCameraXPos = ptCamera->tPositionF.x;
    ptGridDynamicData->fCameraZPos = ptCamera->tPositionF.z;
    ptGridDynamicData->tCameraViewProjection = ptCamera->tViewProjMat;
    
    gptGfx->bind_graphics_bind_groups(ptCommandBuffer, tGridShader, 0, 0, NULL, 1, &tGridDynamicBinding);

    gptGfx->set_scissor_region(ptCommandBuffer, tArea.atScissors);
    gptGfx->set_viewport(ptCommandBuffer, tArea.atViewports);

    plDraw tGridDraw = {
        .uVertexCount   = 6,
        .uInstanceCount = 1,
    };
    *gptData->pdDrawCalls += 1.0;
    gptGfx->draw(ptCommandBuffer, 1, &tGridDraw);
}

static void
pl__render_view_debug_pass(plView* ptView, const plCamera* ptCamera, const plCamera* ptCullCamera)
{
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    const plVec2 tDimensions = ptView->tTargetSize;

    plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "view debug drawlists");
    gptGfx->begin_command_recording(ptPostCmdBuffer);

    plRenderInfo tRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tFinalTexture,
                .eLoadOp        = PL_LOAD_OP_LOAD,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_COLOR_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            }
        },
        .tDepthAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .fClearZ         = 0.0f
        },
        .tStencilAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .uClearStencil   = 0
        }
    };

    // Load the post-processed view color and retain scene depth for regular debug lists.

    const plPassResources tResources = {
        .atTextures = {
            {
                .tHandle = ptView->tFinalTexture,
                .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX,
                .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                .eUsage   = PL_TEXTURE_USAGE_COLOR_ATTACHMENT
            },
            {
                .tHandle = ptView->tDepthTexture,
                .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX,
                .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                .eUsage   = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT
            }
        }
    };

    gptGfx->begin_render_pass(ptPostCmdBuffer, &tRenderInfo, &tResources);
    gptGfx->set_depth_bias(ptPostCmdBuffer, 0.0f, 0.0f, 0.0f);

    plRenderAttachmentInfo tRenderAttachmentInfo = {
        .aeColorFormats = {
            PL_FORMAT_R16G16B16A16_FLOAT
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    gptDraw->submit_3d_drawlist(ptView->pt3DDrawList, ptPostCmdBuffer, tDimensions.x, tDimensions.y, &ptCamera->tViewProjMat, PL_DRAW_FLAG_REVERSE_Z_DEPTH | PL_DRAW_FLAG_DEPTH_TEST, 1, &tRenderAttachmentInfo);
    gptDraw->submit_3d_drawlist(ptView->pt3DSelectionDrawList, ptPostCmdBuffer, tDimensions.x, tDimensions.y, &ptCamera->tViewProjMat, PL_DRAW_FLAG_REVERSE_Z_DEPTH | PL_DRAW_FLAG_DEPTH_TEST, 1, &tRenderAttachmentInfo);
    for(uint32_t i = 0; i < pl_sb_size(ptView->sbptQueuedDrawlists); i++)
        gptDraw->submit_3d_drawlist(ptView->sbptQueuedDrawlists[i], ptPostCmdBuffer, tDimensions.x, tDimensions.y, &ptCamera->tViewProjMat, PL_DRAW_FLAG_REVERSE_Z_DEPTH | PL_DRAW_FLAG_DEPTH_TEST, 1, &tRenderAttachmentInfo);

    // Overlays draw last without testing or writing depth, so scene geometry and
    // regular debug lists cannot hide them. Their colors bypass post-processing.
    gptDraw->submit_3d_drawlist(ptView->pt3DGizmoDrawList, ptPostCmdBuffer, tDimensions.x, tDimensions.y, &ptCamera->tViewProjMat, 0, 1, &tRenderAttachmentInfo);
    for(uint32_t i = 0; i < pl_sb_size(ptView->sbptQueuedOverlayDrawlists); i++)
        gptDraw->submit_3d_drawlist(ptView->sbptQueuedOverlayDrawlists[i], ptPostCmdBuffer, tDimensions.x, tDimensions.y, &ptCamera->tViewProjMat, 0, 1, &tRenderAttachmentInfo);
    gptGfx->end_render_pass(ptPostCmdBuffer);
    gptGfx->end_command_recording(ptPostCmdBuffer);

    const plSubmitInfo tPostSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
    gptGfx->return_command_buffer(ptPostCmdBuffer);
}

//-----------------------------------------------------------------------------
// [SECTION] picking & outline passes
//-----------------------------------------------------------------------------

// Reject only boxes wholly outside a side plane of the picked pixel's frustum.
// Homogeneous planes avoid divisions at the eye plane and work with either projection.
static bool
pl__renderer_pick_bounds_visible(const plAABB* ptBounds, const plMat4* ptViewProjection, plVec4 tPixelNdc)
{
    const plVec4 tRowX = {ptViewProjection->col[0].x, ptViewProjection->col[1].x, ptViewProjection->col[2].x, ptViewProjection->col[3].x};
    const plVec4 tRowY = {ptViewProjection->col[0].y, ptViewProjection->col[1].y, ptViewProjection->col[2].y, ptViewProjection->col[3].y};
    const plVec4 tRowW = {ptViewProjection->col[0].w, ptViewProjection->col[1].w, ptViewProjection->col[2].w, ptViewProjection->col[3].w};
    plVec4 atPlanes[4];
    for(uint32_t i = 0; i < 4; i++)
    {
        atPlanes[0].d[i] = tRowX.d[i] - tPixelNdc.x * tRowW.d[i];
        atPlanes[1].d[i] = tPixelNdc.z * tRowW.d[i] - tRowX.d[i];
        atPlanes[2].d[i] = tRowY.d[i] - tPixelNdc.y * tRowW.d[i];
        atPlanes[3].d[i] = tPixelNdc.w * tRowW.d[i] - tRowY.d[i];
    }
    for(uint32_t i = 0; i < 4; i++)
    {
        const plVec4 tPlane = atPlanes[i];
        const plVec3 tSupport = {
            tPlane.x >= 0.0f ? ptBounds->tMax.x : ptBounds->tMin.x,
            tPlane.y >= 0.0f ? ptBounds->tMax.y : ptBounds->tMin.y,
            tPlane.z >= 0.0f ? ptBounds->tMax.z : ptBounds->tMin.z
        };
        if(pl_dot_vec3(tPlane.xyz, tSupport) + tPlane.w < -0.0001f)
            return false;
    }
    return true;
}

static void
pl__render_view_pick_pass(plView* ptView, plBindGroupHandle tViewBG, plCommandBuffer* ptSceneCmdBuffer, const plRenderBins* ptBins)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "Picking Submission");

    const plEcsTypeKey tTransformComponentType =gptTransform->get_ecs_type_key_transform();
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plDevice*      ptDevice  = gptData->ptDevice;
    plDrawStream*  ptStream  = &gptData->tDrawStream;
    plScene*       ptScene   = ptView->ptParentScene;

    const plVec2 tDimensions = ptView->tTargetSize;

    plVec2 tMousePos = gptIOI->get_mouse_pos();
    tMousePos = pl_sub_vec2(tMousePos, ptView->tPicking.tOffset);
    tMousePos = pl_div_vec2(tMousePos, ptView->tPicking.tWindowScale);

    // Only the fragment under the mouse can report a hit (see pl_picking.frag),
    // so rasterize just that pixel. Clamped so the scissor stays inside the
    // target; off-target mice then never match & report no hit, as before.
    const int iPickX = (int)pl_clampf(0.0f, floorf(tMousePos.x), pl_maxf(0.0f, tDimensions.x - 1.0f));
    const int iPickY = (int)pl_clampf(0.0f, floorf(tMousePos.y), pl_maxf(0.0f, tDimensions.y - 1.0f));

    plDrawArea tArea = {
        .ptDrawStream = ptStream,
        .atScissors = 
        {
            {
                .iOffsetX = iPickX,
                .iOffsetY = iPickY,
                .uWidth   = 1,
                .uHeight  = 1,
            }
        },
        .atViewports =
        {
            {
                .fWidth  = tDimensions.x,
                .fHeight = tDimensions.y,
                .fMaxDepth = 1.0f
            }
        }
    };

    plShaderVariantDesc tPickingVariant = {
        .ptAttachmentInfo = &gptData->tPickAttachmentInfo
    };

    plShaderHandle tPickShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "picking", &tPickingVariant);


    ptView->tPicking.abReadbackPending[uFrameIdx] = true;
    ptView->tPicking.abResultReady[uFrameIdx] = false;
    ptView->tPicking.bRequestPending = false;

    plRenderInfo tPickRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                // The result goes to the pick buffer; the color output is never read.
                // Albedo has the matching format & is dead once lighting & SSGI are
                // done (it is cleared by the next frame's g-buffer pass).
                .tTexture       = ptView->tAlbedoTexture,
                .eLoadOp        = PL_LOAD_OP_DONT_CARE,
                .eStoreOp       = PL_STORE_OP_DONT_CARE,
                .eUsage         = PL_TEXTURE_USAGE_COLOR_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            }
        },
        .tDepthAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .fClearZ         = 0.0f
        },
        .tStencilAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .uClearStencil   = 0
        }
    };

    gptGfx->begin_render_pass(ptSceneCmdBuffer, &tPickRenderInfo, NULL);
    gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
    gptGfx->bind_shader(ptSceneCmdBuffer, tPickShader);
    gptGfx->bind_vertex_buffer(ptSceneCmdBuffer, ptScene->tVertexBuffer);

    gptGfx->set_scissor_region(ptSceneCmdBuffer, tArea.atScissors);
    gptGfx->set_viewport(ptSceneCmdBuffer, tArea.atViewports);

    plBindGroupHandle atBindGroups[2] = {tViewBG, ptView->tPicking.atBindGroups[uFrameIdx]};
    gptGfx->bind_graphics_bind_groups(ptSceneCmdBuffer, tPickShader, 0, 2, atBindGroups, 0, NULL);

    // Expand by one pixel for conservative rasterization/rounding at box edges.
    const plVec4 tPixelNdc = {
        2.0f * ((float)iPickX - 1.0f) / tDimensions.x - 1.0f,
        2.0f * ((float)iPickY - 1.0f) / tDimensions.y - 1.0f,
        2.0f * ((float)iPickX + 2.0f) / tDimensions.x - 1.0f,
        2.0f * ((float)iPickY + 2.0f) / tDimensions.y - 1.0f
    };
    const uint32_t uVisibleDrawCount = pl_sb_size(ptBins->sbuVisibleDrawables);

    
    for(uint32_t i = 0; i < uVisibleDrawCount; i++)
    {
        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptBins->sbuVisibleDrawables[i]];
        plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[ptBins->sbuVisibleDrawables[i]];

        plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
        // A missed base object must not suppress its individually positioned instances.
        if(pl__renderer_pick_bounds_visible(&ptObject->tAABB, &ptView->tViewData.tCameraViewProjection[0], tPixelNdc))
        {
            uint32_t uId = ptDrawableResources->tEntity.uIndex;
            
            plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptObject->tTransform);
            
            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynPick));
            plGpuDynPick tDynPick = {
                .uID = uId,
                .tModel = ptTransform->tWorld,
                .tMousePos = {
                    .xy = tMousePos
                }
            };
            plGpuDynPick* ptDynamicData = (plGpuDynPick*)tDynamicBinding.pcData;
            memcpy(ptDynamicData, &tDynPick, sizeof(plGpuDynPick));
            
            gptGfx->bind_graphics_bind_groups(ptSceneCmdBuffer, tPickShader, 0, 0, NULL, 1, &tDynamicBinding);

            plDrawIndex tDraw = {
                .tIndexBuffer   = ptScene->tIndexBuffer,
                .uIndexCount    = ptDrawable->uTriangleCount * 3,
                .uIndexStart    = ptDrawable->uIndexOffset,
                .uInstanceCount = 1
            };
            gptGfx->draw_indexed(ptSceneCmdBuffer, 1, &tDraw);
            *gptData->pdDrawCalls += 1.0;
        }

        // instance draw
        for(uint32_t uInstanceIndex = 0; uInstanceIndex < pl_sb_size(ptDrawableResources->sbtEntities); uInstanceIndex++)
        {
            plObjectComponent* ptInstanceObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->sbtEntities[uInstanceIndex]);
            if(!pl__renderer_pick_bounds_visible(&ptInstanceObject->tAABB, &ptView->tViewData.tCameraViewProjection[0], tPixelNdc))
                continue;
            plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptInstanceObject->tTransform);
            
            plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynPick));
            plGpuDynPick* ptDynamicData = (plGpuDynPick*)tDynamicBinding.pcData;
            
            ptDynamicData->uID = ptDrawableResources->sbtEntities[uInstanceIndex].uIndex;
            ptDynamicData->tModel = ptTransform->tWorld;
            ptDynamicData->tMousePos.xy = tMousePos;
            
            gptGfx->bind_graphics_bind_groups(ptSceneCmdBuffer, tPickShader, 0, 0, NULL, 1, &tDynamicBinding);

            plDrawIndex tDraw = {
                .tIndexBuffer   = ptScene->tIndexBuffer,
                .uIndexCount    = ptDrawable->uTriangleCount * 3,
                .uIndexStart    = ptDrawable->uIndexOffset,
                .uInstance      = uInstanceIndex + 1,
                .uInstanceCount = 1
            };
            gptGfx->draw_indexed(ptSceneCmdBuffer, 1, &tDraw);
            *gptData->pdDrawCalls += 1.0;
        }

    }
    gptGfx->end_render_pass(ptSceneCmdBuffer);
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

static void
pl__render_view_uv_pass(plView* ptView)
{
    // for convenience
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice* ptDevice  = gptData->ptDevice;
    plScene* ptScene = ptView->ptParentScene;

    plCommandBuffer* ptUVCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "outline seed coordinates");
    gptGfx->begin_command_recording(ptUVCmdBuffer);

    plRenderInfo tUVRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tOutline.tMaskTexture0,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_COLOR_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            }
        },
        .tDepthAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .fClearZ         = 1.0f
        },
        .tStencilAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .uClearStencil   = 0
        }
    };

    gptGfx->begin_render_pass(ptUVCmdBuffer, &tUVRenderInfo, NULL);
    gptGfx->push_debug_group(ptUVCmdBuffer, "Outline Seed Coordinates", (plVec4){0.33f, 0.72f, 0.10f, 1.0f});

    // submit nonindexed draw using basic API

    plShaderVariantDesc tUVMapVariant = {
        .ptAttachmentInfo = &gptData->tUVAttachmentInfo
    };

    plShaderHandle tUVShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "uvmap", &tUVMapVariant);
    gptGfx->bind_shader(ptUVCmdBuffer, tUVShader);

    plTexture* ptTargetTexture = gptGfx->get_texture(ptDevice, ptView->tFinalTexture);

    plScissor tUVScissor = {
        .uWidth  = (uint32_t)ptTargetTexture->tDesc.tDimensions.x,
        .uHeight = (uint32_t)ptTargetTexture->tDesc.tDimensions.y
    };

    plRenderViewport tUVViewport = {
        .fWidth = ptTargetTexture->tDesc.tDimensions.x,
        .fHeight = ptTargetTexture->tDesc.tDimensions.y,
        .fMaxDepth = 1.0f
    };

    gptGfx->set_scissor_region(ptUVCmdBuffer, &tUVScissor);
    gptGfx->set_viewport(ptUVCmdBuffer, &tUVViewport);

    plDraw tDraw = {
        .uVertexCount   = 3,
        .uInstanceCount = 1,
    };
    *gptData->pdDrawCalls += 1.0;
    gptGfx->draw(ptUVCmdBuffer, 1, &tDraw);

    // end render pass
    gptGfx->pop_debug_group(ptUVCmdBuffer);
    gptGfx->end_render_pass(ptUVCmdBuffer);
    gptGfx->end_command_recording(ptUVCmdBuffer);

    const plSubmitInfo tUVSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptUVCmdBuffer, &tUVSubmitInfo);
    gptGfx->return_command_buffer(ptUVCmdBuffer);
}

static void
pl__render_view_jfa_pass(plView* ptView, const plRenderBins* ptBins)
{
    // for convenience
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice* ptDevice  = gptData->ptDevice;
    plScene* ptScene   = ptView->ptParentScene;
    const plVec2 tDimensions = ptView->tTargetSize;

    // find next power of 2
    uint32_t uJumpDistance = 1;
    uint32_t uHalfWidth = ptView->tOutline.uWidth / 2;
    if (uHalfWidth && !(uHalfWidth & (uHalfWidth - 1))) 
        uJumpDistance = uHalfWidth;
    while(uJumpDistance < uHalfWidth)
        uJumpDistance <<= 1;

    // calculate number of jumps necessary
    uint32_t uJumpSteps = 0;
    while(uJumpDistance)
    {
        uJumpSteps++;
        uJumpDistance >>= 1;
    }

    float fJumpDistance = (float)uHalfWidth;
    if(pl_sb_size(ptBins->asbuDrawables[PL_RENDER_BUCKET_OUTLINE]) + pl_sb_size(ptBins->asbuDrawables[PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED]) + pl_sb_size(ptBins->asbuDrawables[PL_RENDER_BUCKET_FOLIAGE_OUTLINE]) + pl_sb_size(ptBins->asbuDrawables[PL_RENDER_BUCKET_OUTLINE_TRANSMISSION]) == 0)
    {
        uJumpSteps = 1;
    }

    const plDispatch tDispach = {
        .uGroupCountX     = (uint32_t)ceilf(tDimensions.x / 8.0f),
        .uGroupCountY     = (uint32_t)ceilf(tDimensions.y / 8.0f),
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };

    plComputeShaderHandle tJFAShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "jumpfloodalgo", NULL);
    for(uint32_t i = 0; i < uJumpSteps; i++)
    {
        plCommandBuffer* ptJumpCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "JFA");
        gptGfx->begin_command_recording(ptJumpCmdBuffer);

        // begin main renderpass (directly to swapchain)
        const plPassResources tResources = {
            .atTextures = {
                {
                    .tHandle = ptView->tOutline.tMaskTexture0,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                    .eUsage = PL_TEXTURE_USAGE_STORAGE
                },
                {
                    .tHandle = ptView->tOutline.tMaskTexture1,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                    .eUsage = PL_TEXTURE_USAGE_STORAGE
                }
            }
        };
        gptGfx->begin_compute_pass(ptJumpCmdBuffer, &tResources);
        gptGfx->push_debug_group(ptJumpCmdBuffer, "JFA", (plVec4){0.73f, 0.02f, 0.80f, 1.0f});

        ptView->tOutline.uLastMaskIndex = (i % 2 == 0) ? 1 : 0;

        // submit nonindexed draw using basic API
        gptGfx->bind_compute_shader(ptJumpCmdBuffer, tJFAShader);

        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plVec4));
        plVec4* ptJumpDistance = (plVec4*)tDynamicBinding.pcData;
        ptJumpDistance->x = tDimensions.x;
        ptJumpDistance->y = tDimensions.y;
        ptJumpDistance->z = fJumpDistance;

        gptGfx->bind_compute_bind_groups(ptJumpCmdBuffer, tJFAShader, 0, 1, &ptView->tOutline.atJumpFloodBG[i % 2], 1, &tDynamicBinding);
        gptGfx->dispatch(ptJumpCmdBuffer, 1, &tDispach);

        // end render pass
        gptGfx->pop_debug_group(ptJumpCmdBuffer);
        gptGfx->end_compute_pass(ptJumpCmdBuffer);

        // end recording
        gptGfx->end_command_recording(ptJumpCmdBuffer);

        const plSubmitInfo tJumpSubmitInfo = {
            .uWaitSemaphoreCount     = 1,
            .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
            .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()},
        };
        gptGfx->submit_command_buffer(ptJumpCmdBuffer, &tJumpSubmitInfo);
        gptGfx->return_command_buffer(ptJumpCmdBuffer);

        fJumpDistance = fJumpDistance / 2.0f;
        if(fJumpDistance < 1.0f)
            fJumpDistance = 1.0f;
    }
}

static void
pl__render_view_outline_pass(plView* ptView)
{
    // Always copies the HDR image, even without an active outline.
    // This prepares tFinalTexture for the following post-processing chain.

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();

    plCommandBuffer* ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "HDR Copy and Outline");
    gptGfx->begin_command_recording(ptCommandBuffer);

    // for convenience
    plDevice*     ptDevice   = gptData->ptDevice;
    plScene*      ptScene    = ptView->ptParentScene;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    const plVec2 tDimensions = ptView->tTargetSize;

    plDrawArea tArea = {
        .atScissors = 
        {
            {
                .uWidth  = (uint32_t)tDimensions.x,
                .uHeight = (uint32_t)tDimensions.y,
            }
        },
        .atViewports =
        {
            {
                .fWidth  = tDimensions.x,
                .fHeight = tDimensions.y,
                .fMaxDepth = 1.0f
            }
        }
    };

    plRenderInfo tPostRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tFinalTexture,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_COLOR_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            }
        }
    };

    gptGfx->begin_render_pass(ptCommandBuffer, &tPostRenderInfo, NULL);
    gptGfx->push_debug_group(ptCommandBuffer, "HDR Copy and Outline", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

    plDraw tDraw = {
        .uInstanceCount = 1,
        .uVertexCount   = 3
    };

    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynPost));

    plGpuDynPost* ptDynamicData = (plGpuDynPost*)tDynamicBinding.pcData;
    const plVec4 tOutlineColor = (plVec4){(float)sin(gptIOI->get_io()->dTime * 3.0) * 0.25f + 0.75f, 0.0f, 0.0f, 1.0f};
    ptDynamicData->fTargetWidth = (float)ptView->tOutline.uWidth * tOutlineColor.r + 1.0f;
    ptDynamicData->tOutlineColor = tOutlineColor;
    plVec2 tUVScale = {0};
    pl_renderer_get_view_color_bind_group(ptView, &tUVScale);
    ptDynamicData->fXScale = tUVScale.x;
    ptDynamicData->fYScale = tUVScale.y;

    plShaderVariantDesc tTonemapVariant = {
        .ptAttachmentInfo = &gptData->tPostProcessAttachmentInfo
    };

    plShaderHandle tTonemapShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "jumpfloodalgo2", &tTonemapVariant);
    gptGfx->bind_shader(ptCommandBuffer, tTonemapShader);
    plBindGroupHandle atBindGroups[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->tOutline.atCompositeBG[ptView->tOutline.uLastMaskIndex]};
    gptGfx->bind_graphics_bind_groups(ptCommandBuffer, tTonemapShader, 0, 2, atBindGroups, 1, &tDynamicBinding);
    gptGfx->set_scissor_region(ptCommandBuffer, tArea.atScissors);
    gptGfx->set_viewport(ptCommandBuffer, tArea.atViewports);

    *gptData->pdDrawCalls += 1.0;
    gptGfx->draw(ptCommandBuffer, 1, &tDraw);

    gptGfx->pop_debug_group(ptCommandBuffer);
    gptGfx->end_render_pass(ptCommandBuffer);

    gptGfx->end_command_recording(ptCommandBuffer);

    const plSubmitInfo tOutlineSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCommandBuffer, &tOutlineSubmitInfo);
    gptGfx->return_command_buffer(ptCommandBuffer);

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] screen-space depth, AO & indirect lighting
//-----------------------------------------------------------------------------

// Extend the existing depth/normal buffer with opaque forward surfaces before screen-space effects.
static void
pl__render_view_forward_depth_normal_pass(plView* ptView, plCommandBuffer* ptCmd, plDrawArea* ptArea, const plRenderBins* ptBins)
{
    plScene* ptScene = ptView->ptParentScene;
    const plRenderBucket atBuckets[] = {
        PL_RENDER_BUCKET_FORWARD,
        PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED,
        PL_RENDER_BUCKET_OUTLINE,
        PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED,
        PL_RENDER_BUCKET_FOLIAGE,
        PL_RENDER_BUCKET_FOLIAGE_OUTLINE
    };
    gptGfx->push_debug_group(ptCmd, "Forward Depth/Normals", (plVec4){0.2f, 0.3f, 0.4f, 1.0f});
    for(uint32_t i = 0; i < 6; i++)
    {
        if(pl_sb_size(ptBins->asbuDrawables[atBuckets[i]]) == 0)
            continue;

        const int iFoliage = i >= 4;
        plGraphicsState tState = {
            .bDepthWriteEnabled = true,
            .eDepthMode         = PL_COMPARE_MODE_GREATER_OR_EQUAL,
            .eCullMode          = (i == 0 || i == 2) ? PL_CULL_MODE_CULL_BACK : PL_CULL_MODE_NONE,
            .bWireframe         = iFoliage ? false : ptScene->bWireframe
        };
        plShaderVariantDesc tVariant = {
            .ptAttachmentInfo   = &gptData->tDeferredLightingAttachmentInfo,
            .ptGraphicsState    = &tState,
            .pFragmentConstants = &iFoliage
        };
        plForwardPassInfo tInfo = {
            .tBucket = atBuckets[i],
            .tShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "ao_forward", &tVariant),
            .ptArea = ptArea
        };
        pl__render_view_forward_pass(ptScene, ptCmd, ptView->atViewBG[gptGfx->get_current_frame_index()], &tInfo, ptBins);
    }
    gptGfx->pop_debug_group(ptCmd);
}

static void
pl__renderer_release_ao_working_textures(plView* ptView)
{
    // Releases only working levels; tAO.tResult stays valid for lighting bindings.

    for(uint32_t i = 0; i < 3; i++)
    {
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tAO.atVisibility[i]))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAO.atVisibility[i]);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tAO.atDepth[i]))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAO.atDepth[i]);
        ptView->tAO.atVisibility[i] = (plTextureHandle){0};
        ptView->tAO.atDepth[i] = (plTextureHandle){0};
    }
    ptView->tAO.tSize = (plVec2){0};
}

static void
pl__renderer_ensure_ao_working_textures(plView* ptView, int iLevels)
{
    // Called only for enabled AO. Keep unused MSAO levels until resize or release.
    // The final lighting result is managed with the main view textures.
    if(ptView->tAO.tSize.x != ptView->tTargetSize.x || ptView->tAO.tSize.y != ptView->tTargetSize.y)
        pl__renderer_release_ao_working_textures(ptView);

    ptView->tAO.tSize = ptView->tTargetSize;
    for(int i = 0; i < iLevels; i++)
    {
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tAO.atVisibility[i]))
            continue;
        const uint32_t uScale = 1u << i;
        plTextureDesc tDesc = {
            .tDimensions = {
                (float)(((uint32_t)ptView->tTargetSize.x + uScale - 1) / uScale),
                (float)(((uint32_t)ptView->tTargetSize.y + uScale - 1) / uScale),
                1
            },
            .eFormat     = PL_FORMAT_R32_FLOAT,
            .uLayers     = 1,
            .uMips       = 1,
            .eType       = PL_TEXTURE_TYPE_2D,
            .eUsage      = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
            .pcDebugName = "AO depth"
        };
        gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tAO.atDepth[i]);

        tDesc.eFormat = PL_FORMAT_R32G32B32A32_FLOAT;
        tDesc.pcDebugName = "AO visibility";
        gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tAO.atVisibility[i]);
    }
}

static void
pl__render_view_ao_pass(plView* ptView, plCommandBuffer* ptCmd, const plRendererAOOptions* ptOptions, int iLevels)
{
    plScene* ptScene = ptView->ptParentScene;
    // Working textures are ready; transient bindings and barriers belong to recording.
    PL_RENDERER_STAT("renderer / AO views", 1);
    PL_RENDERER_STAT("renderer / AO dispatches", iLevels * 2 + 1);
    PL_RENDERER_STAT("renderer / AO output pixels", (double)ptView->tTargetSize.x * ptView->tTargetSize.y);

    gptGfx->push_debug_group(ptCmd, "Ambient Occlusion", (plVec4){0.2f, 0.3f, 0.4f, 1.0f});
    // Each level has a depth reduction and an AO evaluation; the last pass filters
    // and writes shared visibility before ambient lighting consumes it.
    for(int iPass = 0; iPass < iLevels * 2 + 1; iPass++)
    {
        const bool bApply = iPass == iLevels * 2;
        const bool bDepth = !bApply && iPass % 2 == 0;
        const int iLevel = bApply ? 0 : iPass / 2;
        const char* pcShader = bApply ? "ao_apply" : (bDepth ? "ao_depth" : "ao_evaluate");
        plTextureHandle tTarget = bApply ? ptView->tAO.tResult : (bDepth ? ptView->tAO.atDepth[iLevel] : ptView->tAO.atVisibility[iLevel]);
        plTextureHandle tSource = bApply ? ptView->tAO.atVisibility[0] : (bDepth ? (iLevel == 0 ? ptView->tDepthTexture : ptView->tAO.atDepth[iLevel - 1]) : ptView->tAO.atDepth[iLevel]);
        plBindGroupDesc tBGDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ao"),
            .pcDebugName = pcShader
        };
        plBindGroupHandle tBG = gptGfx->create_bind_group(gptData->ptDevice, &tBGDesc);
        plBindGroupUpdateData tBGData = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = tTarget},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = tSource},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = bApply ? ptView->tAO.atVisibility[iLevels == 3 ? 1 : 0] : ptView->tNormalTexture},
                {.uSlot = 3, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = bApply ? ptView->tAO.atVisibility[iLevels == 3 ? 2 : 0] : ptView->tNormalTexture}
            },
            .atSamplerBindings = {{.uSlot = 5, .tSampler = gptData->tSamplerLinearClamp}}
        };
        gptGfx->update_bind_group(gptData->ptDevice, tBG, &tBGData);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tBG);

        plPassResources tResources = {
            .atTextures = {
                {.tHandle = tTarget, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE}
            }
        };
        gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_compute_pass(ptCmd, &tResources);
        plDynamicBinding tDynamic = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(plGpuDynAOData));
        plGpuDynAOData* ptGPU = (plGpuDynAOData*)tDynamic.pcData;
        *ptGPU = (plGpuDynAOData){
            .tProjection    = ptView->tViewData.tCameraProjection[0],
            .tProjectionInv = ptView->tViewData.tCameraProjectionInv[0],
            .tView          = ptView->tViewData.tCameraView[0],
            .tViewportSize  = ptView->tTargetSize,
            .iLevel         = iLevel,
            .iMode          = ptOptions->tMode,
            .iLevels        = iLevels,
            .fRadius        = pl_clampf(0.001f, ptOptions->fRadius, 1000.0f),
            .fStrength      = pl_clampf(0.0f, ptOptions->fStrength, 8.0f),
            .fBias          = pl_clampf(0.0f, ptOptions->fBias, 0.5f)
        };
        plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, pcShader, NULL);
        gptGfx->bind_compute_shader(ptCmd, tShader);
        gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 1, &tBG, 1, &tDynamic);
        const uint32_t uScale = 1u << iLevel;
        plDispatch tDispatch = {
            .uGroupCountX     = (((uint32_t)ptView->tTargetSize.x + uScale - 1) / uScale + 7) / 8,
            .uGroupCountY     = (((uint32_t)ptView->tTargetSize.y + uScale - 1) / uScale + 7) / 8,
            .uGroupCountZ     = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptCmd, 1, &tDispatch);
        gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_TEXTURES);
        gptGfx->end_compute_pass(ptCmd);
    }
    gptGfx->pop_debug_group(ptCmd);
}

static bool
pl__renderer_ssgi_enabled(plView* ptView)
{
    plScene* ptScene = ptView->ptParentScene;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;
    return ptSettings->tSSGI.bEnabled && ptSettings->tSSGI.fStrength > 0.0f && ptSettings->tSSGI.fRadius > 0.0f && ptScene->tShaderDebugMode == PL_SHADER_DEBUG_MODE_NONE && ptView->tTargetSize.x > 0 && ptView->tTargetSize.y > 0;
}

static void
pl__renderer_release_ssgi_texture(plView* ptView)
{
    plDevice* ptDevice = gptData->ptDevice;
    if(gptGfx->is_texture_valid(ptDevice, ptView->tSSGITexture))
    {
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tSSGITexture);
        ptView->tSSGITexture = (plTextureHandle){0};
    }
}

static void
pl__renderer_ensure_ssgi_texture(plView* ptView)
{
    // Called only for enabled SSGI. Main-target recreation releases this texture;
    // active viewport changes within the existing HDR capacity reuse it.
    plDevice* ptDevice = gptData->ptDevice;
    if(!gptGfx->is_texture_valid(ptDevice, ptView->tSSGITexture))
    {
        plTextureDesc tDesc = {
            .tDimensions = gptGfx->get_texture(ptDevice, ptView->tRawOutputTexture)->tDesc.tDimensions,
            .eFormat     = PL_FORMAT_R16G16B16A16_FLOAT,
            .uLayers     = 1, .uMips = 1, .eType = PL_TEXTURE_TYPE_2D,
            .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
            .pcDebugName = "SSGI indirect"
        };
        gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tSSGITexture);
    }
}

// Trace into a separate texture, then filter and add to HDR before outlines.
static void
pl__render_view_ssgi_pass(plView* ptView, plCommandBuffer* ptCmd, const plRendererSSGIOptions* ptOptions)
{
    plDevice* ptDevice = gptData->ptDevice;
    plScene* ptScene = ptView->ptParentScene;
    // The caller has checked enablement and ensured the intermediate texture.
    PL_RENDERER_STAT("renderer / SSGI views", 1);
    PL_RENDERER_STAT("renderer / SSGI output pixels", (double)ptView->tTargetSize.x * ptView->tTargetSize.y);
    plDynamicBinding tDynamic = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynSSGI));
    plGpuDynSSGI* ptData = (plGpuDynSSGI*)tDynamic.pcData;
    *ptData = (plGpuDynSSGI){
        .tProjection = ptView->tViewData.tCameraProjection[0],
        .tProjectionInv = ptView->tViewData.tCameraProjectionInv[0],
        .tView = ptView->tViewData.tCameraView[0],
        .tParameters = {
            fminf(fmaxf(ptOptions->fRadius, 0.01f), 1000.0f),
            fminf(fmaxf(ptOptions->fThickness, 0.001f), 10.0f),
            fminf(ptOptions->fStrength, 10.0f), 0.0f
        },
        .uWidth     = (uint32_t)ptView->tTargetSize.x,
        .uHeight    = (uint32_t)ptView->tTargetSize.y,
        .uRayCount  = ptOptions->uRayCount ? pl_min(ptOptions->uRayCount, 32u) : 8,
        .uStepCount = ptOptions->uStepCount ? pl_min(ptOptions->uStepCount, 64u) : 16
    };
    for(uint32_t uPass = 0; uPass < 2; uPass++)
    {
        const char* pcShader = uPass == 0 ? "ssgi_trace" : "ssgi_apply";
        plTextureHandle atTextures[] = {
            uPass == 0 ? ptView->tSSGITexture : ptView->tRawOutputTexture,
            uPass == 0 ? ptView->tRawOutputTexture : ptView->tSSGITexture,
            ptView->tDepthTexture,
            ptView->tNormalTexture,
            ptView->tAlbedoTexture,
            ptView->tAOMetalRoughnessTexture
        };
        plBindGroupDesc tBGDesc = {
            .ptPool = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ssgi"),
            .pcDebugName = pcShader
        };
        plBindGroupHandle tBG = gptGfx->create_bind_group(ptDevice, &tBGDesc);
        plBindGroupUpdateData tUpdate = {
            .atSamplerBindings = {{.uSlot = 6, .tSampler = gptData->tSamplerLinearClamp}}
        };
        plPassResources tResources = {0};
        for(uint32_t i = 0; i < 6; i++)
        {
            tUpdate.atTextureBindings[i] = (plBindGroupUpdateTextureData){
                .tTexture = atTextures[i], .uSlot = i,
                .eType = i == 0 ? PL_TEXTURE_BINDING_TYPE_STORAGE : PL_TEXTURE_BINDING_TYPE_SAMPLED
            };
            tResources.atTextures[i] = (plPassTextureResource){
                .tHandle = atTextures[i], .eStages = PL_SHADER_STAGE_COMPUTE,
                .eAccess = i == 0 ? PL_PASS_RESOURCE_ACCESS_READ_WRITE : PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = i == 0 ? PL_TEXTURE_USAGE_STORAGE : PL_TEXTURE_USAGE_SAMPLED
            };
        }
        gptGfx->update_bind_group(ptDevice, tBG, &tUpdate);
        gptGfx->queue_bind_group_for_deletion(ptDevice, tBG);
        gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_compute_pass(ptCmd, &tResources);
        gptGfx->push_debug_group(ptCmd, pcShader, (plVec4){0.2f, 0.6f, 0.3f, 1.0f});
        plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, pcShader, NULL);
        gptGfx->bind_compute_shader(ptCmd, tShader);
        gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 1, &tBG, 1, &tDynamic);
        plDispatch tDispatch = {
            .uGroupCountX = (ptData->uWidth + 7) / 8, .uGroupCountY = (ptData->uHeight + 7) / 8,
            .uGroupCountZ = 1, .uThreadPerGroupX = 8, .uThreadPerGroupY = 8, .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptCmd, 1, &tDispatch);
        gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
        gptGfx->pop_debug_group(ptCmd);
        gptGfx->end_compute_pass(ptCmd);
    }
}

//-----------------------------------------------------------------------------
// [SECTION] bloom
//-----------------------------------------------------------------------------

static void
pl__renderer_release_bloom_textures(plView* ptView)
{
    // Resize/disable retain CPU array capacity; view destruction frees it afterward.
    for(uint32_t i = 0; i < pl_sb_size(ptView->tBloom.sbtDownChain); i++)
    {
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtDownChain[i]);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtUpChain[i]);
    }
    pl_sb_reset(ptView->tBloom.sbtDownChain);
    pl_sb_reset(ptView->tBloom.sbtUpChain);
    ptView->tBloom.uChainLength = 0;
}

static void
pl__renderer_ensure_bloom_textures(plView* ptView, const plRendererBloomOptions* ptOptions)
{
    // Called during view preparation. Shrinking the requested chain retains spare
    // levels; resize_view releases textures before dimensions are used here again.
    uint32_t uBloomTextureCount = pl_sb_size(ptView->tBloom.sbtDownChain);

    if(ptOptions->tFlags & PL_RENDERER_BLOOM_FLAGS_ACTIVE && uBloomTextureCount < ptOptions->uChainLength)
    {

        uint32_t uNewTexturesNeeded = ptOptions->uChainLength - uBloomTextureCount;

        plTextureDesc tBloomTextureDesc = {
            .tDimensions   = {ptView->tTargetSize.x, ptView->tTargetSize.y, 1},
            .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
            .uLayers       = 1,
            .uMips         = 1,
            .eType         = PL_TEXTURE_TYPE_2D,
            .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
            .pcDebugName   = "bloom"
        };

        tBloomTextureDesc.tDimensions.x *= powf(0.5f, (float)uBloomTextureCount);
        tBloomTextureDesc.tDimensions.y *= powf(0.5f, (float)uBloomTextureCount);

        for(uint32_t i = 0; i < uNewTexturesNeeded; i++)
        {

            // view too small for more mips; this view just uses a shorter
            // chain (don't modify the shared scene settings)
            if(tBloomTextureDesc.tDimensions.x < 1.0f || tBloomTextureDesc.tDimensions.y < 1.0f)
                break;

            plTextureHandle tBloomUpTexture = {0};
            plTextureHandle tBloomDownTexture = {0};

            gptStarter->create_texture(&tBloomTextureDesc, NULL, 0, &tBloomUpTexture);
            gptStarter->create_texture(&tBloomTextureDesc, NULL, 0, &tBloomDownTexture);

            pl_sb_push(ptView->tBloom.sbtDownChain, tBloomDownTexture);
            pl_sb_push(ptView->tBloom.sbtUpChain, tBloomUpTexture);

            tBloomTextureDesc.tDimensions.x *= 0.5f;
            tBloomTextureDesc.tDimensions.y *= 0.5f;
        }
    }
    ptView->tBloom.uChainLength = pl_min(ptOptions->uChainLength, pl_sb_size(ptView->tBloom.sbtDownChain));
}

static void
pl__render_view_bloom_pass(plView* ptView)
{
    PL_RENDERER_STAT("renderer / bloom views", 1);
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "bloom");

    // for convenience
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;
    plScene*       ptScene   = ptView->ptParentScene;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;

    const uint32_t uChainLength = ptView->tBloom.uChainLength;

    for(uint32_t i = 0; i < uChainLength - 1; i++)
    {

        const int iSourceMip = i;
        const int iTargetMip = i + 1;

        const plBindGroupDesc tTonemapBGDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"),
            .pcDebugName = "temp bind group c0"
        };
        plBindGroupHandle tTonemapBG = gptGfx->create_bind_group(gptData->ptDevice, &tTonemapBGDesc);

        const plBindGroupUpdateData tTonemapBGData = {
            .atTextureBindings = {
                { // target
                    .tTexture      = ptView->tBloom.sbtDownChain[iTargetMip],
                    .uSlot         = 0,
                    .eType         = PL_TEXTURE_BINDING_TYPE_STORAGE
                },
                { // source
                    .tTexture      = i == 0 ? ptView->tFinalTexture : ptView->tBloom.sbtDownChain[iSourceMip],
                    .uSlot         = 1,
                    .eType         = PL_TEXTURE_BINDING_TYPE_SAMPLED
                }
            },
            .atSamplerBindings = {
                { .uSlot = 2, .tSampler = gptData->tSamplerLinearClamp }
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, tTonemapBG, &tTonemapBGData);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tTonemapBG);

        plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "bloom_downsample");
        gptGfx->begin_command_recording(ptPostCmdBuffer);

        const plPassResources tResources = {
            .atTextures = {
                {
                    .tHandle = tTonemapBGData.atTextureBindings[0].tTexture,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                    .eUsage = PL_TEXTURE_USAGE_STORAGE
                }
            }
        };

        gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
        gptGfx->push_debug_group(ptPostCmdBuffer, "bloom_downsample", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});

        plDynamicBinding tTonemapDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynBloomData));
        plGpuDynBloomData* ptTonemapData = (plGpuDynBloomData*)tTonemapDynamicBinding.pcData;
        memset(ptTonemapData, 0, sizeof(plGpuDynBloomData));
        ptTonemapData->iMipLevel = i;
        ptTonemapData->tViewportSize = ptView->tTargetSize;
        ptTonemapData->tSourceUVScale = (plVec2){1.0f, 1.0f};
        if(i == 0)
        {
            // final texture is only reallocated when growing, so the view may
            // only cover its top-left portion
            const plVec3 tFinalDims = gptGfx->get_texture(ptDevice, ptView->tFinalTexture)->tDesc.tDimensions;
            ptTonemapData->tSourceUVScale.x = ptView->tTargetSize.x / tFinalDims.x;
            ptTonemapData->tSourceUVScale.y = ptView->tTargetSize.y / tFinalDims.y;
        }

        plComputeShaderHandle tTonemapShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "bloom_downsample", NULL);
        gptGfx->bind_compute_shader(ptPostCmdBuffer, tTonemapShader);
        gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, tTonemapShader, 0, 1, &tTonemapBG, 1, &tTonemapDynamicBinding);

        plDispatch tTonemapDispatch = {
            .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
            .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
            .uGroupCountZ     = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptPostCmdBuffer, 1, &tTonemapDispatch);

        gptGfx->pop_debug_group(ptPostCmdBuffer);
        gptGfx->end_compute_pass(ptPostCmdBuffer);

        gptGfx->end_command_recording(ptPostCmdBuffer);

        const plSubmitInfo tPostSubmitInfo = {
            .uWaitSemaphoreCount     = 1,
            .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
            .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
        };
        gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
        gptGfx->return_command_buffer(ptPostCmdBuffer);
    }

    for(uint32_t i = 0; i < uChainLength - 1; i++)
    {

        const int iTargetMip = uChainLength - 2 - i;
        const int iSourceMip = iTargetMip + 1;

        const plBindGroupDesc tTonemapBGDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_upsample"),
            .pcDebugName = "temp bind group c0"
        };
        plBindGroupHandle tTonemapBG = gptGfx->create_bind_group(gptData->ptDevice, &tTonemapBGDesc);

        const plBindGroupUpdateData tTonemapBGData = {
            .atTextureBindings = {
                { // target
                    .tTexture      = ptView->tBloom.sbtUpChain[iTargetMip],
                    .uSlot         = 0,
                    .eType         = PL_TEXTURE_BINDING_TYPE_STORAGE
                },
                { // target previous mip
                    .tTexture      = ptView->tBloom.sbtUpChain[iSourceMip],
                    .uSlot         = 1,
                    .eType         = PL_TEXTURE_BINDING_TYPE_SAMPLED
                },
                { // source
                    .tTexture      = ptView->tBloom.sbtDownChain[iSourceMip],
                    .uSlot         = 2,
                    .eType         = PL_TEXTURE_BINDING_TYPE_SAMPLED
                }
            },
            .atSamplerBindings = {
                { .uSlot = 3, .tSampler = gptData->tSamplerLinearClamp }
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, tTonemapBG, &tTonemapBGData);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tTonemapBG);

        plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "bloom_upsample");
        gptGfx->begin_command_recording(ptPostCmdBuffer);

        const plPassResources tResources = {
            .atTextures = {
                {
                    .tHandle = tTonemapBGData.atTextureBindings[0].tTexture,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                    .eUsage = PL_TEXTURE_USAGE_STORAGE
                }
            }
        };

        gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
        gptGfx->push_debug_group(ptPostCmdBuffer, "Bloom Upsample", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});

        plDynamicBinding tTonemapDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynBloomData));
        plGpuDynBloomData* ptTonemapData = (plGpuDynBloomData*)tTonemapDynamicBinding.pcData;
        ptTonemapData->bloomStrength = ptSettings->tBloom.fStrength;
        ptTonemapData->blurRadius = ptSettings->tBloom.fRadius;
        ptTonemapData->isLowestMip = i == 0 ? 1 : 0;
        ptTonemapData->iMipLevel = 0;
        ptTonemapData->tSourceUVScale = (plVec2){1.0f, 1.0f};
        ptTonemapData->tViewportSize = ptView->tTargetSize;

        plComputeShaderHandle tTonemapShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "bloom_upsample", NULL);
        gptGfx->bind_compute_shader(ptPostCmdBuffer, tTonemapShader);
        gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, tTonemapShader, 0, 1, &tTonemapBG, 1, &tTonemapDynamicBinding);

        plDispatch tTonemapDispatch = {
            .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
            .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
            .uGroupCountZ     = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptPostCmdBuffer, 1, &tTonemapDispatch);

        gptGfx->pop_debug_group(ptPostCmdBuffer);
        gptGfx->end_compute_pass(ptPostCmdBuffer);

        gptGfx->end_command_recording(ptPostCmdBuffer);

        const plSubmitInfo tPostSubmitInfo = {
            .uWaitSemaphoreCount     = 1,
            .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
            .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
        };
        gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
        gptGfx->return_command_buffer(ptPostCmdBuffer);
    }

    {
        const plBindGroupDesc tTonemapBGDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"),
            .pcDebugName = "temp bind group c0"
        };
        plBindGroupHandle tTonemapBG = gptGfx->create_bind_group(gptData->ptDevice, &tTonemapBGDesc);

        const plBindGroupUpdateData tTonemapBGData = {
            .atTextureBindings = {
                { // target
                    .tTexture      = ptView->tFinalTexture,
                    .uSlot         = 0,
                    .eType         = PL_TEXTURE_BINDING_TYPE_STORAGE
                },
                { // target previous mip
                    .tTexture      = ptView->tBloom.sbtUpChain[0],
                    .uSlot         = 1,
                    .eType         = PL_TEXTURE_BINDING_TYPE_SAMPLED
                }
            },
            .atSamplerBindings = {
                { .uSlot = 2, .tSampler = gptData->tSamplerLinearClamp }
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, tTonemapBG, &tTonemapBGData);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tTonemapBG);

        plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "bloom_apply");
        gptGfx->begin_command_recording(ptPostCmdBuffer);

        const plPassResources tResources = {
            .atTextures = {
                {
                    .tHandle = tTonemapBGData.atTextureBindings[0].tTexture,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                    .eUsage = PL_TEXTURE_USAGE_STORAGE
                }
            }
        };

        gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
        gptGfx->push_debug_group(ptPostCmdBuffer, "bloom_apply", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});

        plDynamicBinding tTonemapDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynBloomData));
        plGpuDynBloomData* ptTonemapData = (plGpuDynBloomData*)tTonemapDynamicBinding.pcData;
        ptTonemapData->bloomStrength = ptSettings->tBloom.fStrength;
        ptTonemapData->blurRadius = ptSettings->tBloom.fRadius;
        ptTonemapData->isLowestMip = 0;
        ptTonemapData->iMipLevel = 0;
        ptTonemapData->tSourceUVScale = (plVec2){1.0f, 1.0f};
        ptTonemapData->tViewportSize = ptView->tTargetSize;

        plComputeShaderHandle tTonemapShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "bloom_apply", NULL);
        gptGfx->bind_compute_shader(ptPostCmdBuffer, tTonemapShader);
        gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, tTonemapShader, 0, 1, &tTonemapBG, 1, &tTonemapDynamicBinding);

        plDispatch tTonemapDispatch = {
            .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
            .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
            .uGroupCountZ     = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptPostCmdBuffer, 1, &tTonemapDispatch);

        gptGfx->pop_debug_group(ptPostCmdBuffer);
        gptGfx->end_compute_pass(ptPostCmdBuffer);

        gptGfx->end_command_recording(ptPostCmdBuffer);

        const plSubmitInfo tPostSubmitInfo = {
            .uWaitSemaphoreCount     = 1,
            .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
            .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
        };
        gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
        gptGfx->return_command_buffer(ptPostCmdBuffer);
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] clouds
//-----------------------------------------------------------------------------

static void
pl__cloud_release_low_resolution(plView* ptView)
{
    pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tClouds.tLowResTexture);
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tClouds.tLowResTexture))
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tClouds.tLowResTexture);
    ptView->tClouds.tLowResTexture = (plTextureHandle){0};
    for(uint32_t i = 0; i < 2; i++)
    {
        pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tClouds.atHistory[i]);
        pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tClouds.atDistance[i]);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tClouds.atHistory[i]))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tClouds.atHistory[i]);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tClouds.atDistance[i]))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tClouds.atDistance[i]);
        ptView->tClouds.atHistory[i] = (plTextureHandle){0};
        ptView->tClouds.atDistance[i] = (plTextureHandle){0};
    }
    ptView->tClouds.bHistoryValid = false;
    ptView->tClouds.uHistoryIndex = 0;
}

static void
pl__cloud_release_shadows(plScene* ptScene)
{
    ptScene->tSceneData.tCloudShadowCenter.w = -1.0f;
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptScene->atCloudShadowBG[i]))
            gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptScene->atCloudShadowBG[i]);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptScene->atCloudShadowTexture[i]))
        {
            pl__renderer_return_bindless_texture_index(ptScene, ptScene->atCloudShadowTexture[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->atCloudShadowTexture[i]);
        }
        ptScene->atCloudShadowBG[i] = (plBindGroupHandle){0};
        ptScene->atCloudShadowTexture[i] = (plTextureHandle){0};
        ptScene->auCloudShadowIndex[i] = UINT32_MAX;
    }
}

static void
pl__cloud_ensure_shadows(plScene* ptScene)
{
    const plTextureDesc tDesc = {
        .tDimensions = {256, 256 * 32, 1}, .eFormat = PL_FORMAT_R32_FLOAT,
        .uLayers = 1, .uMips = 1, .eType = PL_TEXTURE_TYPE_2D,
        .eUsage = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName = "cloud deep shadow atlas"
    };
    const plBindGroupDesc tBGDesc = {
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_texture_lut"),
        .ptPool = gptData->ptBindGroupPool, .pcDebugName = "cloud deep shadow output"
    };
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptScene->atCloudShadowTexture[i]))
            continue;
        gptStarter->create_texture(&tDesc, NULL, 0, &ptScene->atCloudShadowTexture[i]);
        ptScene->atCloudShadowBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tBGDesc);
        const plBindGroupUpdateData tBindings = {
            .atTextureBindings = {{.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptScene->atCloudShadowTexture[i]}}
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atCloudShadowBG[i], &tBindings);
        ptScene->auCloudShadowIndex[i] = pl__renderer_get_bindless_texture_index(ptScene, ptScene->atCloudShadowTexture[i]);
    }
}

static void
pl__cloud_ensure_low_resolution(plView* ptView)
{
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tClouds.tLowResTexture))
        return;
    plTextureDesc tDesc = gptGfx->get_texture(gptData->ptDevice, ptView->tFinalTexture)->tDesc;
    tDesc.tDimensions.x = ceilf(tDesc.tDimensions.x / 2.0f);
    tDesc.tDimensions.y = ceilf(tDesc.tDimensions.y / 2.0f);
    tDesc.eUsage = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED;
    tDesc.pcDebugName = "half resolution cloud radiance and transmittance";
    gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tClouds.tLowResTexture);
    for(uint32_t i = 0; i < 2; i++)
    {
        tDesc.pcDebugName = "cloud temporal radiance and transmittance";
        gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tClouds.atHistory[i]);
    }
    tDesc.eFormat = PL_FORMAT_R32G32_FLOAT;
    tDesc.pcDebugName = "cloud representative distance and source depth";
    for(uint32_t i = 0; i < 2; i++)
        gptStarter->create_texture(&tDesc, NULL, 0, &ptView->tClouds.atDistance[i]);
}

static void
pl__cloud_render_half_resolution(plView* ptView, plCommandBuffer* ptCmd)
{
    // Resources are ready; history acceptance and advancement follow this recording.
    plScene* ptScene = ptView->ptParentScene;
    const uint32_t uFrame = gptGfx->get_current_frame_index();
    const uint32_t uCurrent = ptView->tClouds.uHistoryIndex;
    const uint32_t uPrevious = 1 - uCurrent;
    const plRenderEnvironment* ptEnvironment = &ptScene->tPrepared.tEnvironment;
    const float fDelta = ptScene->tSceneData.g_time - ptView->tClouds.fHistoryTime;
    const bool bTemporal = ptEnvironment->fCloudTemporalBlend > 0.0f && fabsf(ptView->tViewData.tCameraProjection[0].d[15]) < 0.5f;
    const plVec3 tCamera = ptView->tViewData.tCameraPos.xyz;
    const plVec3 tForward = pl_mul_mat4_vec4(&ptView->tViewData.tCameraViewInv[0], (plVec4){0, 0, 1, 0}).xyz;
    const bool bHistory = bTemporal && ptView->tClouds.bHistoryValid && ptView->tClouds.ulHistoryFrame + 1 == gptIO->ulFrameCount && fDelta >= 0.0f && fDelta < 0.25f &&
        ptView->tClouds.tHistorySize.x == ptView->tTargetSize.x && ptView->tClouds.tHistorySize.y == ptView->tTargetSize.y &&
        memcmp(&ptView->tClouds.tHistoryEnvironment, ptEnvironment, sizeof(*ptEnvironment)) == 0 &&
        memcmp(&ptView->tClouds.tHistoryProjection, &ptView->tViewData.tCameraProjection[0], sizeof(plMat4)) == 0 &&
        pl_length_vec3(pl_sub_vec3(tCamera, ptView->tClouds.tHistoryCamera)) * ptScene->tSceneData.fAtmosphereConversion < 0.5f &&
        pl_dot_vec3(tForward, ptView->tClouds.tHistoryForward) > 0.9f;

    const float fHistoryWeight = bHistory ? pl_clampf(0.0f, ptEnvironment->fCloudTemporalBlend, 0.95f) : 0.0f;
    PL_RENDERER_STAT("renderer / cloud temporal resolves", bTemporal ? 1 : 0);
    PL_RENDERER_STAT("renderer / cloud history accepted views", bHistory ? 1 : 0);
    PL_RENDERER_STAT("renderer / cloud history rejected views", bTemporal && !bHistory ? 1 : 0);
    const plTextureHandle tResolvedCloud = bTemporal ? ptView->tClouds.atHistory[uCurrent] : ptView->tClouds.tLowResTexture;
    gptGfx->push_debug_group(ptCmd, "Half resolution clouds, temporal resolve and upsample", (plVec4){0.3f, 0.5f, 0.8f, 1});
    for(uint32_t uPass = 0; uPass < 3; uPass++)
    {
        if(uPass == 1 && !bTemporal)
            continue;
        plTextureHandle tOutput = uPass == 0 ? ptView->tClouds.tLowResTexture : uPass == 1 ? ptView->tClouds.atHistory[uCurrent] : ptView->tRawOutputTexture;
        plComputeShaderHandle tShader = uPass == 0 ? ptScene->tCloudLowResShader : uPass == 1 ? ptScene->tCloudTemporalShader : ptScene->tCloudCompositeShader;
        const plBindGroupDesc tDesc = {
            .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, uPass == 0 ? "cloud_lowres" : uPass == 1 ? "cloud_temporal" : "aerial_luts"),
            .ptPool = gptData->aptTempGroupPools[uFrame], .pcDebugName = "cloud composite"
        };
        plBindGroupHandle tGroup = gptGfx->create_bind_group(gptData->ptDevice, &tDesc);
        plBindGroupUpdateData tBindings = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = tOutput},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tDepthTexture}
            }
        };
        if(uPass == 0)
            tBindings.atTextureBindings[2] = (plBindGroupUpdateTextureData){.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptView->tClouds.atDistance[uCurrent]};

        else if(uPass == 1)
        {
            tBindings.atTextureBindings[1] = (plBindGroupUpdateTextureData){.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tClouds.tLowResTexture};
            tBindings.atTextureBindings[2] = (plBindGroupUpdateTextureData){.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tClouds.atDistance[uCurrent]};
            tBindings.atTextureBindings[3] = (plBindGroupUpdateTextureData){.uSlot = 3, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tClouds.atHistory[uPrevious]};
            tBindings.atTextureBindings[4] = (plBindGroupUpdateTextureData){.uSlot = 4, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tClouds.atDistance[uPrevious]};
        }
        else
            tBindings.atTextureBindings[2] = (plBindGroupUpdateTextureData){.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = tResolvedCloud};

        gptGfx->update_bind_group(gptData->ptDevice, tGroup, &tBindings);
        plPassResources tResources = {
            .atTextures = {
                {.tHandle = tOutput, .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = uPass < 2 ? PL_PASS_RESOURCE_ACCESS_WRITE : PL_PASS_RESOURCE_ACCESS_READ_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE},
                {.tHandle = ptView->tDepthTexture, .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED},
                {.tHandle = uPass == 0 ? ptScene->atCloudShadowTexture[uFrame] : tResolvedCloud, .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}
            }
        };
        if(uPass == 0)
            tResources.atTextures[3] = (plPassTextureResource){.tHandle = ptView->tClouds.atDistance[uCurrent], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE};
        else if(uPass == 1)
        {
            // All passes use the graphics queue. Barriers also order history reads
            // against the preceding frame's writes, including frames in flight.
            for(uint32_t i = 1; i < 5; i++)
                tResources.atTextures[i] = (plPassTextureResource){.tHandle = tBindings.atTextureBindings[i].tTexture, .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED};
        }
        else
        {
            // Transition the source-depth metadata for the later water lookup,
            // including when temporal resolve is disabled.
            tResources.atTextures[3] = (plPassTextureResource){.tHandle = ptView->tClouds.atDistance[uCurrent], .eStages = PL_PIPELINE_STAGE_FRAGMENT, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED};
        }
        gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_compute_pass(ptCmd, &tResources);
        plDynamicBinding tDynamic = pl__allocate_dynamic_data(gptData->ptDevice, uPass == 1 ? sizeof(plCloudTemporalData) : 16);
        if(uPass == 1)
        {
            *(plCloudTemporalData*)tDynamic.pcData = (plCloudTemporalData){
                .tPreviousViewProjection = ptView->tClouds.tHistoryViewProjection,
                .tPreviousCamera = {.xyz = ptView->tClouds.tHistoryCamera},
                .tParams = {fHistoryWeight, fDelta, 0, 0}
            };
        }
        else
        {
            memset(tDynamic.pcData, 0, 16);
            ((float*)tDynamic.pcData)[1] = fHistoryWeight > 0.0f ? fmodf((float)(gptIO->ulFrameCount % 1024) * 0.618033989f, 1.0f) : -1.0f;
        }
        plBindGroupHandle atGroups[] = {ptScene->atSceneBindGroups[uFrame], ptView->atViewBG[uFrame], tGroup};
        gptGfx->bind_compute_shader(ptCmd, tShader);
        gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 3, atGroups, 1, &tDynamic);
        uint32_t uDivisor = uPass < 2 ? 2 : 1;
        uint32_t uWidth = ((uint32_t)ptView->tTargetSize.x + uDivisor - 1) / uDivisor;
        uint32_t uHeight = ((uint32_t)ptView->tTargetSize.y + uDivisor - 1) / uDivisor;
        if(uPass == 0)
        {
            PL_RENDERER_STAT("renderer / cloud integration pixels", (double)uWidth * uHeight);
        }
        const plDispatch tDispatch = {.uGroupCountX = (uWidth + 7) / 8, .uGroupCountY = (uHeight + 7) / 8, .uGroupCountZ = 1, .uThreadPerGroupX = 8, .uThreadPerGroupY = 8, .uThreadPerGroupZ = 1};
        gptGfx->dispatch(ptCmd, 1, &tDispatch);
        gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
        gptGfx->end_compute_pass(ptCmd);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tGroup);
    }
    ptView->tClouds.uHistoryIndex = uPrevious;
    ptView->tClouds.bHistoryValid = bTemporal;
    ptView->tClouds.ulHistoryFrame = gptIO->ulFrameCount;
    ptView->tClouds.fHistoryTime = ptScene->tSceneData.g_time;
    ptView->tClouds.tHistorySize = ptView->tTargetSize;
    ptView->tClouds.tHistoryViewProjection = ptView->tViewData.tCameraViewProjection[0];
    ptView->tClouds.tHistoryProjection = ptView->tViewData.tCameraProjection[0];
    ptView->tClouds.tHistoryCamera = tCamera;
    ptView->tClouds.tHistoryForward = tForward;
    
    // Copy padding too: the next frame's byte comparison must not depend on
    // whether a C struct assignment happened to preserve those bytes.
    memcpy(&ptView->tClouds.tHistoryEnvironment, ptEnvironment, sizeof(*ptEnvironment));
    gptGfx->pop_debug_group(ptCmd);
}

static void
pl__cloud_shadow_prepare(plScene* ptScene, const plCamera* ptCamera)
{
    plGpuSceneData* ptData = &ptScene->tSceneData;
    ptData->tCloudShadowCenter.w = -1.0f;
    const plRenderEnvironment* ptEnvironment = &ptScene->tPrepared.tEnvironment;
    const bool bClouds = ptData->tCloudLayer.x > 0.0f && ptData->tCloudLayer.w > 0.0f;
    // Include views that are not rendered this frame when retiring unused targets.
    if(!bClouds || ptEnvironment->uCloudResolutionDivisor < 2)
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbptViews); i++)
            pl__cloud_release_low_resolution(ptScene->sbptViews[i]);
    }
    if(!bClouds || pl_length_vec3(ptData->tDirection) < 1e-6f)
    {
        pl__cloud_release_shadows(ptScene);
        return;
    }
    pl__cloud_ensure_shadows(ptScene);

    const float fScale = pl_maxf(ptData->fAtmosphereConversion, 1e-7f);
    plVec3 tCenter = ptCamera ? pl_mul_vec3_scalarf(ptCamera->tPositionF, fScale) : (plVec3){0};
    const float fRadius = ptData->planetRadius + ptData->tCloudLayer.y + 0.5f * ptData->tCloudLayer.z;
    tCenter.y = sqrtf(pl_maxf(0.0f, fRadius * fRadius - tCenter.x * tCenter.x - tCenter.z * tCenter.z)) - ptData->planetRadius;
    const float fRange = 40.0f;
    const float fCurveMargin = (2.0f * fRange * (fabsf(tCenter.x) + fabsf(tCenter.z)) + 2.0f * fRange * fRange) / pl_maxf(fRadius, 1.0f);
    const plVec3 tHalfSize = {fRange, 0.5f * ptData->tCloudLayer.z + fCurveMargin + 0.1f, fRange};
    const plVec3 tForward = pl_norm_vec3(ptData->tDirection); // from sun toward scene
    const plVec3 tReference = fabsf(tForward.y) > 0.99f ? (plVec3){1, 0, 0} : (plVec3){0, 1, 0};
    const plVec3 tRight = pl_norm_vec3(pl_cross_vec3(tReference, tForward));
    const plVec3 tUp = pl_cross_vec3(tForward, tRight);
    const plVec3 atAxes[] = {tRight, tUp, tForward};
    // Snap in light space, including deep-opacity slices. A one-cell move now
    // reuses the same world sampling lattice instead of sliding it through noise.
    const plCloudShadowGrid tGrid = pl__cloud_shadow_grid(tCenter, tHalfSize, atAxes, 256, 32);
    ptData->tCloudShadowRight = tGrid.atAxes[0];
    ptData->tCloudShadowUp = tGrid.atAxes[1];
    ptData->tCloudShadowForward = tGrid.atAxes[2];
    ptData->tCloudShadowCenter = (plVec4){.xyz = tGrid.tCenter, .w = (float)ptScene->auCloudShadowIndex[gptGfx->get_current_frame_index()]};
}

static void
pl__cloud_shadow_render(plScene* ptScene)
{
    if(ptScene->tSceneData.tCloudShadowCenter.w < 0.0f) return;
    const uint32_t uFrame = gptGfx->get_current_frame_index();
    plCommandBuffer* ptCmd = gptGfx->request_command_buffer(gptStarter->get_current_command_pool(), "cloud deep shadows");
    gptGfx->begin_command_recording(ptCmd);
    const plPassResources tResources = {
        .atTextures = {
            {.tHandle = ptScene->atCloudShadowTexture[uFrame], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE}
        }
    };
    gptGfx->begin_compute_pass(ptCmd, &tResources);
    gptGfx->push_debug_group(ptCmd, "Cloud deep shadow cache", (plVec4){0.4f, 0.5f, 0.8f, 1});
    plBindGroupHandle atGroups[] = {ptScene->atSceneBindGroups[uFrame], ptScene->atCloudShadowBG[uFrame]};
    gptGfx->bind_compute_shader(ptCmd, ptScene->tCloudShadowShader);
    gptGfx->bind_compute_bind_groups(ptCmd, ptScene->tCloudShadowShader, 0, 2, atGroups, 0, NULL);
    const plDispatch tDispatch = {
        .uGroupCountX     = 32,
        .uGroupCountY     = 32,
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptCmd, 1, &tDispatch);
    gptGfx->pop_debug_group(ptCmd);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->end_command_recording(ptCmd);
    const plSubmitInfo tSubmit = {
        .uWaitSemaphoreCount     = 1, .atWaitSemaphores = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1, .atSignalSemaphores = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCmd, &tSubmit);
    gptGfx->return_command_buffer(ptCmd);
}


static void
pl__cloud_probe_composite(plScene* ptScene, plEnvironmentProbeData* ptProbe, plEnvironmentProbeDataPack* ptPack, uint32_t uFace, plCommandBuffer* ptCmd)
{
    if(ptScene->tSceneData.tCloudLayer.x <= 0.0f || ptScene->tSceneData.tCloudLayer.w <= 0.0f) return;
    const uint32_t uFrame = gptGfx->get_current_frame_index();
    const plBindGroupDesc tDesc = {
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"),
        .ptPool = gptData->aptTempGroupPools[uFrame], .pcDebugName = "probe clouds"
    };
    plBindGroupHandle tGroup = gptGfx->create_bind_group(gptData->ptDevice, &tDesc);
    const plBindGroupUpdateData tBindings = {
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptProbe->atRawOutputTextureViews[uFace]},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptPack->atDepthTextureViews[uFace]}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, tGroup, &tBindings);
    const plPassResources tResources = {
        .atTextures = {
            {.tHandle = ptProbe->atRawOutputTextureViews[uFace], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE},
            {.tHandle = ptPack->atDepthTextureViews[uFace], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED},
            {.tHandle = ptScene->atCloudShadowTexture[uFrame], .eStages = PL_PIPELINE_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}
        }
    };
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, &tResources);
    plDynamicBinding tDynamic = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(uint32_t));
    *(uint32_t*)tDynamic.pcData = uFace;
    plBindGroupHandle atGroups[] = {ptScene->atSceneBindGroups[uFrame], ptProbe->tViewBG, tGroup};
    gptGfx->bind_compute_shader(ptCmd, ptScene->tCloudShader);
    gptGfx->bind_compute_bind_groups(ptCmd, ptScene->tCloudShader, 0, 3, atGroups, 1, &tDynamic);
    const plDispatch tDispatch = {
        .uGroupCountX     = ((uint32_t)ptProbe->tTargetSize.x + 7) / 8,
        .uGroupCountY     = ((uint32_t)ptProbe->tTargetSize.y + 7) / 8,
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptCmd, 1, &tDispatch);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tGroup);
}

static void
pl__cloud_render_full_resolution(plView* ptView, plCommandBuffer* ptPostCmdBuffer)
{
    // Full-resolution recording only; the caller releases half-resolution resources.
    plDevice*      ptDevice  = gptData->ptDevice;
    plScene*       ptScene   = ptView->ptParentScene;

    const plPassResources tResources = {
        .atTextures = {
            {
                .tHandle = ptView->tRawOutputTexture,
                .eStages = PL_PIPELINE_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                .eUsage = PL_TEXTURE_USAGE_STORAGE
            },
            {
                .tHandle = ptView->tDepthTexture,
                .eStages = PL_PIPELINE_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_SAMPLED
            },
            {
                .tHandle = ptScene->atCloudShadowTexture[gptGfx->get_current_frame_index()],
                .eStages = PL_PIPELINE_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_SAMPLED
            }
        }
    };

    gptGfx->consumer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
    gptGfx->push_debug_group(ptPostCmdBuffer, "Volumetric Clouds", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});

    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t));
    uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
    *ptDynamicData = 0; // camera index

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    // The aerial bind group targets the post-outline texture. Clouds now write
    // opaque HDR before transparency, so bind the raw output explicitly.
    const plBindGroupDesc tBGDesc = {
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"),
        .ptPool = gptData->aptTempGroupPools[uFrameIdx], .pcDebugName = "opaque HDR clouds"
    };
    plBindGroupHandle tCloudBG = gptGfx->create_bind_group(ptDevice, &tBGDesc);
    const plBindGroupUpdateData tBindings = {
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptView->tRawOutputTexture},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tDepthTexture}
        }
    };
    gptGfx->update_bind_group(ptDevice, tCloudBG, &tBindings);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tCloudBG);
    gptGfx->bind_compute_shader(ptPostCmdBuffer, ptScene->tCloudShader);
    plBindGroupHandle atPostBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atViewBG[uFrameIdx], tCloudBG };
    gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, ptScene->tCloudShader, 0, PL_ARRAYSIZE(atPostBGs), atPostBGs, 1, &tDynamicBinding);

    plDispatch tCloudDispatch = {
        .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
        .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptPostCmdBuffer, 1, &tCloudDispatch);

    gptGfx->producer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptPostCmdBuffer);
    gptGfx->end_compute_pass(ptPostCmdBuffer);
}

//-----------------------------------------------------------------------------
// [SECTION] aerial perspective, tonemapping & FXAA
//-----------------------------------------------------------------------------

static void
pl__render_view_aerial_pass(plView* ptView)
{
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;
    plScene*       ptScene   = ptView->ptParentScene;

    plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "aerial perspective composite");
    gptGfx->begin_command_recording(ptPostCmdBuffer);

    const plPassResources tResources = {
        .atTextures = {
            {
                .tHandle = ptView->tFinalTexture,
                .eStages = PL_SHADER_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                .eUsage = PL_TEXTURE_USAGE_STORAGE
            }
        }
    };

    gptGfx->consumer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
    gptGfx->push_debug_group(ptPostCmdBuffer, "Aerial Compute", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});
    
    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t));
    uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
    *ptDynamicData = 0; // camera index

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    gptGfx->bind_compute_shader(ptPostCmdBuffer, ptScene->tSkyAerialShader);
    plBindGroupHandle atPostBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atViewBG[uFrameIdx], ptView->tAtmosphere.atAerialBG[uFrameIdx] };
    gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, ptScene->tSkyAerialShader, 0, PL_ARRAYSIZE(atPostBGs), atPostBGs, 1, &tDynamicBinding);

    plDispatch tTonemapDispatch = {
        .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
        .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptPostCmdBuffer, 1, &tTonemapDispatch);

    gptGfx->producer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptPostCmdBuffer);
    gptGfx->end_compute_pass(ptPostCmdBuffer);

    gptGfx->end_command_recording(ptPostCmdBuffer);

    const plSubmitInfo tPostSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
    gptGfx->return_command_buffer(ptPostCmdBuffer);
}

static void
pl__render_view_tonemap_pass(plView* ptView)
{
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;
    plScene*       ptScene   = ptView->ptParentScene;

    plCommandBuffer* ptPostCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "tonemap");
    gptGfx->begin_command_recording(ptPostCmdBuffer);

    const plPassResources tResources = {
        .atTextures = {
            {
                .tHandle = ptView->tFinalTexture,
                .eStages = PL_SHADER_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE,
                .eUsage = PL_TEXTURE_USAGE_STORAGE
            }
        }
    };

    gptGfx->consumer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptPostCmdBuffer, &tResources);
    gptGfx->push_debug_group(ptPostCmdBuffer, "Tonemap Compute", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});
    
    plDynamicBinding tTonemapDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynTonemap));
    plGpuDynTonemap* ptTonemapData = (plGpuDynTonemap*)tTonemapDynamicBinding.pcData;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;
    ptTonemapData->iMode = ptSettings->tTonemap.tMode;
    ptTonemapData->fExposure = ptSettings->tTonemap.fExposure;
    ptTonemapData->fBrightness = ptSettings->tTonemap.fBrightness;
    ptTonemapData->fContrast = ptSettings->tTonemap.fContrast;
    ptTonemapData->fSaturation = ptSettings->tTonemap.fSaturation;

    plComputeShaderHandle tTonemapShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "tonemap", NULL);
    gptGfx->bind_compute_shader(ptPostCmdBuffer, tTonemapShader);
    gptGfx->bind_compute_bind_groups(ptPostCmdBuffer, tTonemapShader, 0, 1, &ptView->tTonemapBG, 1, &tTonemapDynamicBinding);

    plDispatch tTonemapDispatch = {
        .uGroupCountX     = (uint32_t)(ceilf(ptView->tTargetSize.x / 8.0f)),
        .uGroupCountY     = (uint32_t)(ceilf(ptView->tTargetSize.y / 8.0f)),
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptPostCmdBuffer, 1, &tTonemapDispatch);

    gptGfx->producer_barrier(ptPostCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptPostCmdBuffer);
    gptGfx->end_compute_pass(ptPostCmdBuffer);

    gptGfx->end_command_recording(ptPostCmdBuffer);

    const plSubmitInfo tPostSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptPostCmdBuffer, &tPostSubmitInfo);
    gptGfx->return_command_buffer(ptPostCmdBuffer);
}

static void
pl__render_view_fxaa_pass(plView* ptView)
{
    if(ptView->tTargetSize.x <= 0 || ptView->tTargetSize.y <= 0)
        return;
    PL_RENDERER_STAT("renderer / FXAA views", 1);
    plDevice* ptDevice = gptData->ptDevice;
    plScene* ptScene = ptView->ptParentScene;
    // FXAA can't filter in place (neighboring invocations need the original
    // image), so it reads a copy. The HDR target is dead once tonemapping has
    // run (the next frame's g-buffer pass clears it) & matches the final
    // texture's format & capacity, so it holds the copy instead of a dedicated texture.
    const plTextureHandle tInput = ptView->tRawOutputTexture;

    const plBindGroupDesc tBGDesc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"),
        .pcDebugName = "FXAA"
    };
    plBindGroupHandle tBG = gptGfx->create_bind_group(ptDevice, &tBGDesc);
    const plBindGroupUpdateData tBGData = {
        .atTextureBindings = {
            {.tTexture = ptView->tFinalTexture, .uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE},
            {.tTexture = tInput, .uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
        },
        .atSamplerBindings = {{.uSlot = 2, .tSampler = gptData->tSamplerLinearClamp}}
    };
    gptGfx->update_bind_group(ptDevice, tBG, &tBGData);
    gptGfx->queue_bind_group_for_deletion(ptDevice, tBG);

    plCommandBuffer* ptCmd = gptGfx->request_command_buffer(gptStarter->get_current_command_pool(), "FXAA");
    gptGfx->begin_command_recording(ptCmd);
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, NULL);
    const plImageCopy tCopy = {
        .uSourceExtentX         = (uint32_t)ptView->tTargetSize.x,
        .uSourceExtentY         = (uint32_t)ptView->tTargetSize.y,
        .uSourceExtentZ         = 1,
        .uSourceLayerCount      = 1,
        .uDestinationLayerCount = 1
    };
    gptGfx->copy_texture(ptCmd, ptView->tFinalTexture, tInput, 1, &tCopy);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);

    const plPassResources tResources = {
        .atTextures = {
            {.tHandle = ptView->tFinalTexture, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_TEXTURE_USAGE_STORAGE},
            {.tHandle = tInput, .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ, .eUsage = PL_TEXTURE_USAGE_SAMPLED}
        }
    };
    gptGfx->begin_compute_pass(ptCmd, &tResources);
    gptGfx->push_debug_group(ptCmd, "FXAA Compute", (plVec4){0.0f, 0.32f, 0.10f, 1.0f});
    plDynamicBinding tDynamic = pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynFXAA));
    plGpuDynFXAA* ptData = (plGpuDynFXAA*)tDynamic.pcData;
    *ptData = (plGpuDynFXAA){.iWidth = (int)ptView->tTargetSize.x, .iHeight = (int)ptView->tTargetSize.y};
    plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "fxaa", NULL);
    gptGfx->bind_compute_shader(ptCmd, tShader);
    gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 1, &tBG, 1, &tDynamic);
    const plDispatch tDispatch = {
        .uGroupCountX = ((uint32_t)ptData->iWidth + 7) / 8,
        .uGroupCountY = ((uint32_t)ptData->iHeight + 7) / 8,
        .uGroupCountZ = 1,
        .uThreadPerGroupX = 8, .uThreadPerGroupY = 8, .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptCmd, 1, &tDispatch);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptCmd);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->end_command_recording(ptCmd);

    const plSubmitInfo tSubmit = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCmd, &tSubmit);
    gptGfx->return_command_buffer(ptCmd);
}

//-----------------------------------------------------------------------------
// [SECTION] probe capture workspaces & recording
//-----------------------------------------------------------------------------

static plProbeCaptureSettings*
pl__renderer_probe_capture(plScene* ptScene, plEcsTypeKey tType, plEntity tEntity)
{
    void* pComponent = gptEcs->get_component(ptScene->ptComponentLibrary, tType, tEntity);
    if(!pComponent)
        return NULL;
    if(tType == gptData->tDiffuseProbeVolumeComponentType)
        return &((plDiffuseProbeVolumeComponent*)pComponent)->tCapture;
    return &((plReflectionProbeComponent*)pComponent)->tSettings;
}

// Position of sample uSample from the entity's translation (no ECS lookup).
static plVec3
pl__renderer_probe_sample_position(plVec3 tPosition, const plEnvironmentProbeData* ptProbe, uint32_t uSample)
{
    if(ptProbe->auProbeCount[0])
    {
        const uint32_t auCell[3] = {
            uSample % ptProbe->auProbeCount[0],
            (uSample / ptProbe->auProbeCount[0]) % ptProbe->auProbeCount[1],
            uSample / (ptProbe->auProbeCount[0] * ptProbe->auProbeCount[1])
        };
        for(uint32_t i = 0; i < 3; i++)
            tPosition.d[i] += ((float)auCell[i] - 0.5f * (float)(ptProbe->auProbeCount[i] - 1)) * ptProbe->tSpacing.d[i];
    }
    return tPosition;
}

static plVec3
pl__renderer_probe_position(plScene* ptScene, const plEnvironmentProbeData* ptProbe, uint32_t uSample)
{
    plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, gptTransform->get_ecs_type_key_transform(), ptProbe->tEntity);
    return pl__renderer_probe_sample_position(ptTransform->tTranslation, ptProbe, uSample);
}

static void
pl__renderer_probe_destroy_capture(plEnvironmentProbeData* ptProbe)
{
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawOutputTexture))
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawOutputTexture);
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawDistanceTexture))
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawDistanceTexture);
    gptStarter->return_staging_buffer(&ptProbe->tViewBuffer);
    gptStarter->return_staging_buffer(&ptProbe->tSunCameraBuffers);
    gptStarter->return_staging_buffer(&ptProbe->tDShadowCameraBuffers);
    gptStarter->return_staging_buffer(&ptProbe->tDLightShadowDataBuffer);
    if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tViewBG))
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tViewBG);
    if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tGBufferBG))
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tGBufferBG);
    if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tDShadowBG))
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tDShadowBG);
    if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tSunCameraBG))
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tSunCameraBG);
    for(uint32_t i = 0; i < 6; i++)
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->atRawOutputTextureViews[i]))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->atRawOutputTextureViews[i]);
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawOutputMipView))
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawOutputMipView);
    *ptProbe = (plEnvironmentProbeData){0};
}

static void
pl__renderer_probe_begin_capture(plScene* ptScene, plEnvironmentProbeData* ptProbe, uint32_t uSlot)
{
    // Workspaces are kept per capture resolution (like the data packs), so alternating
    // between e.g. 128 px reflection probes and 32 px volume samples doesn't destroy
    // and recreate capture resources on every switch. The raw capture textures persist
    // across frames (a probe may capture over several frames) and are only touched by
    // the GPU, but the host-written buffers and their bind groups are duplicated per
    // frame in flight so no CPU wait is needed before the next frame rewrites them, and
    // per batch slot so several samples can be recorded into one submission.
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index() + uSlot * PL_MAX_FRAMES_IN_FLIGHT;
    int iOwner = -1;
    int iFrame = -1;
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeCaptures); i++)
    {
        const plEnvironmentProbeData* ptEntry = &ptScene->sbtProbeCaptures[i];
        if(ptEntry->tTargetSize.x != ptProbe->tTargetSize.x)
            continue;
        if(!ptEntry->bBorrowedTextures)
            iOwner = (int)i;
        if(ptEntry->uCaptureFrame == uFrameIdx)
            iFrame = (int)i;
    }
    if(iOwner < 0)
    {
        plEnvironmentProbeData tCapture = {
            .tTargetSize = ptProbe->tTargetSize,
            .bReflection = true,
            .bVisibility = true,
            .uCaptureFrame = uFrameIdx
        };
        pl__renderer_probe_create_capture(ptScene, &tCapture);
        pl_sb_push(ptScene->sbtProbeCaptures, tCapture);
        iFrame = (int)pl_sb_size(ptScene->sbtProbeCaptures) - 1;
    }
    else if(iFrame < 0)
    {
        const plEnvironmentProbeData* ptOwner = &ptScene->sbtProbeCaptures[iOwner];
        plEnvironmentProbeData tCapture = {
            .tTargetSize         = ptProbe->tTargetSize,
            .bReflection         = true,
            .bVisibility         = true,
            .uCaptureFrame       = uFrameIdx,
            .bBorrowedTextures   = true,
            .tRawOutputTexture   = ptOwner->tRawOutputTexture,
            .tRawDistanceTexture = ptOwner->tRawDistanceTexture
        };
        memcpy(tCapture.atRawOutputTextureViews, ptOwner->atRawOutputTextureViews, sizeof(tCapture.atRawOutputTextureViews));
        tCapture.tRawOutputMipView = ptOwner->tRawOutputMipView;
        pl__renderer_probe_create_buffers(ptScene, &tCapture);
        pl__renderer_probe_create_bindgroups(ptScene, &tCapture);
        pl__renderer_probe_update_bindgroups(ptScene, &tCapture);
        pl_sb_push(ptScene->sbtProbeCaptures, tCapture);
        iFrame = (int)pl_sb_size(ptScene->sbtProbeCaptures) - 1;
    }
    const plEnvironmentProbeData* ptCapture = &ptScene->sbtProbeCaptures[iFrame];
    ptProbe->tRawOutputTexture = ptCapture->tRawOutputTexture;
    ptProbe->tRawDistanceTexture = ptCapture->tRawDistanceTexture;
    ptProbe->tViewBuffer = ptCapture->tViewBuffer;
    ptProbe->tSunCameraBuffers = ptCapture->tSunCameraBuffers;
    ptProbe->tDShadowCameraBuffers = ptCapture->tDShadowCameraBuffers;
    ptProbe->tDLightShadowDataBuffer = ptCapture->tDLightShadowDataBuffer;
    ptProbe->tViewBG = ptCapture->tViewBG;
    ptProbe->tGBufferBG = ptCapture->tGBufferBG;
    ptProbe->tDShadowBG = ptCapture->tDShadowBG;
    ptProbe->tSunCameraBG = ptCapture->tSunCameraBG;
    memcpy(ptProbe->atRawOutputTextureViews, ptCapture->atRawOutputTextureViews, sizeof(ptProbe->atRawOutputTextureViews));
    ptProbe->tRawOutputMipView = ptCapture->tRawOutputMipView;
    // Workspace bind groups are written when the workspace is created and when a
    // buffer they reference is replaced (see pl__renderer_probe_update_capture_bindgroups).
}

static void
pl__renderer_probe_end_capture(plScene* ptScene, plEnvironmentProbeData* ptProbe, uint32_t uIndex)
{
    // Detach borrowed handles without freeing the cached workspace. Raw faces must
    // survive across scheduler turns until incremental capture/filtering is complete.

    ptProbe->tRawOutputTexture = (plTextureHandle){0};
    ptProbe->tRawDistanceTexture = (plTextureHandle){0};
    ptProbe->tViewBuffer = (plBufferHandle){0};
    ptProbe->tSunCameraBuffers = (plBufferHandle){0};
    ptProbe->tDShadowCameraBuffers = (plBufferHandle){0};
    ptProbe->tDLightShadowDataBuffer = (plBufferHandle){0};
    ptProbe->tViewBG = (plBindGroupHandle){0};
    ptProbe->tGBufferBG = (plBindGroupHandle){0};
    ptProbe->tDShadowBG = (plBindGroupHandle){0};
    ptProbe->tSunCameraBG = (plBindGroupHandle){0};
    memset(ptProbe->atRawOutputTextureViews, 0, sizeof(ptProbe->atRawOutputTextureViews));
    ptProbe->tRawOutputMipView = (plTextureHandle){0};
    const plProbeSample* ptSample = pl__probe_active_sample(ptProbe);
    if(!ptSample->uDirtyFaces && !ptSample->bFiltering)
    {
        // resume with the next sample (the scheduler moves on when it is past the end)
        ptScene->uProbeUpdateIndex = uIndex;
        ptScene->uProbeUpdateSample = ptProbe->uActiveSample + 1;
    }
}

// Records the capture of the probe's active sample into ptCmd: the shadow maps and
// sky-view LUT (once, shared by every face) followed by the next uFaceCount faces.
// The workspace handles must already be bound with pl__renderer_probe_begin_capture.
static void
pl__renderer_probe_record_capture(plScene* ptScene, plEnvironmentProbeData* ptProbe, plProbeCaptureSettings* ptProbeComp, plCommandBuffer* ptCmd, uint32_t uFaceCount)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    const plRenderEnvironment* ptEnvironment = &ptScene->tPrepared.tEnvironment;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;
    plDevice* ptDevice = gptData->ptDevice;
    plDrawStream* ptStream = &gptData->tDrawStream;
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plProbeSample* ptSample = pl__probe_active_sample(ptProbe);

    const plVec3 atPitchYawRoll[6] = {
        {    0.0f,  PL_PI_2,  0.0f },
        {    0.0f, -PL_PI_2,  0.0f },
        {  PL_PI_2,   PL_PI,  0.0f },
        { -PL_PI_2,   PL_PI,  0.0f },
        {    PL_PI,    0.0f, PL_PI },
        {     0.0f,    0.0f,  0.0f },
    };

    ptProbe->tViewData.tViewportSize = (plVec4){.x = ptProbe->tTargetSize.x, .y = ptProbe->tTargetSize.y, .z = 1.0f, .w = 1.0f};
    const plVec3 tCapturePosition = pl__renderer_probe_position(ptScene, ptProbe, ptProbe->uActiveSample);
    ptSample->tCapturePosition = tCapturePosition;
    ptProbe->tViewData.tCameraPos.xyz = tCapturePosition;
    const float fCaptureNearZ = ptProbe->bVisibility ? PL_PROBE_VISIBILITY_NEAR_Z : 0.26f;
    ptProbe->tViewData.fCameraRange  = pl_maxf(0.5f, ptProbeComp->fCaptureRange > 0.0f ? ptProbeComp->fCaptureRange : ptProbeComp->fRange) - fCaptureNearZ;
    ptProbe->tViewData.fCameraNearZ  = fCaptureNearZ;
    ptProbe->tViewData.fAspectRatio  = 1.0f;

    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~probe face pre-calc~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    plDrawArea tArea = {
        .ptDrawStream = ptStream,
        .atScissors = 
        {
                {
                    .uWidth  = (uint32_t)ptProbeComp->uResolution,
                    .uHeight = (uint32_t)ptProbeComp->uResolution,
                }
        },
        .atViewports =
        {
                {
                    .fWidth  = (float)ptProbeComp->uResolution,
                    .fHeight = (float)ptProbeComp->uResolution,
                    .fMaxDepth = 1.0f
                }
        }
    };
    

    plCamera atEnvironmentCamera[6] = {0};

    for(uint32_t uFaceIndex = 0; uFaceIndex < 6; uFaceIndex++)
    {
        gptCamera->init(&atEnvironmentCamera[uFaceIndex]);
        atEnvironmentCamera[uFaceIndex].eProjectionType = PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE;
        atEnvironmentCamera[uFaceIndex].eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
        atEnvironmentCamera[uFaceIndex].tPosition   = (plVec3d){(double)tCapturePosition.x, (double)tCapturePosition.y, (double)tCapturePosition.z};
        atEnvironmentCamera[uFaceIndex].fNearZ       = fCaptureNearZ;
        atEnvironmentCamera[uFaceIndex].fFarZ        = ptProbe->tViewData.fCameraRange + fCaptureNearZ;
        atEnvironmentCamera[uFaceIndex].fYFov        = PL_PI_2;
        atEnvironmentCamera[uFaceIndex].fAspectRatio = 1.0f;
        gptCamera->set_euler(&atEnvironmentCamera[uFaceIndex], atPitchYawRoll[uFaceIndex].x, atPitchYawRoll[uFaceIndex].y, atPitchYawRoll[uFaceIndex].z);
        gptCamera->update(&atEnvironmentCamera[uFaceIndex]);

        ptProbe->tViewData.tCameraProjection[uFaceIndex]     = atEnvironmentCamera[uFaceIndex].tProjMat;
        ptProbe->tViewData.tCameraView[uFaceIndex]           = atEnvironmentCamera[uFaceIndex].tViewMat;
        ptProbe->tViewData.tInvViewMatNoTranslation[uFaceIndex] = atEnvironmentCamera[uFaceIndex].tInvViewMatNoTranslation;
        ptProbe->tViewData.tCameraProjectionInv[uFaceIndex]  = pl_mat4_invert(&atEnvironmentCamera[uFaceIndex].tProjMat);
        ptProbe->tViewData.tCameraViewInv[uFaceIndex]        = pl_mat4_invert(&atEnvironmentCamera[uFaceIndex].tViewMat);
        ptProbe->tViewData.tCameraViewProjection[uFaceIndex] = pl_mul_mat4(&atEnvironmentCamera[uFaceIndex].tProjMat, &atEnvironmentCamera[uFaceIndex].tViewMat);
    }

    // copy global buffer data for probe rendering
    plBuffer* ptProbeGlobalBuffer = gptGfx->get_buffer(ptDevice, ptProbe->tViewBuffer);
    memcpy(ptProbeGlobalBuffer->tMemoryAllocation.pHostMapped, &ptProbe->tViewData, sizeof(plGpuViewData));

    // Shadow maps and the sky-view LUT depend only on the capture position, so they
    // are built once for this batch of faces (fitted to the cube around the probe)
    // instead of once per face.
    {
        plCommandBuffer* ptCSMCommandBuffer = ptCmd;
        gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);

        plRenderInfo tShadowRenderInfo = {
            .tRenderArea = {
                .tMin = {0},
                .tMax = {.x = (float)ptScene->uSunShadowAtlasResolution, .y = (float)ptScene->uSunShadowAtlasResolution}
            },
            .tDepthAttachment = {
                .tTexture        = ptScene->tSunShadowTexture,
                .eLoadOp         = PL_LOAD_OP_CLEAR,
                .eStoreOp        = PL_STORE_OP_STORE,
                .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
                .fClearZ         = 0.0f
            }
        };

        gptGfx->begin_render_pass(ptCSMCommandBuffer, &tShadowRenderInfo, NULL);
        gptGfx->push_debug_group(ptCSMCommandBuffer, "Probe CSM", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

        pl__renderer_generate_sun_shadow_map(ptCSMCommandBuffer, ptScene, &ptProbe->tViewData, ptProbe->tViewBuffer, ptProbe->tSunCameraBuffers, &atEnvironmentCamera[0], ptProbe->tSunCameraBG, true);

        plCSMInfo tCSMInfo = {
            .tBindGroup = ptProbe->tDShadowBG,
            .tDShadowCameraBuffer = ptProbe->tDShadowCameraBuffers,
            .tDLightShadowDataBuffer = ptProbe->tDLightShadowDataBuffer,
            .sbtDLightShadowData = ptProbe->sbtDLightShadowData,
            .bProbe = true
        };
        pl__renderer_generate_direction_view_map(ptCSMCommandBuffer, ptScene, &atEnvironmentCamera[0], tCSMInfo);
        gptGfx->pop_debug_group(ptCSMCommandBuffer);
        gptGfx->end_render_pass(ptCSMCommandBuffer);

        if(ptEnvironment->eMode & PL_RENDERER_SKY_MODE_REALISTIC)
        {
            plCommandBuffer* ptSunCmdBuffer = ptCmd;
            gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);

            plPassResources tPassResources0 = {
                .atTextures = {
                    {
                        .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                        .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                        .eStages = PL_PIPELINE_STAGE_COMPUTE,
                        .tHandle = ptScene->atSunTransmissionLut[uFrameIdx]
                    },
                    {
                        .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                        .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                        .eStages = PL_PIPELINE_STAGE_COMPUTE,
                        .tHandle = ptScene->atSunMultiscatterLut[uFrameIdx]
                    },
                    {
                        .eUsage  = PL_TEXTURE_USAGE_STORAGE,
                        .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                        .eStages = PL_PIPELINE_STAGE_COMPUTE,
                        .tHandle = ptScene->tSkyProbeLut
                    }
                }
            };

            gptGfx->begin_compute_pass(ptSunCmdBuffer, &tPassResources0);
            gptGfx->push_debug_group(ptSunCmdBuffer, "Sky LUT", (plVec4){0.33f, 0.42f, 0.70f, 1.0f});

            plDispatch tDispatch3 = {
                .uGroupCountX = (uint32_t)ceilf(ptSettings->tSky.tSkyLutResolution.x / 8.0f),
                .uGroupCountY = (uint32_t)ceilf(ptSettings->tSky.tSkyLutResolution.y / 8.0f),
                .uGroupCountZ = 1,
                .uThreadPerGroupX = 8,
                .uThreadPerGroupY = 8,
                .uThreadPerGroupZ = 1
            };

            // Integrate the sky-view LUT for this camera.
            gptGfx->bind_compute_shader(ptSunCmdBuffer, ptScene->tSkyViewLutShader);
            plBindGroupHandle atSkyLutBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptProbe->tViewBG, ptScene->tSkyProbeLutBG2 };
            gptGfx->bind_compute_bind_groups(ptSunCmdBuffer, ptScene->tSkyViewLutShader, 0, PL_ARRAYSIZE(atSkyLutBGs), atSkyLutBGs, 0, NULL);

            gptGfx->dispatch(ptSunCmdBuffer, 1, &tDispatch3);

            gptGfx->pop_debug_group(ptSunCmdBuffer);
            gptGfx->end_compute_pass(ptSunCmdBuffer);


        }

    }

    for(uint32_t uFaceIndex = 0; uFaceIndex < uFaceCount; uFaceIndex++)
    {
        uint32_t uFace = (ptSample->uCurrentFace + uFaceIndex) % 6;
        plCommandBuffer* ptCmdBuffer = ptCmd;
        gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);

        PL_RENDERER_STAT("renderer / reflection probe faces rendered", 1);

        //~~~~~~~~~~~~~~~~~~~~~~~~~~subpass 0 - g buffer fill~~~~~~~~~~~~~~~~~~~~~~~~~~

        plEnvironmentProbeDataPack* ptPack = &ptScene->sbtProbeDataPacks[ptProbe->uDataPackIndex];

        plRenderInfo tRenderInfo = {
            .tRenderArea = {
                .tMin = {0},
                .tMax = ptProbe->tTargetSize
            },
            .atColorAttachments = {
                {
                    .tTexture       = ptProbe->atRawOutputTextureViews[uFace],
                    .eLoadOp        = PL_LOAD_OP_CLEAR,
                    .eStoreOp       = PL_STORE_OP_STORE,
                    .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
                },
                {
                    .tTexture       = ptPack->atAlbedoTextureViews[uFace],
                    .eLoadOp        = PL_LOAD_OP_CLEAR,
                    .eStoreOp       = PL_STORE_OP_STORE,
                    .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
                },
                {
                    .tTexture       = ptPack->atNormalTextureViews[uFace],
                    .eLoadOp        = PL_LOAD_OP_CLEAR,
                    .eStoreOp       = PL_STORE_OP_STORE,
                    .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
                },
                {
                    .tTexture       = ptPack->atAOMetalRoughnessTextureViews[uFace],
                    .eLoadOp        = PL_LOAD_OP_CLEAR,
                    .eStoreOp       = PL_STORE_OP_STORE,
                    .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .tClearColor    = {0.0f, 0.0f, 0.0f, 0.0f}
                }
            },
            .tDepthAttachment = {
                .tTexture        = ptPack->atDepthTextureViews[uFace],
                .eLoadOp         = PL_LOAD_OP_CLEAR,
                .eStoreOp        = PL_STORE_OP_STORE,
                .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .fClearZ         = 0.0f
            },
            .tStencilAttachment = {
                .tTexture        = ptPack->atDepthTextureViews[uFace],
                .eLoadOp         = PL_LOAD_OP_CLEAR,
                .eStoreOp        = PL_STORE_OP_STORE,
                .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .uClearStencil   = 0
            }
        };

        // begin main renderpass (directly to swapchain)
        
        gptGfx->begin_render_pass(ptCmdBuffer, &tRenderInfo, NULL);
        gptGfx->set_depth_bias(ptCmdBuffer, 0.0f, 0.0f, 0.0f);

        plCullData tCullData = {
            .ptScene      = ptScene,
        };
        pl__camera_build_perspective_frustum(&atEnvironmentCamera[uFace], &tCullData.tFrustum);
        pl__renderer_prepare_cull_frustum(&tCullData);
        
        plJobDesc tJobDesc = {
            .task  = pl__renderer_cull_job,
            .pData = &tCullData
        };

        plAtomicCounter* ptCullCounter = NULL;
        gptJob->dispatch_batch(uDrawableCount, 0, tJobDesc, &ptCullCounter);
        gptJob->wait_for_counter(ptCullCounter);

        // The prior face is fully recorded before these scene-owned bins are reused.
        plRenderBins* ptBins = &ptScene->tRenderBins;
        pl__renderer_reset_render_bins(ptBins);

        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
            if(!ptDrawable->bCulled && !(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PROBE))
            {
                plDrawableResources*         ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
                plObjectComponent*           ptObject            = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
                plMesh*                      ptMainMesh          = gptAsset->get_data(ptObject->tMesh);
                plSubmesh*                   ptMesh              = &ptMainMesh->atSubmeshes[ptDrawableResources->uSubmeshIndex];
                plMaterial*                  ptMaterial          = gptAsset->get_data(ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[ptDrawableResources->uSubmeshIndex - ptObject->uFirstSubmesh] : ptMesh->tMaterial);
                

                const plRenderBucket tBucket = pl__renderer_classify_drawable(ptDrawable, ptMaterial, false, true);
                if(tBucket != PL_RENDER_BUCKET_COUNT)
                    pl_sb_push(ptBins->asbuDrawables[tBucket], uDrawableIndex);
            }
        }

        // Record mesh G-buffer buckets before capture terrain.
        const plGeometryTarget tGeometryTarget = {
            .tGBufferBG   = ptProbe->tGBufferBG,
            .tViewBG      = ptProbe->tViewBG,
            .uGlobalIndex = uFace,
            .ptArea       = &tArea,
            .bProbe       = true,
            .bVisibility  = ptProbe->bVisibility
        };
        pl__render_gbuffer_stage(ptScene, ptCmdBuffer, &tGeometryTarget, ptBins);

        if(ptScene->ptTerrain)
        {
            gptGfx->push_debug_group(ptCmdBuffer, "Probe Terrain", (plVec4){0.33f, 0.42f, 0.20f, 1.0f});


            gptGfx->set_depth_bias(ptCmdBuffer, 0.0f, 0.0f, 0.0f);
            gptGfx->bind_shader(ptCmdBuffer, ptScene->tTerrainShader);
            gptGfx->bind_vertex_buffer(ptCmdBuffer, ptScene->ptTerrain->tVertexBuffer);
            plBindGroupHandle atBindGroups[] = {ptScene->atSceneBindGroups[uFrameIdx], ptProbe->tGBufferBG};
            gptGfx->bind_graphics_bind_groups(
                ptCmdBuffer,
                ptScene->tTerrainShader,
                0, 2,
                atBindGroups,
                0, NULL
            );

            for(uint32_t i = 0; i < pl_sb_size(ptScene->ptTerrain->sbtChunkFiles); i++)
            {
                pl__render_chunk(ptScene, ptScene->ptTerrain, &atEnvironmentCamera[uFace], ptCmdBuffer, &ptScene->ptTerrain->sbtChunkFiles[i].tFile.atChunks[0], &ptScene->ptTerrain->sbtChunkFiles[i].tFile, uFace, ptProbe->tTargetSize.x);
            }

            gptGfx->pop_debug_group(ptCmdBuffer);
        }
        

        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~subpass 1 - lighting~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        const plPassResources tResourceUpdates = {
            .atTextures = {
                {
                    .tHandle = ptPack->atAlbedoTextureViews[uFace],
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
                },
                {
                    .tHandle = ptPack->atNormalTextureViews[uFace],
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
                },
                {
                    .tHandle = ptPack->atAOMetalRoughnessTextureViews[uFace],
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
                },
                {
                    .tHandle = ptPack->atDepthTextureViews[uFace],
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
                }
            }
        };

        gptGfx->intra_pass_barrier(ptCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_BARRIER_SCOPE_ALL, &tResourceUpdates);

        plDeferredLightingPassInfo tDeferredLightingPassInfo = {
            .uGlobalIndex = uFace,
            .tBG2 = ptPack->atLightingBindGroup[uFace],
            .ptArea = &tArea,
            .bProbe = true
        };
        pl__render_view_deferred_lighting_pass(ptScene, ptCmdBuffer, ptProbe->tViewBG, &tDeferredLightingPassInfo);

        gptGfx->producer_barrier(ptCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX, PL_BARRIER_SCOPE_ALL);
        gptGfx->end_render_pass(ptCmdBuffer);

        plRenderInfo tForwardRenderInfo = {
        .tRenderArea = {
                .tMin = {0},
                .tMax = ptProbe->tTargetSize
            },
            .atColorAttachments = {
                {
                    .tTexture       = ptProbe->atRawOutputTextureViews[uFace],
                    .eLoadOp        = PL_LOAD_OP_LOAD,
                    .eStoreOp       = PL_STORE_OP_STORE,
                    .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
                }
            },
            .tDepthAttachment = {
                .tTexture        = ptPack->atDepthTextureViews[uFace],
                .eLoadOp         = PL_LOAD_OP_LOAD,
                .eStoreOp        = PL_STORE_OP_STORE,
                .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .fClearZ         = 0.0f
            },
            .tStencilAttachment = {
                .tTexture        = ptPack->atDepthTextureViews[uFace],
                .eLoadOp         = PL_LOAD_OP_LOAD,
                .eStoreOp        = PL_STORE_OP_STORE,
                .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .uClearStencil   = 0
            }
        };

        gptGfx->consumer_barrier(ptCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_render_pass(ptCmdBuffer, &tForwardRenderInfo, NULL);
        gptGfx->set_depth_bias(ptCmdBuffer, 0.0f, 0.0f, 0.0f);
        
        if(ptProbeComp->tFlags & PL_PROBE_FLAGS_INCLUDE_SKY)
        {
            if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX && ptScene->tSkyboxTexture.uIndex != 0)
            {
                plMat4 tTransformMat = pl_mat4_translate_vec3(tCapturePosition);
                pl__render_view_skybox_pass(ptScene, ptCmdBuffer, ptProbe->tViewBG, &tTransformMat, &tArea, uFace);  
            }
            else if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
            {
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t));
                uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
                *ptDynamicData = uFace;
                gptGfx->bind_shader(ptCmdBuffer, ptScene->tSkyShader);
                plBindGroupHandle atSkyBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptProbe->tViewBG, ptScene->tSkyProbeBG2 };
                gptGfx->bind_graphics_bind_groups(ptCmdBuffer, ptScene->tSkyShader, 0, PL_ARRAYSIZE(atSkyBGs), atSkyBGs, 1, &tDynamicBinding);
                plDraw tDraw = {
                    .uInstanceCount = 1,
                    .uVertexCount = 3
                };
                gptGfx->draw(ptCmdBuffer, 1, &tDraw);
            }
        }

        pl__render_forward_opaque_stage(ptScene, ptCmdBuffer, &tGeometryTarget, ptBins);
        pl__render_forward_blended_stage(ptScene, ptCmdBuffer, &tGeometryTarget, ptBins);

        plForwardPassInfo tForwardPassInfo4 = {
            .tBucket = PL_RENDER_BUCKET_TRANSMISSION,
            .tShader = ptScene->tForwardNoCullShader,
            .ptArea = &tArea,
            .uGlobalIndex = uFace,
            .bProbe = true
        };
        pl__render_view_forward_pass(ptScene, ptCmdBuffer, ptProbe->tViewBG, &tForwardPassInfo4, ptBins);

        plForwardPassInfo tForwardPassInfo7 = {
            .tBucket = PL_RENDER_BUCKET_FOLIAGE,
            .tShader = ptScene->tForwardNoCullShader,
            .ptArea = &tArea,
            .uGlobalIndex = uFace,
            .bProbe = true
        };
        pl__render_view_forward_pass(ptScene, ptCmdBuffer, ptProbe->tViewBG, &tForwardPassInfo7, ptBins);

        gptGfx->end_render_pass(ptCmdBuffer);
        if((ptProbeComp->tFlags & PL_PROBE_FLAGS_INCLUDE_SKY) && ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
            pl__cloud_probe_composite(ptScene, ptProbe, ptPack, uFace, ptCmdBuffer);
        pl__renderer_probe_visibility(ptScene, ptProbe, ptCmdBuffer, (int)uFace);


    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] probe scheduling & GPU records
//-----------------------------------------------------------------------------

static void
pl__renderer_probe_update_all(plScene* ptScene)
{
    // Called on frame slot zero. Publish currently initialized owner records before
    // recording local captures; first-time outputs enter selection on a later invocation.

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    const plEcsTypeKey tTransformComponentType =gptTransform->get_ecs_type_key_transform();

    // for convenience
    plDevice* ptDevice = gptData->ptDevice;

    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plTimelineSemaphore* ptSemaphore = gptStarter->get_current_timeline_semaphore();

    for(uint32_t i = 1; i < pl_sb_size(ptScene->sbtProbeData); i++)
    {
        plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
        plProbeCaptureSettings* ptCapture = pl__renderer_probe_capture(ptScene, ptProbe->tComponentType, ptProbe->tEntity);
        uint32_t uVersion = gptAsset->is_valid(ptCapture->tBakedProbe) ? gptAsset->get_version(ptCapture->tBakedProbe) : 0;
        bool bRecreate = ptCapture->tBakedProbe.uData != ptProbe->tBakedAsset.uData || uVersion != ptProbe->uBakedVersion;
        bRecreate |= !ptProbe->bBaked && ptCapture->uResolution != (uint32_t)ptProbe->tTargetSize.x;
        if(ptProbe->auProbeCount[0] && !ptProbe->bBaked)
        {
            plDiffuseProbeVolumeComponent* ptVolume = gptEcs->get_component(ptScene->ptComponentLibrary, ptProbe->tComponentType, ptProbe->tEntity);
            bRecreate |= memcmp(ptVolume->auProbeCount, ptProbe->auProbeCount, sizeof(ptProbe->auProbeCount)) != 0 ||
                         memcmp(&ptVolume->tSpacing, &ptProbe->tSpacing, sizeof(plVec3)) != 0 || ptVolume->bVisibility != ptProbe->bVisibility;
        }
        if(bRecreate)
        {
            plEntity tEntity = ptProbe->tEntity;
            plEcsTypeKey tType = ptProbe->tComponentType;
            pl_renderer_remove_component_from_scene(ptScene, tEntity, tType);
            pl__renderer_add_probes_to_scene(ptScene, 1, &tEntity, tType);
            i = 0;
        }
    }

    const uint32_t uProbeCount = pl_sb_size(ptScene->sbtProbeData);
    if(ptScene->tFlags & PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY)
    {
        if(!ptScene->bProbeRefreshPending)
        {
            ptScene->dProbeRefreshQueuedTime = gptIO->dTime;
            ptScene->dProbeEnvironmentChangeTime = gptIO->dTime;
        }
        ptScene->bProbeRefreshPending = true;
    }
    bool bRefresh = !ptScene->tDefaultProbeData.sbtSamples[0].bInitialized || (ptScene->bProbeRefreshPending && (gptIO->dTime - ptScene->dProbeEnvironmentChangeTime >= 0.5 || gptIO->dTime - ptScene->dProbeRefreshQueuedTime >= 2.0));
    if(bRefresh)
        ptScene->bProbeRefreshPending = false;
    ptScene->uScheduledProbe = UINT32_MAX;
    ptScene->uScheduledSample = 0;

    for(uint32_t uProbeIndex = 0; uProbeIndex < uProbeCount; uProbeIndex++)
    {
        // The sky probe also participates in sheen filtering, but has no ECS component.
        plEnvironmentProbeData* ptProbe = uProbeIndex == 0 ? &ptScene->tDefaultProbeData : &ptScene->sbtProbeData[uProbeIndex];
        plProbeCaptureSettings* ptProbeComp = uProbeIndex == 0 ? NULL : pl__renderer_probe_capture(ptScene, ptProbe->tComponentType, ptProbe->tEntity);
        const plTransformComponent* ptTransform = ptProbeComp ? gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptProbe->tEntity) : NULL;
        ptProbe->bRealtime = ptProbeComp && (ptProbeComp->tFlags & PL_PROBE_FLAGS_REALTIME);

        if(ptProbe->bBaked)
            continue;

        if(ptProbe->bReflection && (ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED) && !gptGfx->is_texture_valid(ptDevice, ptProbe->tSheenEnvTexture))
        {
            PL_LOG_INFO(gptLog, gptData->uLogChannel, "creating required sheen env texture");
            const plTextureDesc tTextureDesc = {
                .tDimensions = {ptProbe->tTargetSize.x, ptProbe->tTargetSize.y, 1},
                .eFormat     = PL_FORMAT_R16G16B16A16_FLOAT,
                .uLayers     = 6,
                .uMips       = (uint32_t)floorf(log2f(ptProbe->tTargetSize.x)) - 3, // guarantee final dispatch during filtering is 16 threads
                .eType       = PL_TEXTURE_TYPE_CUBE,
                .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
                .pcDebugName = "tSheenEnvTexture"
            };
            gptStarter->create_texture(&tTextureDesc, NULL, 0, &ptProbe->tSheenEnvTexture);
            ptProbe->uSheenEnvSampler = pl__renderer_get_bindless_cube_texture_index(ptScene, ptProbe->tSheenEnvTexture);
            if(ptProbeComp)
                ptProbeComp->tFlags |= PL_PROBE_FLAGS_DIRTY;
            else
                ptProbe->sbtSamples[0].bRefreshPending = true;
        }
        else if(!(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED) && gptGfx->is_texture_valid(ptDevice, ptProbe->tSheenEnvTexture))
        {
            PL_LOG_INFO(gptLog, gptData->uLogChannel, "freeing unneeded sheen env texture");
            pl__renderer_return_bindless_cube_texture_index(ptScene, ptProbe->tSheenEnvTexture);
            gptGfx->queue_texture_for_deletion(ptDevice, ptProbe->tSheenEnvTexture);
            ptProbe->tSheenEnvTexture = (plTextureHandle){0};
            ptProbe->uSheenEnvSampler = 0;
        }

        const bool bDirty = bRefresh || (ptProbeComp && (ptProbeComp->tFlags & PL_PROBE_FLAGS_DIRTY));
        for(uint32_t j = 0; j < pl_sb_size(ptProbe->sbtSamples); j++)
        {
            plProbeSample* ptSample = &ptProbe->sbtSamples[j];
            const bool bMoved = ptTransform && pl_length_vec3(pl_sub_vec3(pl__renderer_probe_sample_position(ptTransform->tTranslation, ptProbe, j), ptSample->tCapturePosition)) > 0.0001f;
            if(bDirty || bMoved || !ptSample->bInitialized)
                ptSample->bRefreshPending = true;
        }


        if(uProbeIndex == 0)
        {
            // Scene teardown owns the sky probe's resources through this array entry.
            ptScene->sbtProbeData[0].tSheenEnvTexture = ptProbe->tSheenEnvTexture;
            ptScene->sbtProbeData[0].uSheenEnvSampler = ptProbe->uSheenEnvSampler;
        }
    }

    // The dirty flag has been applied to every sample; clear it.
    for(uint32_t i = 1; i < uProbeCount; i++)
        pl__renderer_probe_capture(ptScene, ptScene->sbtProbeData[i].tComponentType, ptScene->sbtProbeData[i].tEntity)->tFlags &= ~PL_PROBE_FLAGS_DIRTY;

    // Raw capture textures are shared per resolution: a sample with captured-but-unfinished
    // faces (or pending filtering) must finish before any other sample uses them.
    bool bResumeFound = false;
    for(uint32_t i = 1; i < uProbeCount && !bResumeFound; i++)
    {
        const plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
        if(ptProbe->bBaked)
            continue;
        for(uint32_t j = 0; j < pl_sb_size(ptProbe->sbtSamples); j++)
        {
            const plProbeSample* ptSample = &ptProbe->sbtSamples[j];
            if(ptSample->bFiltering || (ptSample->uDirtyFaces && ptSample->uCurrentFace))
            {
                ptScene->uProbeUpdateIndex = i;
                ptScene->uProbeUpdateSample = j;
                bResumeFound = true;
                break;
            }
        }
    }

    // Round robin over (probe, sample) pairs starting at the resume point. Repeated
    // invalidations queue another cycle; they never rewind an in-progress capture or
    // starve later samples. The start probe is visited twice: from the resume sample
    // first and, after wrapping around, its earlier samples last.
    {
        const uint32_t uStartProbe = ptScene->uProbeUpdateIndex % uProbeCount;
        for(uint32_t k = 0; k <= uProbeCount && ptScene->uScheduledProbe == UINT32_MAX; k++)
        {
            const uint32_t uIndex = (uStartProbe + k) % uProbeCount;
            plEnvironmentProbeData* ptProbe = uIndex == 0 ? &ptScene->tDefaultProbeData : &ptScene->sbtProbeData[uIndex];
            if(ptProbe->bBaked)
                continue;
            const uint32_t uSampleCount = pl_sb_size(ptProbe->sbtSamples);
            const uint32_t uFirst = k == 0 ? ptScene->uProbeUpdateSample : 0;
            const uint32_t uLast = k == uProbeCount ? pl_min(ptScene->uProbeUpdateSample, uSampleCount) : uSampleCount;
            for(uint32_t j = uFirst; j < uLast; j++)
            {
                if(pl__probe_sample_has_work(&ptProbe->sbtSamples[j], ptProbe->bRealtime))
                {
                    ptScene->uScheduledProbe = uIndex;
                    ptScene->uScheduledSample = j;
                    ptScene->uProbeUpdateIndex = uIndex;
                    ptScene->uProbeUpdateSample = j;
                    break;
                }
            }
        }
    }

    pl_sb_reset(ptScene->sbtGPUProbeData);
    pl_sb_reset(ptScene->sbuProbeCandidates);

    pl__renderer_update_sky_probe(ptScene);
    if(ptScene->uScheduledProbe == 0 && !ptScene->tDefaultProbeData.sbtSamples[0].uDirtyFaces && !ptScene->tDefaultProbeData.sbtSamples[0].bFiltering)
    {
        ptScene->uProbeUpdateIndex = 1;
        ptScene->uProbeUpdateSample = 0;
    }

    // Newly captured probes become selectable only after their filtered outputs are
    // complete (for a volume: every sample). Volume samples have no GPU record of their
    // own; shading reaches them through the volume's SH/visibility atlases.
    for(uint32_t i = 1; i < pl_sb_size(ptScene->sbtProbeData); i++)
    {
        plEnvironmentProbeData* ptProbeData = &ptScene->sbtProbeData[i];
        const bool bReady = pl__probe_all_initialized(ptProbeData);
        plProbeCaptureSettings* ptProbe = pl__renderer_probe_capture(ptScene, ptProbeData->tComponentType, ptProbeData->tEntity);
        plTransformComponent* ptProbeTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptProbeData->tEntity);
        plGpuProbe tProbeData = {
            .tPosition              = ptProbeTransform->tTranslation,
            .fRangeSqr              = ptProbe->fRange * ptProbe->fRange,
            .uGGXEnvSampler         = ptProbeData->uGGXEnvSampler,
            .uDiffuseSHSampler      = ptProbeData->uDiffuseSHSampler,
            .uCharlieEnvSampler     = ptProbeData->bBaked && !ptProbeData->uSheenEnvSampler ? ptScene->tDefaultProbeData.uSheenEnvSampler : ptProbeData->uSheenEnvSampler,
            .tMin.xyz               = (plVec3){ptProbeTransform->tTranslation.x - ptProbe->fRange, ptProbeTransform->tTranslation.y - ptProbe->fRange, ptProbeTransform->tTranslation.z - ptProbe->fRange},
            .tMax.xyz               = (plVec3){ptProbeTransform->tTranslation.x + ptProbe->fRange, ptProbeTransform->tTranslation.y + ptProbe->fRange, ptProbeTransform->tTranslation.z + ptProbe->fRange},
            .iMips                  = ptProbeData->iMips,
            .iDiffuse               = ptProbeData->bDiffuse && bReady,
            .iReflection            = ptProbeData->bReflection && bReady,
            .iParallaxCorrection    = (int)(ptProbe->tFlags & PL_PROBE_FLAGS_PARALLAX_CORRECTION_BOX)
        };
        if(ptProbeData->auProbeCount[0])
        {
            const uint32_t* auCount = ptProbeData->auProbeCount;
            tProbeData.iGridX = (int)auCount[0];
            tProbeData.iGridY = (int)auCount[1];
            tProbeData.iGridZ = (int)auCount[2];
            for(uint32_t j = 0; j < 3; j++)
            {
                float fExtent = 0.5f * (float)(auCount[j] - 1) * ptProbeData->tSpacing.d[j];
                tProbeData.tMin.d[j] = ptProbeTransform->tTranslation.d[j] - fExtent;
                tProbeData.tMax.d[j] = ptProbeTransform->tTranslation.d[j] + fExtent;
            }
            const plDiffuseProbeVolumeComponent* ptVolume = gptEcs->get_component(ptScene->ptComponentLibrary, ptProbeData->tComponentType, ptProbeData->tEntity);
            tProbeData.uVisibilitySampler = ptVolume->bVisibility ? ptProbeData->uVisibilitySampler : 0;
            tProbeData.fNormalBias = pl_maxf(0.0f, ptVolume->fNormalBias);
            tProbeData.tMin.w = 2.0f * pl_maxf(1.0f, pl_length_vec3(ptProbeData->tSpacing));
        }
        // Only volume owners and initialized reflection probes are selectable.
        if(tProbeData.iDiffuse || tProbeData.iReflection)
            pl_sb_push(ptScene->sbuProbeCandidates, (uint32_t)pl_sb_size(ptScene->sbtGPUProbeData));
        pl_sb_push(ptScene->sbtGPUProbeData, tProbeData);
    }

    if(pl_sb_size(ptScene->sbtGPUProbeData) > 0)
    {

        plBuffer* ptProbeDataBuffer = gptGfx->get_buffer(ptDevice, ptScene->tGPUProbeDataBuffers);
        memcpy(ptProbeDataBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtGPUProbeData, sizeof(plGpuProbe) * pl_sb_size(ptScene->sbtGPUProbeData));
    }

    pl__renderer_update_object_probes(ptScene);

    // Local probes. The scheduled sample, plus further pending samples of the same diffuse
    // volume up to PL_PROBE_SAMPLES_PER_FRAME, are recorded into one command buffer (one
    // workspace slot each) and submitted once. Reflection probes keep one sample per frame.
    if(ptScene->uScheduledProbe != UINT32_MAX && ptScene->uScheduledProbe > 0 && ptScene->uScheduledProbe < uProbeCount)
    {
        const uint32_t uProbeIndex = ptScene->uScheduledProbe;
        plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[uProbeIndex];
        plProbeCaptureSettings* ptProbeComp = pl__renderer_probe_capture(ptScene, ptProbe->tComponentType, ptProbe->tEntity);
        ptProbe->uActiveSample = ptScene->uScheduledSample;
        if(pl__probe_active_sample(ptProbe)->bFiltering)
        {
            pl__renderer_probe_begin_capture(ptScene, ptProbe, 0);
            pl__renderer_probe_create_environment_map(ptScene, ptProbe, ptProbeComp->uSamples, true, NULL);
            pl__renderer_probe_end_capture(ptScene, ptProbe, uProbeIndex);
        }
        else
        {
            plCommandBuffer* ptCmd = gptGfx->request_command_buffer(ptCmdPool, "probe capture");
            gptGfx->begin_command_recording(ptCmd);
            const uint32_t uBudget = ptProbe->bReflection ? 1 : PL_PROBE_SAMPLES_PER_FRAME;
            const uint32_t uSampleCount = pl_sb_size(ptProbe->sbtSamples);
            bool bInitialFilter = false;
            uint32_t uSampleIndex = ptScene->uScheduledSample;
            for(uint32_t uSlot = 0; uSlot < uBudget; uSlot++)
            {
                ptProbe->uActiveSample = uSampleIndex;
                plProbeSample* ptSample = pl__probe_active_sample(ptProbe);
                pl__renderer_probe_begin_capture(ptScene, ptProbe, uSlot);

                // Diffuse volume samples are small (32 px by default) and their shadows are
                // shared across faces, so they capture every dirty face at once; reflection
                // probes keep spreading faces over frames according to their interval.
                const uint32_t uFaceCount = ptProbe->bReflection ? pl_min(ptSample->uDirtyFaces, pl_max(1u, pl_min(6u, ptProbeComp->uInterval))) : ptSample->uDirtyFaces;
                pl__renderer_probe_record_capture(ptScene, ptProbe, ptProbeComp, ptCmd, uFaceCount);
                ptSample->uCurrentFace = (ptSample->uCurrentFace + uFaceCount) % 6;
                ptSample->uDirtyFaces -= uFaceCount;
                if(ptSample->uDirtyFaces == 0)
                {
                    if(!ptProbe->bReflection)
                    {
                        // Diffuse-only: project SH (and visibility) right away, in this command buffer.
                        pl__renderer_probe_create_environment_map(ptScene, ptProbe, ptProbeComp->uSamples, false, ptCmd);
                        ptSample->bRefreshPending = false;
                    }
                    else if(!ptSample->bInitialized)
                        bInitialFilter = true; // filtered after this command buffer is submitted
                    else
                    {
                        ptSample->bFiltering = true;
                        ptSample->uFilterStep = 0;
                    }
                }
                if(bInitialFilter)
                    break; // keep the workspace handles bound for the filter below
                pl__renderer_probe_end_capture(ptScene, ptProbe, uProbeIndex);

                // next pending sample of this volume
                uint32_t uNext = uSampleIndex + 1;
                while(uNext < uSampleCount && !pl__probe_sample_has_work(&ptProbe->sbtSamples[uNext], ptProbe->bRealtime))
                    uNext++;
                if(uNext >= uSampleCount || ptProbe->sbtSamples[uNext].bFiltering)
                    break;
                uSampleIndex = uNext;
            }
            gptGfx->end_command_recording(ptCmd);
            const plSubmitInfo tSubmitInfo = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            // No CPU wait: every host-visible buffer a capture writes (view, shadow
            // cameras, shadow data) belongs to this frame's workspace slot.
            gptGfx->submit_command_buffer(ptCmd, &tSubmitInfo);
            gptGfx->return_command_buffer(ptCmd);

            if(bInitialFilter)
            {
                pl__renderer_probe_create_environment_map(ptScene, ptProbe, ptProbeComp->uSamples, false, NULL);
                pl__probe_active_sample(ptProbe)->bRefreshPending = false;
                pl__renderer_probe_end_capture(ptScene, ptProbe, uProbeIndex);
            }
        }
    }

    ptScene->tFlags &= ~PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY;

    uint32_t uSamples = 0;
    uint32_t uReady = 0;
    uint32_t uBaked = 0;
    uint32_t uFiltering = 0;
    uint32_t uRealtime = 0;
    for(uint32_t i = 1; i < uProbeCount; i++)
    {
        const plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
        const uint32_t uSampleCount = pl_sb_size(ptProbe->sbtSamples);
        uSamples += uSampleCount;
        if(ptProbe->bBaked)
            uBaked += uSampleCount;
        else
            uRealtime += ptProbe->bRealtime ? uSampleCount : 0;
        for(uint32_t j = 0; j < uSampleCount; j++)
        {
            const plProbeSample* ptSample = &ptProbe->sbtSamples[j];
            uFiltering += ptSample->bFiltering;
            uReady += ptSample->bInitialized && !ptSample->bFiltering && !ptSample->uDirtyFaces && !ptSample->bRefreshPending;
        }
    }
    const plProbeSample* ptSky = &ptScene->tDefaultProbeData.sbtSamples[0];
    bool bSkyPending = ptScene->bProbeRefreshPending || !ptSky->bInitialized || ptSky->bFiltering || ptSky->uDirtyFaces || ptSky->bRefreshPending;
    bool bActive = uReady < uSamples || uRealtime || bSkyPending;
    if(bActive)
    {
        gptScreenLog->add_message_ex((uint64_t)(uintptr_t)ptScene, 3.0, bActive ? PL_COLOR_32_YELLOW : PL_COLOR_32_GREEN, 1.0f, "Probe Capture %s (%s): %u/%u ready, %u baked, %u filtering, %u real time%s", "Active", ptScene->pcName, uReady, uSamples, uBaked, uFiltering, uRealtime, bSkyPending ? " / sky pending" : "");
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] scene bindings & atmosphere resources
//-----------------------------------------------------------------------------

static void
pl__renderer_scene_create_bindgroups(plScene* ptScene)
{
    plBindGroupLayoutHandle tGlobalSceneBindGroupLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene");
    plBindGroupLayoutHandle tSunTransmissionBindGroupLayout1 = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_texture_lut");
    plBindGroupLayoutHandle tSunMultiscatterBindGroupLayout1 = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_multiscatter_lut");

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        // create global bindgroup
        const plBindGroupDesc tGlobalBindGroupDesc = {
            .ptPool      = gptData->ptBindGroupPool,
            .tLayout     = tGlobalSceneBindGroupLayout,
            .pcDebugName = "global bind group"
        };
        ptScene->atSceneBindGroups[i] = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBindGroupDesc);

        const plBindGroupDesc tTransmissionBG1Desc = {
            .tLayout     = tSunTransmissionBindGroupLayout1,
            .pcDebugName = "tSunTransmissionBG1",
            .ptPool      = gptData->ptBindGroupPool
        };
        ptScene->atSunTransmissionBG1[i] = gptGfx->create_bind_group(gptData->ptDevice, &tTransmissionBG1Desc);
        const plBindGroupDesc tMultiscatterBG1Desc = {
            .tLayout     = tSunMultiscatterBindGroupLayout1,
            .pcDebugName = "tSunMultiscatterBG1",
            .ptPool      = gptData->ptBindGroupPool
        };
        ptScene->atSunMultiscatterBG1[i] = gptGfx->create_bind_group(gptData->ptDevice, &tMultiscatterBG1Desc);

        const plBindGroupDesc tSkinBindGroup2Desc = {
            .ptPool      = gptData->ptBindGroupPool,
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skinning_1"),
            .pcDebugName = "skin bind group 2"
        };
        ptScene->atSkinBindGroup1[i] = gptGfx->create_bind_group(gptData->ptDevice, &tSkinBindGroup2Desc);

        const plBindGroupDesc tGlobalBGDesc = {
            .ptPool      = gptData->ptBindGroupPool,
            .tLayout     = ptScene->tShadowGlobalBGLayout,
            .pcDebugName = "temporary global bind group 0"
        };
        ptScene->atShadowBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBGDesc);
    }

    const plBindGroupDesc tSkyLutBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_lut_2"),
        .pcDebugName = "atSkyLutBG2",
        .ptPool      = gptData->ptBindGroupPool
    };
    ptScene->tSkyProbeLutBG2 = gptGfx->create_bind_group(gptData->ptDevice, &tSkyLutBG2Desc);

    const plBindGroupDesc tSkyBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_2"),
        .pcDebugName = "tSkyBG1",
        .ptPool      = gptData->ptBindGroupPool
    };
    ptScene->tSkyProbeBG2 = gptGfx->create_bind_group(gptData->ptDevice, &tSkyBG2Desc);

    const plBindGroupDesc tSkinBindGroupDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skinning_0"),
        .pcDebugName = "skin bind group"
    };
    ptScene->tSkinBindGroup0 = gptGfx->create_bind_group(gptData->ptDevice, &tSkinBindGroupDesc);
}

static void
pl__renderer_scene_update_sky_luts_bindgroups(plScene* ptScene)
{
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        const plBindGroupUpdateData tBGMultiscatterData1 = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptScene->atSunMultiscatterLut[i]},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSunMultiscatterBG1[i], &tBGMultiscatterData1);

        const plBindGroupUpdateData tBGSunTransmissionLut = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptScene->atSunTransmissionLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSunTransmissionBG1[i], &tBGSunTransmissionLut);
    }

    const plBindGroupUpdateData tBGData3 = {
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->tSkyProbeLut},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[0]}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptScene->tSkyProbeBG2, &tBGData3);

    const plBindGroupUpdateData tBGSkyLut = {
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptScene->tSkyProbeLut},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[0]},
            {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunMultiscatterLut[0]}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptScene->tSkyProbeLutBG2, &tBGSkyLut);
}

static void
pl__renderer_scene_update_bindgroups(plScene* ptScene)
{

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        const plBindGroupUpdateData tSkinBGData = {
            .atBufferBindings  = {
                { .uSlot = 0, .tBuffer = ptScene->atDynamicSkinBuffer[i], .szBufferRange = ptScene->tInit.szSkinBufferSize }
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSkinBindGroup1[i], &tSkinBGData);

        // partially update global bindgroup
        const plBindGroupUpdateData tGlobalBindGroupData = {
            .atBufferBindings = {
                { .uSlot = 0, .tBuffer = ptScene->atSceneBuffer[i], .szBufferRange = sizeof(plGpuSceneData) },
                { .uSlot = 1, .tBuffer = ptScene->tStorageBuffer, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tStorageBuffer)->tDesc.szByteSize },
                { .uSlot = 2, .tBuffer = ptScene->atTransformBuffer[i], .szBufferRange = sizeof(plGpuTransform) * ptScene->uTransformCapacity },
                { .uSlot = 3, .tBuffer = ptScene->tMaterialDataBuffer, .szBufferRange = ptScene->tInit.szMaterialBufferSize },
                { .uSlot = PL_PROBE_SELECTION_TABLE_SLOT, .tBuffer = ptScene->atProbeSelectionBuffers[i], .szBufferRange = sizeof(plGpuProbeSelection) * (PL_MAX_PROBE_SELECTION_INDEX + 1) },
            },
            .atSamplerBindings = {
                { .uSlot = 4, .tSampler = gptData->tSamplerLinearClamp },
                { .uSlot = 5, .tSampler = gptData->tSamplerNearestClamp },
                { .uSlot = 6, .tSampler = gptData->tSamplerLinearRepeat },
                { .uSlot = 7, .tSampler = gptData->tSamplerNearestRepeat }
            },
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atSceneBindGroups[i], &tGlobalBindGroupData);

        const plBindGroupUpdateData tShadowBGData = {
            .atBufferBindings = {
                {
                    .tBuffer       = ptScene->atShadowCameraBuffers[i],
                    .uSlot         = 0,
                    .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atShadowCameraBuffers[i])->tDesc.szByteSize
                },
                {
                    .tBuffer       = ptScene->tInstanceBuffer,
                    .uSlot         = 1,
                    .szBufferRange = sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity
                }   
            }
        };

        gptGfx->update_bind_group(gptData->ptDevice, ptScene->atShadowBG[i], &tShadowBGData);
    }

    const plBindGroupUpdateData tBGData0 = {
        .atBufferBindings = {
            { .uSlot = 0, .tBuffer = ptScene->tStorageBuffer, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tStorageBuffer)->tDesc.szByteSize},
            { .uSlot = 1, .tBuffer = ptScene->tVertexBuffer,  .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tVertexBuffer)->tDesc.szByteSize}
        },
        .atSamplerBindings = {
             { .uSlot = 2, .tSampler = gptData->tSamplerLinearRepeat}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptScene->tSkinBindGroup0, &tBGData0);

    pl__renderer_scene_update_sky_luts_bindgroups(ptScene);
}

static void
pl__renderer_scene_create_sky_luts_textures(plScene* ptScene, const plRendererSkyOptions* ptOptions)
{
    plDevice* ptDevice = gptData->ptDevice;
    if(gptGfx->is_texture_valid(ptDevice, ptScene->atSunTransmissionLut[0]))
    {
        gptGfx->queue_texture_for_deletion(ptDevice, ptScene->tSkyProbeLut);
        for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        {
            gptGfx->queue_texture_for_deletion(ptDevice, ptScene->atSunTransmissionLut[i]);
            gptGfx->queue_texture_for_deletion(ptDevice, ptScene->atSunMultiscatterLut[i]);
        }
    }

    const plTextureDesc tSunTransmissionLutDesc = {
        .tDimensions = { .xy = ptOptions->tTransmissionLutResolution, 1},
        .eFormat     = PL_FORMAT_R11G11B10_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tSunTransmissionLut"
    };

    const plTextureDesc tSunMultiscatterLutDesc = {
        .tDimensions = { .xy = ptOptions->tMultiscatterLutResolution, 1},
        .eFormat     = PL_FORMAT_R11G11B10_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tSunMultiscatterLut"
    };

    const plTextureDesc tSkyLutDesc = {
        .tDimensions = { .xy = ptOptions->tSkyLutResolution, 1},
        .eFormat     = PL_FORMAT_R11G11B10_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tSkyLut"
    };
    
    gptStarter->create_texture(&tSkyLutDesc, NULL, 0, &ptScene->tSkyProbeLut);
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->create_texture(&tSunTransmissionLutDesc, NULL, 0, &ptScene->atSunTransmissionLut[i]);
        gptStarter->create_texture(&tSunMultiscatterLutDesc, NULL, 0, &ptScene->atSunMultiscatterLut[i]);
        ptScene->abSunTransmissionLutDirty[i] = true; // new textures have no contents yet
    }
}

//-----------------------------------------------------------------------------
// [SECTION] shader layouts & pipeline creation
//-----------------------------------------------------------------------------

static void
pl__renderer_scene_create_bindgroup_layouts(plScene* ptScene)
{
    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "cube_filter_set_0",
            .atTextureBindings = {
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
            .atSamplerBindings= {
                {.uSlot = 0, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "cube_filter_set_1",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 3, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 4, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 5, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "panorama_to_cubemap",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 3, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 4, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 5, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 6, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "panorama_to_cubemap", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "shadow",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "shadow", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "view",
            .atTextureBindings = {
                {.uSlot = 9, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT}
            },
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_UNIFORM, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_UNIFORM, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_BUFFER_BINDING_TYPE_UNIFORM, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 3, .eType = PL_BUFFER_BINDING_TYPE_UNIFORM, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 4, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 5, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 6, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 7, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 8, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_COMPUTE},
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "view", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "scene",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 2, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 3, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = PL_PROBE_SELECTION_TABLE_SLOT, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_FRAGMENT},
            },
            .atSamplerBindings= {
                {.uSlot = 4, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 5, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 6, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 7, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX}
            },
            .atTextureBindings = {
                {.uSlot = PL_MAX_BINDLESS_TEXTURE_SLOT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .uDescriptorCount = PL_MAX_BINDLESS_TEXTURES, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE},
                {.uSlot = PL_MAX_BINDLESS_CUBE_TEXTURE_SLOT, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .uDescriptorCount = PL_MAX_BINDLESS_TEXTURES, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX | PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "scene", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "sky_2",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "sky_2", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "skinning_0",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
            },
            .atSamplerBindings= {
                {.uSlot = 2, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "skinning_0", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "skinning_1",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "skinning_1", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "sky_lut_2",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "sky_lut_2", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "deferred_lighting_2",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT, .eStages = PL_SHADER_STAGE_FRAGMENT},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT, .eStages = PL_SHADER_STAGE_FRAGMENT},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT, .eStages = PL_SHADER_STAGE_FRAGMENT},
                {.uSlot = 3, .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT, .eStages = PL_SHADER_STAGE_FRAGMENT}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName       = "ssgi",
            .atSamplerBindings = {{.uSlot = 6, .eStages = PL_SHADER_STAGE_COMPUTE}}
        };
        for(uint32_t i = 0; i < 6; i++)
        {
            tDesc.atTextureBindings[i] = (plTextureBinding){.uSlot = i, .eType = i == 0 ? PL_TEXTURE_BINDING_TYPE_STORAGE : PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE};
            }
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "ssgi", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "bloom downsample",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
            .atSamplerBindings= {
                {.uSlot = 2, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample", tHandle);
    }

    {
        const plBindGroupLayoutDesc tOceanDesc = {
            .pcDebugName = "ocean FFT",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
            .atTextureBindings = {
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tOceanLayout = gptGfx->create_bind_group_layout(gptData->ptDevice, &tOceanDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "ocean_fft", tOceanLayout);
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "ambient occlusion",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 3, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
            .atSamplerBindings = {{.uSlot = 5, .eStages = PL_SHADER_STAGE_COMPUTE}}
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "ao", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "bloom upsample",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
            .atSamplerBindings= {
                {.uSlot = 3, .eStages = PL_SHADER_STAGE_COMPUTE}
            },
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "bloom_upsample", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "tonemap",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "tonemap", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "jfa 0",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "jfa_0", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "jfa 1",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "jfa_1", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "aerial_luts",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "cloud_lowres",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "cloud_lowres", tHandle);
        tDesc.pcDebugName = "cloud_temporal";
        tDesc.atTextureBindings[2].eType = PL_TEXTURE_BINDING_TYPE_SAMPLED;
        tDesc.atTextureBindings[3] = tDesc.atTextureBindings[1];
        tDesc.atTextureBindings[3].uSlot = 3;
        tDesc.atTextureBindings[4] = tDesc.atTextureBindings[1];
        tDesc.atTextureBindings[4].uSlot = 4;
        tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "cloud_temporal", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "gbuffer_fill_1",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX},
                {.uSlot = 7, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_FRAGMENT}
            },
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "skybox_2",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_FRAGMENT | PL_SHADER_STAGE_VERTEX}
            },
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "skybox_2", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "sky_multiscatter_lut",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "sky_multiscatter_lut", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "simple_buffer_lut",
            .atBufferBindings = {
                {.uSlot = 0, .eType = PL_BUFFER_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE }
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "simple_buffer_lut", tHandle);
    }

    {
        plBindGroupLayoutDesc tDesc = {
            .pcDebugName = "simple_texture_lut",
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
            }
        };
        plBindGroupLayoutHandle tHandle = gptGfx->create_bind_group_layout(gptData->ptDevice, &tDesc);
        gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "simple_texture_lut", tHandle);
    }
}

static void
pl__renderer_scene_create_compute_shaders(plScene* ptScene)
{
    plDevice* ptDevice = gptData->ptDevice;

    plShaderOptions tOriginalOptions = *gptShader->get_options();

    plShaderOptions tNewDefaultShaderOptions = {
        .eOptimizationLevel = PL_RENDERER_SHADER_OPTIMIZATION,
        .apcIncludeDirectories = {
            "../shaders/"
        },
        .apcDirectories = {
            "../shaders/"
        },
        .eFlags = PL_SHADER_FLAGS_AUTO_OUTPUT
            #ifdef PL_CONFIG_DEBUG
                | PL_SHADER_FLAGS_INCLUDE_DEBUG | PL_SHADER_FLAGS_ALWAYS_COMPILE
            #endif

    };
    gptShader->set_options(&tNewDefaultShaderOptions);

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName        = "ocean_fft",
            .tShader            = gptShader->load_glsl("pl_ocean_fft.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_fft"))->tDesc}
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "ocean_fft", &tDesc);
    }
    {
        plComputeShaderDesc tClusterDesc = {
            .pcDebugName = "cluster_lights",
            .tShader = gptShader->load_glsl("pl_cluster_lights.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cluster_lights", &tClusterDesc);
    }

    {
        int aiPlaceHolder[3] = {0};
        plComputeShaderDesc tDesc = {
            .pcDebugName = "panorama_to_cubemap",
            .tShader = gptShader->load_glsl("pl_panorama_to_cubemap.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "panorama_to_cubemap"))->tDesc,
            },
            .atConstants = {
                { .eType = PL_DATA_TYPE_INT },
                { .eType = PL_DATA_TYPE_INT },
                { .eType = PL_DATA_TYPE_INT }
            },
            .pTempConstantData = aiPlaceHolder
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "panorama_to_cubemap", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "jumpfloodalgo",
            .tShader = gptShader->load_glsl("pl_jumpfloodalgo.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "jfa_0"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "jumpfloodalgo", &tDesc);
    }

    {
        const char* apcNames[] = {"ssgi_trace", "ssgi_apply"};
        const char* apcFiles[] = {"pl_ssgi_trace.comp", "pl_ssgi_apply.comp"};
        for(uint32_t i = 0; i < 2; i++)
        {
            plComputeShaderDesc tDesc = {
                .pcDebugName = apcNames[i],
                .tShader = gptShader->load_glsl(apcFiles[i], "main", NULL, NULL),
                .atBindGroupLayouts = {
                    gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ssgi"))->tDesc
                }
            };
            gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, apcNames[i], &tDesc);
        }
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "bloom_apply",
            .tShader = gptShader->load_glsl("pl_bloom_apply.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "bloom_apply", &tDesc);
    }

    {
        const char* apcNames[] = {"ao_depth", "ao_evaluate", "ao_apply"};
        const char* apcFiles[] = {"pl_ao_depth.comp", "pl_ao_evaluate.comp", "pl_ao_apply.comp"};
        for(uint32_t i = 0; i < 3; i++)
        {
            plComputeShaderDesc tDesc = {
                .pcDebugName = apcNames[i],
                .tShader = gptShader->load_glsl(apcFiles[i], "main", NULL, NULL),
                .atBindGroupLayouts = {
                    gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ao"))->tDesc
                }
            };
            gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, apcNames[i], &tDesc);
        }
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "bloom_downsample",
            .tShader = gptShader->load_glsl("pl_bloom_downsample.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "bloom_downsample", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "bloom_upsample",
            .tShader = gptShader->load_glsl("pl_bloom_upsample.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_upsample"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "bloom_upsample", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "brdf_lut",
            .tShader = gptShader->load_glsl("pl_brdf_lut.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_buffer_lut"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "brdf_lut", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cloud_shadow",
            .tShader = gptShader->load_glsl("pl_cloud_shadow.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_texture_lut"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cloud_shadow", &tDesc);
    }
    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "sky_transmission_lut",
            .tShader = gptShader->load_glsl("pl_sky_transmission_lut.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_texture_lut"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "sky_transmission_lut", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "sky_multiscatter_lut",
            .tShader = gptShader->load_glsl("pl_sky_multiscatter_lut.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_multiscatter_lut"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "sky_multiscatter_lut", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "sky_lut",
            .tShader = gptShader->load_glsl("pl_sky_lut.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_lut_2"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "sky_lut", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "sky_aerial_lut",
            .tShader = gptShader->load_glsl("pl_sky_aerial_lut.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "sky_aerial_lut", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cloud_lowres",
            .tShader = gptShader->load_glsl("pl_cloud_lowres.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cloud_lowres"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cloud_lowres", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cloud_temporal",
            .tShader = gptShader->load_glsl("pl_cloud_temporal.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cloud_temporal"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cloud_temporal", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cloud_composite",
            .tShader = gptShader->load_glsl("pl_cloud_composite.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cloud_composite", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "clouds",
            .tShader = gptShader->load_glsl("pl_clouds.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "clouds", &tDesc);
    }
    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "sky_aerial",
            .tShader = gptShader->load_glsl("pl_sky_aerial.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"))->tDesc,
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "sky_aerial", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cube_filter_specular",
            .tShader = gptShader->load_glsl("pl_cube_filter_specular.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cube_filter_specular", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cube_mip",
            .tShader = gptShader->load_glsl("pl_cube_mip.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cube_mip", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "probe_visibility",
            .tShader = gptShader->load_glsl("pl_probe_visibility.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "probe_visibility", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cube_filter_diffuse",
            .tShader = gptShader->load_glsl("pl_cube_filter_diffuse.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cube_filter_diffuse", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "cube_filter_sheen",
            .tShader = gptShader->load_glsl("pl_cube_filter_sheen.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "cube_filter_set_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "cube_filter_sheen", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "skinning",
            .tShader = gptShader->load_glsl("pl_skinning.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skinning_0"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skinning_1"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "skinning", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "tonemap",
            .tShader = gptShader->load_glsl("pl_tonemap.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "tonemap"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "tonemap", &tDesc);
    }

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName = "fxaa",
            .tShader = gptShader->load_glsl("pl_fxaa.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "bloom_downsample"))->tDesc
            }
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "fxaa", &tDesc);
    }

    gptShader->set_options(&tOriginalOptions);
}

static void
pl__renderer_scene_create_shaders(plScene* ptScene)
{
    plDevice* ptDevice = gptData->ptDevice;

    plShaderOptions tOriginalOptions = *gptShader->get_options();

    plShaderOptions tNewDefaultShaderOptions = {
        .eOptimizationLevel = PL_RENDERER_SHADER_OPTIMIZATION,
        .apcIncludeDirectories = {
            "../shaders/"
        },
        .apcDirectories = {
            "../shaders/"
        },
        .eFlags = PL_SHADER_FLAGS_AUTO_OUTPUT
            #ifdef PL_CONFIG_DEBUG
                | PL_SHADER_FLAGS_INCLUDE_DEBUG | PL_SHADER_FLAGS_ALWAYS_COMPILE
            #endif

    };
    gptShader->set_options(&tNewDefaultShaderOptions);


    {
        plShaderDesc tDesc = {
            .pcDebugName     = "skybox",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_skybox.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skybox_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "skybox", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "jumpfloodalgo2",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_jumpfloodalgo.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "jfa_1"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tPostProcessAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "jumpfloodalgo2", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "sky",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_sky.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "sky", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "gbuffer_fill",
            .tVertexShader   = gptShader->load_glsl("pl_gbuffer_fill.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_gbuffer_fill.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_NONE},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "gbuffer_fill", &tDesc);
        int iFoliage = 0;
        tDesc.pcDebugName = "ao_forward";
        tDesc.tVertexShader = gptShader->load_glsl("pl_forward.vert", "main", NULL, NULL);
        tDesc.tFragmentShader = gptShader->load_glsl("pl_ao_forward.frag", "main", NULL, NULL);
        tDesc.atBindGroupLayouts[1] = gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc;
        tDesc.tGraphicsState.bDepthWriteEnabled = true;
        tDesc.tGraphicsState.eDepthMode = PL_COMPARE_MODE_GREATER_OR_EQUAL;
        tDesc.atFragmentConstants[0].eType = PL_DATA_TYPE_INT;
        tDesc.pFragmentTempConstantData = &iFoliage;
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "ao_forward", &tDesc);
    }

    {
        int iDataHolder = 0;
        plShaderDesc tDesc = {
            .pcDebugName     = "gbuffer_fill_debug",
            .tVertexShader   = gptShader->load_glsl("pl_gbuffer_fill.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_gbuffer_fill_debug.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atFragmentConstants = {
                { .eType = PL_DATA_TYPE_INT }
            },
            .atBlendStates = {
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_NONE},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                {.bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"))->tDesc
            },
            .pFragmentTempConstantData = &iDataHolder,
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "gbuffer_fill_debug", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "foliage",
            .tVertexShader   = gptShader->load_glsl("pl_forward.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_forward_foliage.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL, // AO prepass may already own this depth.
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "foliage", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "forward",
            .tVertexShader   = gptShader->load_glsl("pl_forward.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_forward.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    // Source-over alpha: keep an opaque scene opaque beneath transparency.
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "forward", &tDesc);
    }

    {
        int iPlaceHolder = 0;
        plShaderDesc tDesc = {
            .pcDebugName     = "forward_debug",
            .tVertexShader   = gptShader->load_glsl("pl_forward.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_forward_debug.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atFragmentConstants = {
                { .eType = PL_DATA_TYPE_INT }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    // Source-over alpha: keep an opaque scene opaque beneath transparency.
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc
            },
            .pFragmentTempConstantData = &iPlaceHolder,
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "forward_debug", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "probe_debug",
            .tVertexShader   = gptShader->load_glsl("pl_probe_debug.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_probe_debug.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled = true,
                .eDepthMode         = PL_COMPARE_MODE_GREATER,
                .eCullMode          = PL_CULL_MODE_NONE
            },
            .atBlendStates = {
                {.uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "probe_debug", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "grid",
            .tVertexShader   = gptShader->load_glsl("pl_grid.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_grid.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_GREATER,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    // Source-over alpha: keep an opaque scene opaque beneath transparency.
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                }
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "grid", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "transmission",
            .tVertexShader   = gptShader->load_glsl("pl_forward.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_forward.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tTransparentAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "transmission", &tDesc);
        int aiWaterConstants[] = {-1, -1, 7, -1, -1, -1};
        for(uint32_t i = 0; i < PL_ARRAYSIZE(aiWaterConstants); i++)
            tDesc.atFragmentConstants[i].eType = PL_DATA_TYPE_INT;
        tDesc.pFragmentTempConstantData = aiWaterConstants;
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "water", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName   = "uvmap",
            .tVertexShader = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_uvmap.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = true,
                .eStencilMode        = PL_COMPARE_MODE_LESS,
                .uStencilRef         = 128,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL }
            },
            .tRenderAttachmentInfo = gptData->tUVAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "uvmap", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "picking",
            .tVertexShader   = gptShader->load_glsl("pl_picking.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_picking.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
                .eCullMode           = PL_CULL_MODE_CULL_BACK,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tPickAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "picking", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName   = "shadow",
            .tVertexShader = gptShader->load_glsl("pl_shadow.vert", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = true,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "shadow"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDepthAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "shadow", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "alphashadow",
            .tVertexShader   = gptShader->load_glsl("pl_shadow.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_shadow.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = true,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eColorOp =        PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                    .eAlphaOp =        PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "shadow"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDepthAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "alphashadow", &tDesc);
    }

    {
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_probe.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_ONE,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_R | PL_COLOR_WRITE_MASK_G | PL_COLOR_WRITE_MASK_B
                },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting_sun",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_sun.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {
                    .bBlendEnabled = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_ONE,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp =        PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp =        PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_R | PL_COLOR_WRITE_MASK_G | PL_COLOR_WRITE_MASK_B
                },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_sun", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting_directional",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_directional.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atBlendStates = {
                {
                    .bBlendEnabled = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_ONE,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp =        PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp =        PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_R | PL_COLOR_WRITE_MASK_G | PL_COLOR_WRITE_MASK_B
                },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_directional", &tDesc);
        tDesc.pcDebugName = "deferred_lighting_clustered";
        tDesc.tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_clustered.frag", "main", NULL, NULL);
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_clustered", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting_spot",
            .tVertexShader   = gptShader->load_glsl("pl_deferred_lighting_spot.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_spot.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_LESS,
                .eCullMode           = PL_CULL_MODE_CULL_FRONT,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_ONE,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_R | PL_COLOR_WRITE_MASK_G | PL_COLOR_WRITE_MASK_B
                }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_spot", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting_point",
            .tVertexShader   = gptShader->load_glsl("pl_deferred_lighting_point.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_point.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_LESS,
                .eCullMode           = PL_CULL_MODE_CULL_FRONT,
                .bWireframe          = false,
                .bDepthClampEnabled  = true,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp =        PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp =        PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_R | PL_COLOR_WRITE_MASK_G | PL_COLOR_WRITE_MASK_B
                },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_point", &tDesc);
    }

   {
        int aiPlaceHolder[2] = {0};
        plShaderDesc tDesc = {
            .pcDebugName     = "deferred_lighting_debug",
            .tVertexShader   = gptShader->load_glsl("pl_full_screen.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_deferred_lighting_debug.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = false,
                .eDepthMode          = PL_COMPARE_MODE_ALWAYS,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 }
                    }
                }
            },
            .atFragmentConstants = {
                { .eType = PL_DATA_TYPE_INT },
                { .eType = PL_DATA_TYPE_INT }
            },
            .atBlendStates = {
                {
                    .bBlendEnabled   = true,
                    .eSrcColorFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstColorFactor = PL_BLEND_FACTOR_ONE,
                    .eColorOp        = PL_BLEND_OP_ADD,
                    .eSrcAlphaFactor = PL_BLEND_FACTOR_SRC_ALPHA,
                    .eDstAlphaFactor = PL_BLEND_FACTOR_ONE,
                    .eAlphaOp        = PL_BLEND_OP_ADD,
                    .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL
                },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 },
                { .bBlendEnabled = false, .uColorWriteMask = 0 }
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"))->tDesc
            },
            .pFragmentTempConstantData = aiPlaceHolder,
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "deferred_lighting_debug", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName     = "terrain",
            .tVertexShader   = gptShader->load_glsl("pl_terrain.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_terrain.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER,
                .eCullMode           = PL_CULL_MODE_CULL_BACK,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 }
                    }
                }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_NONE },
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "terrain", &tDesc);
    }

   {
        int iDataHolder = 0;
        plShaderDesc tDesc = {
            .pcDebugName     = "terrain_debug",
            .tVertexShader   = gptShader->load_glsl("pl_terrain.vert", "main", NULL, NULL),
            .tFragmentShader = gptShader->load_glsl("pl_terrain_debug.frag", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = false,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 }
                    }
                }
            },
            .atFragmentConstants = {
                { .eType = PL_DATA_TYPE_INT }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_NONE },
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL},
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .pFragmentTempConstantData = &iDataHolder,
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDeferredLightingAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "terrain_debug", &tDesc);
    }

   {
        plShaderDesc tDesc = {
            .pcDebugName   = "terrain_shadow",
            .tVertexShader = gptShader->load_glsl("pl_terrain_shadow.vert", "main", NULL, NULL),
            .tGraphicsState = {
                .bDepthWriteEnabled  = true,
                .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
                .eCullMode           = PL_CULL_MODE_NONE,
                .bWireframe          = false,
                .bDepthClampEnabled  = true,
                .bStencilTestEnabled = false,
                .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
                .uStencilRef         = 0xff,
                .uStencilMask        = 0xff,
                .eStencilOpFail      = PL_STENCIL_OP_KEEP,
                .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
                .eStencilOpPass      = PL_STENCIL_OP_KEEP
            },
            .atVertexBufferLayouts = {
                {
                    .atAttributes = {
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT3 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 },
                        {.eFormat = PL_VERTEX_FORMAT_FLOAT2 }
                    }
                }
            },
            .atBlendStates = {
                { .bBlendEnabled = false, .uColorWriteMask = PL_COLOR_WRITE_MASK_ALL}
            },
            .atBindGroupLayouts = {
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "scene"))->tDesc,
                gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "shadow"))->tDesc
            },
            .tRenderAttachmentInfo = gptData->tDepthAttachmentInfo
        };
        gptShaderLibrary->register_shader(ptScene->ptShaderLibrary, "terrain_shadow", &tDesc);
    }

    gptShader->set_options(&tOriginalOptions);
}

//-----------------------------------------------------------------------------
// [SECTION] scene textures, buffers & BRDF LUT
//-----------------------------------------------------------------------------

static void
pl__renderer_scene_create_textures(plScene* ptScene)
{
    ptScene->tSceneData.tCloudShadowCenter.w = -1.0f;

    // shadow atlas
    const plTextureDesc tShadowDepthTextureDesc = {
        .tDimensions   = {(float)ptScene->uShadowAtlasResolution, (float)ptScene->uShadowAtlasResolution, 1},
        .eFormat       = PL_FORMAT_D16_UNORM,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "point and spot shadow atlas"
    };
    gptStarter->create_texture(&tShadowDepthTextureDesc, NULL, 0, &ptScene->tShadowTexture);
    
    // sun shadow atlas
    const plTextureDesc tSunShadowDepthTextureDesc = {
        .tDimensions   = {(float)ptScene->uSunShadowAtlasResolution, (float)ptScene->uSunShadowAtlasResolution, 1},
        .eFormat       = PL_FORMAT_D16_UNORM,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "sun and directional shadow atlas"
    };
    gptStarter->create_texture(&tSunShadowDepthTextureDesc, NULL, 0, &ptScene->tSunShadowTexture);
    
    // brdf lut
    const plTextureDesc tLutTextureDesc = {
        .tDimensions = {(float)1024, (float)1024, 1},
        .eFormat     = PL_FORMAT_R32G32B32A32_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tBrdfLutTexture"
    };
    gptStarter->create_texture(&tLutTextureDesc, NULL, 0, &ptScene->tBrdfLutTexture);

    // Bootstrap uses authored options; there may not have been a scene preparation yet.
    const plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);
    pl__renderer_scene_create_sky_luts_textures(ptScene, &ptSettings->tSky);
}

static void
pl__renderer_scene_create_buffers(plScene* ptScene)
{
    const plBufferDesc tIndexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_INDEX | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = ptScene->tInit.szIndexBufferSize,
        .pcDebugName = "index buffer"
    };

    const plBufferDesc tVertexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_VERTEX | PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = ptScene->tInit.szVertexBufferSize,
        .pcDebugName = "vertex buffer"
    };

    const plBufferDesc tStorageBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = ptScene->tInit.szDataBufferSize,
        .pcDebugName = "storage buffer"
    };

    const plBufferDesc tMaterialDataBufferDesc = {
        .eUsage    = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize = ptScene->tInit.szMaterialBufferSize,
        .pcDebugName = "material buffer"
    };

    gptStarter->create_buffer(&tIndexBufferDesc, NULL, &ptScene->tIndexBuffer);
    gptStarter->create_buffer(&tVertexBufferDesc, NULL, &ptScene->tVertexBuffer);
    gptStarter->create_buffer(&tStorageBufferDesc, NULL, &ptScene->tStorageBuffer);
    gptStarter->create_buffer(&tMaterialDataBufferDesc, NULL, &ptScene->tMaterialDataBuffer);

    gptStarter->get_staging_buffer(4096, &ptScene->tGPUProbeDataBuffers, "probe buffer");
    gptStarter->get_staging_buffer(sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity, &ptScene->tInstanceBuffer, "instance");
    
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->get_staging_buffer(sizeof(plGpuSceneData), &ptScene->atSceneBuffer[i], "scene buffer");
        gptStarter->get_staging_buffer(PL_MAX_LIGHTS * sizeof(plGpuPointLightShadow), &ptScene->atPointLightShadowDataBuffer[i], "point shadow buffer");
        gptStarter->get_staging_buffer(PL_MAX_LIGHTS * sizeof(plGpuSpotLightShadow), &ptScene->atSpotLightShadowDataBuffer[i], "spot shadow buffer");
        gptStarter->get_staging_buffer(4096, &ptScene->atShadowCameraBuffers[i], "shadow camera buffer");
        gptStarter->get_staging_buffer(ptScene->tInit.szSkinBufferSize, &ptScene->atDynamicSkinBuffer[i], "joint buffer");

        gptStarter->get_staging_buffer(sizeof(plGpuPointLight) * PL_MAX_LIGHTS, &ptScene->atPointLightBuffer[i], "point light");
        gptStarter->get_staging_buffer(sizeof(plGpuSpotLight) * PL_MAX_LIGHTS, &ptScene->atSpotLightBuffer[i], "spot light");
        gptStarter->get_staging_buffer(sizeof(plGpuDirectionLight) * PL_MAX_LIGHTS, &ptScene->atDirectionLightBuffer[i], "direction light");
        gptStarter->get_staging_buffer(sizeof(plGpuProbeSelection) * (PL_MAX_PROBE_SELECTION_INDEX + 1), &ptScene->atProbeSelectionBuffers[i], "probe selections");
        gptStarter->get_staging_buffer(sizeof(plGpuTransform) * ptScene->uTransformCapacity, &ptScene->atTransformBuffer[i], "transform");
        
    }

    // Packed RGBA16F probe output; buffer zero also serves the RGBA32F BRDF LUT.
    for(uint32_t i = 0; i < 6; i++)
    {
        const size_t uMaxFaceSize = ((size_t)1024 * (size_t)1024) * 4 * (i == 0 ? sizeof(float) : sizeof(uint16_t));

        const plBufferDesc tInputBufferDesc = {
            .eUsage    = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
            .szByteSize = uMaxFaceSize,
            .pcDebugName = "filter buffers"
        };
        gptStarter->create_buffer(&tInputBufferDesc, NULL, &ptScene->atFilterWorkingBuffers[i]);
    }
}

static void
pl__renderer_scene_create_brdf_lut(plScene* ptScene)
{
    const plBindGroupDesc tBrdfBGSet1Desc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "simple_buffer_lut"),
        .pcDebugName = "brdf_lut_set_1"
    };
    plBindGroupHandle tBrdfBGSet1 = gptGfx->create_bind_group(gptData->ptDevice, &tBrdfBGSet1Desc);
    
    const size_t uFaceSize = ((size_t)1024 * (size_t)1024) * 4 * sizeof(float);

    const plBindGroupUpdateData tBrdfBGSet1Data = {
        .atBufferBindings = {
            { .uSlot = 0, .tBuffer = ptScene->atFilterWorkingBuffers[0], .szBufferRange = uFaceSize}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, tBrdfBGSet1, &tBrdfBGSet1Data);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tBrdfBGSet1);

    plComputeShaderHandle tBrdfLutShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "brdf_lut", NULL);
    
    const plDispatch tDispach0 = {
        .uGroupCountX     = (uint32_t)1024 / 16,
        .uGroupCountY     = (uint32_t)1024 / 16,
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 16,
        .uThreadPerGroupY = 16,
        .uThreadPerGroupZ = 1
    };

    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plTimelineSemaphore* ptSemaphore = gptStarter->get_current_timeline_semaphore();

    plCommandBuffer* ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "BRDF LUT integration");
    gptGfx->begin_command_recording(ptCommandBuffer);

    gptData->tCurrentDynamicDataBlock = gptGfx->allocate_dynamic_data_block(gptData->ptDevice);

    plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(plGpuDynFilterSpec));
    plGpuDynFilterSpec* ptDynamicData = (plGpuDynFilterSpec*)tDynamicBinding.pcData;
    ptDynamicData->iResolution = 1024;
    ptDynamicData->fRoughness = 0.0f;
    ptDynamicData->iSampleCount = (int)1024;
    ptDynamicData->iWidth = 0;
    ptDynamicData->fLodBias = 0.0f;
    ptDynamicData->iCurrentMipLevel = 0;

    const plPassResources tPassResources = {
        .atBuffers = {
            {
                .tHandle = ptScene->atFilterWorkingBuffers[0],
                .eStages = PL_SHADER_STAGE_COMPUTE,
                .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                .eUsage = PL_BUFFER_USAGE_STORAGE
            }
        }
    };

    gptGfx->begin_compute_pass(ptCommandBuffer, &tPassResources);
    gptGfx->bind_compute_bind_groups(ptCommandBuffer, tBrdfLutShader, 0, 1, &tBrdfBGSet1, 1, &tDynamicBinding);
    gptGfx->bind_compute_shader(ptCommandBuffer, tBrdfLutShader);
    gptGfx->dispatch(ptCommandBuffer, 1, &tDispach0);
    gptGfx->end_compute_pass(ptCommandBuffer);

    gptGfx->end_command_recording(ptCommandBuffer);

    const plSubmitInfo tSubmitInfo0 = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {ptSemaphore},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {ptSemaphore},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo0);
    gptGfx->wait_on_command_buffer(ptCommandBuffer);
    gptGfx->return_command_buffer(ptCommandBuffer);

    ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "BRDF LUT texture upload");
    gptGfx->begin_command_recording(ptCommandBuffer);
    gptGfx->begin_compute_pass(ptCommandBuffer, NULL);

    const plBufferImageCopy tBufferImageCopy0 = {
        .uImageWidth = 1024,
        .uImageHeight = 1024,
        .uImageDepth = 1,
        .uLayerCount = 1,
        .szBufferOffset = 0,
        .uBaseArrayLayer = 0,
    };
    gptGfx->copy_buffer_to_texture(ptCommandBuffer, ptScene->atFilterWorkingBuffers[0], ptScene->tBrdfLutTexture, 1, &tBufferImageCopy0);
    gptGfx->end_compute_pass(ptCommandBuffer);
    gptGfx->end_command_recording(ptCommandBuffer);
    const plSubmitInfo tSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {ptSemaphore},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {ptSemaphore},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCommandBuffer, &tSubmitInfo);
    gptGfx->wait_on_command_buffer(ptCommandBuffer);
    gptGfx->return_command_buffer(ptCommandBuffer);
}

//-----------------------------------------------------------------------------
// [SECTION] view resources & bindings
//-----------------------------------------------------------------------------

static void
pl__renderer_view_create_sky_luts_textures(plView* ptView, const plRendererSkyOptions* ptOptions)
{
    plDevice* ptDevice = gptData->ptDevice;

    if(gptGfx->is_texture_valid(ptDevice, ptView->tAtmosphere.atSkyViewLut[0]))
    {
        for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        {
            gptGfx->queue_texture_for_deletion(ptDevice, ptView->tAtmosphere.atSkyViewLut[i]);
            gptGfx->queue_texture_for_deletion(ptDevice, ptView->tAtmosphere.atAerialLut[i]);
        }
    }

    const plTextureDesc tSkyLutDesc = {
        .tDimensions = { .xy = ptOptions->tSkyLutResolution, 1},
        .eFormat     = PL_FORMAT_R11G11B10_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tSkyLut"
    };

    const plTextureDesc tAerialLutDesc = {
        .tDimensions = ptOptions->tAerialLutResolution,
        .eFormat     = PL_FORMAT_R16G16B16A16_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_3D,
        .eUsage      = PL_TEXTURE_USAGE_STORAGE | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "tAerialLut"
    };

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->create_texture(&tSkyLutDesc, NULL, 0, &ptView->tAtmosphere.atSkyViewLut[i]);
        gptStarter->create_texture(&tAerialLutDesc, NULL, 0, &ptView->tAtmosphere.atAerialLut[i]);
    }
}

static void
pl__renderer_view_create_textures(plView* ptView)
{
    // Creation/growth path: retire replaced images, invalidate dependent history,
    // and reserve margin beyond the active viewport. The caller refreshes bindings afterward.


    plDevice* ptDevice = gptData->ptDevice;
    pl__renderer_release_ssgi_texture(ptView);
    plVec3 tNewDimensions = {ptView->tTargetSize.x + 300.0f, ptView->tTargetSize.y + 300.0f, 1};

    if(gptGfx->is_texture_valid(ptDevice, ptView->tRawOutputTexture))
    {
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tRawOutputTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tAlbedoTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tNormalTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tAOMetalRoughnessTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tAO.tResult);
        pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tContactShadowDepthTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tContactShadowDepthTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tDepthTexture);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tOutline.tMaskTexture0);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tOutline.tMaskTexture1);
        gptGfx->queue_texture_for_deletion(ptDevice, ptView->tFinalTexture);
        pl__cloud_release_low_resolution(ptView);

        if(gptGfx->is_texture_valid(ptDevice, ptView->tTransmissionTexture))
        {
            pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionTexture);
            pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionDepthTexture);
            gptGfx->queue_texture_for_deletion(ptDevice, ptView->tTransmissionTexture);
            const plTextureDesc tRawOutput2TextureDesc = {
                .tDimensions   = tNewDimensions,
                .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
                .uLayers       = 1,
                .uMips         = 0,
                .eType         = PL_TEXTURE_TYPE_2D,
                .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_STORAGE,
                .pcDebugName = "transmission color snapshot"
            };
            gptStarter->create_texture(&tRawOutput2TextureDesc, NULL, 0, &ptView->tTransmissionTexture);
            gptGfx->queue_texture_for_deletion(ptDevice, ptView->tTransmissionDepthTexture);
            const plTextureDesc tDepthCopyDesc = {
                .tDimensions = tNewDimensions,
                .eFormat     = PL_FORMAT_D32_FLOAT_S8_UINT,
                .uLayers     = 1,
                .uMips       = 1,
                .eType       = PL_TEXTURE_TYPE_2D,
                .eUsage      = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
                .pcDebugName = "transmission depth snapshot"
            };
            gptStarter->create_texture(&tDepthCopyDesc, NULL, 0, &ptView->tTransmissionDepthTexture);
            ptView->tViewData.iTransmissionFrameBufferIndex = pl__renderer_get_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionTexture);
            ptView->tViewData.iTransmissionDepthIndex = pl__renderer_get_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionDepthTexture);
        }
    }

    const plTextureDesc tRawOutputTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName   = "view color target"
    };

    const plTextureDesc tNormalTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_R16G16_FLOAT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "g-buffer normal"
    };

    const plTextureDesc tAlbedoTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_R8G8B8A8_UNORM,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "albedo texture"
    };

    const plTextureDesc tDepthTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_D32_FLOAT_S8_UINT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
        .pcDebugName   = "offscreen depth texture"
    };

    const plTextureDesc tMaskTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_R32G32_FLOAT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName   = "mask texture"
    };


    const plTextureDesc tAOMetalRoughnessTextureDesc = {
        .tDimensions   = tNewDimensions,
        .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "ORM / probe selection"
    };

    gptStarter->create_texture(&tRawOutputTextureDesc, NULL, 0, &ptView->tRawOutputTexture);
    gptStarter->create_texture(&tAlbedoTextureDesc, NULL, 0, &ptView->tAlbedoTexture);
    gptStarter->create_texture(&tNormalTextureDesc, NULL, 0, &ptView->tNormalTexture);
    gptStarter->create_texture(&tAOMetalRoughnessTextureDesc, NULL, 0, &ptView->tAOMetalRoughnessTexture);
    const plTextureDesc tAOResultDesc = {
        .tDimensions = tNewDimensions,
        .eFormat     = PL_FORMAT_R16_FLOAT,
        .uLayers     = 1,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eUsage      = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName = "screen AO"
    };
    gptStarter->create_texture(&tAOResultDesc, NULL, 0, &ptView->tAO.tResult);
    gptStarter->create_texture(&tDepthTextureDesc, NULL, 0, &ptView->tDepthTexture);
    plTextureDesc tContactDepthDesc = tDepthTextureDesc;
    tContactDepthDesc.pcDebugName = "contact shadow depth";
    gptStarter->create_texture(&tContactDepthDesc, NULL, 0, &ptView->tContactShadowDepthTexture);
    ptView->tViewData.iContactShadowDepthIndex = (int)pl__renderer_get_bindless_texture_index(ptView->ptParentScene, ptView->tContactShadowDepthTexture);
    gptStarter->create_texture(&tMaskTextureDesc, NULL, 0, &ptView->tOutline.tMaskTexture0);
    gptStarter->create_texture(&tMaskTextureDesc, NULL, 0, &ptView->tOutline.tMaskTexture1);
    gptStarter->create_texture(&tRawOutputTextureDesc, NULL, 0, &ptView->tFinalTexture);

    // Creation/resize precedes preparation and uses the current authored options.
    const plRenderSettings* ptSettings = gptAsset->get_data(ptView->ptParentScene->tSettings);
    pl__renderer_view_create_sky_luts_textures(ptView, &ptSettings->tSky);
}

static void
pl__renderer_view_create_buffers(plView* ptView)
{
    const plBufferDesc tClusterDesc = {
        .eUsage = PL_BUFFER_USAGE_STORAGE,
        .szByteSize = PL_CLUSTER_BUFFER_SIZE,
        .pcDebugName = "cluster light lists"
    };

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->get_staging_buffer(4096, &ptView->tShadows.atSunCameraBuffers[i], "sun shadow camera buffer");
        gptStarter->get_staging_buffer(4096, &ptView->tShadows.atDirectionalCameraBuffers[i], "directional shadow camera buffer");
        gptStarter->get_staging_buffer(PL_MAX_LIGHTS * sizeof(plGpuDirectionLightShadow), &ptView->tShadows.atDirectionalDataBuffers[i], "directional shadow buffer");
        gptStarter->get_staging_buffer(sizeof(plGpuViewData), &ptView->atViewBuffers[i], "view buffer");
        gptStarter->get_readback_buffer(sizeof(uint32_t) * 2, &ptView->tPicking.atReadbackBuffers[i], "pick buffer");
        gptStarter->create_buffer(&tClusterDesc, NULL, &ptView->atClusterBuffers[i]);
    }
}

static void
pl__renderer_view_create_bindgroups(plView* ptView)
{
    plScene* ptScene = ptView->ptParentScene;

    ptView->tFinalTextureBG = gptDraw->create_bind_group_for_texture(ptView->tFinalTexture);

    const plBindGroupDesc tJFABindGroupDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "jfa_0"),
        .pcDebugName = "temp jfa bind group"
    };

    ptView->tOutline.atJumpFloodBG[0] = gptGfx->create_bind_group(gptData->ptDevice, &tJFABindGroupDesc);
    ptView->tOutline.atJumpFloodBG[1] = gptGfx->create_bind_group(gptData->ptDevice, &tJFABindGroupDesc);

    const plBindGroupDesc tOutlineBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "jfa_1"),
        .pcDebugName = "temp bind group 0"
    };
    ptView->tOutline.atCompositeBG[0] = gptGfx->create_bind_group(gptData->ptDevice, &tOutlineBGDesc);
    ptView->tOutline.atCompositeBG[1] = gptGfx->create_bind_group(gptData->ptDevice, &tOutlineBGDesc);

    // lighting bind group
    const plBindGroupDesc tLightingBindGroupDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "deferred_lighting_2"),
        .pcDebugName = "lighting bind group"
    };
    ptView->tLightingBindGroup = gptGfx->create_bind_group(gptData->ptDevice, &tLightingBindGroupDesc);

    const plBindGroupDesc tTonemapBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "tonemap"),
        .pcDebugName = "tonemap bind group c0"
    };
    ptView->tTonemapBG = gptGfx->create_bind_group(gptData->ptDevice, &tTonemapBGDesc);

    const plBindGroupDesc tGlobalBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = ptScene->tShadowGlobalBGLayout,
        .pcDebugName = "temporary global bind group 0"
    };

    const plBindGroupDesc tPickBindGroupDesc = {
        .ptPool = gptData->ptBindGroupPool,
        .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"),
        .pcDebugName = "pick bind group"
    };

    const plBindGroupDesc tDeferredBG1Desc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"),
        .pcDebugName = "view specific bindgroup"
    };

    const plBindGroupDesc tViewBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = ptScene->tViewBGLayout,
        .pcDebugName = "light bind group 2"
    };

    const plBindGroupDesc tSkyLutBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_lut_2"),
        .pcDebugName = "atSkyLutBG2",
        .ptPool      = gptData->ptBindGroupPool
    };

    const plBindGroupDesc tSkyAerialLutBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"),
        .pcDebugName = "atSkyAerialLutBG2",
        .ptPool      = gptData->ptBindGroupPool
    };

    const plBindGroupDesc tSkyBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "sky_2"),
        .pcDebugName = "tSkyBG1",
        .ptPool      = gptData->ptBindGroupPool
    };

    const plBindGroupDesc tSkyAerialBG2Desc = {
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "aerial_luts"),
        .pcDebugName = "tSkyAerialBG2",
        .ptPool      = gptData->ptBindGroupPool
    };

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        ptView->tShadows.atDirectionalBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBGDesc);
        ptView->tShadows.atSunBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBGDesc);
        ptView->tPicking.atBindGroups[i] = gptGfx->create_bind_group(gptData->ptDevice, &tPickBindGroupDesc);
        ptView->atDeferredBG1[i] = gptGfx->create_bind_group(gptData->ptDevice, &tDeferredBG1Desc);
        ptView->atViewBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tViewBGDesc);
        ptView->tAtmosphere.atSkyViewLutBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tSkyLutBG2Desc);
        ptView->tAtmosphere.atAerialLutBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tSkyAerialLutBG2Desc);
        ptView->tAtmosphere.atSkyBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tSkyBG2Desc);
        ptView->tAtmosphere.atAerialBG[i] = gptGfx->create_bind_group(gptData->ptDevice, &tSkyAerialBG2Desc);
    }
}

static void
pl__renderer_view_update_sky_luts_bindgroups(plView* ptView)
{
    plScene* ptScene = ptView->ptParentScene;

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        const plBindGroupUpdateData tBGSkyLut = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptView->tAtmosphere.atSkyViewLut[i]},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[i]},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunMultiscatterLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tAtmosphere.atSkyViewLutBG[i], &tBGSkyLut);

        const plBindGroupUpdateData tBGData4 = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptView->tAtmosphere.atAerialLut[i]},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[i]},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunMultiscatterLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tAtmosphere.atAerialLutBG[i], &tBGData4);

        const plBindGroupUpdateData tBGData3 = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tAtmosphere.atSkyViewLut[i]},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptScene->atSunTransmissionLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tAtmosphere.atSkyBG[i], &tBGData3);

        const plBindGroupUpdateData tBGData6 = {
            .atTextureBindings = {
                {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptView->tFinalTexture},
                {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tDepthTexture},
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tAtmosphere.atAerialLut[i]}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tAtmosphere.atAerialBG[i], &tBGData6);
    }
}

static void
pl__renderer_view_update_bindgroups(plView* ptView)
{
    plScene* ptScene = ptView->ptParentScene;

    const plBindGroupUpdateData tJFABGData0 = {
        .atTextureBindings = {
            {
                .tTexture = ptView->tOutline.tMaskTexture0,
                .uSlot    = 0,
                .eType    = PL_TEXTURE_BINDING_TYPE_STORAGE
            },
            {
                .tTexture = ptView->tOutline.tMaskTexture1,
                .uSlot    = 1,
                .eType    = PL_TEXTURE_BINDING_TYPE_STORAGE
            }
        }
    };
    const plBindGroupUpdateData tJFABGData1 = {
        .atTextureBindings = {
            {
                .tTexture = ptView->tOutline.tMaskTexture1,
                .uSlot    = 0,
                .eType    = PL_TEXTURE_BINDING_TYPE_STORAGE
            },
            {
                .tTexture = ptView->tOutline.tMaskTexture0,
                .uSlot    = 1,
                .eType    = PL_TEXTURE_BINDING_TYPE_STORAGE
            }
        }
    };

    gptGfx->update_bind_group(gptData->ptDevice, ptView->tOutline.atJumpFloodBG[0], &tJFABGData0);
    gptGfx->update_bind_group(gptData->ptDevice, ptView->tOutline.atJumpFloodBG[1], &tJFABGData1);

    const plBindGroupUpdateData tBGData = {
        .atTextureBindings = {
            {
                .tTexture = ptView->tAlbedoTexture,
                .uSlot    = 0,
                .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
            },
            {
                .tTexture = ptView->tNormalTexture,
                .uSlot    = 1,
                .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
            },
            {
                .tTexture = ptView->tAOMetalRoughnessTexture,
                .uSlot    = 2,
                .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
            },
            {
                .tTexture = ptView->tDepthTexture,
                .uSlot    = 3, 
                .eType = PL_TEXTURE_BINDING_TYPE_INPUT_ATTACHMENT
            }
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptView->tLightingBindGroup, &tBGData);

    const plBindGroupUpdateData tTonemapBGData = {
        .atTextureBindings = {
            {.tTexture = ptView->tFinalTexture, .uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptView->tTonemapBG, &tTonemapBGData);

    const plBindGroupUpdateData tOutlineBGData0 = {
        .atTextureBindings = {
            {
                .tTexture = ptView->tRawOutputTexture,
                .uSlot    = 0,
                .eType    = PL_TEXTURE_BINDING_TYPE_SAMPLED
            },
            {
                .tTexture = ptView->tOutline.tMaskTexture0,
                .uSlot    = 1,
                .eType    = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptView->tOutline.atCompositeBG[0], &tOutlineBGData0);

    const plBindGroupUpdateData tOutlineBGData1 = {
        .atTextureBindings = {
            {
                .tTexture = ptView->tRawOutputTexture,
                .uSlot    = 0,
                .eType    = PL_TEXTURE_BINDING_TYPE_SAMPLED
            },
            {
                .tTexture = ptView->tOutline.tMaskTexture1,
                .uSlot    = 1,
                .eType    = PL_TEXTURE_BINDING_TYPE_SAMPLED
            }
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptView->tOutline.atCompositeBG[1], &tOutlineBGData1);

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        const plBindGroupUpdateData tDShadowBGData = {
            .atBufferBindings = {
                {
                    .tBuffer       = ptView->tShadows.atDirectionalCameraBuffers[i],
                    .uSlot         = 0,
                    .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptView->tShadows.atDirectionalCameraBuffers[i])->tDesc.szByteSize
                },
                {
                    .tBuffer       = ptScene->tInstanceBuffer,
                    .uSlot         = 1,
                    .szBufferRange = sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity
                } 
            }
        };

        const plBindGroupUpdateData tDShadowBGData2 = {
            .atBufferBindings = {
                {
                    .tBuffer       = ptView->tShadows.atSunCameraBuffers[i],
                    .uSlot         = 0,
                    .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptView->tShadows.atSunCameraBuffers[i])->tDesc.szByteSize
                },
                {
                    .tBuffer       = ptScene->tInstanceBuffer,
                    .uSlot         = 1,
                    .szBufferRange = sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity
                } 
            }
        };

        gptGfx->update_bind_group(gptData->ptDevice, ptView->tShadows.atDirectionalBG[i], &tDShadowBGData);
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tShadows.atSunBG[i], &tDShadowBGData2);

        const plBindGroupUpdateData tPickBGData = {
            .atBufferBindings = {
                { .uSlot = 0, .tBuffer = ptView->tPicking.atReadbackBuffers[i], .szBufferRange = sizeof(uint32_t) * 2}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, ptView->tPicking.atBindGroups[i], &tPickBGData);

        const plBindGroupUpdateData tView2BGData = {
            .atBufferBindings = {
                {.uSlot = 7, .tBuffer = ptScene->tGPUProbeDataBuffers, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tGPUProbeDataBuffers)->tDesc.szByteSize},
                { .tBuffer = ptView->atViewBuffers[i], .uSlot = 0, .szBufferRange = sizeof(plGpuViewData)}
            }
        };
        
        gptGfx->update_bind_group(gptData->ptDevice, ptView->atDeferredBG1[i], &tView2BGData);

        const plBindGroupUpdateData tViewBGData = {
            .atTextureBindings = {
                {.uSlot = 9, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = ptView->tAO.tResult}
            },
            .atBufferBindings  = {
                { .uSlot = 0, .tBuffer = ptView->atViewBuffers[i], .szBufferRange = sizeof(plGpuViewData) },
                { .uSlot = 1, .tBuffer = ptScene->atPointLightBuffer[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atPointLightBuffer[i])->tDesc.szByteSize},
                { .uSlot = 2, .tBuffer = ptScene->atSpotLightBuffer[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atSpotLightBuffer[i])->tDesc.szByteSize},
                { .uSlot = 3, .tBuffer = ptScene->atDirectionLightBuffer[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atDirectionLightBuffer[i])->tDesc.szByteSize},
                { .uSlot = 4, .tBuffer = ptView->tShadows.atDirectionalDataBuffers[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptView->tShadows.atDirectionalDataBuffers[i])->tDesc.szByteSize},
                { .uSlot = 5, .tBuffer = ptScene->atPointLightShadowDataBuffer[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atPointLightShadowDataBuffer[i])->tDesc.szByteSize},
                { .uSlot = 6, .tBuffer = ptScene->atSpotLightShadowDataBuffer[i], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atSpotLightShadowDataBuffer[i])->tDesc.szByteSize},
                { .uSlot = 7, .tBuffer = ptScene->tGPUProbeDataBuffers, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tGPUProbeDataBuffers)->tDesc.szByteSize},
                { .uSlot = 8, .tBuffer = ptView->atClusterBuffers[i], .szBufferRange = PL_CLUSTER_BUFFER_SIZE },
            }
        };

        gptGfx->update_bind_group(gptData->ptDevice, ptView->atViewBG[i], &tViewBGData);

        if(ptView->ptParentScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED)
        {
            const plBindGroupUpdateData tGlobalBindGroupData = {
                .atTextureBindings = {
                    {
                        .tTexture = ptView->tTransmissionTexture,
                        .uSlot    = PL_MAX_BINDLESS_TEXTURE_SLOT,
                        .uIndex   = (uint32_t)ptView->tViewData.iTransmissionFrameBufferIndex,
                        .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED
                    },
                    {
                        .tTexture = ptView->tTransmissionDepthTexture,
                        .uSlot = PL_MAX_BINDLESS_TEXTURE_SLOT,
                        .uIndex = (uint32_t)ptView->tViewData.iTransmissionDepthIndex,
                        .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED
                    }
                }
            };
            gptGfx->update_bind_group(gptData->ptDevice, ptView->ptParentScene->atSceneBindGroups[i], &tGlobalBindGroupData);
        }
    }

    pl__renderer_view_update_sky_luts_bindgroups(ptView);
}

//-----------------------------------------------------------------------------
// [SECTION] probe output & capture resources
//-----------------------------------------------------------------------------

static void
pl__renderer_probe_create_textures(plScene* ptScene, plEnvironmentProbeData* ptProbeData)
{

    if(ptProbeData->bDiffuse)
    {
        const plTextureDesc tSHTextureDesc = {
            .tDimensions = {9, (float)pl_max(1u, ptProbeData->auProbeCount[0] * ptProbeData->auProbeCount[1] * ptProbeData->auProbeCount[2]), 1},
            .eFormat     = PL_FORMAT_R16G16B16A16_FLOAT,
            .uLayers     = 1,
            .uMips       = 1,
            .eType       = PL_TEXTURE_TYPE_2D,
            .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
            .pcDebugName = "probe diffuse SH"
        };
        gptStarter->create_texture(&tSHTextureDesc, NULL, 0, &ptProbeData->tDiffuseSHTexture);
        ptProbeData->uDiffuseSHSampler = pl__renderer_get_bindless_texture_index(ptScene, ptProbeData->tDiffuseSHTexture);
    }

    if(ptProbeData->bVisibility)
    {
        uint32_t uCount = ptProbeData->auProbeCount[0] * ptProbeData->auProbeCount[1] * ptProbeData->auProbeCount[2];
        const plTextureDesc tVisibilityDesc = {
            .tDimensions = {
                (float)(pl_min(uCount, PL_PROBE_VISIBILITY_COLUMNS) * PL_PROBE_VISIBILITY_TILE),
                (float)(((uCount + PL_PROBE_VISIBILITY_COLUMNS - 1) / PL_PROBE_VISIBILITY_COLUMNS) * PL_PROBE_VISIBILITY_TILE),
                1
            },
            .eFormat = PL_FORMAT_R16G16_FLOAT,
            .uLayers = 1,
            .uMips   = 1,
            .eType   = PL_TEXTURE_TYPE_2D,
            .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
            .pcDebugName = "probe visibility moments"
        };
        size_t szSize = (size_t)tVisibilityDesc.tDimensions.x * (size_t)tVisibilityDesc.tDimensions.y * 4;
        void* pZero = PL_ALLOC(szSize);
        memset(pZero, 0, szSize);
        gptStarter->create_texture(&tVisibilityDesc, pZero, szSize, &ptProbeData->tVisibilityTexture);
        PL_FREE(pZero);
        ptProbeData->uVisibilitySampler = pl__renderer_get_bindless_texture_index(ptScene, ptProbeData->tVisibilityTexture);
    }

    if(ptProbeData->bReflection)
    {
        const plTextureDesc tTextureDesc = {
            .tDimensions = {ptProbeData->tTargetSize.x, ptProbeData->tTargetSize.y, 1},
            .eFormat     = PL_FORMAT_R16G16B16A16_FLOAT,
            .uLayers     = 6,
            .uMips       = (uint32_t)floorf(log2f(ptProbeData->tTargetSize.x)) - 3, // guarantee final dispatch during filtering is 16 threads
            .eType       = PL_TEXTURE_TYPE_CUBE,
            .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
            .pcDebugName = "probe tGGXEnvTexture"
        };
        gptStarter->create_texture(&tTextureDesc, NULL, 0, &ptProbeData->tGGXEnvTexture);
        ptProbeData->uGGXEnvSampler = pl__renderer_get_bindless_cube_texture_index(ptScene, ptProbeData->tGGXEnvTexture);
    }

}

static void
pl__renderer_probe_create_capture(plScene* ptScene, plEnvironmentProbeData* ptProbeData)
{
    const plTextureDesc tRawOutputTextureCubeDesc = {
        .tDimensions   = {ptProbeData->tTargetSize.x, ptProbeData->tTargetSize.y, 1},
        .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
        .uLayers       = 6,
        .uMips         = ptProbeData->bReflection ? 0 : 1,
        .eType         = PL_TEXTURE_TYPE_CUBE,
        .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName   = "offscreen final cube"
    };
    gptStarter->create_texture(&tRawOutputTextureCubeDesc, NULL, 0, &ptProbeData->tRawOutputTexture);

    if(ptProbeData->bVisibility)
    {
        plTextureDesc tDistanceDesc = tRawOutputTextureCubeDesc;
        tDistanceDesc.eFormat = PL_FORMAT_R32_FLOAT;
        tDistanceDesc.eUsage = PL_TEXTURE_USAGE_SAMPLED;
        tDistanceDesc.uMips = 1;
        tDistanceDesc.pcDebugName = "probe radial distance";
        gptStarter->create_texture(&tDistanceDesc, NULL, 0, &ptProbeData->tRawDistanceTexture);
    }
    plTextureViewDesc tRawOutputTextureViewDesc = {
        .eFormat     = tRawOutputTextureCubeDesc.eFormat,
        .uBaseMip    = 0,
        .uMips       = 1,
        .uBaseLayer  = 0,
        .uLayerCount = 1,
        .tTexture    = ptProbeData->tRawOutputTexture,
        .eType       = PL_TEXTURE_TYPE_2D
    };

    for(uint32_t uFace = 0; uFace < 6; uFace++)
    {
        tRawOutputTextureViewDesc.uBaseLayer = uFace;
        ptProbeData->atRawOutputTextureViews[uFace] = gptGfx->create_texture_view(gptData->ptDevice, &tRawOutputTextureViewDesc);
    }

    // Created once per workspace instead of on every reflection filter.
    const plTextureViewDesc tMipViewDesc = {
        .tTexture    = ptProbeData->tRawOutputTexture,
        .eFormat     = tRawOutputTextureCubeDesc.eFormat,
        .eType       = PL_TEXTURE_TYPE_2D_ARRAY,
        .uMips       = tRawOutputTextureCubeDesc.uMips,
        .uLayerCount = 6,
        .pcDebugName = "probe mip source"
    };
    ptProbeData->tRawOutputMipView = gptGfx->create_texture_view(gptData->ptDevice, &tMipViewDesc);
    pl__renderer_probe_create_buffers(ptScene, ptProbeData);
    pl__renderer_probe_create_bindgroups(ptScene, ptProbeData);
    pl__renderer_probe_update_bindgroups(ptScene, ptProbeData);
}

static void
pl__renderer_probe_create_buffers(plScene* ptScene, plEnvironmentProbeData* ptProbeData)
{
    if(ptProbeData->bBaked)
        return;
    gptStarter->get_staging_buffer(pl_max(4096u, pl_sb_size(ptScene->sbtDirectionLightData) * sizeof(plMat4)), &ptProbeData->tDShadowCameraBuffers, "probe directional shadow camera buffer");
    gptStarter->get_staging_buffer(4096, &ptProbeData->tSunCameraBuffers, "probe sun shadow camera buffer");
    gptStarter->get_staging_buffer(pl_max(PL_MAX_LIGHTS, pl_sb_size(ptScene->sbtDirectionLightData) * 6) * sizeof(plGpuDirectionLightShadow), &ptProbeData->tDLightShadowDataBuffer, "directional shadow buffer");
    gptStarter->get_staging_buffer(sizeof(plGpuViewData), &ptProbeData->tViewBuffer, "view buffer");
}

static void
pl__renderer_probe_create_bindgroups(plScene* ptScene, plEnvironmentProbeData* ptProbeData)
{
    if(ptProbeData->bBaked)
        return;
    
    const plBindGroupDesc tGlobalBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = ptScene->tShadowGlobalBGLayout,
        .pcDebugName = "temporary global bind group 0"
    };
    ptProbeData->tDShadowBG = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBGDesc);
    ptProbeData->tSunCameraBG = gptGfx->create_bind_group(gptData->ptDevice, &tGlobalBGDesc);

    const plBindGroupDesc tGBufferFillBG1Desc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "gbuffer_fill_1"),
        .pcDebugName = "gbuffer fill bg1"
    };
    ptProbeData->tGBufferBG = gptGfx->create_bind_group(gptData->ptDevice, &tGBufferFillBG1Desc);

    const plBindGroupDesc tViewBGDesc = {
        .ptPool      = gptData->ptBindGroupPool,
        .tLayout     = ptScene->tViewBGLayout,
        .pcDebugName = "probe scene bg"
    };
    ptProbeData->tViewBG = gptGfx->create_bind_group(gptData->ptDevice, &tViewBGDesc);
}

static void
pl__renderer_probe_update_bindgroups(plScene* ptScene, plEnvironmentProbeData* ptProbeData)
{
    if(ptProbeData->bBaked || !gptGfx->is_buffer_valid(gptData->ptDevice, ptProbeData->tViewBuffer))
        return;
    
    const plBindGroupUpdateData tDShadowBGData = {
        .atBufferBindings = {
            {
                .tBuffer       = ptProbeData->tDShadowCameraBuffers,
                .uSlot         = 0,
                .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptProbeData->tDShadowCameraBuffers)->tDesc.szByteSize
            },
            {
                .tBuffer       = ptScene->tInstanceBuffer,
                .uSlot         = 1,
                .szBufferRange = sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity
            }
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptProbeData->tDShadowBG, &tDShadowBGData);

    const plBindGroupUpdateData tDShadowBGData2 = {
        .atBufferBindings = {
            {
                .tBuffer       = ptProbeData->tSunCameraBuffers,
                .uSlot         = 0,
                .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptProbeData->tSunCameraBuffers)->tDesc.szByteSize
            },
            {
                .tBuffer       = ptScene->tInstanceBuffer,
                .uSlot         = 1,
                .szBufferRange = sizeof(plShadowInstanceBufferData) * ptScene->uShadowInstanceCapacity
            }
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptProbeData->tSunCameraBG, &tDShadowBGData2);

    const plBindGroupUpdateData tGBufferFillBG1Data = {
        .atBufferBindings = {
            { .uSlot = 7, .tBuffer = ptScene->tGPUProbeDataBuffers, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tGPUProbeDataBuffers)->tDesc.szByteSize},
            { .tBuffer = ptProbeData->tViewBuffer, .uSlot = 0, .szBufferRange = sizeof(plGpuViewData)}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, ptProbeData->tGBufferBG, &tGBufferFillBG1Data);

    const plBindGroupUpdateData tViewBGData = {
        .atTextureBindings = {
            {.uSlot = 9, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED, .tTexture = gptData->tDummyTexture}
        },
        .atBufferBindings  = {
            { .uSlot = 0, .tBuffer = ptProbeData->tViewBuffer, .szBufferRange = sizeof(plGpuViewData) },
            { .uSlot = 1, .tBuffer = ptScene->atPointLightBuffer[0], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atPointLightBuffer[0])->tDesc.szByteSize},
            { .uSlot = 2, .tBuffer = ptScene->atSpotLightBuffer[0], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atSpotLightBuffer[0])->tDesc.szByteSize},
            { .uSlot = 3, .tBuffer = ptScene->atDirectionLightBuffer[0], .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->atDirectionLightBuffer[0])->tDesc.szByteSize},
            { .uSlot = 4, .tBuffer = ptProbeData->tDLightShadowDataBuffer, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptProbeData->tDLightShadowDataBuffer)->tDesc.szByteSize},
            { .uSlot = 5, .tBuffer = ptScene->atPointLightShadowDataBuffer[0], .szBufferRange =  gptGfx->get_buffer(gptData->ptDevice, ptScene->atPointLightShadowDataBuffer[0])->tDesc.szByteSize},
            { .uSlot = 6, .tBuffer = ptScene->atSpotLightShadowDataBuffer[0], .szBufferRange =  gptGfx->get_buffer(gptData->ptDevice, ptScene->atSpotLightShadowDataBuffer[0])->tDesc.szByteSize},
            { .uSlot = 7, .tBuffer = ptScene->tGPUProbeDataBuffers, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tGPUProbeDataBuffers)->tDesc.szByteSize},
            { .uSlot = 8, .tBuffer = ptScene->tGPUProbeDataBuffers, .szBufferRange = gptGfx->get_buffer(gptData->ptDevice, ptScene->tGPUProbeDataBuffers)->tDesc.szByteSize }, // Probes use the full-light fallback; bind a valid unused storage buffer.
        }
    };
    
    gptGfx->update_bind_group(gptData->ptDevice, ptProbeData->tViewBG, &tViewBGData);
}

static void
pl__renderer_probe_update_capture_bindgroups(plScene* ptScene)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeCaptures); i++)
        pl__renderer_probe_update_bindgroups(ptScene, &ptScene->sbtProbeCaptures[i]);
}

//-----------------------------------------------------------------------------
// [SECTION] skybox conversion
//-----------------------------------------------------------------------------

void
pl__renderer_scene_load_skybox_from_panorama(plScene* ptScene, const char* pcPath, int iResolution)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    plDevice* ptDevice = gptData->ptDevice;
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();

    int iPanoramaWidth = 0;
    int iPanoramaHeight = 0;
    int iUnused = 0;
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "load image");
    float* pfPanoramaData = gptImage->load_hdr_from_file(pcPath, &iPanoramaWidth, &iPanoramaHeight, &iUnused, 4);
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    PL_ASSERT(pfPanoramaData);

    const size_t uFaceSize = ((size_t)iResolution * (size_t)iResolution) * 4 * sizeof(float);
    {
        int aiSkyboxSpecializationData[] = {iResolution, iPanoramaWidth, iPanoramaHeight};
        plComputeShaderVariantDesc tPanoramaVariant = {
            .pConstants = aiSkyboxSpecializationData
        };
        plComputeShaderHandle tPanoramaShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "panorama_to_cubemap", &tPanoramaVariant);
        pl_temp_allocator_reset(&gptData->tTempAllocator);

        plBufferHandle atComputeBuffers[7] = {0};
        const uint32_t uPanoramaSize = iPanoramaHeight * iPanoramaWidth * 4 * sizeof(float);
        gptStarter->get_staging_buffer(uPanoramaSize, &atComputeBuffers[0], "panorama input");
        plBuffer* ptComputeBuffer = gptGfx->get_buffer(ptDevice, atComputeBuffers[0]);
        memcpy(ptComputeBuffer->tMemoryAllocation.pHostMapped, pfPanoramaData, uPanoramaSize);
        
        gptImage->free(pfPanoramaData);

        const plBufferDesc tOutputBufferDesc = {
            .eUsage    = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
            .szByteSize = uFaceSize,
            .pcDebugName = "panorama output buffer"
        };
        
        for(uint32_t i = 0; i < 6; i++)
            gptStarter->create_buffer(&tOutputBufferDesc, NULL, &atComputeBuffers[i + 1]);

        const plBindGroupDesc tComputeBindGroupDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "panorama_to_cubemap"),
            .pcDebugName = "compute bind group"
        };
        plBindGroupHandle tComputeBindGroup = gptGfx->create_bind_group(ptDevice, &tComputeBindGroupDesc);

        const plBindGroupUpdateData tBGData = {
            .atBufferBindings = {
                { .uSlot = 0, .tBuffer = atComputeBuffers[0], .szBufferRange = uPanoramaSize},
                { .uSlot = 1, .tBuffer = atComputeBuffers[1], .szBufferRange = uFaceSize},
                { .uSlot = 2, .tBuffer = atComputeBuffers[2], .szBufferRange = uFaceSize},
                { .uSlot = 3, .tBuffer = atComputeBuffers[3], .szBufferRange = uFaceSize},
                { .uSlot = 4, .tBuffer = atComputeBuffers[4], .szBufferRange = uFaceSize},
                { .uSlot = 5, .tBuffer = atComputeBuffers[5], .szBufferRange = uFaceSize},
                { .uSlot = 6, .tBuffer = atComputeBuffers[6], .szBufferRange = uFaceSize} 
            }
        };
        gptGfx->update_bind_group(ptDevice, tComputeBindGroup, &tBGData);
        gptGfx->queue_bind_group_for_deletion(ptDevice, tComputeBindGroup);

        // calculate cubemap data
        const plDispatch tDispach = {
            .uGroupCountX     = (uint32_t)iResolution / 16,
            .uGroupCountY     = (uint32_t)iResolution / 16,
            .uGroupCountZ     = 2,
            .uThreadPerGroupX = 16,
            .uThreadPerGroupY = 16,
            .uThreadPerGroupZ = 3
        };
        
        plCommandBuffer* ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "panorama to cubemap");
        gptGfx->begin_command_recording(ptCommandBuffer);

        const plPassResources tPassResources = {
            .atBuffers = {
                { .tHandle = atComputeBuffers[0], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ,  .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[1], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[2], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[3], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[4], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[5], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE },
                { .tHandle = atComputeBuffers[6], .eStages = PL_SHADER_STAGE_COMPUTE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE, .eUsage = PL_BUFFER_USAGE_STORAGE }
            }
        };

        gptGfx->begin_compute_pass(ptCommandBuffer, &tPassResources);
        gptGfx->bind_compute_bind_groups(ptCommandBuffer, tPanoramaShader, 0, 1, &tComputeBindGroup, 0, NULL);
        gptGfx->bind_compute_shader(ptCommandBuffer, tPanoramaShader);
        gptGfx->dispatch(ptCommandBuffer, 1, &tDispach);
        gptGfx->end_compute_pass(ptCommandBuffer);
        gptGfx->end_command_recording(ptCommandBuffer);
        gptGfx->submit_command_buffer(ptCommandBuffer, NULL);
        gptGfx->wait_on_command_buffer(ptCommandBuffer);
        gptGfx->return_command_buffer(ptCommandBuffer);

        const plTextureDesc tSkyboxTextureDesc = {
            .tDimensions = {(float)iResolution, (float)iResolution, 1},
            .eFormat     = PL_FORMAT_R32G32B32A32_FLOAT,
            .uLayers     = 6,
            .uMips       = 1,
            .eType       = PL_TEXTURE_TYPE_CUBE,
            .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
            .pcDebugName = "skybox"
        };
        gptStarter->create_texture(&tSkyboxTextureDesc, NULL, 0, &ptScene->tSkyboxTexture);

        ptCommandBuffer = gptGfx->request_command_buffer(ptCmdPool, "skybox upload and mipmaps");
        gptGfx->begin_command_recording(ptCommandBuffer);
        gptGfx->begin_compute_pass(ptCommandBuffer, NULL);

        for(uint32_t i = 0; i < 6; i++)
        {
            const plBufferImageCopy tBufferImageCopy = {
                .uImageWidth = iResolution,
                .uImageHeight = iResolution,
                .uImageDepth = 1,
                .uLayerCount    = 1,
                .szBufferOffset = 0,
                .uBaseArrayLayer = i,
            };
            gptGfx->copy_buffer_to_texture(ptCommandBuffer, atComputeBuffers[i + 1], ptScene->tSkyboxTexture, 1, &tBufferImageCopy);
        }

        gptGfx->generate_mipmaps(ptCommandBuffer, ptScene->tSkyboxTexture);

        gptGfx->end_compute_pass(ptCommandBuffer);
        gptGfx->end_command_recording(ptCommandBuffer);
        gptGfx->submit_command_buffer(ptCommandBuffer, NULL);
        gptGfx->wait_on_command_buffer(ptCommandBuffer);
        gptGfx->return_command_buffer(ptCommandBuffer);
        
        for(uint32_t i = 0; i < 7; i++)
            gptGfx->destroy_buffer(ptDevice, atComputeBuffers[i]);

    
        if(!gptGfx->is_bind_group_valid(ptDevice, ptScene->tSkyboxBindGroup))
        {
            const plBindGroupDesc tSkyboxBindGroupDesc = {
                .ptPool = gptData->ptBindGroupPool,
                .tLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "skybox_2"),
                .pcDebugName = "skybox bind group"
            };
            ptScene->tSkyboxBindGroup = gptGfx->create_bind_group(ptDevice, &tSkyboxBindGroupDesc);
        }

        {
            const plBindGroupUpdateData tBGData1 = {
                .atTextureBindings = {
                    {.tTexture = ptScene->tSkyboxTexture, .uSlot = 0, .uIndex = 0, .eType = PL_TEXTURE_BINDING_TYPE_SAMPLED}
                }
            };
            gptGfx->update_bind_group(ptDevice, ptScene->tSkyboxBindGroup, &tBGData1);
        }
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] shared renderer resource initialization
//-----------------------------------------------------------------------------

static bool
pl__renderer_initialize(void)
{

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    if(gptData->bFullyInitialized)
    {
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
        return false;
    }

    gptData->bFullyInitialized = true;

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "create resources");

    // create dummy textures
    const plTextureDesc tDummyTextureDesc = {
        .tDimensions   = {2, 2, 1},
        .eFormat       = PL_FORMAT_R32G32B32A32_FLOAT,
        .uLayers       = 1,
        .uMips         = 1,
        .eType         = PL_TEXTURE_TYPE_2D,
        .eUsage        = PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName   = "dummy"
    };

    const float afDummyTextureData[] = {
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    gptStarter->create_texture(&tDummyTextureDesc, afDummyTextureData, sizeof(afDummyTextureData), &gptData->tDummyTexture);

    const plTextureDesc tSkyboxTextureDesc = {
        .tDimensions = {1, 1, 1},
        .eFormat     = PL_FORMAT_R32G32B32A32_FLOAT,
        .uLayers     = 6,
        .uMips       = 1,
        .eType       = PL_TEXTURE_TYPE_CUBE,
        .eUsage      = PL_TEXTURE_USAGE_SAMPLED,
        .pcDebugName = "dummy cube"
    };
    gptStarter->create_texture(&tSkyboxTextureDesc, NULL, 0, &gptData->tDummyTextureCube);

    // create samplers
    const plSamplerDesc tSamplerLinearClampDesc = {
        .eMagFilter      = PL_FILTER_LINEAR,
        .eMinFilter      = PL_FILTER_LINEAR,
        .fMinMip         = 0.0f,
        .fMaxMip         = 64.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_CLAMP_TO_EDGE,
        .eUAddressMode   = PL_ADDRESS_MODE_CLAMP_TO_EDGE,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "linear clamp"
    };
    gptData->tSamplerLinearClamp = gptGfx->create_sampler(gptData->ptDevice, &tSamplerLinearClampDesc);

    const plSamplerDesc tSamplerNearestClampDesc = {
        .eMagFilter      = PL_FILTER_NEAREST,
        .eMinFilter      = PL_FILTER_NEAREST,
        .fMinMip         = 0.0f,
        .fMaxMip         = 64.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_CLAMP_TO_EDGE,
        .eUAddressMode   = PL_ADDRESS_MODE_CLAMP_TO_EDGE,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "nearest clamp"
    };
    gptData->tSamplerNearestClamp = gptGfx->create_sampler(gptData->ptDevice, &tSamplerNearestClampDesc);

    const plSamplerDesc tSamplerLinearRepeatDesc = {
        .eMagFilter      = PL_FILTER_LINEAR,
        .eMinFilter      = PL_FILTER_LINEAR,
        .fMinMip         = 0.0f,
        .fMaxMip         = 64.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eUAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "linear repeat"
    };
    gptData->tSamplerLinearRepeat = gptGfx->create_sampler(gptData->ptDevice, &tSamplerLinearRepeatDesc);

    const plSamplerDesc tSamplerNearestRepeatDesc = {
        .eMagFilter      = PL_FILTER_NEAREST,
        .eMinFilter      = PL_FILTER_NEAREST,
        .fMinMip         = 0.0f,
        .fMaxMip         = 64.0f,
        .eVAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eUAddressMode   = PL_ADDRESS_MODE_WRAP,
        .eMipmapMode     = PL_MIPMAP_MODE_LINEAR,
        .pcDebugName     = "nearest repeat"
    };
    gptData->tSamplerNearestRepeat = gptGfx->create_sampler(gptData->ptDevice, &tSamplerNearestRepeatDesc);

    gptData->tMainAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R16G16B16A16_FLOAT,
            PL_FORMAT_R8G8B8A8_UNORM,
            PL_FORMAT_R16G16_FLOAT,
            PL_FORMAT_R16G16B16A16_FLOAT
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    gptData->tDeferredLightingAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R16G16B16A16_FLOAT,
            PL_FORMAT_R8G8B8A8_UNORM,
            PL_FORMAT_R16G16_FLOAT,
            PL_FORMAT_R16G16B16A16_FLOAT
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    gptData->tTransparentAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R16G16B16A16_FLOAT
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    gptData->tDepthAttachmentInfo = (plRenderAttachmentInfo){
        .eDepthFormat = PL_FORMAT_D16_UNORM
    };

    gptData->tPickAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R8G8B8A8_UNORM
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    gptData->tPostProcessAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R16G16B16A16_FLOAT
        }
    };

    gptData->tUVAttachmentInfo = (plRenderAttachmentInfo){
        .aeColorFormats = {
            PL_FORMAT_R32G32_FLOAT
        },
        .eDepthFormat = PL_FORMAT_D32_FLOAT_S8_UINT,
        .eStencilFormat = PL_FORMAT_D32_FLOAT_S8_UINT
    };

    PL_PROFILE_END_SAMPLE(gptProfile, 0);

    pl_temp_allocator_reset(&gptData->tTempAllocator);

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return true;
};

//-----------------------------------------------------------------------------
// [SECTION] scene membership & instance updates
//-----------------------------------------------------------------------------

static bool
pl__renderer_add_drawable_objects_to_scene(plScene* ptScene, uint32_t uObjectCount, const plEntity* atObjects)
{

    if(uObjectCount == 0)
        return true;

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);


    ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_OBJECT_COUNT_DIRTY;

    for(uint32_t i = 0; i < uObjectCount; i++)
    {
        plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, atObjects[i]);
        
        // A removed group can contain entities deleted in the same ECS change batch.
        if(!ptObject)
            continue;

        const plDrawableKey tExistingKey = { .uEntity = atObjects[i].uData, .uSubmesh = PL_DRAWABLE_OBJECT_KEY };
        if(pl_hm_has_key(&ptScene->tInstanceHashmap, atObjects[i].uData) || pl_hm_has_key(&ptScene->tDrawableHashmap, pl_hm_hash(&tExistingKey, sizeof(tExistingKey), 0)))
            continue;

        plMesh* ptMainMesh = gptAsset->get_data(ptObject->tMesh);

        // fill in any attributes the mesh is missing (each returns true if it added data)
        bool bAssetModified = gptMesh->generate_indices(ptMainMesh);
        bAssetModified = gptMesh->generate_normals(ptMainMesh) || bAssetModified;
        bAssetModified = gptMesh->generate_tangents(ptMainMesh) || bAssetModified;
        bAssetModified = gptMesh->generate_uvs(ptMainMesh) || bAssetModified;
        bAssetModified = gptMesh->generate_colors(ptMainMesh) || bAssetModified;
        if(bAssetModified)
        {
            // TODO: decide if generated data should be saved back automatically
            gptAsset->save(ptObject->tMesh, PL_ASSET_ENCODING_AUTO);
        }

        // check if can be instanced
        bool bAddInstance = false;
        plEntity tFirstEntity = {0};
        if(ptObject->atMaterialOverrides == NULL && !gptEcs->has_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), atObjects[i])) // ignore material overrides for now
        {
            const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
            for(uint32_t uDrawableIndex = 0; uDrawableIndex < uDrawableCount; uDrawableIndex++)
            {
                plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbuActiveDrawables[uDrawableIndex]];
                plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[ptScene->sbuActiveDrawables[uDrawableIndex]];
                plObjectComponent* ptExistingObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);

                if(!ptExistingObject || ptExistingObject->atMaterialOverrides || gptEcs->has_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), ptDrawableResources->tEntity))
                    continue;

                if(ptExistingObject->tMesh.uData != ptObject->tMesh.uData)
                    continue;

                if(ptExistingObject->uFirstSubmesh != ptObject->uFirstSubmesh)
                    continue;

                if(ptExistingObject->uSubmeshCount != ptObject->uSubmeshCount)
                    continue;

                if((ptExistingObject->tFlags & ~PL_OBJECT_FLAGS_DIRTY) != (ptObject->tFlags & ~PL_OBJECT_FLAGS_DIRTY))
                    continue;

                if(ptDrawable->uInstanceCount >= PL_MAX_INSTANCES_PER_DRAWABLE)
                    continue;

                tFirstEntity = ptDrawableResources->tEntity;
                bAddInstance = true;
                break;
            }
        }

        if(bAddInstance)
        {

            pl_hm_insert(&ptScene->tInstanceHashmap, atObjects[i].uData, tFirstEntity.uData);

            const plDrawableKey tKey = {
                .uEntity  = tFirstEntity.uData,
                .uSubmesh = PL_DRAWABLE_OBJECT_KEY
            };

            uint64_t uFirstDrawHash = pl_hm_hash(&tKey, sizeof(plDrawableKey), 0);
            if(pl_hm_has_key(&ptScene->tDrawableHashmap, uFirstDrawHash))
            {
                uint32_t uFirstSubmeshIndex = (uint32_t)pl_hm_lookup(&ptScene->tDrawableHashmap, uFirstDrawHash);

                const plDrawableKey tFirstKey = {
                    .uEntity  = tFirstEntity.uData,
                    .uSubmesh = uFirstSubmeshIndex
                };

                uint64_t uMainDrawHash = pl_hm_hash(&tFirstKey, sizeof(plDrawableKey), 0);
                uint64_t uMainDrawableIndex = pl_hm_lookup(&ptScene->tDrawableHashmap, uMainDrawHash);
                plDrawableResources* ptMainDrawableResources = &ptScene->sbtDrawableResources[uMainDrawableIndex];

                uint32_t uSubmeshCount = ptMainDrawableResources->uSubmeshCount;
                uint32_t uFirstSubmesh = ptMainDrawableResources->uSubmeshIndex;
                for(uint32_t uSubmeshIndex = 0; uSubmeshIndex < uSubmeshCount; uSubmeshIndex++)
                {
                    const plDrawableKey tKey2 = {
                        .uEntity  = tFirstEntity.uData,
                        .uSubmesh = uFirstSubmesh + uSubmeshIndex
                    };
                    uint64_t uDrawHash = pl_hm_hash(&tKey2, sizeof(plDrawableKey), 0);

                    if(pl_hm_has_key(&ptScene->tDrawableHashmap, uDrawHash))
                    {

                        uint64_t uDrawableIndex = pl_hm_lookup(&ptScene->tDrawableHashmap, uDrawHash);
                        plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
                        plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
                        pl_sb_push(ptDrawableResources->sbtEntities, atObjects[i]);
                        ptDrawable->uInstanceCount++;
                        gptFreeList->return_node(&ptScene->tTransformFreelist, ptDrawableResources->ptTransformNode);
                        gptFreeList->return_node(&ptScene->tInstanceFreelist, ptDrawableResources->ptInstanceNode);
                        ptDrawableResources->ptTransformNode = pl__renderer_allocate_node(ptScene, &ptScene->tTransformFreelist, ptDrawable->uInstanceCount);
                        ptDrawableResources->ptInstanceNode = pl__renderer_allocate_node(ptScene, &ptScene->tInstanceFreelist, ptDrawable->uInstanceCount * 6);
                        ptDrawable->uTransformIndex = (uint32_t)ptDrawableResources->ptTransformNode->uOffset;
                        ptDrawable->uInstanceIndex = (uint32_t)ptDrawableResources->ptInstanceNode->uOffset;
                        ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;
                    }
                }
            }
        }
        else
        {
            const plDrawableKey tObjectKey = {
                .uEntity  = atObjects[i].uData,
                .uSubmesh = PL_DRAWABLE_OBJECT_KEY
            };

            pl_hm_insert(&ptScene->tDrawableHashmap, pl_hm_hash(&tObjectKey, sizeof(tObjectKey), 0), ptObject->uFirstSubmesh);

            for(uint32_t uSubmeshIndex = 0; uSubmeshIndex < ptObject->uSubmeshCount; uSubmeshIndex++)
            {

                const plDrawableKey tKey = {
                    .uEntity  = atObjects[i].uData,
                    .uSubmesh = ptObject->uFirstSubmesh + uSubmeshIndex
                };

                uint64_t uDrawHash = pl_hm_hash(&tKey, sizeof(plDrawableKey), 0);
                if(pl_hm_has_key(&ptScene->tDrawableHashmap, uDrawHash))
                    continue;

                plSubmesh* ptMesh = &ptMainMesh->atSubmeshes[ptObject->uFirstSubmesh + uSubmeshIndex];

                uint32_t uDrawableIndex = pl__renderer_get_drawable_slot(ptScene);
                plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
                plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
                ptDrawableResources->uSubmeshIndex = uSubmeshIndex + ptObject->uFirstSubmesh;
                if(uSubmeshIndex == 0)
                    ptDrawableResources->uSubmeshCount = ptObject->uSubmeshCount;
                else
                    ptDrawableResources->uSubmeshCount = 0;

                ptDrawable->uInstanceCount = 1;
                ptDrawableResources->tEntity = atObjects[i];
                ptDrawableResources->uSkinIndex = UINT32_MAX;
                ptDrawableResources->ptTransformNode = pl__renderer_allocate_node(ptScene, &ptScene->tTransformFreelist, ptDrawable->uInstanceCount);
                ptDrawableResources->ptInstanceNode = pl__renderer_allocate_node(ptScene, &ptScene->tInstanceFreelist, ptDrawable->uInstanceCount * 6);
                ptDrawable->uTransformIndex = (uint32_t)ptDrawableResources->ptTransformNode->uOffset;
                ptDrawable->uInstanceIndex = (uint32_t)ptDrawableResources->ptInstanceNode->uOffset;
                ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;

                pl_hm_insert(&ptScene->tDrawableHashmap, uDrawHash, uDrawableIndex);

                bool bResult = pl__renderer_add_drawable_data_to_global_buffer(ptScene, uDrawableIndex, ptObject->uFirstSubmesh + uSubmeshIndex);
                if(!bResult)
                {
                    PL_ASSERT(false && "Renderer Buffers Full");
                    PL_PROFILE_END_SAMPLE(gptProfile, 0);
                    return false;
                }

                plAssetHandle tMaterial = ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[uSubmeshIndex] : ptMesh->tMaterial;
                ptDrawable->uMaterialIndex = pl__renderer_get_or_create_material_slot(ptScene, tMaterial);
                pl_renderer_update_scene_asset(ptScene, tMaterial);
            }
        }
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return true;
}

// Regroup before walking drawables: removal can swap slots and addition can grow arrays.
static void
pl__renderer_update_object_groups(plScene* ptScene)
{
    plObjectComponent* atObjects = NULL;
    const plEntity* atEntities = NULL;
    uint32_t uCount = gptEcs->get_components(ptScene->ptComponentLibrary, gptData->tObjectComponentType, (void**)&atObjects, &atEntities);
    for(uint32_t i = 0; i < uCount; i++)
    {
        plEntity tEntity = atEntities[i];
        plObjectComponent* ptObject = &atObjects[i];
        bool bInstance = pl_hm_has_key(&ptScene->tInstanceHashmap, tEntity.uData);
        const plDrawableKey tKey = {
            .uEntity = tEntity.uData,
            .uSubmesh = PL_DRAWABLE_OBJECT_KEY
        };
        if(!bInstance && !pl_hm_has_key(&ptScene->tDrawableHashmap, pl_hm_hash(&tKey, sizeof(tKey), 0)))
            continue;
        bool bRebuild = (ptObject->tFlags & PL_OBJECT_FLAGS_DIRTY) != 0;
        if(bInstance)
        {
            plEntity tBase = { .uData = pl_hm_lookup(&ptScene->tInstanceHashmap, tEntity.uData) };
            plObjectComponent* ptBase = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tBase);
            bRebuild |= !ptBase || (ptBase->tFlags & ~PL_OBJECT_FLAGS_DIRTY) != (ptObject->tFlags & ~PL_OBJECT_FLAGS_DIRTY);
        }
        if(bRebuild)
        {
            ptObject->tFlags &= ~PL_OBJECT_FLAGS_DIRTY;
            pl_renderer_remove_component_from_scene(ptScene, tEntity, gptData->tObjectComponentType);
            pl__renderer_add_drawable_objects_to_scene(ptScene, 1, &tEntity);
        }
    }
}

static void
pl__renderer_add_probes_to_scene(plScene* ptScene, uint32_t uCount, const plEntity* atProbes, plEcsTypeKey tType)
{
    for(uint32_t i = 0; i < uCount; i++)
    {
        plProbeCaptureSettings* ptProbe = pl__renderer_probe_capture(ptScene, tType, atProbes[i]);
        bool bExists = false;
        for(uint32_t j = 1; j < pl_sb_size(ptScene->sbtProbeData); j++)
            bExists |= ptScene->sbtProbeData[j].tEntity.uData == atProbes[i].uData && ptScene->sbtProbeData[j].tComponentType == tType;

        if(bExists || !ptProbe || !gptEcs->has_component(ptScene->ptComponentLibrary, gptTransform->get_ecs_type_key_transform(), atProbes[i]))
            continue;

        const plProbeAsset* ptBaked = pl__renderer_probe_asset(ptProbe->tBakedProbe, tType);
        plEnvironmentProbeData tProbeData = {
            .tEntity        = atProbes[i],
            .tComponentType = tType,
            .tBakedAsset    = ptProbe->tBakedProbe,
            .uBakedVersion  = gptAsset->is_valid(ptProbe->tBakedProbe) ? gptAsset->get_version(ptProbe->tBakedProbe) : 0,
            .bBaked         = ptBaked != NULL,
            .bDiffuse       = tType != gptData->tReflectionProbeComponentType,
            .bReflection    = tType != gptData->tDiffuseProbeVolumeComponentType
        };
        uint32_t uSamples = 1;
        if(tType == gptData->tDiffuseProbeVolumeComponentType)
        {
            plDiffuseProbeVolumeComponent* ptVolume = gptEcs->get_component(ptScene->ptComponentLibrary, tType, atProbes[i]);
            if(ptBaked)
            {
                memcpy(ptVolume->auProbeCount, ptBaked->auProbeCount, sizeof(ptVolume->auProbeCount));
                ptVolume->tSpacing = ptBaked->tSpacing;
            }
            for(uint32_t j = 0; j < 3; j++)
            {
                ptVolume->auProbeCount[j] = pl_max(1u, pl_min(ptVolume->auProbeCount[j], pl_min(64u, 4096u / uSamples)));
                ptVolume->tSpacing.d[j] = pl_maxf(0.01f, ptVolume->tSpacing.d[j]);
                tProbeData.auProbeCount[j] = ptVolume->auProbeCount[j];
                uSamples *= ptVolume->auProbeCount[j];
            }
            tProbeData.tSpacing = ptVolume->tSpacing;
            tProbeData.bVisibility = ptBaked ? (ptBaked->uFlags & 8) != 0 : ptVolume->bVisibility;
        }
        // Capture/filter kernels require power-of-two dimensions of at least 32.
        if(ptBaked)
            ptProbe->uResolution = ptBaked->uResolution;
        uint32_t uResolution = 32;
        while(uResolution < ptProbe->uResolution && uResolution < 1024)
            uResolution *= 2;
        ptProbe->uResolution = uResolution;
        tProbeData.tTargetSize = (plVec2){(float)uResolution, (float)uResolution};
        tProbeData.uDataPackIndex = ptBaked ? 0 : pl__renderer_probe_data_pack_index(ptScene, uResolution);
        tProbeData.iMips = (int)(uint32_t)floorf(log2f((float)uResolution)) - 3;
        // One entry per component; per-sample capture state lives in sbtSamples.
        pl_sb_resize(tProbeData.sbtSamples, uSamples);
        for(uint32_t j = 0; j < uSamples; j++)
            tProbeData.sbtSamples[j] = (plProbeSample){.bInitialized = ptBaked != NULL};
        pl__renderer_probe_create_textures(ptScene, &tProbeData);
        if(ptBaked)
            pl__renderer_probe_upload_bake(ptScene, &tProbeData, ptBaked);
        pl_sb_push(ptScene->sbtProbeData, tProbeData);
    }
}

static void
pl__renderer_add_lights_to_scene(plScene* ptScene, uint32_t uCount, const plEntity* atLights)
{
    for(uint32_t i = 0; i < uCount; i++)
    {
        plRendererLight tRendererLight = {
            .tEntity = atLights[i]
        };

        plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, atLights[i]);

        if(ptLight->tType == PL_LIGHT_TYPE_POINT)
        {  
            if(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW)
            {
                tRendererLight.ptShadowBufferOffset = pl__renderer_allocate_node(ptScene, &ptScene->tShadowCameraFreeList, sizeof(plMat4) * 6);
            }
            pl_sb_push(ptScene->sbtPointLights, tRendererLight);
        }
        else if(ptLight->tType == PL_LIGHT_TYPE_SPOT)
        {  
            if(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW)
            {
                tRendererLight.ptShadowBufferOffset = pl__renderer_allocate_node(ptScene, &ptScene->tShadowCameraFreeList, sizeof(plMat4));
            }
            pl_sb_push(ptScene->sbtSpotLights, tRendererLight);
        }
        else
        {
            pl_sb_push(ptScene->sbtDirectionLights, tRendererLight);
        }
    }
    
}

static void
pl__renderer_update_instance_buffer(plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "update shadow instance buffer");

    plDevice* ptDevice  = gptData->ptDevice;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;
    
    // update transform & instance buffers since we are now using indices
    plBuffer* ptInstanceBuffer = gptGfx->get_buffer(ptDevice, ptScene->tInstanceBuffer);

    const uint32_t uObjectCount = pl_sb_size(ptScene->sbuActiveDrawables);

    if(ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT)
    {
        for(uint32_t i = 0; i < uObjectCount; i++)
        {
            plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbuActiveDrawables[i]];

            for(int32_t iViewport = 0; iViewport < 6; iViewport++)
            {
                for(uint32_t uInstance = 0; uInstance < ptDrawable->uInstanceCount; uInstance++)
                {
                    uint32_t uTransformIndex = ptScene->sbtDrawables[ptScene->sbuActiveDrawables[i]].uTransformIndex + uInstance;

                    plShadowInstanceBufferData tShadowInstanceData = {
                        .uTransformIndex = uTransformIndex,
                        .iViewportIndex  = iViewport
                    };
                    
                    memcpy(&ptInstanceBuffer->tMemoryAllocation.pHostMapped[(ptDrawable->uInstanceIndex + uInstance + ptDrawable->uInstanceCount * iViewport)  * sizeof(tShadowInstanceData)], &tShadowInstanceData, sizeof(tShadowInstanceData));
                }
            }
        }
    }
    else
    {
        for(uint32_t i = 0; i < uObjectCount; i++)
        {
            plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbuActiveDrawables[i]];

            // if using instancing, set index into instance buffer and
            // this includes setting the viewport instance data for multiviewport
            // shadow technique
            for(int32_t iViewport = 0; iViewport < 6; iViewport++)
            {
                for(uint32_t uInstance = 0; uInstance < ptDrawable->uInstanceCount; uInstance++)
                {
                    uint32_t uTransformIndex = ptScene->sbtDrawables[ptScene->sbuActiveDrawables[i]].uTransformIndex + uInstance;

                    plShadowInstanceBufferData tShadowInstanceData = {
                        .uTransformIndex = uTransformIndex,
                        .iViewportIndex  = 0
                    };
                    
                    memcpy(&ptInstanceBuffer->tMemoryAllocation.pHostMapped[(ptDrawable->uInstanceIndex + uInstance + ptDrawable->uInstanceCount * iViewport) * sizeof(tShadowInstanceData)], &tShadowInstanceData, sizeof(tShadowInstanceData));
                }
            }
        }
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] material shader variants
//-----------------------------------------------------------------------------

static void
pl__renderer_load_shaders(plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "create shaders");

    ptScene->tViewBGLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view");
    ptScene->tShadowGlobalBGLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "shadow");

    if(!(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_ACTIVE))
    {
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
        return;
    }


    PL_LOG_INFO_F(gptLog, gptData->uLogChannel, "reload shaders for scene %s", ptScene->pcName);

    plShaderOptions tOriginalOptions = *gptShader->get_options();

    plShaderOptions tNewDefaultShaderOptions = {
        .eOptimizationLevel = PL_RENDERER_SHADER_OPTIMIZATION,
        .apcIncludeDirectories = {
            "../shaders/"
        },
        .apcDirectories = {
            "../shaders/"
        },
        .eFlags = PL_SHADER_FLAGS_AUTO_OUTPUT
            #ifdef PL_CONFIG_DEBUG
                | PL_SHADER_FLAGS_INCLUDE_DEBUG | PL_SHADER_FLAGS_ALWAYS_COMPILE
            #endif

    };
    gptShader->set_options(&tNewDefaultShaderOptions);


    int aiLightingConstantData[] = {ptScene->tShaderDebugMode};

    plShaderVariantDesc tDeferredVariant = {
        .ptAttachmentInfo = &gptData->tDeferredLightingAttachmentInfo,
        .pFragmentConstants = aiLightingConstantData
    };
    
    if(ptScene->tShaderDebugMode)
        ptScene->tDirectionalLightingShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_debug", &tDeferredVariant);
    else
    {
        ptScene->tSunShader                 = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_sun", &tDeferredVariant);
        ptScene->tDirectionalLightingShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_directional", &tDeferredVariant);
    }

    ptScene->tClusteredLightingShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_clustered", &tDeferredVariant);
    ptScene->tSpotLightingShader      = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_spot", &tDeferredVariant);
    ptScene->tPointLightingShader     = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting_point", &tDeferredVariant);
    ptScene->tProbeLightingShader     = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "deferred_lighting", &tDeferredVariant);

    plShaderVariantDesc tTerrainVariant = {
        .ptAttachmentInfo = &gptData->tDeferredLightingAttachmentInfo,
        .pFragmentConstants = aiLightingConstantData,
    };
    if(ptScene->tShaderDebugMode)
        ptScene->tTerrainShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "terrain_debug", &tTerrainVariant);
    else
        ptScene->tTerrainShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "terrain", &tTerrainVariant);

    plShaderVariantDesc tShadowVariant = {
        .ptAttachmentInfo = &gptData->tDepthAttachmentInfo
    };
    ptScene->tTerrainShadowShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "terrain_shadow", &tShadowVariant);
    ptScene->tShadowShader        = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "shadow", &tShadowVariant);

    plShaderVariantDesc tTransparentVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo
    };
    ptScene->tSkyShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "sky", &tTransparentVariant);

    // compute
    ptScene->tSkinningShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "skinning", NULL);
    ptScene->tSunTransmissionLutShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "sky_transmission_lut", NULL);
    ptScene->tSunMultiscatterShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "sky_multiscatter_lut", NULL);
    ptScene->tSkyViewLutShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "sky_lut", NULL);
    ptScene->tSkyAerialLutShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "sky_aerial_lut", NULL);
    ptScene->tSkyAerialShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "sky_aerial", NULL);
    ptScene->tCloudShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "clouds", NULL);
    ptScene->tCloudLowResShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cloud_lowres", NULL);
    ptScene->tCloudCompositeShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cloud_composite", NULL);
    ptScene->tCloudTemporalShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cloud_temporal", NULL);
    ptScene->tCloudShadowShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cloud_shadow", NULL);


    plGraphicsState tAlphaShadowState = {
        .bDepthWriteEnabled  = 1,
        .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
        .eCullMode           = PL_CULL_MODE_NONE,
        .bWireframe          = 0,
        .bDepthClampEnabled  = 1,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_KEEP,
        .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
        .eStencilOpPass      = PL_STENCIL_OP_KEEP
    };

    plShaderVariantDesc tAlphaShadowVariant = {
        .ptAttachmentInfo = &gptData->tDepthAttachmentInfo,
        .ptGraphicsState = &tAlphaShadowState
    };
    ptScene->tShadowAlphaShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "alphashadow", &tAlphaShadowVariant);

    plGraphicsState tGBufferFileVariantTemp = {
        .bDepthWriteEnabled  = true,
        .eDepthMode          = PL_COMPARE_MODE_GREATER,
        .eCullMode           = PL_CULL_MODE_CULL_BACK,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_KEEP,
        .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
        .eStencilOpPass      = PL_STENCIL_OP_KEEP,
        .bWireframe          = false
    };

    plShaderVariantDesc tGBufferVariant = {
        .ptAttachmentInfo = &gptData->tDeferredLightingAttachmentInfo,
        .pVertexConstants = aiLightingConstantData,
        .pFragmentConstants = aiLightingConstantData,
        .ptGraphicsState = &tGBufferFileVariantTemp
    };

    if(ptScene->tShaderDebugMode)
    {
        ptScene->tGBufferFillShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill_debug", &tGBufferVariant);
        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tGBufferFillNoCullShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill_debug", &tGBufferVariant);

        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tGBufferFileVariantTemp.bWireframe = true;
        ptScene->tGBufferFillWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill_debug", &tGBufferVariant);
        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tGBufferFillNoCullWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill_debug", &tGBufferVariant);
    }
    else
    {
        tGBufferVariant.pFragmentConstants = NULL;
        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        ptScene->tGBufferFillShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill", &tGBufferVariant);
        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tGBufferFillNoCullShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill", &tGBufferVariant);

        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tGBufferFileVariantTemp.bWireframe = true;
        ptScene->tGBufferFillWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill", &tGBufferVariant);
        tGBufferFileVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tGBufferFillNoCullWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "gbuffer_fill", &tGBufferVariant);
    }

    plGraphicsState tForwardVariantTemp = {
        .bDepthWriteEnabled  = 1,
        .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
        .eCullMode           = PL_CULL_MODE_CULL_BACK,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_KEEP,
        .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
        .eStencilOpPass      = PL_STENCIL_OP_KEEP,
        .bWireframe          = false
    };

    plShaderVariantDesc tForwardVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo,
        .pVertexConstants = aiLightingConstantData,
        .pFragmentConstants = aiLightingConstantData,
        .ptGraphicsState = &tForwardVariantTemp
    };

    if(ptScene->tShaderDebugMode)
    {
        ptScene->tForwardShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tForwardNoCullShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = true;
        ptScene->tForwardWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tForwardNoCullWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = true;
        tForwardVariantTemp.bDepthWriteEnabled = false;
        ptScene->tForwardWireframeTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = false;
        ptScene->tForwardTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        tForwardVariantTemp.bWireframe = true;
        tForwardVariantTemp.bDepthWriteEnabled = false;
        ptScene->tForwardNoCullWireframeTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        tForwardVariantTemp.bWireframe = false;
        ptScene->tForwardNoCullTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tForwardVariant);
    }
    else
    {
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        ptScene->tForwardShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tForwardNoCullShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = true;
        ptScene->tForwardWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        ptScene->tForwardNoCullWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);

        tForwardVariantTemp.bDepthWriteEnabled = false;
        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = true;
        tForwardVariantTemp.bDepthWriteEnabled = false;
        ptScene->tForwardWireframeTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_CULL_BACK;
        tForwardVariantTemp.bWireframe = false;
        ptScene->tForwardTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        tForwardVariantTemp.bWireframe = true;
        tForwardVariantTemp.bDepthWriteEnabled = false;
        ptScene->tForwardNoCullWireframeTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);

        tForwardVariantTemp.eCullMode = PL_CULL_MODE_NONE;
        tForwardVariantTemp.bWireframe = false;
        ptScene->tForwardNoCullTransparent = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tForwardVariant);
    }

    plShaderVariantDesc tFoliageVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo,
        .pVertexConstants = aiLightingConstantData,
        .pFragmentConstants = aiLightingConstantData,
        // .ptGraphicsState = &tForwardVariantTemp
    };

    ptScene->tFoliageShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "foliage", &tFoliageVariant);

    plGraphicsState tTransmissionVariantTemp = {
        .bDepthWriteEnabled  = 1,
        .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
        .eCullMode           = PL_CULL_MODE_NONE,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_KEEP,
        .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
        .eStencilOpPass      = PL_STENCIL_OP_KEEP,
        .bWireframe          = false
    };

    plShaderVariantDesc tTransmissionVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo,
        .pVertexConstants = aiLightingConstantData,
        .pFragmentConstants = aiLightingConstantData,
        .ptGraphicsState = &tTransmissionVariantTemp
    };

    if(ptScene->tShaderDebugMode)
    {
        ptScene->tTransmissionShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tTransmissionVariant);
        tTransmissionVariantTemp.bWireframe = true;
        ptScene->tTransmissionWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward_debug", &tTransmissionVariant);
    }
    else
    {
        ptScene->tTransmissionShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "transmission", &tTransmissionVariant);
        tTransmissionVariantTemp.bWireframe = true;
        ptScene->tTransmissionWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "transmission", &tTransmissionVariant);
    }

    plGraphicsState tOutlineVariantTemp = {
        .bDepthWriteEnabled  = 1,
        .bStencilTestEnabled = 1,
        .eDepthMode          = PL_COMPARE_MODE_GREATER_OR_EQUAL,
        .eCullMode           = PL_CULL_MODE_NONE,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_REPLACE,
        .eStencilOpDepthFail = PL_STENCIL_OP_REPLACE,
        .eStencilOpPass      = PL_STENCIL_OP_REPLACE,
        .bWireframe          = false
    };

    plShaderVariantDesc tOutlineVariant = {
        .ptAttachmentInfo = &gptData->tTransparentAttachmentInfo,
        .ptGraphicsState = &tOutlineVariantTemp
    };

    ptScene->tOutlineShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tOutlineVariant);
    tOutlineVariantTemp.eCullMode = PL_CULL_MODE_NONE;
    ptScene->tOutlineNoCullShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "forward", &tOutlineVariant);

    plGraphicsState tTerrainVariantTemp = {
        .bDepthWriteEnabled  = 1,
        .eDepthMode          = PL_COMPARE_MODE_GREATER,
        .eCullMode           = PL_CULL_MODE_NONE,
        .eStencilMode        = PL_COMPARE_MODE_ALWAYS,
        .uStencilRef         = 0xff,
        .uStencilMask        = 0xff,
        .eStencilOpFail      = PL_STENCIL_OP_KEEP,
        .eStencilOpDepthFail = PL_STENCIL_OP_KEEP,
        .eStencilOpPass      = PL_STENCIL_OP_KEEP,
        .bWireframe          = 1
    };

    plShaderVariantDesc tTerrainWireframeVariant = {
        .ptAttachmentInfo = &gptData->tMainAttachmentInfo,
        .ptGraphicsState = &tTerrainVariantTemp,
    };
    ptScene->tTerrainWireframeShader = gptShaderLibrary->get_shader(ptScene->ptShaderLibrary, "terrain", &tTerrainWireframeVariant);
    
    gptShader->set_options(&tOriginalOptions);
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] debug drawlist population
//-----------------------------------------------------------------------------

static void
pl__renderer_render_debug_view(plView* ptView, const plRenderViewDesc* ptViewDesc)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    plScene* ptScene   = ptView->ptParentScene;
    const plCamera* ptCamera = ptViewDesc->ptCamera;

    if(ptView->bFreezeCameraNextFrame || !ptView->bFrozenCamera)
    {
        ptView->tCullCamera = *ptCamera;
        ptView->bFreezeCameraNextFrame = false;
    }

    const plCamera* ptCullCamera = ptView->bFrustumCulling ? &ptView->tCullCamera : NULL;

    // debug lights
    if(ptView->bDrawLightsDebug)
    {
        PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "draw lights");

        plLightComponent* ptLights = NULL;
        const uint32_t uLightCount = gptEcs->get_components(ptScene->ptComponentLibrary, gptData->tLightComponentType, (void**)&ptLights, NULL);

        for(uint32_t i = 0; i < uLightCount; i++)
        {
            if(ptLights[i].tFlags & PL_LIGHT_FLAG_VISUALIZER)
            {
                const plVec4 tColor = {.rgb = ptLights[i].tColor, .a = 1.0f};
                if(ptLights[i].tType == PL_LIGHT_TYPE_POINT)
                {
                    plSphere tSphere = {
                        .fRadius = ptLights[i].fRadius,
                        .tCenter = ptLights[i].tPosition
                    };
                    gptDraw->add_3d_sphere(ptView->pt3DDrawList, tSphere, 6, 6, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.005f});
                    tSphere.fRadius = ptLights[i].fRange;
                    plSphere tSphere2 = {
                        .fRadius = ptLights[i].fRange,
                        .tCenter = ptLights[i].tPosition
                    };
                    gptDraw->add_3d_sphere(ptView->pt3DDrawList, tSphere2, 0, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
                }
                else if(ptLights[i].tType == PL_LIGHT_TYPE_SPOT)
                {
                    plCone tCone0 = {
                        .fRadius = tanf(ptLights[i].fOuterConeAngle * 0.5f) * ptLights[i].fRange,
                        .tTipPos = ptLights[i].tPosition,
                        .tBasePos = pl_add_vec3(ptLights[i].tPosition, pl_mul_vec3_scalarf(ptLights[i].tDirection, ptLights[i].fRange))
                    };
                    gptDraw->add_3d_cone(ptView->pt3DDrawList, tCone0, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});

                    if(ptLights[i].fInnerConeAngle > 0.0f)
                    {
                        plCone tCone1 = {
                            .fRadius = tanf(ptLights[i].fInnerConeAngle) * ptLights[i].fRange,
                            .tTipPos = ptLights[i].tPosition,
                            .tBasePos = pl_add_vec3(ptLights[i].tPosition, pl_mul_vec3_scalarf(ptLights[i].tDirection, ptLights[i].fRange))
                        };
                        gptDraw->add_3d_cone(ptView->pt3DDrawList, tCone1, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
                    }
                }

                else if(ptLights[i].tType == PL_LIGHT_TYPE_DIRECTIONAL)
                {
                    plVec3 tDirection = pl_norm_vec3(ptLights[i].tDirection);
                    plCone tCone0 = {
                        .fRadius = 0.125f,
                        .tBasePos = (plVec3){0.0f, 3.0f, 0.0f},
                        .tTipPos = pl_add_vec3((plVec3){0.0f, 3.0f, 0.0f}, pl_mul_vec3_scalarf(tDirection, 0.25f))
                    };
                    gptDraw->add_3d_cone(ptView->pt3DDrawList, tCone0, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
                    plCylinder tCylinder = {
                        .fRadius = 0.0625f,
                        .tBasePos = tCone0.tBasePos,
                        .tTipPos = pl_add_vec3((plVec3){0.0f, 3.0f, 0.0f}, pl_mul_vec3_scalarf(tDirection, -0.25f))
                    };
                    gptDraw->add_3d_cylinder(ptView->pt3DDrawList, tCylinder, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
                }
            }
        }
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
    }

    // debug bounding boxes
    if(ptView->bDrawBoundingBoxesDebug)
    {
        PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "draw bounding boxes");
        const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];

            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);

            uint32_t uInstances = pl_sb_size(ptDrawableResources->sbtEntities);
            for(uint32_t j = 0; j < uInstances; j++)
            {
                plEntity tInstancedEntity = ptDrawableResources->sbtEntities[j];
                plObjectComponent* ptInstancedObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tInstancedEntity);
                gptDraw->add_3d_aabb(ptView->pt3DDrawList, ptInstancedObject->tAABB.tMin, ptInstancedObject->tAABB.tMax, (plDrawLineOptions){.uColor = PL_COLOR_32_RGB(1.0f, 0.2f, 0.0f), .fThickness = 0.02f});
            }
            gptDraw->add_3d_aabb(ptView->pt3DDrawList, ptObject->tAABB.tMin, ptObject->tAABB.tMax, (plDrawLineOptions){.uColor = PL_COLOR_32_RGB(0.2f, 0.8f, 0.0f), .fThickness = 0.02f});
        }
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
    }

    if(ptView->bDrawObjectNames)
    {
        PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "draw names");
        plEcsTypeKey tTagType = gptEcs->get_ecs_type_key_tag();
        const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
        for(uint32_t i = 0; i < uDrawableCount; i++)
        {
            uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
            plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];

            uint32_t uInstances = pl_sb_size(ptDrawableResources->sbtEntities);
            for(uint32_t j = 0; j < uInstances; j++)
            {
                plEntity tInstancedEntity = ptDrawableResources->sbtEntities[j];
                plTagComponent* ptTag = gptEcs->get_component(ptScene->ptComponentLibrary, tTagType, tInstancedEntity);
                plObjectComponent* ptInstancedObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tInstancedEntity);

                if(ptTag)
                    gptDraw->add_3d_text(ptView->pt3DDrawList, pl_aabb_center(&ptInstancedObject->tAABB), (plDrawTextOptions){.uColor = PL_COLOR_32_RGB(1.0f, 0.2f, 0.0f), .ptFont = gptUI->get_default_font()}, ptTag->pcName);
            }

            plTagComponent* ptTag = gptEcs->get_component(ptScene->ptComponentLibrary, tTagType, ptDrawableResources->tEntity);
            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
            if(ptTag)
                gptDraw->add_3d_text(ptView->pt3DDrawList, pl_aabb_center(&ptObject->tAABB), (plDrawTextOptions){.uColor = PL_COLOR_32_RGB(0.2f, 0.8f, 0.0f), .ptFont = gptUI->get_default_font()}, ptTag->pcName);
        }
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
    }

    // debug bvh
    if(ptView->bDrawBvhDebug)
    {
        PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "draw BVH");

        plObjectComponent* ptComponents = NULL;
        gptEcs->get_components(ptScene->ptComponentLibrary, gptData->tObjectComponentType, (void**)&ptComponents, NULL);

        plBVHNode* ptNode = NULL;
        uint32_t uLeafIndex = UINT32_MAX;
        while (gptBvh->traverse(&ptScene->tBvh, &ptNode, &uLeafIndex))
        {
            if(uLeafIndex != UINT32_MAX)
            {
                plObjectComponent* ptObject = &ptComponents[uLeafIndex];
                gptDraw->add_3d_aabb(ptView->pt3DDrawList, ptObject->tAABB.tMin, ptObject->tAABB.tMax, (plDrawLineOptions){.fThickness = 0.02f, .uColor = PL_COLOR_32_DARK_BLUE});
            }
            else
            {
                gptDraw->add_3d_aabb(ptView->pt3DDrawList, ptNode->tAABB.tMin, ptNode->tAABB.tMax, (plDrawLineOptions){.fThickness = 0.02f, .uColor = PL_COLOR_32_WHITE});
            }
        }
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
    }

    if(ptView->bShowOrigin)
    {
        const plMat4 tTransform = pl_identity_mat4();
        gptDraw->add_3d_transform(ptView->pt3DDrawList, &tTransform, 10.0f, (plDrawLineOptions){.fThickness = 0.02f});
    }

    const plRenderEnvironment* ptEnvironment = &ptScene->tPrepared.tEnvironment;

    if(ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_SHOW_VISUALIZER)
    {
        const plVec4 tColor = {.rgb = ptEnvironment->tSunColor, .a = 1.0f};
        plVec3 tDirection = pl_norm_vec3(ptEnvironment->tSunDirection);
        plCone tCone0 = {
            .fRadius = 0.125f,
            .tBasePos = pl_add_vec3((plVec3){0.0f, 3.0f, 0.0f}, pl_mul_vec3_scalarf(tDirection, -0.25f)),
            .tTipPos = (plVec3){0.0f, 3.0f, 0.0f}
        };
        gptDraw->add_3d_cone(ptView->pt3DDrawList, tCone0, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
        plCylinder tCylinder = {
            .fRadius = 0.0625f,
            .tBasePos = tCone0.tBasePos,
            .tTipPos = pl_add_vec3(tCone0.tBasePos, pl_mul_vec3_scalarf(tDirection, -1.0f))
        };
        gptDraw->add_3d_cylinder(ptView->pt3DDrawList, tCylinder, 0, (plDrawLineOptions){.uColor = PL_COLOR_32_VEC4(tColor), .fThickness = 0.01f});
    }

    if(ptView->bFrozenCamera)
    {
        const plDrawFrustumDesc tFrustumDesc = {
            .fAspectRatio = ptCullCamera->fAspectRatio,
            .fFarZ        = ptCullCamera->fFarZ,
            .fNearZ       = ptCullCamera->fNearZ,
            .fYFov        = ptCullCamera->fYFov
        };
        gptDraw->add_3d_frustum(ptView->pt3DSelectionDrawList, &ptCullCamera->tInvViewMat, tFrustumDesc, (plDrawLineOptions){.uColor = PL_COLOR_32_YELLOW, .fThickness = 0.02f});
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] global sky probe capture
//-----------------------------------------------------------------------------

static void
pl__renderer_update_sky_probe(plScene* ptScene)
{

    const plRenderEnvironment* ptEnvironment = &ptScene->tPrepared.tEnvironment;
    const plRenderSettings* ptSettings = &ptScene->tPrepared.tSettings;


    // for convenience
    plDevice* ptDevice = gptData->ptDevice;
    plDrawStream* ptStream = &gptData->tDrawStream;

    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plTimelineSemaphore* ptSemaphore = gptStarter->get_current_timeline_semaphore();

    plEnvironmentProbeDataPack* ptPack = &ptScene->sbtProbeDataPacks[ptScene->tDefaultProbeData.uDataPackIndex];
    plGpuProbe tProbeData = {
        .tPosition              = {0},
        .fRangeSqr              = FLT_MAX,
        .uGGXEnvSampler         = ptScene->tDefaultProbeData.uGGXEnvSampler,
        .uDiffuseSHSampler      = ptScene->tDefaultProbeData.uDiffuseSHSampler,
        .uCharlieEnvSampler     = ptScene->tDefaultProbeData.uSheenEnvSampler,
        .tMin.xyz               = (plVec3){-FLT_MAX, -FLT_MAX, -FLT_MAX},
        .tMax.xyz               = (plVec3){FLT_MAX, FLT_MAX, FLT_MAX},
        .iMips                  = ptScene->tDefaultProbeData.iMips,
        .iDiffuse               = 1,
        .iReflection            = 1,
        .iParallaxCorrection    = 0
    };
    pl_sb_push(ptScene->sbtGPUProbeData, tProbeData);

    plEnvironmentProbeData* ptProbe = &ptScene->tDefaultProbeData;
    plProbeSample* ptSample = &ptProbe->sbtSamples[0];
    if(ptSample->bInitialized && ptScene->uScheduledProbe != 0)
        return;
    if(ptSample->bFiltering)
    {
        pl__renderer_probe_create_environment_map(ptScene, ptProbe, 512, true, NULL);
        return;
    }
    const uint32_t uFaceCount = ptSample->bInitialized ? 1 : 6;

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~common data~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    const plVec3 atPitchYawRoll[6] = {
        {    0.0f,  PL_PI_2,  0.0f },
        {    0.0f, -PL_PI_2,  0.0f },
        {  PL_PI_2,   PL_PI,  0.0f },
        { -PL_PI_2,   PL_PI,  0.0f },
        {    PL_PI,    0.0f, PL_PI },
        {     0.0f,    0.0f,  0.0f },
    };


    // for(uint32_t uProbeIndex = 0; uProbeIndex < uProbeCount; uProbeIndex++)
    {
        ptScene->tDefaultProbeData.tViewData.tViewportSize = (plVec4){.x = ptScene->tDefaultProbeData.tTargetSize.x, .y = ptScene->tDefaultProbeData.tTargetSize.y, .z = 1.0f, .w = 1.0f};
        ptScene->tDefaultProbeData.tViewData.tCameraPos.xyz = (plVec3){0};
        ptScene->tDefaultProbeData.tViewData.fCameraRange  = 100000.0f - 0.26f;
        ptScene->tDefaultProbeData.tViewData.fCameraNearZ  = 0.26f;
        ptScene->tDefaultProbeData.tViewData.fAspectRatio  = 1.0f;

        //~~~~~~~~~~~~~~~~~~~~~~~~~~~~probe face pre-calc~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        plDrawArea tArea = {
            .ptDrawStream = ptStream,
            .atScissors = 
            {
                    {
                        .uWidth  = (uint32_t)ptScene->tDefaultProbeData.tTargetSize.x,
                        .uHeight = (uint32_t)ptScene->tDefaultProbeData.tTargetSize.x,
                    }
            },
            .atViewports =
            {
                    {
                        .fWidth  = (float)ptScene->tDefaultProbeData.tTargetSize.x,
                        .fHeight = (float)ptScene->tDefaultProbeData.tTargetSize.x,
                        .fMaxDepth = 1.0f
                    }
            }
        };
        

        plCamera atEnvironmentCamera[6] = {0};

        for(uint32_t uFaceIndex = 0; uFaceIndex < 6; uFaceIndex++)
        {
            gptCamera->init(&atEnvironmentCamera[uFaceIndex]);
            atEnvironmentCamera[uFaceIndex].eProjectionType = PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE;
            atEnvironmentCamera[uFaceIndex].eDepthMode      = PL_CAMERA_DEPTH_MODE_REVERSE_Z;
            atEnvironmentCamera[uFaceIndex].tPosition   = (plVec3d){0};
            atEnvironmentCamera[uFaceIndex].fNearZ       = 0.26f;
            atEnvironmentCamera[uFaceIndex].fFarZ        = 100000.0f;
            atEnvironmentCamera[uFaceIndex].fYFov        = PL_PI_2;
            atEnvironmentCamera[uFaceIndex].fAspectRatio = 1.0f;
            gptCamera->set_euler(&atEnvironmentCamera[uFaceIndex], atPitchYawRoll[uFaceIndex].x, atPitchYawRoll[uFaceIndex].y, atPitchYawRoll[uFaceIndex].z);
            gptCamera->update(&atEnvironmentCamera[uFaceIndex]);

            ptScene->tDefaultProbeData.tViewData.tCameraProjection[uFaceIndex]     = atEnvironmentCamera[uFaceIndex].tProjMat;
            ptScene->tDefaultProbeData.tViewData.tCameraView[uFaceIndex]           = atEnvironmentCamera[uFaceIndex].tViewMat;
            ptScene->tDefaultProbeData.tViewData.tInvViewMatNoTranslation[uFaceIndex] = atEnvironmentCamera[uFaceIndex].tInvViewMatNoTranslation;
            ptScene->tDefaultProbeData.tViewData.tCameraProjectionInv[uFaceIndex]  = pl_mat4_invert(&atEnvironmentCamera[uFaceIndex].tProjMat);
            ptScene->tDefaultProbeData.tViewData.tCameraViewInv[uFaceIndex]        = pl_mat4_invert(&atEnvironmentCamera[uFaceIndex].tViewMat);
            ptScene->tDefaultProbeData.tViewData.tCameraViewProjection[uFaceIndex] = pl_mul_mat4(&atEnvironmentCamera[uFaceIndex].tProjMat, &atEnvironmentCamera[uFaceIndex].tViewMat);
        }

        // copy global buffer data for probe rendering
        plBuffer* ptProbeGlobalBuffer = gptGfx->get_buffer(ptDevice, ptScene->tDefaultProbeData.tViewBuffer);
        memcpy(ptProbeGlobalBuffer->tMemoryAllocation.pHostMapped, &ptScene->tDefaultProbeData.tViewData, sizeof(plGpuViewData));

        for(uint32_t uFaceIndex = 0; uFaceIndex < uFaceCount; uFaceIndex++)
        {

            if(ptEnvironment->eMode & PL_RENDERER_SKY_MODE_REALISTIC)
            {
                plCommandBuffer* ptSunCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "sky probe sky-view LUT");
                gptGfx->begin_command_recording(ptSunCmdBuffer);

                plPassResources tPassResources0 = {
                    .atTextures = {
                        {
                            .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                            .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                            .eStages = PL_PIPELINE_STAGE_COMPUTE,
                            .tHandle = ptScene->atSunTransmissionLut[uFrameIdx]
                        },
                        {
                            .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                            .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                            .eStages = PL_PIPELINE_STAGE_COMPUTE,
                            .tHandle = ptScene->atSunMultiscatterLut[uFrameIdx]
                        },
                        {
                            .eUsage  = PL_TEXTURE_USAGE_STORAGE,
                            .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                            .eStages = PL_PIPELINE_STAGE_COMPUTE,
                            .tHandle = ptScene->tSkyProbeLut
                        }
                    }
                };

                gptGfx->begin_compute_pass(ptSunCmdBuffer, &tPassResources0);
                gptGfx->push_debug_group(ptSunCmdBuffer, "Sky LUT", (plVec4){0.33f, 0.42f, 0.70f, 1.0f});

                plDispatch tDispatch3 = {
                    .uGroupCountX = (uint32_t)ceilf(ptSettings->tSky.tSkyLutResolution.x / 8.0f),
                    .uGroupCountY = (uint32_t)ceilf(ptSettings->tSky.tSkyLutResolution.y / 8.0f),
                    .uGroupCountZ = 1,
                    .uThreadPerGroupX = 8,
                    .uThreadPerGroupY = 8,
                    .uThreadPerGroupZ = 1
                };

                // Integrate the sky-view LUT for this camera.
                gptGfx->bind_compute_shader(ptSunCmdBuffer, ptScene->tSkyViewLutShader);
                plBindGroupHandle atSkyLutBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptScene->tDefaultProbeData.tViewBG, ptScene->tSkyProbeLutBG2 };
                gptGfx->bind_compute_bind_groups(ptSunCmdBuffer, ptScene->tSkyViewLutShader, 0, PL_ARRAYSIZE(atSkyLutBGs), atSkyLutBGs, 0, NULL);

                gptGfx->dispatch(ptSunCmdBuffer, 1, &tDispatch3);

                gptGfx->pop_debug_group(ptSunCmdBuffer);
                gptGfx->end_compute_pass(ptSunCmdBuffer);

                gptGfx->end_command_recording(ptSunCmdBuffer);

                const plSubmitInfo tSunTransmissionSubmitInfo = {
                    .uWaitSemaphoreCount     = 1,
                    .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
                    .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                    .uSignalSemaphoreCount   = 1,
                    .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
                    .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
                };
                gptGfx->submit_command_buffer(ptSunCmdBuffer, &tSunTransmissionSubmitInfo);
                gptGfx->return_command_buffer(ptSunCmdBuffer);
            }

            plCommandBuffer* ptCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "global sky probe capture");
            gptGfx->begin_command_recording(ptCmdBuffer);

            uint32_t uFace = ptSample->uCurrentFace + uFaceIndex;
            PL_RENDERER_STAT("renderer / sky probe faces rendered", 1);
            uFace = uFace % 6;

            plRenderInfo tForwardRenderInfo = {
           .tRenderArea = {
                    .tMin = {0},
                    .tMax = ptScene->tDefaultProbeData.tTargetSize
                },
                .atColorAttachments = {
                    {
                        .tTexture       = ptScene->tDefaultProbeData.atRawOutputTextureViews[uFace],
                        .eLoadOp        = PL_LOAD_OP_CLEAR,
                        .eStoreOp       = PL_STORE_OP_STORE,
                        .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                        .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
                    }
                },
                .tDepthAttachment = {
                    .tTexture        = ptPack->atDepthTextureViews[uFace],
                    .eLoadOp         = PL_LOAD_OP_CLEAR,
                    .eStoreOp        = PL_STORE_OP_STORE,
                    .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .fClearZ         = 0.0f
                },
                .tStencilAttachment = {
                    .tTexture        = ptPack->atDepthTextureViews[uFace],
                    .eLoadOp         = PL_LOAD_OP_CLEAR,
                    .eStoreOp        = PL_STORE_OP_STORE,
                    .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                    .uClearStencil   = 0
                }
            };

            gptGfx->consumer_barrier(ptCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
            gptGfx->begin_render_pass(ptCmdBuffer, &tForwardRenderInfo, NULL);
            gptGfx->set_depth_bias(ptCmdBuffer, 0.0f, 0.0f, 0.0f);
            
            if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX && ptScene->tSkyboxTexture.uIndex != 0)
            {
                plMat4 tTransformMat = pl_identity_mat4();
                pl__render_view_skybox_pass(ptScene, ptCmdBuffer, ptScene->tDefaultProbeData.tViewBG, &tTransformMat, &tArea, uFace);  
            }
            else if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
            {
                plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t));
                uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
                *ptDynamicData = uFace;
                gptGfx->bind_shader(ptCmdBuffer, ptScene->tSkyShader);
                plBindGroupHandle atSkyBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptScene->tDefaultProbeData.tViewBG, ptScene->tSkyProbeBG2 };
                gptGfx->bind_graphics_bind_groups(ptCmdBuffer, ptScene->tSkyShader, 0, PL_ARRAYSIZE(atSkyBGs), atSkyBGs, 1, &tDynamicBinding);
                plDraw tDraw = {
                    .uInstanceCount = 1,
                    .uVertexCount = 3
                };
                gptGfx->draw(ptCmdBuffer, 1, &tDraw);
            }

            gptGfx->end_render_pass(ptCmdBuffer);
            if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
                pl__cloud_probe_composite(ptScene, &ptScene->tDefaultProbeData, ptPack, uFace, ptCmdBuffer);

            gptGfx->end_command_recording(ptCmdBuffer);

            const plSubmitInfo tProbeSubmitInfo = {
                .uWaitSemaphoreCount     = 1,
                .atWaitSemaphores        = {ptSemaphore},
                .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
                .uSignalSemaphoreCount   = 1,
                .atSignalSemaphores      = {ptSemaphore},
                .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
            };
            gptGfx->submit_command_buffer(ptCmdBuffer, &tProbeSubmitInfo);
            gptGfx->wait_on_command_buffer(ptCmdBuffer);
            gptGfx->return_command_buffer(ptCmdBuffer);
        }
        
        ptSample->uCurrentFace = (ptSample->uCurrentFace + uFaceCount) % 6;
        if(!ptSample->bInitialized)
        {
            pl__renderer_probe_create_environment_map(ptScene, ptProbe, 512, false, NULL);
            ptSample->uDirtyFaces = 0;
            ptSample->bRefreshPending = false;
        }
        else if(--ptSample->uDirtyFaces == 0)
        {
            ptSample->bFiltering = true;
            ptSample->uFilterStep = 0;
        }
    }
}

//-----------------------------------------------------------------------------
// [SECTION] probe selection
//-----------------------------------------------------------------------------

static void
pl__probe_selection_table_reset(plProbeSelectionTable* ptTable, bool bSkyAvailable)
{
    memset(ptTable->atEntries, 0, sizeof(ptTable->atEntries));
    ptTable->tLookup = (plHashMapStatic64){
        .auKeys        = ptTable->auKeys,
        .auValueBucket = ptTable->auValues,
        .uBucketCount  = PL_PROBE_SELECTION_HASH_SIZE
    };
    pl_hms_clear(&ptTable->tLookup);
    ptTable->uCount = 3;
    ptTable->uOverflowRequests = 0;
    ptTable->uInvalidRequests = 0;
    ptTable->atEntries[2].iCount = bSkyAvailable ? 1 : 0;
}

static uint32_t
pl__probe_selection_table_intern(plProbeSelectionTable* ptTable, plGpuProbeSelection tSelection)
{
    // Check before packing (including unused fields): truncation would alias
    // distinct selections. Invalid keys use the same safe fallback as overflow.
    if((uint32_t)tSelection.iProbe0 > 32767u || (uint32_t)tSelection.iProbe1 > 32767u || (uint32_t)tSelection.iProbe2 > 32767u || (uint32_t)tSelection.iReflectionProbe > UINT16_MAX || (uint32_t)tSelection.iCount > 3u)
    {
        ptTable->uInvalidRequests++;
        return 2;
    }

    if(tSelection.iCount == 0)
        return 1;

    if(memcmp(&tSelection, &ptTable->atEntries[2], sizeof(tSelection)) == 0)
        return 2;

    // Exact key: three 15-bit diffuse indices, a 16-bit reflection index and
    // a 2-bit count. Bit 63 stays zero, avoiding PL_DS_HASH_INVALID.
    const uint64_t uKey = (uint64_t)tSelection.iProbe0 | ((uint64_t)tSelection.iProbe1 << 15) | ((uint64_t)tSelection.iProbe2 << 30) | ((uint64_t)tSelection.iReflectionProbe << 45) | ((uint64_t)tSelection.iCount << 61);
    const uint64_t uExisting = pl_hms_get(&ptTable->tLookup, uKey);
    if(uExisting != PL_DS_HASH_INVALID)
        return (uint32_t)uExisting;
    
    // Never evict an entry: earlier draws may already reference it.
    if(ptTable->uCount > PL_MAX_PROBE_SELECTION_INDEX)
    {
        ptTable->uOverflowRequests++;
        return 2;
    }

    uint32_t uIndex = ptTable->uCount++;
    if(ptTable->uCount - 3 > ptTable->uPeakEntries)
        ptTable->uPeakEntries = ptTable->uCount - 3;
    ptTable->atEntries[uIndex] = tSelection;
    pl_hms_set(&ptTable->tLookup, uKey, uIndex);
    return uIndex;
}

// Select at the object's world-space bounds center, with stable ties by probe
// index. Reflection selection is independent of the three diffuse probes.
static plGpuProbeSelection
pl__renderer_select_probes(const plScene* ptScene, plVec3 tPosition)
{
    const plGpuProbe* ptProbes = ptScene->sbtGPUProbeData;
    const uint32_t uProbeCount = pl_sb_size(ptScene->sbtGPUProbeData);
    int aiIndices[3] = {0};
    float afDistances[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
    float fReflectionDistance = FLT_MAX;
    int iReflectionProbe = 0;
    int iCount = 0;
    for(uint32_t uCandidate = 0; uCandidate < pl_sb_size(ptScene->sbuProbeCandidates); uCandidate++)
    {
        uint32_t i = ptScene->sbuProbeCandidates[uCandidate];
        plVec3 tDelta = pl_sub_vec3(ptProbes[i].tPosition, tPosition);
        if(ptProbes[i].iGridX > 0)
        {
            for(uint32_t j = 0; j < 3; j++)
                tDelta.d[j] = tPosition.d[j] - pl_clampf(ptProbes[i].tMin.d[j], tPosition.d[j], ptProbes[i].tMax.d[j]);
        }
        float fDistanceSqr = pl_dot_vec3(tDelta, tDelta);
        if(fDistanceSqr > ptProbes[i].fRangeSqr)
            continue;
        if(ptProbes[i].iReflection && fDistanceSqr < fReflectionDistance)
        {
            fReflectionDistance = fDistanceSqr;
            iReflectionProbe = (int)i;
        }
        if(!ptProbes[i].iDiffuse)
            continue;

        for(int j = 0; j < 3; j++)
        {
            if(fDistanceSqr >= afDistances[j])
                continue;
            for(int k = 2; k > j; k--)
            {
                afDistances[k] = afDistances[k - 1];
                aiIndices[k] = aiIndices[k - 1];
            }
            afDistances[j] = fDistanceSqr;
            aiIndices[j] = (int)i;
            if(iCount < 3)
                iCount++;
            break;
        }
    }

    // Probe zero is the global sky fallback, when one is available.
    if(iCount == 0 && uProbeCount > 0)
        iCount = 1;
    return (plGpuProbeSelection){
        .iProbe0          = aiIndices[0],
        .iProbe1          = aiIndices[1],
        .iProbe2          = aiIndices[2],
        .iCount           = iCount,
        .iReflectionProbe = iReflectionProbe
    };
}

static uint32_t
pl__renderer_intern_probe_selection(plScene* ptScene, plGpuProbeSelection tSelection)
{
    uint32_t uOldCount = ptScene->tProbeSelections.uCount;
    uint32_t uIndex = pl__probe_selection_table_intern(&ptScene->tProbeSelections, tSelection);
    if(ptScene->tProbeSelections.uCount != uOldCount)
    {
        PL_RENDERER_STAT("renderer / probe selections created", 1);
        plBuffer* ptBuffer = gptGfx->get_buffer(gptData->ptDevice, ptScene->atProbeSelectionBuffers[gptGfx->get_current_frame_index()]);
        ((plGpuProbeSelection*)ptBuffer->tMemoryAllocation.pHostMapped)[uIndex] = tSelection;
    }
    else if(uIndex == 2 && memcmp(&tSelection, &ptScene->tProbeSelections.atEntries[2], sizeof(tSelection)) != 0)
    {
        PL_RENDERER_STAT("renderer / probe selection fallback requests", 1);
        if(!ptScene->bProbeSelectionOverflowReported)
        {
            ptScene->bProbeSelectionOverflowReported = true;
            PL_LOG_WARN(gptLog, gptData->uLogChannel, "Probe selection table full or packed-key bounds exceeded; using sky fallback (warning once per scene)");
        }
        return uIndex | PL_PROBE_SELECTION_FALLBACK_FLAG;
    }
    return uIndex;
}

static void
pl__renderer_update_object_probes(plScene* ptScene)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plBuffer* ptBuffer = gptGfx->get_buffer(gptData->ptDevice, ptScene->atTransformBuffer[uFrameIdx]);
    plGpuTransform* ptTransforms = (plGpuTransform*)ptBuffer->tMemoryAllocation.pHostMapped;
    const uint32_t uProbeCount = pl_sb_size(ptScene->sbtGPUProbeData);

    // A selection depends only on the candidate records and the object's bounds center,
    // so the table and per-transform results persist until the records change. Bit 0 is
    // forced on so the zero-initialized signature always triggers the first reset.
    uint64_t uSignature = uProbeCount ? pl_hm_hash(ptScene->sbtGPUProbeData, uProbeCount * sizeof(plGpuProbe), 0) : 0;
    if(pl_sb_size(ptScene->sbuProbeCandidates))
        uSignature = pl_hm_hash(ptScene->sbuProbeCandidates, pl_sb_size(ptScene->sbuProbeCandidates) * sizeof(uint32_t), uSignature);
    uSignature |= 1;
    const uint32_t uCacheSize = ptScene->uTransformCapacity;
    if(uSignature != ptScene->uProbeSelectionSignature || pl_sb_size(ptScene->sbuProbeSelectionCache) != uCacheSize)
    {
        ptScene->uProbeSelectionSignature = uSignature;
        pl__probe_selection_table_reset(&ptScene->tProbeSelections, uProbeCount > 0);
        pl_sb_resize(ptScene->sbuProbeSelectionCache, uCacheSize);
        pl_sb_resize(ptScene->sbtProbeSelectionCenters, uCacheSize);
        for(uint32_t i = 0; i < uCacheSize; i++)
            ptScene->sbuProbeSelectionCache[i] = UINT32_MAX;
        memset(ptScene->auProbeSelectionsSynced, 0, sizeof(ptScene->auProbeSelectionsSynced));
    }

    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
    for(uint32_t i = 0; i < uDrawableCount; i++)
    {
        uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
        plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
        plDrawableResources* ptResources = &ptScene->sbtDrawableResources[uDrawableIndex];
        const uint32_t uEntityCount = pl_sb_size(ptResources->sbtEntities);
        for(uint32_t j = 0; j <= uEntityCount; j++)
        {
            plEntity tEntity = j == 0 ? ptResources->tEntity : ptResources->sbtEntities[j - 1];
            plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tEntity);
            plVec3 tCenter = pl_mul_vec3_scalarf(pl_add_vec3(ptObject->tAABB.tMin, ptObject->tAABB.tMax), 0.5f);
            const uint32_t uSlot = ptDrawable->uTransformIndex + j;
            if(uSlot >= uCacheSize)
            {
                ptTransforms[uSlot].uProbeSelection = pl__renderer_intern_probe_selection(ptScene, pl__renderer_select_probes(ptScene, tCenter));
                continue;
            }
            if(ptScene->sbuProbeSelectionCache[uSlot] == UINT32_MAX || memcmp(&ptScene->sbtProbeSelectionCenters[uSlot], &tCenter, sizeof(plVec3)) != 0)
            {
                ptScene->sbtProbeSelectionCenters[uSlot] = tCenter;
                ptScene->sbuProbeSelectionCache[uSlot] = pl__renderer_intern_probe_selection(ptScene, pl__renderer_select_probes(ptScene, tCenter));
            }
            // The transform buffer is per frame, so the cached result is written every frame.
            ptTransforms[uSlot].uProbeSelection = ptScene->sbuProbeSelectionCache[uSlot];
        }
    }

    // Entries interned since this frame slot was last used (by any frame) are missing
    // from its selection buffer; copy just that range, including the three fixed entries.
    uint32_t* puSynced = &ptScene->auProbeSelectionsSynced[uFrameIdx];
    const uint32_t uEntryCount = ptScene->tProbeSelections.uCount;
    if(*puSynced < uEntryCount)
    {
        plBuffer* ptSelections = gptGfx->get_buffer(gptData->ptDevice, ptScene->atProbeSelectionBuffers[uFrameIdx]);
        memcpy(&((plGpuProbeSelection*)ptSelections->tMemoryAllocation.pHostMapped)[*puSynced], &ptScene->tProbeSelections.atEntries[*puSynced], (uEntryCount - *puSynced) * sizeof(plGpuProbeSelection));
        *puSynced = uEntryCount;
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] ocean resource lifecycle & FFT simulation
//-----------------------------------------------------------------------------

// Per-scene, per-material spectral oceans. All work runs on the renderer's
// ordered graphics queue; compute barriers protect reuse across frames/views.

// integer hash used to seed the spectrum deterministically
static inline uint32_t
pl__ocean_hash(uint32_t uValue)
{
    uValue ^= uValue >> 16; uValue *= 0x7feb352du;
    uValue ^= uValue >> 15; uValue *= 0x846ca68bu;
    return uValue ^ (uValue >> 16);
}

// Deterministic Phillips spectrum, in world units (gravity = 9.81 units/s^2).
// Output: h0.real, h0.imaginary, angular frequency, unused. Unshifted FFT order.
// The L1 spectral bound normalizes the maximum possible vertical displacement
// to fft_height_limit, independently of resolution. Actual waves are lower.
static inline void
pl__ocean_build_spectrum(plMaterialWater tWater, plVec4* atOutput)
{
    const int iResolution = tWater.iFftResolution;
    const double dTau = 6.283185307179586;
    const double dDeltaK = dTau / tWater.fFftPatchSize;
    const double dHeading = tWater.fFftWindHeading * dTau / 360.0;
    const double dWindX = cos(dHeading), dWindZ = sin(dHeading);
    const double dWindLength = (double)tWater.fFftWindSpeed * tWater.fFftWindSpeed / 9.81;
    double dBound = 0;
    for(int iZ = 0; iZ < iResolution; iZ++)
    {
        for(int iX = 0; iX < iResolution; iX++)
        {
            plVec4* ptH0 = &atOutput[iZ * iResolution + iX];
            const plVec4 tZero = {0};
            *ptH0 = tZero;
            // Remove self-conjugate Nyquist axes for real horizontal displacement.
            if((iX == 0 && iZ == 0) || iX == iResolution / 2 || iZ == iResolution / 2 || dWindLength == 0)
                continue;
            const double dKx = (iX < iResolution / 2 ? iX : iX - iResolution) * dDeltaK;
            const double dKz = (iZ < iResolution / 2 ? iZ : iZ - iResolution) * dDeltaK;
            const double dK2 = dKx * dKx + dKz * dKz;
            const double dDirectional = (dKx * dWindX + dKz * dWindZ) / sqrt(dK2);
            double dPower = exp(-1.0 / (dK2 * dWindLength * dWindLength)) * dDirectional * dDirectional / (dK2 * dK2);
            if(dDirectional < 0)
                dPower *= tWater.fFftWindDependency;
            dPower *= exp(-dK2 * tWater.fFftDamping * tWater.fFftDamping);
            const uint32_t uSeed = (uint32_t)tWater.iFftSeed ^ ((uint32_t)(iZ * iResolution + iX) * 0x9e3779b9u);
            const double dU = ((pl__ocean_hash(uSeed) >> 8) + 1.0) / 16777217.0;
            const double dV = (pl__ocean_hash(uSeed ^ 0x68bc21ebu) >> 8) / 16777216.0;
            const double dRadius = sqrt(-log(dU) * dPower);
            ptH0->x = (float)(dRadius * cos(dTau * dV));
            ptH0->y = (float)(dRadius * sin(dTau * dV));
            ptH0->z = (float)sqrt(9.81 * sqrt(dK2));
            dBound += 2.0 * hypot(ptH0->x, ptH0->y);
        }
    }
    const double dScale = dBound > 0 ? (double)tWater.fFftHeight * iResolution * iResolution / dBound : 0;
    for(int i = 0; i < iResolution * iResolution; i++)
    {
        atOutput[i].x = (float)(atOutput[i].x * dScale);
        atOutput[i].y = (float)(atOutput[i].y * dScale);
    }
}

static void
pl__ocean_release(plScene* ptScene, plOcean* ptOcean)
{
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptOcean->tDisplacement))
    {
        pl__renderer_return_bindless_texture_index(ptScene, ptOcean->tDisplacement);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptOcean->tDisplacement);
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptOcean->tSpectrum);
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptOcean->tScratch);
    }
    ptOcean->tDisplacement = (plTextureHandle){0};
}

static void
pl__ocean_cleanup(plScene* ptScene)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtOceans); i++)
        pl__ocean_release(ptScene, &ptScene->sbtOceans[i]);
    pl_sb_free(ptScene->sbtOceans);
}

// Called during the existing material upload flush, before rendering can see
// updated parameters. Descriptor replacement therefore never races old frames.
// ptMaterial is the sanitized copy used by the entire GPU material upload.
static void
pl__ocean_update_material(plScene* ptScene, plAssetHandle tMaterial, const plMaterial* ptMaterial, plGpuWater* ptGpuWater)
{
    const plMaterialWater tWater = ptMaterial->tWater;
    ptGpuWater->tWaves = (plVec4){(float)tWater.iWaveMode, tWater.fGerstnerSteepness, tWater.fFftHeight, tWater.fFftChoppiness};
    ptGpuWater->tOcean = (plVec4){-1, tWater.fFftPatchSize, (float)tWater.iFftResolution, 0};
    plOcean* ptOcean = NULL;
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtOceans); i++)
    {
        if(ptScene->sbtOceans[i].tMaterial.uData == tMaterial.uData)
            ptOcean = &ptScene->sbtOceans[i];
    }
    if(ptMaterial->eMaterialModel != PL_MATERIAL_MODEL_WATER || tWater.iWaveMode != PL_WATER_WAVE_MODE_FFT)
    {
        if(ptOcean) pl__ocean_release(ptScene, ptOcean);
        return;
    }
    if(!ptOcean)
    {
        plOcean tOcean = {.tMaterial = tMaterial};
        pl_sb_push(ptScene->sbtOceans, tOcean);
        ptOcean = &pl_sb_back(ptScene->sbtOceans);
    }
    pl__ocean_release(ptScene, ptOcean);
    ptOcean->tSettings = tWater;
    const uint32_t uResolution = (uint32_t)tWater.iFftResolution;
    plVec4* ptSpectrum = PL_ALLOC(sizeof(plVec4) * uResolution * uResolution);
    pl__ocean_build_spectrum(tWater, ptSpectrum);
    double dEnergy = 0.0;
    for(uint32_t i = 0; i < uResolution * uResolution; i++)
        dEnergy += (double)ptSpectrum[i].x * ptSpectrum[i].x + (double)ptSpectrum[i].y * ptSpectrum[i].y;
    ptGpuWater->tOcean.w = (float)(3.0 * sqrt(2.0 * dEnergy) / (uResolution * uResolution)); // crest reference: 3 RMS
    plBufferDesc tBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = sizeof(plVec4) * uResolution * uResolution,
        .pcDebugName = "ocean spectrum"
    };
    gptStarter->create_buffer(&tBufferDesc, ptSpectrum, &ptOcean->tSpectrum);
    PL_FREE(ptSpectrum);
    tBufferDesc.szByteSize = sizeof(plVec2) * uResolution * uResolution * 3;
    tBufferDesc.pcDebugName = "ocean FFT scratch";
    gptStarter->create_buffer(&tBufferDesc, NULL, &ptOcean->tScratch);
    const plTextureDesc tTextureDesc = {
        .tDimensions = {(float)uResolution, (float)uResolution, 1}, .uLayers = 1, .uMips = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eFormat     = PL_FORMAT_R32G32B32A32_FLOAT,
        .eUsage      = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName = "ocean displacement"
    };
    gptStarter->create_texture(&tTextureDesc, NULL, 0, &ptOcean->tDisplacement);
    ptOcean->uTextureIndex = pl__renderer_get_bindless_texture_index(ptScene, ptOcean->tDisplacement);
    ptGpuWater->tOcean.x = (float)ptOcean->uTextureIndex;
}

static void
pl__ocean_simulate(plScene* ptScene, plCommandBuffer* ptCmd)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtOceans); i++)
    {
        plOcean* ptOcean = &ptScene->sbtOceans[i];
        if(!gptGfx->is_texture_valid(gptData->ptDevice, ptOcean->tDisplacement)) continue;
        if(!gptAsset->is_valid(ptOcean->tMaterial)) continue;
        const uint32_t uResolution = (uint32_t)ptOcean->tSettings.iFftResolution;
        PL_RENDERER_STAT("renderer / ocean simulations", 1);
        PL_RENDERER_STAT("renderer / ocean FFT texels", (double)uResolution * uResolution);
        const plBindGroupDesc tBGDesc = {
            .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
            .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_fft"),
            .pcDebugName = "ocean FFT"
        };
        const plBindGroupHandle tBG = gptGfx->create_bind_group(gptData->ptDevice, &tBGDesc);
        const plBindGroupUpdateData tBGData = {
            .atBufferBindings = {
                {.uSlot = 0, .tBuffer = ptOcean->tSpectrum, .szBufferRange = sizeof(plVec4) * uResolution * uResolution},
                {.uSlot = 1, .tBuffer = ptOcean->tScratch, .szBufferRange = sizeof(plVec2) * uResolution * uResolution * 3}
            },
            .atTextureBindings = {
                {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptOcean->tDisplacement}
            }
        };
        gptGfx->update_bind_group(gptData->ptDevice, tBG, &tBGData);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tBG);
        const plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "ocean_fft", NULL);
        gptGfx->push_debug_group(ptCmd, "Ocean FFT", (plVec4){0.0f, 0.4f, 0.6f, 1.0f});
        for(uint32_t uPass = 0; uPass < 2; uPass++)
        {
            const plPassResources tResources = {
                .atBuffers = {
                    {.tHandle = ptOcean->tSpectrum, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_BUFFER_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ},
                    {.tHandle = ptOcean->tScratch, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_BUFFER_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE}
                },
                .atTextures = {
                    {.tHandle = ptOcean->tDisplacement, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_TEXTURE_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE}
                }
            };
            gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
            gptGfx->begin_compute_pass(ptCmd, &tResources);
            struct { uint32_t uResolution, uPass; float fTime, fChoppiness; } tParams = {uResolution, uPass, (float)gptIO->dTime * ptOcean->tSettings.fFftSpeed, ptOcean->tSettings.fFftChoppiness};
            plDynamicBinding tDynamic = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(tParams));
            memcpy(tDynamic.pcData, &tParams, sizeof(tParams));
            gptGfx->bind_compute_shader(ptCmd, tShader);
            gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 1, &tBG, 1, &tDynamic);
            const plDispatch tDispatch = {
                .uGroupCountX     = uResolution,
                .uGroupCountY     = 1,
                .uGroupCountZ     = 1,
                .uThreadPerGroupX = 256,
                .uThreadPerGroupY = 1,
                .uThreadPerGroupZ = 1
            };
            gptGfx->dispatch(ptCmd, 1, &tDispatch);
            gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
            gptGfx->end_compute_pass(ptCmd);
        }
        gptGfx->pop_debug_group(ptCmd);
    }
}
