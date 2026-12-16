/*
   pl_renderer_water.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] shader layouts & compute pipelines
// [SECTION] water clipmap geometry
// [SECTION] ocean spectrum
// [SECTION] ocean resources & GPU material upload
// [SECTION] FFT simulation & gradient mipmaps
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_renderer_internal.h"

//-----------------------------------------------------------------------------
// [SECTION] shader layouts & compute pipelines
//-----------------------------------------------------------------------------

static void
pl__water_create_bindgroup_layouts(plScene* ptScene)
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

    const plBindGroupLayoutDesc tGradientDesc = {
        .pcDebugName = "ocean gradient",
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .eStages = PL_SHADER_STAGE_COMPUTE}
        }
    };
    plBindGroupLayoutHandle tGradientLayout = gptGfx->create_bind_group_layout(gptData->ptDevice, &tGradientDesc);
    gptShaderLibrary->register_bind_group_layout(ptScene->ptShaderLibrary, "ocean_gradient", tGradientLayout);
}

static void
pl__water_create_compute_shaders(plScene* ptScene)
{
    plDevice* ptDevice = gptData->ptDevice;

    {
        plComputeShaderDesc tDesc = {
            .pcDebugName        = "ocean_fft",
            .tShader            = gptShader->load_glsl("pl_ocean_fft.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_fft"))->tDesc}
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "ocean_fft", &tDesc);
    }
    {
        plComputeShaderDesc tDesc = {
            .pcDebugName        = "ocean_gradient",
            .tShader            = gptShader->load_glsl("pl_ocean_gradient.comp", "main", NULL, NULL),
            .atBindGroupLayouts = {gptGfx->get_bind_group_layout(ptDevice, gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_gradient"))->tDesc}
        };
        gptShaderLibrary->register_compute_shader(ptScene->ptShaderLibrary, "ocean_gradient", &tDesc);
    }
}

//-----------------------------------------------------------------------------
// [SECTION] water clipmap geometry
//-----------------------------------------------------------------------------

// A filled center followed by square rings, in draw order. Each view can
// stop at any complete ring without rebuilding or uploading geometry.
#define PL_WATER_CLIPMAP_LEVELS 18

static void
pl__water_clipmap_prepare(plScene* ptScene, plMaterialWater tWater)
{
    // Share the densest requested grid across oceans. A coarse FFT can
    // still carry short detail waves, so resolve both scales near the camera.
    float fStep;
    if(tWater.iWaveMode == PL_WATER_WAVE_MODE_FFT)
    {
        const float fTexel = tWater.fFftPatchSize / tWater.iFftResolution;
        fStep = 0.25f * pl_min(fTexel, tWater.fDetailScale);
    }
    else
    {
        // Aim for sixteen cells per shortest active analytic wavelength.
        fStep = tWater.fAmplitude0 > 0.0f ? tWater.fWavelength0 : tWater.fWavelength1;
        if(tWater.fAmplitude1 > 0.0f)
            fStep = pl_min(fStep, tWater.fWavelength1);
        fStep /= 16.0f;
    }
    if(ptScene->fWaterClipmapStep == 0.0f || fStep < ptScene->fWaterClipmapStep)
        ptScene->fWaterClipmapStep = fStep;

    if(gptGfx->is_buffer_valid(gptData->ptDevice, ptScene->tWaterClipmapVertices))
        return;

    const int iRadius = PL_WATER_CLIPMAP_RADIUS;
    const uint32_t uWidth = 2 * iRadius + 1;
    const uint32_t uVertexCount = PL_WATER_CLIPMAP_LEVELS * uWidth * uWidth;
    plVec3* atVertices = PL_ALLOC(sizeof(plVec3) * uVertexCount);
    uint32_t* auIndices = PL_ALLOC(sizeof(uint32_t) * uVertexCount * 6);
    uint32_t uVertex = 0;
    uint32_t uIndex = 0;
    for(uint32_t uLevel = 0; uLevel < PL_WATER_CLIPMAP_LEVELS; uLevel++)
    {
        const int iHole = uLevel ? iRadius / 2 : 0;
        for(int z = -iRadius; z <= iRadius; z++)
        {
            for(int x = -iRadius; x <= iRadius; x++)
            {
                const uint32_t i = uVertex++;
                atVertices[i] = (plVec3){(float)x, (float)(1u << uLevel), (float)z};
                if(x == iRadius || z == iRadius)
                    continue;
                if(x >= -iHole && x < iHole && z >= -iHole && z < iHole)
                    continue;

                auIndices[uIndex++] = i;
                auIndices[uIndex++] = i + uWidth;
                auIndices[uIndex++] = i + 1;
                auIndices[uIndex++] = i + 1;
                auIndices[uIndex++] = i + uWidth;
                auIndices[uIndex++] = i + uWidth + 1;
            }
        }
    }

    const plBufferDesc tVertices = {
        .eUsage = PL_BUFFER_USAGE_VERTEX | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize = sizeof(plVec3) * uVertexCount,
        .pcDebugName = "water clipmap vertices"
    };
    const plBufferDesc tIndices = {
        .eUsage = PL_BUFFER_USAGE_INDEX | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize = sizeof(uint32_t) * uIndex,
        .pcDebugName = "water clipmap indices"
    };
    gptStarter->create_buffer(&tVertices, atVertices, &ptScene->tWaterClipmapVertices);
    gptStarter->create_buffer(&tIndices, auIndices, &ptScene->tWaterClipmapIndices);
    PL_FREE(atVertices);
    PL_FREE(auIndices);
}

static plDrawGeometry
pl__water_clipmap_geometry(const plScene* ptScene, const plGpuViewData* ptView)
{
    // Cover the far corners for any camera orientation, including wide and
    // orthographic views. Leave two cells for snapping to the parent lattice.
    const plMat4* ptProjection = &ptView->tCameraProjection[0];
    const float fFar = ptView->fCameraNearZ + ptView->fCameraRange;
    const float fW = fabsf(ptProjection->d[15]) < 0.5f ? fFar : 1.0f;
    const float fX = fW / ptProjection->d[0];
    const float fY = fW / ptProjection->d[5];
    const float fRadius = sqrtf(fFar * fFar + fX * fX + fY * fY);

    // Powers of two keep both levels on the same binary lattice.
    float fStep = exp2f(floorf(log2f(ptScene->fWaterClipmapStep)));
    float fExtent = (PL_WATER_CLIPMAP_RADIUS - 2) * fStep;
    uint32_t uLevels = 1;
    while(fExtent < fRadius)
    {
        fExtent *= 2.0f;
        if(uLevels < PL_WATER_CLIPMAP_LEVELS)
            uLevels++;
        else
            fStep *= 2.0f;
    }

    // Center = (2R)^2 cells. Each subsequent ring omits the central R^2.
    return (plDrawGeometry){
        .tVertexBuffer = ptScene->tWaterClipmapVertices,
        .tIndexBuffer = ptScene->tWaterClipmapIndices,
        .uTriangleCount = 2 * PL_WATER_CLIPMAP_RADIUS * PL_WATER_CLIPMAP_RADIUS * (4 + 3 * (uLevels - 1)),
        .fWaterClipmapStep = fStep
    };
}

//-----------------------------------------------------------------------------
// [SECTION] ocean spectrum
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
// Adjacent patches differ by eight. Hand a wavelength to the larger patch
// once that patch has four samples per cycle. Compare integer mode radii
// so the shared boundary belongs to exactly one band.
#define PL_OCEAN_PATCH_RATIO 8

static double
pl__ocean_build_spectrum(plMaterialWater tWater, int iCascade, float fPatchSize, plVec4* atOutput)
{
    const int iResolution = tWater.iFftResolution;
    const double dTau = 6.283185307179586;
    const double dDeltaK = dTau / fPatchSize;
    const int iUpper = iResolution / 4;
    const int iLower = iUpper / PL_OCEAN_PATCH_RATIO;
    // The square root of the frequency cell area scales the random amplitude.
    const double dCellScale = (double)tWater.fFftPatchSize / fPatchSize;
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
            const int iModeX = iX < iResolution / 2 ? iX : iX - iResolution;
            const int iModeZ = iZ < iResolution / 2 ? iZ : iZ - iResolution;
            const int iRadius2 = iModeX * iModeX + iModeZ * iModeZ;
            if((iCascade > 0 && iRadius2 > iUpper * iUpper) || (iCascade + 1 < tWater.iFftCascades && iRadius2 <= iLower * iLower))
                continue;
            const double dKx = iModeX * dDeltaK;
            const double dKz = iModeZ * dDeltaK;
            const double dK2 = dKx * dKx + dKz * dKz;
            const double dDirectional = (dKx * dWindX + dKz * dWindZ) / sqrt(dK2);
            double dPower = exp(-1.0 / (dK2 * dWindLength * dWindLength)) * dDirectional * dDirectional / (dK2 * dK2);
            if(dDirectional < 0)
                dPower *= tWater.fFftWindDependency;
            dPower *= exp(-dK2 * tWater.fFftDamping * tWater.fFftDamping);
            const uint32_t uSeed = (uint32_t)tWater.iFftSeed ^ ((uint32_t)iCascade * 0x85ebca6bu) ^ ((uint32_t)(iZ * iResolution + iX) * 0x9e3779b9u);
            const double dU = ((pl__ocean_hash(uSeed) >> 8) + 1.0) / 16777217.0;
            const double dV = (pl__ocean_hash(uSeed ^ 0x68bc21ebu) >> 8) / 16777216.0;
            const double dRadius = dCellScale * sqrt(-log(dU) * dPower);
            ptH0->x = (float)(dRadius * cos(dTau * dV));
            ptH0->y = (float)(dRadius * sin(dTau * dV));
            ptH0->z = (float)sqrt(9.81 * sqrt(dK2));
            dBound += 2.0 * hypot(ptH0->x, ptH0->y);
        }
    }
    return dBound;
}

//-----------------------------------------------------------------------------
// [SECTION] ocean resources & GPU material upload
//-----------------------------------------------------------------------------

static void
pl__ocean_release(plScene* ptScene, plOcean* ptOcean)
{
    for(int i = 0; i < ptOcean->tSettings.iFftCascades; i++)
    {
        plOceanCascade* ptCascade = &ptOcean->atCascades[i];
        pl__renderer_return_bindless_texture_index(ptScene, ptCascade->tGradient);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptCascade->tGradientMip0);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptCascade->tGradient);
        pl__renderer_return_bindless_texture_index(ptScene, ptCascade->tDisplacement);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptCascade->tDisplacement);
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptCascade->tSpectrum);
    }
    if(ptOcean->tSettings.iFftCascades > 0)
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptOcean->tScratch);
    *ptOcean = (plOcean){.tMaterial = ptOcean->tMaterial};
}

static void
pl__ocean_cleanup(plScene* ptScene)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtOceans); i++)
        pl__ocean_release(ptScene, &ptScene->sbtOceans[i]);
    pl_sb_free(ptScene->sbtOceans);
    if(gptGfx->is_buffer_valid(gptData->ptDevice, ptScene->tWaterClipmapVertices))
    {
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tWaterClipmapVertices);
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tWaterClipmapIndices);
    }
}

static void
pl__ocean_create_cascade(plScene* ptScene, plOceanCascade* ptCascade, plGpuOceanCascade* ptGpuCascade,
                         uint32_t uResolution, plVec4* ptSpectrum, double dScale)
{
    double dEnergy = 0.0;
    for(uint32_t i = 0; i < uResolution * uResolution; i++)
    {
        ptSpectrum[i].x = (float)(ptSpectrum[i].x * dScale);
        ptSpectrum[i].y = (float)(ptSpectrum[i].y * dScale);
        dEnergy += (double)ptSpectrum[i].x * ptSpectrum[i].x + (double)ptSpectrum[i].y * ptSpectrum[i].y;
    }
    ptCascade->fCrestReference = (float)(3.0 * sqrt(2.0 * dEnergy) / (uResolution * uResolution)); // 3 RMS
    ptGpuCascade->fPatchSize = ptCascade->fPatchSize;
    ptGpuCascade->fCrestReference = ptCascade->fCrestReference;
    const plBufferDesc tBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = sizeof(plVec4) * uResolution * uResolution,
        .pcDebugName = "ocean spectrum"
    };
    gptStarter->create_buffer(&tBufferDesc, ptSpectrum, &ptCascade->tSpectrum);
    const plTextureDesc tTextureDesc = {
        .tDimensions = {(float)uResolution, (float)uResolution, 1}, .uLayers = 1, .uMips = 1,
        .eType       = PL_TEXTURE_TYPE_2D,
        .eFormat     = PL_FORMAT_R32G32B32A32_FLOAT,
        .eUsage      = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_STORAGE,
        .pcDebugName = "ocean displacement"
    };
    gptStarter->create_texture(&tTextureDesc, NULL, 0, &ptCascade->tDisplacement);
    ptGpuCascade->iDisplacement = (int)pl__renderer_get_bindless_texture_index(ptScene, ptCascade->tDisplacement);

    plTextureDesc tGradientDesc = tTextureDesc;
    tGradientDesc.eFormat = PL_FORMAT_R16G16B16A16_FLOAT;
    tGradientDesc.uMips = 0; // full chain for anisotropic sampling
    tGradientDesc.pcDebugName = "ocean gradient";
    gptStarter->create_texture(&tGradientDesc, NULL, 0, &ptCascade->tGradient);
    const plTextureViewDesc tMipDesc = {
        .tTexture    = ptCascade->tGradient,
        .eFormat     = tGradientDesc.eFormat,
        .eType       = PL_TEXTURE_TYPE_2D,
        .uMips       = 1,
        .uLayerCount = 1,
        .pcDebugName = "ocean gradient storage"
    };
    ptCascade->tGradientMip0 = gptGfx->create_texture_view(gptData->ptDevice, &tMipDesc);
    ptGpuCascade->iGradient = (int)pl__renderer_get_bindless_texture_index(ptScene, ptCascade->tGradient);
}

// Called during the existing material upload flush, before rendering can see
// updated parameters. Descriptor replacement therefore never races old frames.
// ptMaterial is the sanitized copy used by the entire GPU material upload.
static void
pl__ocean_update_material(plScene* ptScene, plAssetHandle tMaterial, const plMaterial* ptMaterial, plGpuWater* ptGpuWater)
{
    const plMaterialWater tWater = ptMaterial->tWater;
    ptGpuWater->tWaves = (plVec4){(float)tWater.iWaveMode, tWater.fGerstnerSteepness, tWater.fFftHeight, 0};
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
    ptOcean->dLastFoamTime = -1.0;
    const uint32_t uResolution = (uint32_t)tWater.iFftResolution;
    ptGpuWater->tWaves.y = (float)uResolution;
    ptGpuWater->tWaves.w = (float)tWater.iFftCascades;
    const uint32_t uArea = uResolution * uResolution;
    const plBufferDesc tScratchDesc = {
        .eUsage      = PL_BUFFER_USAGE_STORAGE | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = sizeof(plVec2) * uArea * 3,
        .pcDebugName = "ocean FFT scratch"
    };
    gptStarter->create_buffer(&tScratchDesc, NULL, &ptOcean->tScratch);

    // One L1 bound for the sum preserves the material height limit and the
    // relative power of each band, including when wind or damping is zero.
    plVec4* ptSpectra = PL_ALLOC(sizeof(plVec4) * uArea * tWater.iFftCascades);
    double dBound = 0.0;
    float fPatchSize = tWater.fFftPatchSize;
    for(int i = 0; i < tWater.iFftCascades; i++)
    {
        ptOcean->atCascades[i].fPatchSize = fPatchSize;
        dBound += pl__ocean_build_spectrum(tWater, i, fPatchSize, ptSpectra + i * uArea);
        fPatchSize *= PL_OCEAN_PATCH_RATIO;
    }
    const double dScale = dBound > 0.0 ? (double)tWater.fFftHeight * uArea / dBound : 0.0;
    for(int i = 0; i < tWater.iFftCascades; i++)
    {
        pl__ocean_create_cascade(ptScene, &ptOcean->atCascades[i], &ptGpuWater->atOcean[i],
                                 uResolution, ptSpectra + i * uArea, dScale);
    }
    PL_FREE(ptSpectra);
}

// Run for every dirty material so switching away from FFT releases its ocean.
static void
pl__water_update_material(plScene* ptScene, plAssetHandle tMaterial, const plMaterial* ptMaterial, plGpuWater* ptGpuWater)
{
    pl__ocean_update_material(ptScene, tMaterial, ptMaterial, ptGpuWater);
    const plMaterialWater tWater = ptMaterial->tWater;
    ptGpuWater->tSwell0 = (plVec4){tWater.fAmplitude0, tWater.fWavelength0, tWater.fSpeed0, tWater.fHeading0};
    ptGpuWater->tSwell1 = (plVec4){tWater.fAmplitude1, tWater.fWavelength1, tWater.fSpeed1, tWater.fHeading1};
    ptGpuWater->tDetail = (plVec4){tWater.fDetailScale, tWater.fDetailSpeed, tWater.fFoamSpeed, tWater.fFoamScale};
    ptGpuWater->tShore = (plVec4){tWater.fShoreStrength, tWater.fShoreDepth, tWater.fShoreRayStart, tWater.fShoreRayEnd};
    ptGpuWater->tCaps = (plVec4){tWater.fWhitecapStrength, tWater.fCrestStart, tWater.fCrestFull, tWater.fSlopeStart};
    ptGpuWater->tAppearance = (plVec4){tWater.fSlopeFull, tWater.fMinRoughness, tWater.fFoamRoughness, tWater.fFoamNormalFlatten};
    ptGpuWater->tAbsorption = (plVec4){tWater.fAbsorptionRed, tWater.fAbsorptionGreen, tWater.fAbsorptionBlue, tWater.fAbsorptionDistance};
    ptGpuWater->tScattering = (plVec4){tWater.fScatteringRed, tWater.fScatteringGreen, tWater.fScatteringBlue, tWater.fScatteringStrength};
    ptGpuWater->tDistortion = (plVec4){tWater.fDistortionStrength, tWater.fMaxDistortionPixels, 0.0f, 0.0f};
    if(tWater.iWaveMode == PL_WATER_WAVE_MODE_FFT)
    {
        const float fHeading = tWater.fFftWindHeading * (PL_PI / 180.0f);
        const float fDrift = 0.25f * tWater.fFftWindSpeed * tWater.fFftSpeed;
        ptGpuWater->tDistortion.z = cosf(fHeading) * fDrift;
        ptGpuWater->tDistortion.w = sinf(fHeading) * fDrift;
    }
    ptGpuWater->tOptics = (plVec4){tWater.fMaxPath, tWater.fScatteringDirection, tWater.fEdgeFade, tWater.fIntersectionFade};
    ptGpuWater->tFoamColorDebug = (plVec4){tWater.fFoamRed, tWater.fFoamGreen, tWater.fFoamBlue, tWater.fDebugView};
}

//-----------------------------------------------------------------------------
// [SECTION] FFT simulation & gradient mipmaps
//-----------------------------------------------------------------------------

// The FFT already applied choppiness. Differentiate its actual displacement
// once per simulation, shared by every view and probe using this material.
static void
pl__ocean_generate_gradients(plScene* ptScene, plCommandBuffer* ptCmd, const plOcean* ptOcean, const plOceanCascade* ptCascade)
{
    const plBindGroupDesc tBGDesc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_gradient"),
        .pcDebugName = "ocean gradient"
    };
    const plBindGroupHandle tBG = gptGfx->create_bind_group(gptData->ptDevice, &tBGDesc);
    const plBindGroupUpdateData tBGData = {
        .atTextureBindings = {
            {.uSlot = 0, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptCascade->tDisplacement},
            {.uSlot = 1, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptCascade->tGradientMip0}
        }
    };
    gptGfx->update_bind_group(gptData->ptDevice, tBG, &tBGData);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, tBG);

    const plPassResources tResources = {
        .atTextures = {
            {.tHandle = ptCascade->tDisplacement, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_TEXTURE_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ},
            {.tHandle = ptCascade->tGradientMip0, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_TEXTURE_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE}
        }
    };
    const uint32_t uResolution = (uint32_t)ptOcean->tSettings.iFftResolution;
    const plComputeShaderHandle tShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "ocean_gradient", NULL);
    gptGfx->push_debug_group(ptCmd, "Ocean gradients and mipmaps", (plVec4){0.0f, 0.4f, 0.6f, 1.0f});
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, &tResources);
    const plMaterialWater* ptWater = &ptOcean->tSettings;
    // A new spectrum, a time rewind or zero half-life discards the history.
    const double dElapsed = gptIO->dTime - ptOcean->dLastFoamTime;
    float fRetention = 0.0f;
    if(ptOcean->dLastFoamTime >= 0.0 && dElapsed >= 0.0 && ptWater->fFoamHalfLife > 0.0f)
        fRetention = exp2f(-(float)dElapsed * fabsf(ptWater->fFftSpeed) / ptWater->fFoamHalfLife);
    const struct {
        plVec4 tCapThresholds;
        plVec2 tCompression;
        float  fInverseDiameter;
        float  fCrestReference;
        float  fFoamRetention;
    } tParams = {
        .tCapThresholds   = {ptWater->fCrestStart, ptWater->fCrestFull, ptWater->fSlopeStart, ptWater->fSlopeFull},
        .tCompression     = {ptWater->fCompressionStart, ptWater->fCompressionFull},
        .fInverseDiameter = 0.5f * (float)uResolution / ptCascade->fPatchSize,
        .fCrestReference  = ptCascade->fCrestReference,
        .fFoamRetention   = fRetention
    };
    plDynamicBinding tDynamic = pl__allocate_dynamic_data(gptData->ptDevice, sizeof(tParams));
    memcpy(tDynamic.pcData, &tParams, sizeof(tParams));
    gptGfx->bind_compute_shader(ptCmd, tShader);
    gptGfx->bind_compute_bind_groups(ptCmd, tShader, 0, 1, &tBG, 1, &tDynamic);
    const plDispatch tDispatch = {
        .uGroupCountX     = uResolution / 8,
        .uGroupCountY     = uResolution / 8,
        .uGroupCountZ     = 1,
        .uThreadPerGroupX = 8,
        .uThreadPerGroupY = 8,
        .uThreadPerGroupZ = 1
    };
    gptGfx->dispatch(ptCmd, 1, &tDispatch);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_BLIT | PL_PIPELINE_STAGE_VERTEX, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_compute_pass(ptCmd);

    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, NULL);
    gptGfx->generate_mipmaps(ptCmd, ptCascade->tGradient);
    gptGfx->producer_barrier(ptCmd, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->pop_debug_group(ptCmd);
}

static void
pl__ocean_simulate_cascade(plScene* ptScene, plCommandBuffer* ptCmd, const plOcean* ptOcean, const plOceanCascade* ptCascade)
{
    const uint32_t uResolution = (uint32_t)ptOcean->tSettings.iFftResolution;
    PL_RENDERER_STAT("renderer / ocean FFT cascades", 1);
    PL_RENDERER_STAT("renderer / ocean FFT texels", (double)uResolution * uResolution);
    const plBindGroupDesc tBGDesc = {
        .ptPool      = gptData->aptTempGroupPools[gptGfx->get_current_frame_index()],
        .tLayout     = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "ocean_fft"),
        .pcDebugName = "ocean FFT"
    };
    const plBindGroupHandle tBG = gptGfx->create_bind_group(gptData->ptDevice, &tBGDesc);
    const plBindGroupUpdateData tBGData = {
        .atBufferBindings = {
            {.uSlot = 0, .tBuffer = ptCascade->tSpectrum, .szBufferRange = sizeof(plVec4) * uResolution * uResolution},
            {.uSlot = 1, .tBuffer = ptOcean->tScratch, .szBufferRange = sizeof(plVec2) * uResolution * uResolution * 3}
        },
        .atTextureBindings = {
            {.uSlot = 2, .eType = PL_TEXTURE_BINDING_TYPE_STORAGE, .tTexture = ptCascade->tDisplacement}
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
                {.tHandle = ptCascade->tSpectrum, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_BUFFER_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ},
                {.tHandle = ptOcean->tScratch, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_BUFFER_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_READ_WRITE}
            },
            .atTextures = {
                {.tHandle = ptCascade->tDisplacement, .eStages = PL_SHADER_STAGE_COMPUTE, .eUsage = PL_TEXTURE_USAGE_STORAGE, .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE}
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
    pl__ocean_generate_gradients(ptScene, ptCmd, ptOcean, ptCascade);
}

static void
pl__ocean_simulate(plScene* ptScene, plCommandBuffer* ptCmd)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtOceans); i++)
    {
        plOcean* ptOcean = &ptScene->sbtOceans[i];
        if(!ptOcean->tSettings.iFftCascades || !gptAsset->is_valid(ptOcean->tMaterial)) continue;
        PL_RENDERER_STAT("renderer / ocean simulations", 1);
        for(int j = 0; j < ptOcean->tSettings.iFftCascades; j++)
            pl__ocean_simulate_cascade(ptScene, ptCmd, ptOcean, &ptOcean->atCascades[j]);
        ptOcean->dLastFoamTime = gptIO->dTime;
    }
}
