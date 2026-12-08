/*
   pl_renderer_ext.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] baked probe assets
// [SECTION] decals
// [SECTION] ecs type keys
// [SECTION] renderer, scene & view lifecycle
// [SECTION] editor helpers
// [SECTION] scene membership removal
// [SECTION] scene preparation
// [SECTION] view preparation
// [SECTION] view rendering
// [SECTION] terrain inspection
// [SECTION] renderer tools UI
// [SECTION] frame begin
// [SECTION] drawlist queues & view output
// [SECTION] asset serialization
// [SECTION] asset invalidation & object updates
// [SECTION] ECS component callbacks
// [SECTION] ECS component registration
// [SECTION] light updates
// [SECTION] asset registration & type keys
// [SECTION] scene membership dispatch
// [SECTION] extension loading
// [SECTION] unity
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_renderer_internal.h"
#include "pl_renderer_terrain.c"
#include "pl_renderer_internal.c"

//-----------------------------------------------------------------------------
// [SECTION] baked probe assets
//-----------------------------------------------------------------------------

static size_t
pl__probe_asset_size(const plProbeAsset* ptAsset)
{
    if(!ptAsset || !(ptAsset->uFlags & 3) || (ptAsset->uFlags & ~15u) || ((ptAsset->uFlags & 4) && !(ptAsset->uFlags & 2)) || ptAsset->uResolution < 32 || ptAsset->uResolution > 1024 || (ptAsset->uResolution & (ptAsset->uResolution - 1)))
        return 0;

    uint32_t uCount = 1;
    if(ptAsset->auProbeCount[0])
    {
        if((ptAsset->uFlags & ~8u) != 1)
            return 0;
        for(uint32_t i = 0; i < 3; i++)
        {
            if(!ptAsset->auProbeCount[i] || ptAsset->auProbeCount[i] > 64 || uCount > 4096 / ptAsset->auProbeCount[i] || ptAsset->tSpacing.d[i] < 0.01f)
                return 0;
            uCount *= ptAsset->auProbeCount[i];
        }
    }
    else if(ptAsset->auProbeCount[1] || ptAsset->auProbeCount[2] || (ptAsset->uFlags & ~4u) != 2)
        return 0;
    uint32_t uMips = 0;
    for(uint32_t uSize = ptAsset->uResolution; uSize >= 16; uSize >>= 1)
        uMips++;
    if(ptAsset->uMipCount != ((ptAsset->uFlags & 2) ? uMips : 0))
        return 0;
    size_t szSize = (ptAsset->uFlags & 1) ? (size_t)uCount * 9 * 8 : 0; // RGBA16F SH atlas
    for(uint32_t i = 0; i < ptAsset->uMipCount; i++)
    {
        size_t szWidth = ptAsset->uResolution >> i;
        szSize += szWidth * szWidth * 6 * 8 * ((ptAsset->uFlags & 4) ? 2 : 1);
    }
    if(ptAsset->uFlags & 8)
        szSize += (size_t)pl_min(uCount, PL_PROBE_VISIBILITY_COLUMNS) * ((uCount + PL_PROBE_VISIBILITY_COLUMNS - 1) / PL_PROBE_VISIBILITY_COLUMNS) * PL_PROBE_VISIBILITY_TILE * PL_PROBE_VISIBILITY_TILE * 4;
    return szSize;
}

static void
pl__probe_asset_cleanup(void* pData)
{
    plProbeAsset* ptAsset = pData;
    PL_FREE(ptAsset->puData);
    *ptAsset = (plProbeAsset){0};
}

static bool
pl__probe_asset_serialize(const char* pcPath, const void* pData, plAssetEncoding tEncoding)
{
    const plProbeAsset* ptAsset = pData;
    size_t szSize = pl__probe_asset_size(ptAsset);
    if(tEncoding != PL_ASSET_ENCODING_BINARY || !szSize || !ptAsset->puData)
        return false;
    uint8_t auHeader[48] = {0};
    uint32_t auFields[12] = {
        PL_ASSET_MAGIC,
        PL_PROBE_ASSET_VERSION,
        PL_FOURCC('P', 'R', 'O', 'B'),
        ptAsset->uFlags,
        ptAsset->uResolution,
        ptAsset->uMipCount,
        ptAsset->auProbeCount[0],
        ptAsset->auProbeCount[1],
        ptAsset->auProbeCount[2]
    };
    memcpy(auFields + 9, &ptAsset->tSpacing, sizeof(plVec3));
    for(uint32_t i = 0; i < 12; i++)
        pl__probe_write_u32(auHeader + 4 * i, auFields[i]);
    plVfsFileHandle tFile = gptVfs->open_file(pcPath, PL_VFS_FILE_MODE_WRITE);
    if(!gptVfs->is_file_valid(tFile))
        return false;
    
    // Payload uses the little-endian IEEE float/half texture representation of supported backends.
    bool bResult = gptVfs->write_file(tFile, auHeader, sizeof(auHeader)) == sizeof(auHeader) && gptVfs->write_file(tFile, ptAsset->puData, szSize) == szSize;
    gptVfs->close_file(tFile);
    return bResult;
}

static bool
pl__probe_asset_deserialize(const char* pcPath, void* pData)
{
    plVfsFileHandle tFile = gptVfs->open_file(pcPath, PL_VFS_FILE_MODE_READ);
    if(!gptVfs->is_file_valid(tFile))
        return false;
    size_t szFile = 0;
    gptVfs->read_file(tFile, NULL, &szFile);
    uint8_t auHeader[48];
    uint32_t auFields[12] = {0};
    bool bResult = szFile >= sizeof(auHeader) && gptVfs->read_file_stream(tFile, 1, sizeof(auHeader), auHeader) == sizeof(auHeader);
    if(bResult)
    {
        for(uint32_t i = 0; i < 12; i++)
            auFields[i] = pl__probe_read_u32(auHeader + i * 4);
    }
    plProbeAsset tAsset = {
        .uFlags      = auFields[3],
        .uResolution = auFields[4],
        .uMipCount   = auFields[5],
        .auProbeCount = {
            auFields[6],
            auFields[7],
            auFields[8]
        }
    };
    memcpy(&tAsset.tSpacing, auFields + 9, sizeof(plVec3));
    size_t szSize = pl__probe_asset_size(&tAsset);
    bResult = bResult && auFields[0] == PL_ASSET_MAGIC && auFields[1] == PL_PROBE_ASSET_VERSION && auFields[2] == PL_FOURCC('P', 'R', 'O', 'B') && szSize && szFile == sizeof(auHeader) + szSize;
    if(bResult)
    {
        tAsset.puData = PL_ALLOC(szSize);
        bResult = tAsset.puData && gptVfs->read_file_stream(tFile, 1, szSize, tAsset.puData) == szSize;
    }
    gptVfs->close_file(tFile);
    if(bResult)
    {
        pl__probe_asset_cleanup(pData);
        *(plProbeAsset*)pData = tAsset;
    }
    else
        pl__probe_asset_cleanup(&tAsset);
    return bResult;
}

static const plProbeAsset*
pl__renderer_probe_asset(plAssetHandle tAsset, plEcsTypeKey tType)
{
    if(!gptAsset->is_valid(tAsset) || gptAsset->get_type_key(tAsset) != gptData->tAssetTypeKeyProbe)
        return NULL;
    const plProbeAsset* ptAsset = gptAsset->get_data(tAsset);
    if(!pl__probe_asset_size(ptAsset) || !ptAsset->puData)
        return NULL;
    if(tType == gptData->tDiffuseProbeVolumeComponentType)
        return ptAsset->auProbeCount[0] && (ptAsset->uFlags & ~8u) == 1 ? ptAsset : NULL;
    if(ptAsset->auProbeCount[0])
        return NULL;
    return tType == gptData->tReflectionProbeComponentType && (ptAsset->uFlags & 3) == 2 ? ptAsset : NULL;
}

static size_t
pl__probe_texture_copy(plCommandBuffer* ptCmd, plBufferHandle tBuffer, plTextureHandle tTexture, size_t szOffset, bool bUpload)
{
    const plTextureDesc* ptDesc = &gptGfx->get_texture(gptData->ptDevice, tTexture)->tDesc;
    for(uint32_t i = 0; i < ptDesc->uMips; i++)
    {
        const plBufferImageCopy tCopy = {
            .szBufferOffset = szOffset,
            .uImageWidth    = pl_max(1u, (uint32_t)ptDesc->tDimensions.x >> i),
            .uImageHeight   = pl_max(1u, (uint32_t)ptDesc->tDimensions.y >> i),
            .uImageDepth    = 1,
            .uMipLevel      = i,
            .uLayerCount    = ptDesc->uLayers
        };
        if(bUpload)
            gptGfx->copy_buffer_to_texture(ptCmd, tBuffer, tTexture, 1, &tCopy);
        else
            gptGfx->copy_texture_to_buffer(ptCmd, tTexture, tBuffer, 1, &tCopy);
        szOffset += (size_t)tCopy.uImageWidth * tCopy.uImageHeight * tCopy.uLayerCount * (ptDesc->eFormat == PL_FORMAT_R32G32B32A32_FLOAT ? 16 : ptDesc->eFormat == PL_FORMAT_R16G16_FLOAT ? 4 : 8);
    }
    return szOffset;
}

static void
pl__renderer_probe_transfer(plEnvironmentProbeData* ptProbe, plProbeAsset* ptAsset, bool bUpload)
{
    size_t szSize = pl__probe_asset_size(ptAsset);
    plBufferHandle tBuffer = {0};
    if(bUpload)
    {
        gptStarter->get_staging_buffer(szSize, &tBuffer, "probe asset upload");
        memcpy(gptGfx->get_buffer(gptData->ptDevice, tBuffer)->tMemoryAllocation.pHostMapped, ptAsset->puData, szSize);
    }
    else
        gptStarter->get_readback_buffer(szSize, &tBuffer, "probe asset bake");
    plCommandBuffer* ptCmd = gptGfx->request_command_buffer(gptStarter->get_current_command_pool(), "probe asset transfer");
    gptGfx->begin_command_recording(ptCmd);
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_compute_pass(ptCmd, NULL);
    size_t szOffset = 0;
    if(ptAsset->uFlags & 1)
        szOffset = pl__probe_texture_copy(ptCmd, tBuffer, ptProbe->tDiffuseSHTexture, szOffset, bUpload);
    if(ptAsset->uFlags & 2)
        szOffset = pl__probe_texture_copy(ptCmd, tBuffer, ptProbe->tGGXEnvTexture, szOffset, bUpload);
    if(ptAsset->uFlags & 4)
        szOffset = pl__probe_texture_copy(ptCmd, tBuffer, ptProbe->tSheenEnvTexture, szOffset, bUpload);
    if(ptAsset->uFlags & 8)
        szOffset = pl__probe_texture_copy(ptCmd, tBuffer, ptProbe->tVisibilityTexture, szOffset, bUpload);
    PL_ASSERT(szOffset == szSize);
    gptGfx->end_compute_pass(ptCmd);
    gptGfx->consumer_barrier(ptCmd, PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_ALL, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_command_recording(ptCmd);
    plTimelineSemaphore* ptSemaphore = gptStarter->get_current_timeline_semaphore();
    const plSubmitInfo tSubmit = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {ptSemaphore},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {ptSemaphore},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCmd, &tSubmit);
    gptGfx->wait_on_command_buffer(ptCmd);
    gptGfx->return_command_buffer(ptCmd);
    if(!bUpload)
        memcpy(ptAsset->puData, gptGfx->get_buffer(gptData->ptDevice, tBuffer)->tMemoryAllocation.pHostMapped, szSize);
    gptStarter->return_staging_buffer(&tBuffer);
}

static void
pl__renderer_probe_upload_bake(plScene* ptScene, plEnvironmentProbeData* ptProbe, const plProbeAsset* ptAsset)
{
    if(ptAsset->uFlags & 4)
    {
        plTextureDesc tDesc = gptGfx->get_texture(gptData->ptDevice, ptProbe->tGGXEnvTexture)->tDesc;
        tDesc.pcDebugName = "baked probe sheen";
        gptStarter->create_texture(&tDesc, NULL, 0, &ptProbe->tSheenEnvTexture);
        ptProbe->uSheenEnvSampler = pl__renderer_get_bindless_cube_texture_index(ptScene, ptProbe->tSheenEnvTexture);
    }
    pl__renderer_probe_transfer(ptProbe, (plProbeAsset*)ptAsset, true);
}

plAssetTypeKey
pl_renderer_get_asset_type_key_probe(void)
{
    return gptData->tAssetTypeKeyProbe;
}

static bool
pl__renderer_bake_probe(plScene* ptScene, plEntity tEntity, plEcsTypeKey tType, const char* pcPath)
{
    const char* pcExtension = pcPath ? strrchr(pcPath, '.') : NULL;
    if(!ptScene || !pcExtension || strcmp(pcExtension, ".plprobe") != 0 || (tType != gptData->tReflectionProbeComponentType && tType != gptData->tDiffuseProbeVolumeComponentType))
        return false;
    plProbeCaptureSettings* ptCapture = pl__renderer_probe_capture(ptScene, tType, tEntity);
    if(!ptCapture || (ptCapture->tFlags & PL_PROBE_FLAGS_DIRTY))
        return false;
    plEnvironmentProbeData* ptFirst = NULL;
    for(uint32_t i = 1; i < pl_sb_size(ptScene->sbtProbeData); i++)
    {
        plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
        if(ptProbe->tEntity.uData != tEntity.uData || ptProbe->tComponentType != tType)
            continue;
        for(uint32_t j = 0; j < pl_sb_size(ptProbe->sbtSamples); j++)
        {
            const plProbeSample* ptSample = &ptProbe->sbtSamples[j];
            if(!ptSample->bInitialized || ptSample->bFiltering || ptSample->uDirtyFaces || ptSample->bRefreshPending)
                return false;
            if(!ptProbe->bBaked && pl_length_vec3(pl_sub_vec3(pl__renderer_probe_position(ptScene, ptProbe, j), ptSample->tCapturePosition)) > 0.0001f)
                return false;
        }
        if(ptProbe->auProbeCount[0] && !ptProbe->bBaked)
        {
            plDiffuseProbeVolumeComponent* ptVolume = gptEcs->get_component(ptScene->ptComponentLibrary, tType, tEntity);
            if(memcmp(ptVolume->auProbeCount, ptProbe->auProbeCount, sizeof(ptProbe->auProbeCount)) != 0 || memcmp(&ptVolume->tSpacing, &ptProbe->tSpacing, sizeof(plVec3)) != 0 || ptVolume->bVisibility != ptProbe->bVisibility)
                return false;
        }
        if(!ptFirst)
            ptFirst = ptProbe;
    }
    if(!ptFirst)
        return false;
    plAssetHandle tHandle = gptAsset->find(pcPath);
    if(gptAsset->is_valid(tHandle) && gptAsset->get_type_key(tHandle) != gptData->tAssetTypeKeyProbe)
        return false;
    plProbeAsset tAsset = {
        .uFlags      = (ptFirst->bDiffuse ? 1 : 0) | (ptFirst->bReflection ? 2 : 0) | (gptGfx->is_texture_valid(gptData->ptDevice, ptFirst->tSheenEnvTexture) ? 4 : 0) | (ptFirst->bVisibility ? 8 : 0),
        .uResolution = (uint32_t)ptFirst->tTargetSize.x,
        .uMipCount   = ptFirst->bReflection ? (uint32_t)ptFirst->iMips : 0,
        .tSpacing    = ptFirst->tSpacing
    };
    memcpy(tAsset.auProbeCount, ptFirst->auProbeCount, sizeof(tAsset.auProbeCount));
    tAsset.puData = PL_ALLOC(pl__probe_asset_size(&tAsset));
    if(!tAsset.puData)
        return false;
    pl__renderer_probe_transfer(ptFirst, &tAsset, false);
    if(!pl__probe_asset_serialize(pcPath, &tAsset, PL_ASSET_ENCODING_BINARY))
    {
        pl__probe_asset_cleanup(&tAsset);
        return false;
    }
    if(gptAsset->is_valid(tHandle))
    {
        pl__probe_asset_cleanup(gptAsset->get_data(tHandle));
        *(plProbeAsset*)gptAsset->get_data(tHandle) = tAsset;
        gptAsset->mark_changed(tHandle);
    }
    else
    {
        const plAssetDesc tDesc = {
            .tType = gptData->tAssetTypeKeyProbe,
            .pcPath = pcPath
        };
        tHandle = gptAsset->create(&tDesc, &tAsset);
        if(!gptAsset->is_valid(tHandle))
        {
            pl__probe_asset_cleanup(&tAsset);
            return false;
        }
    }
    ptCapture->tBakedProbe = tHandle;
    ptCapture->tFlags &= ~PL_PROBE_FLAGS_REALTIME;
    gptEcs->mark_component_changed(ptScene->ptComponentLibrary, tEntity, tType);
    return true;
}

bool
pl_renderer_bake_probe(plScene* ptScene, plEntity tEntity, plEcsTypeKey tType, const char* pcPath)
{
    bool bResult = pl__renderer_bake_probe(ptScene, tEntity, tType, pcPath);
    gptScreenLog->add_message_ex(0, 10.0, bResult ? PL_COLOR_32_GREEN : PL_COLOR_32_RED, 1.0f, bResult ? "Probe bake saved: %s" : "Probe bake failed: %s (check path and wait for captures; disable Real Time)", pcPath ? pcPath : "no path");
    return bResult;
}


//-----------------------------------------------------------------------------
// [SECTION] decals
//-----------------------------------------------------------------------------

static plEcsTypeKey
pl_renderer_get_type_key_decal(void)
{
    return gptData->tDecalComponentType;
}

static void
pl__ecs_decal_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plDecalComponent* ptDecal = pComponent;
    if(gptAsset->is_valid(ptDecal->tMaterial))
        gptJson->add_string_member(ptJson, "material", gptAsset->get_path(ptDecal->tMaterial));
    gptJson->add_float_member(ptJson, "opacity", ptDecal->fOpacity);
    gptJson->add_float_member(ptJson, "normal_cutoff", ptDecal->fNormalCutoff);
    gptJson->add_float_member(ptJson, "edge_fade", ptDecal->fEdgeFade);
    gptJson->add_int_member(ptJson, "sort_order", ptDecal->iSortOrder);
    gptJson->add_bool_member(ptJson, "enabled", ptDecal->bEnabled);
}

static bool
pl__ecs_decal_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plDecalComponent* ptDecal = pComponent;
    char acMaterial[PL_MAX_PATH_LENGTH] = {0};
    gptJson->string_member(ptJson, "material", acMaterial, PL_MAX_PATH_LENGTH);
    ptDecal->tMaterial = (plAssetHandle){UINT32_MAX, UINT32_MAX};
    if(acMaterial[0])
        ptDecal->tMaterial = gptAsset->load(acMaterial);
    ptDecal->fOpacity = gptJson->float_member(ptJson, "opacity", 1.0f);
    ptDecal->fNormalCutoff = gptJson->float_member(ptJson, "normal_cutoff", 0.1f);
    ptDecal->fEdgeFade = gptJson->float_member(ptJson, "edge_fade", 0.0f);
    ptDecal->iSortOrder = gptJson->int_member(ptJson, "sort_order", 0);
    ptDecal->bEnabled = gptJson->bool_member(ptJson, "enabled", true);
    return true;
}

static plDecalComponent*
pl__renderer_get_decal(plScene* ptScene, plEntity tEntity)
{
    if(!gptEcs->is_entity_valid(ptScene->ptComponentLibrary, tEntity))
        return NULL;
    plDecalComponent* ptDecal = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tDecalComponentType, tEntity);
    if(!ptDecal || !ptDecal->bEnabled || !(ptDecal->fOpacity > 0.0f) || !gptAsset->is_valid(ptDecal->tMaterial) || gptAsset->get_type_key(ptDecal->tMaterial) != gptMaterial->get_asset_type_key())
        return NULL;
    return ptDecal;
}

static void
pl__renderer_prepare_decal_materials(plScene* ptScene)
{
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtDecals); i++)
    {
        plDecalComponent* ptDecal = pl__renderer_get_decal(ptScene, ptScene->sbtDecals[i]);
        if(ptDecal && !pl_hm_has_key(&ptScene->tMaterialHashmap, ptDecal->tMaterial.uData))
        {
            pl__renderer_get_or_create_material_slot(ptScene, ptDecal->tMaterial);
            pl_renderer_update_scene_asset(ptScene, ptDecal->tMaterial);
        }
    }
}

static void
pl__renderer_prepare_decals(plScene* ptScene)
{
    ptScene->tSceneData.iDecalCount = 0;
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtDecals); i++)
    {
        plEntity tEntity = ptScene->sbtDecals[i];
        plDecalComponent* ptDecal = pl__renderer_get_decal(ptScene, tEntity);
        if(!ptDecal || !pl_hm_has_key(&ptScene->tMaterialHashmap, ptDecal->tMaterial.uData))
            continue; // New materials become available after next begin_frame upload.
        plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, gptTransform->get_ecs_type_key_transform(), tEntity);
        if(!ptTransform)
            continue;
        const plMat4* ptWorld = &ptTransform->tWorld;
        float fDet = pl_dot_vec3(ptWorld->col[0].xyz, pl_cross_vec3(ptWorld->col[1].xyz, ptWorld->col[2].xyz));
        if(!isfinite(fDet) || fabsf(fDet) < 1e-8f)
            continue; // A collapsed projection box has no inverse.
        plGpuDecal tGpu = {0};
        tGpu.tWorldToDecal = pl_mat4_invert(ptWorld);
        // Inverse transpose handles nonuniform scale and parent-induced shear.
        plVec3 tNormal = pl_norm_vec3((plVec3){tGpu.tWorldToDecal.col[0].z, tGpu.tWorldToDecal.col[1].z, tGpu.tWorldToDecal.col[2].z});
        tGpu.tNormalOpacity = (plVec4){tNormal.x, tNormal.y, tNormal.z, pl_clampf(0.0f, ptDecal->fOpacity, 1.0f)};
        tGpu.iMaterialIndex = (int)pl_hm_lookup(&ptScene->tMaterialHashmap, ptDecal->tMaterial.uData);
        tGpu.iSortOrder = ptDecal->iSortOrder;
        tGpu.fNormalCutoff = pl_clampf(-1.0f, ptDecal->fNormalCutoff, 1.0f);
        tGpu.fEdgeFade = pl_clampf(0.0f, ptDecal->fEdgeFade, 1.0f);

        // Stable insertion order for ties. Keep the highest priority decals on overflow.
        int iCount = ptScene->tSceneData.iDecalCount;
        if(iCount == PL_MAX_DECALS)
        {
            if(tGpu.iSortOrder <= ptScene->tSceneData.atDecals[0].iSortOrder)
                continue;
            memmove(ptScene->tSceneData.atDecals, ptScene->tSceneData.atDecals + 1, (PL_MAX_DECALS - 1) * sizeof(plGpuDecal));
            iCount--;
        }
        int iSlot = iCount;
        while(iSlot > 0 && ptScene->tSceneData.atDecals[iSlot - 1].iSortOrder > tGpu.iSortOrder)
        {
            ptScene->tSceneData.atDecals[iSlot] = ptScene->tSceneData.atDecals[iSlot - 1];
            iSlot--;
        }
        ptScene->tSceneData.atDecals[iSlot] = tGpu;
        ptScene->tSceneData.iDecalCount = iCount + 1;
    }
}


//-----------------------------------------------------------------------------
// [SECTION] ecs type keys
//-----------------------------------------------------------------------------

plEcsTypeKey
pl_renderer_get_type_key_object(void)
{
    return gptData->tObjectComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_light(void)
{
    return gptData->tLightComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_reflection_probe(void)
{
    return gptData->tReflectionProbeComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_diffuse_probe_volume(void)
{
    return gptData->tDiffuseProbeVolumeComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_environment(void)
{
    return gptData->tEnvironmentComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_renderer(void)
{
    return gptData->tRendererComponentType;
}

plEcsTypeKey
pl_renderer_get_type_key_terrain(void)
{
    return gptData->tTerrainComponentType;
}

//-----------------------------------------------------------------------------
// [SECTION] renderer, scene & view lifecycle
//-----------------------------------------------------------------------------

bool
pl_renderer_initialize(const plRendererInit* ptSettings)
{
    // Borrows the device; owns the renderer context and descriptor pools.
    // Shared samplers and fallback textures are initialized on first scene creation.

    // allocate renderer data
    gptData = PL_ALLOC(sizeof(plRendererData));
    memset(gptData, 0, sizeof(plRendererData));

    if(gptConsole->add_bool_variable)
    {
        gptConsole->add_toggle_variable("t.Renderer", &gptData->bShowTools, "shows renderer tools", PL_CONSOLE_VARIABLE_FLAGS_CLOSE_CONSOLE);
    }

    gptData->ptDevice = ptSettings->ptDevice;
    gptData->tDeviceInfo = *gptGfx->get_device_info(gptData->ptDevice);

    gptStage->initialize((plStageInit){.ptDevice = gptData->ptDevice});

    // register data with registry (for reloads)
    gptDataRegistry->set_data("renderer data", gptData);

    // add specific log channel for renderer
    plLogExtChannelInit tLogInit = {
        .tType       = PL_LOG_CHANNEL_TYPE_CYCLIC_BUFFER,
        .uEntryCount = 1024
    };
    gptData->uLogChannel = gptLog->add_channel("Renderer", tLogInit);

    plLogExtChannelInit tTerrainLogInit = {
        .tType       = PL_LOG_CHANNEL_TYPE_BUFFER | PL_LOG_CHANNEL_TYPE_CONSOLE,
        .uEntryCount = 1024
    };
    gptData->uLogChannelTerrain = gptLog->add_channel("Terrain", tTerrainLogInit);

    // default options
    gptData->pdDrawCalls = gptStats->get_counter("draw calls");

    // create main bind group pool
    const plBindGroupPoolDesc tBindGroupPoolDesc = {
        .eFlags                      = PL_BIND_GROUP_POOL_FLAGS_INDIVIDUAL_RESET,
        .szSamplerBindings           = 100000,
        .szUniformBufferBindings     = 100000,
        .szStorageBufferBindings     = 100000,
        .szSampledTextureBindings    = 100000,
        .szStorageTextureBindings    = 100000,
        .szAttachmentTextureBindings = 100000
    };
    gptData->ptBindGroupPool = gptGfx->create_bind_group_pool(gptData->ptDevice, &tBindGroupPoolDesc);

    // create pools
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        plBindGroupPoolDesc tPoolDesc = {
            .eFlags                      = PL_BIND_GROUP_POOL_FLAGS_NONE,
            .szSamplerBindings           = 10000,
            .szUniformBufferBindings     = 10000,
            .szStorageBufferBindings     = 10000,
            .szSampledTextureBindings    = 10000,
            .szStorageTextureBindings    = 10000,
            .szAttachmentTextureBindings = 10000
        };
        gptData->aptTempGroupPools[i] = gptGfx->create_bind_group_pool(gptData->ptDevice, &tPoolDesc);
    }

    // the GPU allocators are created lazily on first request; make sure they
    // exist for this device (the renderer itself allocates through gptStarter)
    gptGpuAllocators->get_local_buddy_allocator(gptData->ptDevice);
    gptGpuAllocators->get_local_dedicated_allocator(gptData->ptDevice);
    gptGpuAllocators->get_staging_uncached_allocator(gptData->ptDevice);
    gptGpuAllocators->get_staging_uncached_buddy_allocator(gptData->ptDevice);
    gptGpuAllocators->get_staging_cached_allocator(gptData->ptDevice);

    return true;
};

plScene*
pl_renderer_create_scene(const plSceneDesc* ptInit)
{
    // Creates renderer-owned caches/resources. Attach an externally owned component
    // library with load_component_library; scene destruction does not destroy that library.

    if(!gptData->bFullyInitialized)
    {
        pl__renderer_initialize();
    }

    plSceneDesc tInit = *ptInit;

    if(tInit.szIndexBufferSize == 0)    tInit.szIndexBufferSize    = 1024 * 1024;
    if(tInit.szVertexBufferSize == 0)   tInit.szVertexBufferSize   = 1024 * 1024;
    if(tInit.szDataBufferSize == 0)     tInit.szDataBufferSize     = 1024 * 1024;
    if(tInit.szMaterialBufferSize == 0) tInit.szMaterialBufferSize = 64 * 1024;
    if(tInit.szSkinBufferSize == 0)     tInit.szSkinBufferSize     = 64 * 1024;

    // Current renderer offsets are 32-bit. Leave room for alignment rounding.
    if(tInit.szIndexBufferSize > UINT32_MAX - 4096 || tInit.szVertexBufferSize > UINT32_MAX - 4096 || tInit.szDataBufferSize > UINT32_MAX - 4096 || tInit.szMaterialBufferSize > UINT32_MAX - 4096 || tInit.szSkinBufferSize > UINT32_MAX - 4096)
        return NULL;

    // Keep future appended free ranges aligned to the element type.
    tInit.szIndexBufferSize    = ((tInit.szIndexBufferSize + 127) / 128) * 128;
    tInit.szVertexBufferSize   = ((tInit.szVertexBufferSize + 119) / 120) * 120;
    tInit.szDataBufferSize     = ((tInit.szDataBufferSize + 127) / 128) * 128;
    tInit.szMaterialBufferSize = ((tInit.szMaterialBufferSize + sizeof(plGpuMaterial) - 1) / sizeof(plGpuMaterial)) * sizeof(plGpuMaterial);
    tInit.szSkinBufferSize     = ((tInit.szSkinBufferSize + 127) / 128) * 128;

    plScene* ptScene = PL_ALLOC(sizeof(plScene));
    memset(ptScene, 0, sizeof(plScene));
    ptScene->bShowProbeLighting = true;
    ptScene->fProbeDisplayRadius = 0.1f;
    pl_sb_push(gptData->sbptScenes, ptScene);

    // default limits
    ptScene->uTransformCapacity = 1024;
    ptScene->uShadowInstanceCapacity = 1024;
    gptFreeList->create((uint64_t)ptScene->uTransformCapacity, 1, &ptScene->tTransformFreelist);
    gptFreeList->create((uint64_t)ptScene->uShadowInstanceCapacity, 1, &ptScene->tInstanceFreelist);

    ptScene->tInit = tInit;
    ptScene->ptShaderLibrary = gptShaderLibrary->create_library();

    ptScene->tEnvironment = gptAsset->load("/assets/environments/skybox.plenvironment");
    ptScene->tSettings = gptAsset->load("/assets/settings/default.plrenderer");
    ptScene->uSunShadowAtlasResolution = pl_min(1024u, gptData->tDeviceInfo.tLimits.uMaxTextureSize);

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        ptScene->abSunTransmissionLutDirty[i] = true;

    ptScene->pcName = "unnamed scene";
    ptScene->tInternalFlags = PL_SCENE_INTERNAL_FLAG_ACTIVE | PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;

    pl__renderer_scene_create_bindgroup_layouts(ptScene);

    ptScene->tViewBGLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "view");
    ptScene->tShadowGlobalBGLayout = gptShaderLibrary->get_bind_group_layout(ptScene->ptShaderLibrary, "shadow");

    pl__renderer_scene_create_shaders(ptScene);
    pl__renderer_scene_create_compute_shaders(ptScene);
    pl__renderer_load_shaders(ptScene);

    ptScene->uShadowAtlasResolution = ptInit->uShadowAtlasResolution;
    if(ptScene->uShadowAtlasResolution == 0)
        ptScene->uShadowAtlasResolution = 1024;
    ptScene->uShadowAtlasResolution = pl_min(ptScene->uShadowAtlasResolution, gptData->tDeviceInfo.tLimits.uMaxTextureSize);

    // create scene freelists
    //-----------------------------------------------------------------------------

    gptFreeList->create((uint64_t)tInit.szMaterialBufferSize, sizeof(plGpuMaterial), &ptScene->tMaterialFreeList);
    gptFreeList->create((uint64_t)tInit.szSkinBufferSize, 128, &ptScene->tSkinBufferFreeList);
    gptFreeList->create(tInit.szIndexBufferSize, 128, &ptScene->tIndexBufferFreeList);
    gptFreeList->create(tInit.szVertexBufferSize, 120, &ptScene->tVertexBufferFreeList);
    gptFreeList->create(tInit.szDataBufferSize, 128, &ptScene->tStorageBufferFreeList);
    gptFreeList->create(4096, sizeof(plMat4), &ptScene->tShadowCameraFreeList);

    // create global bindgroup
    ptScene->uTextureIndexCount = 0;

    // create scene resources
    //-----------------------------------------------------------------------------

    pl__renderer_scene_create_textures(ptScene);
    pl__renderer_scene_create_buffers(ptScene);
    pl__renderer_scene_create_bindgroups(ptScene);
    pl__renderer_scene_update_bindgroups(ptScene);
    pl__renderer_scene_create_brdf_lut(ptScene);

    // bindless resource indices
    ptScene->uShadowAtlasIndex = pl__renderer_get_bindless_texture_index(ptScene, ptScene->tShadowTexture);
    ptScene->uSunShadowAtlasIndex = pl__renderer_get_bindless_texture_index(ptScene, ptScene->tSunShadowTexture);
    ptScene->tSceneData.iBrdfLutIndex = pl__renderer_get_bindless_texture_index(ptScene, ptScene->tBrdfLutTexture);

    // create probe meshes & resources
    //-----------------------------------------------------------------------------

    // create probe material & mesh
    ptScene->tSphereMesh = gptAsset->load("/assets/meshes/sphere.plmesh");
    plMesh* ptMesh = gptAsset->get_data(ptScene->tSphereMesh);

    plFreeListNode* ptIndexBufferNode  = pl__renderer_allocate_node(ptScene, &ptScene->tIndexBufferFreeList, (uint32_t)ptMesh->atSubmeshes->szIndexCount * sizeof(uint32_t));
    plFreeListNode* ptVertexBufferNode = pl__renderer_allocate_node(ptScene, &ptScene->tVertexBufferFreeList, (uint32_t)ptMesh->atSubmeshes->szVertexCount * sizeof(plVec3));
    plFreeListNode* ptTransformNode    = pl__renderer_allocate_node(ptScene, &ptScene->tTransformFreelist, 1);
    plFreeListNode* ptInstanceNode     = pl__renderer_allocate_node(ptScene, &ptScene->tInstanceFreelist, 6);

    const plDrawable tDrawable = {
        .uIndexOffset    = (uint32_t)(ptIndexBufferNode->uOffset / sizeof(uint32_t)),
        .uVertexOffset   = (uint32_t)(ptVertexBufferNode->uOffset / sizeof(plVec3)),
        .uTransformIndex = (uint32_t)ptTransformNode->uOffset,
        .uInstanceIndex = (uint32_t)ptInstanceNode->uOffset,
        .uTriangleCount  = (uint32_t)ptMesh->atSubmeshes->szIndexCount / 3,
    };
    ptScene->tUnitSphereDrawable = tDrawable;

    gptStage->stage_buffer_upload(ptScene->tIndexBuffer, ptIndexBufferNode->uOffset, ptMesh->atSubmeshes->puIndices, sizeof(uint32_t) * ptMesh->atSubmeshes->szIndexCount);
    gptStage->stage_buffer_upload(ptScene->tVertexBuffer, ptVertexBufferNode->uOffset, ptMesh->atSubmeshes->ptVertexPositions, sizeof(plVec3) * ptMesh->atSubmeshes->szVertexCount);
    gptStage->flush();

    // create probe material & mesh
    ptScene->tUnitSphereDrawable.uMaterialIndex = pl__renderer_get_or_create_material_slot(ptScene, ptMesh->atSubmeshes->tMaterial);
    pl_renderer_update_scene_asset(ptScene, ptMesh->atSubmeshes->tMaterial);

    plEnvironmentProbeData tProbeData = {
        .bDiffuse    = true,
        .bReflection = true,
        .tTargetSize = {512.0f, 512.0f}
    };
    pl_sb_push(tProbeData.sbtSamples, (plProbeSample){0});
    ptScene->tDefaultProbeData = tProbeData;

    pl__renderer_probe_create_textures(ptScene, &ptScene->tDefaultProbeData);
    pl__renderer_probe_create_capture(ptScene, &ptScene->tDefaultProbeData);
    ptScene->tDefaultProbeData.uDataPackIndex = pl__renderer_probe_data_pack_index(ptScene, (uint32_t)ptScene->tDefaultProbeData.tTargetSize.x);
    ptScene->tDefaultProbeData.iMips = (int)(uint32_t)floorf(log2f(ptScene->tDefaultProbeData.tTargetSize.x)) - 3; // guarantee final dispatch during filtering is 16 threads
    pl_sb_push(ptScene->sbtProbeData, ptScene->tDefaultProbeData);

    return ptScene;
}

void
pl_renderer_destroy_view(plView* ptView)
{
    // Destroy views before their parent scene: bindless indices are returned to it here.
    // GPU handles are queued for retirement; the CPU view and its drawlists are released now.

    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tAtmosphere.atSkyViewLut[0]))
    {
        for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        {
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atSkyViewLut[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atAerialLut[i]);
        }
    }
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAlbedoTexture);
    pl__renderer_release_ao_working_textures(ptView);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAO.tResult);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tNormalTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tAOMetalRoughnessTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tRawOutputTexture);
    pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tContactShadowDepthTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tContactShadowDepthTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tDepthTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tOutline.tMaskTexture0);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tOutline.tMaskTexture1);
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tSSGITexture))
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tSSGITexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tFinalTexture);
    pl__cloud_release_low_resolution(ptView);
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tTransmissionTexture))
    {
        pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionTexture);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tTransmissionTexture);
    }
    if(gptGfx->is_texture_valid(gptData->ptDevice, ptView->tTransmissionDepthTexture))
    {
        pl__renderer_return_bindless_texture_index(ptView->ptParentScene, ptView->tTransmissionDepthTexture);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tTransmissionDepthTexture);
    }
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tFinalTextureBG);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tLightingBindGroup);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tTonemapBG);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tOutline.atCompositeBG[0]);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tOutline.atCompositeBG[1]);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tOutline.atJumpFloodBG[0]);
    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tOutline.atJumpFloodBG[1]);

    for(uint32_t i = 0; i < pl_sb_size(ptView->tBloom.sbtDownChain); i++)
    {
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtDownChain[i]);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtUpChain[i]);
    }
    pl_sb_free(ptView->tBloom.sbtDownChain);
    pl_sb_free(ptView->tBloom.sbtUpChain);
    pl_sb_free(ptView->tShadows.sbtDirectionalData);
    

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->return_staging_buffer(&ptView->tShadows.atSunCameraBuffers[i]);
        gptStarter->return_staging_buffer(&ptView->tShadows.atDirectionalCameraBuffers[i]);
        gptStarter->return_staging_buffer(&ptView->tShadows.atDirectionalDataBuffers[i]);
        gptStarter->return_staging_buffer(&ptView->atViewBuffers[i]);
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptView->atClusterBuffers[i]);
        gptStarter->return_readback_buffer(&ptView->tPicking.atReadbackBuffers[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tPicking.atBindGroups[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->atDeferredBG1[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->atViewBG[i]);
        // These groups are created for every view, even when the effects are disabled.
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tShadows.atDirectionalBG[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tShadows.atSunBG[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atSkyViewLutBG[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atAerialLutBG[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atSkyBG[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptView->tAtmosphere.atAerialBG[i]);
    }

    gptDraw->return_3d_drawlist(ptView->pt3DDrawList);
    gptDraw->return_3d_drawlist(ptView->pt3DGizmoDrawList);
    gptDraw->return_3d_drawlist(ptView->pt3DSelectionDrawList);
    pl_sb_free(ptView->sbptQueuedDrawlists);
    pl_sb_free(ptView->sbptQueuedOverlayDrawlists);

    for(uint32_t i = 0; i < pl_sb_size(ptView->ptParentScene->sbptViews); i++)
    {
        if(ptView->ptParentScene->sbptViews[i] == ptView)
        {
            pl_sb_del(ptView->ptParentScene->sbptViews, i);
            break;
        }
    }

    PL_FREE(ptView);
}

plSceneFlags
pl_renderer_get_scene_flags(const plScene* ptScene)
{
    if(ptScene)
        return ptScene->tFlags;
    return 0;
}

void
pl_renderer_set_scene_flags(plScene* ptScene, plSceneFlags tFlags)
{
    if(ptScene)
        ptScene->tFlags = tFlags;
}

static inline plQuat
pl__quat_rotation_y(float fRadians)
{
    const float fHalfAngle = fRadians * 0.5f;
    return (plQuat){
        .x = 0.0f,
        .y = sinf(fHalfAngle),
        .z = 0.0f,
        .w = cosf(fHalfAngle)
    };
}

void
pl_renderer_load_component_library(plScene* ptScene, plComponentLibrary* ptLibrary)
{
    // Borrows the library and builds renderer membership from its components.
    // This populates a scene; it does not tear down membership from a previously loaded library.

    ptScene->ptComponentLibrary = ptLibrary;

    const plEntity* ptRendererEntities = NULL;
    uint32_t uRendererCount = gptEcs->get_components(ptLibrary, gptData->tRendererComponentType, NULL, &ptRendererEntities);
    
    if(uRendererCount > 0)
    {
        plRendererComponent* ptRendererComp = gptEcs->get_component(ptLibrary, gptData->tRendererComponentType, ptRendererEntities[0]);

        if(ptRendererComp)
            ptScene->tSettings = ptRendererComp->tRenderer;
        else
            ptScene->tSettings = gptAsset->load("/assets/settings/default.plrenderer");
    }
    else
    {
        ptScene->tSettings = gptAsset->load("/assets/settings/default.plrenderer");
    }

    const plEntity* ptEnvironmentEntities = NULL;
    uint32_t uEnvironmentCount = gptEcs->get_components(ptLibrary, gptData->tEnvironmentComponentType, NULL, &ptEnvironmentEntities);
    
    if(uEnvironmentCount > 0)
    {
        plEnvironmentComponent* ptEnvironmentComp = gptEcs->get_component(ptLibrary, gptData->tEnvironmentComponentType, ptEnvironmentEntities[0]);

        if(ptEnvironmentComp)
            ptScene->tEnvironment = ptEnvironmentComp->tEnvironment;
        else
            ptScene->tEnvironment = gptAsset->load("/assets/environments/skybox.plenvironment");
    }
    else
    {
        ptScene->tEnvironment = gptAsset->load("/assets/environments/skybox.plenvironment");
    }
    ptScene->tFlags |= PL_RENDERER_SCENE_FLAGS_SKYBOX_DIRTY;
    ptScene->tFlags |= PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY;

    const plEntity* ptProbeEntities = NULL;
    uint32_t uProbeCount = gptEcs->get_components(ptLibrary, gptData->tReflectionProbeComponentType, NULL, &ptProbeEntities);
    pl__renderer_add_probes_to_scene(ptScene, uProbeCount, ptProbeEntities, gptData->tReflectionProbeComponentType);
    uProbeCount = gptEcs->get_components(ptLibrary, gptData->tDiffuseProbeVolumeComponentType, NULL, &ptProbeEntities);
    pl__renderer_add_probes_to_scene(ptScene, uProbeCount, ptProbeEntities, gptData->tDiffuseProbeVolumeComponentType);

    const plEntity* ptLightEntities = NULL;
    uint32_t uLightCount = gptEcs->get_components(ptLibrary, gptData->tLightComponentType, NULL, &ptLightEntities);
    pl__renderer_add_lights_to_scene(ptScene, uLightCount, ptLightEntities);

    const plEntity* ptObjectEntities = NULL;
    uint32_t uObjectCount = gptEcs->get_components(ptLibrary, gptData->tObjectComponentType, NULL, &ptObjectEntities);
    pl__renderer_add_drawable_objects_to_scene(ptScene, uObjectCount, ptObjectEntities);

    const plEntity* ptDecalEntities = NULL;
    uint32_t uDecalCount = gptEcs->get_components(ptLibrary, gptData->tDecalComponentType, NULL, &ptDecalEntities);
    for(uint32_t i = 0; i < uDecalCount; i++)
    {
        pl_sb_push(ptScene->sbtDecals, ptDecalEntities[i]);
    }

    const plEntity* ptTerrainEntities = NULL;
    uint32_t uTerrainCount = gptEcs->get_components(ptLibrary, gptData->tTerrainComponentType, NULL, &ptTerrainEntities);
    if(uTerrainCount > 0)
    {
        plCommandBuffer* ptCmdBuffer = gptStarter->get_temporary_command_buffer();

        plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptTerrainEntities[0]);
        ptScene->tTerrain = ptTerrainEntities[0];
        ptScene->ptTerrain = pl__renderer_terrain_create(ptCmdBuffer, ptTerrainComp->tTerrain);

        plTerrainAsset* ptTerrainAsset = gptAsset->get_data(ptScene->ptTerrain->tAsset);  

        for(uint32_t i = 0; i < ptTerrainAsset->uElevationZoneCount; i++)
        {
            ptScene->auCurrentFlatMaterial[i] = pl__renderer_get_or_create_material_slot(ptScene, ptTerrainAsset->atElevationZones[i].tFlatMaterial);
            ptScene->auCurrentSteepMaterial[i] = pl__renderer_get_or_create_material_slot(ptScene, ptTerrainAsset->atElevationZones[i].tSteepMaterial);
            pl_renderer_update_scene_asset(ptScene, ptTerrainAsset->atElevationZones[i].tFlatMaterial);
            pl_renderer_update_scene_asset(ptScene, ptTerrainAsset->atElevationZones[i].tSteepMaterial);
        }

        gptStarter->submit_temporary_command_buffer(ptCmdBuffer);

#if 0

        // Test scatter of grass & tree instances over the terrain (kept for future vegetation work).
        plAssetHandle tGrassMesh = gptAsset->load("/assets/meshes/grass.plmesh");
        plAssetHandle tTreeMesh0 = gptAsset->load("/assets/meshes/tree.003_0.plmesh");
        plAssetHandle tTreeMesh1 = gptAsset->load("/assets/meshes/tree.002_1.plmesh");

        uint32_t uSpan = 50;
        float fSpacing = 1.5f;

        for(uint32_t i = 0; i < uSpan; i++)
        {
            for(uint32_t j = 0; j < uSpan; j++)
            {
                uint64_t ulId = 8008 * (j + 1) + i;

                plEntity tNewEntity = gptEcs->create_entity_with_id(ptLibrary, "Grass Cluster", ulId);

                plTransformComponent* ptNewTransform = gptEcs->add_component(
                    ptLibrary, gptTransform->get_ecs_type_key_transform(), tNewEntity);

                // Random values in [0, 1]
                float fJitterX = (float)rand() / (float)RAND_MAX;
                float fJitterZ = (float)rand() / (float)RAND_MAX;
                float fRandomAngle = (float)rand() / (float)RAND_MAX;
                float fRandomScale = (float)rand() / (float)RAND_MAX;

                // Randomize position within each grid cell
                ptNewTransform->tTranslation.x = 5200.0f  + -0.5f * (float)uSpan * fSpacing + (float)i * fSpacing + fJitterX;
                ptNewTransform->tTranslation.z = 14897.0f + -0.5f * (float)uSpan * fSpacing + (float)j * fSpacing + fJitterZ;

                gptTerrain->sample_height(ptTerrainAsset, ptNewTransform->tTranslation.x, ptNewTransform->tTranslation.z, &ptNewTransform->tTranslation.y);
                ptNewTransform->tTranslation.y -= 0.2f;

                // Random uniform scale (0.7 - 1.3)
                float fScale = 0.7f + fRandomScale * 0.6f;
                ptNewTransform->tScale = (plVec3){fScale, fScale, fScale};

                // Random Y rotation (assuming quaternion rotation)
                float fAngle = fRandomAngle * 6.28318530718f;
                ptNewTransform->tRotation = pl__quat_rotation_y(fAngle);

                plObjectComponent* ptNewObject = gptEcs->add_component(
                    ptLibrary, gptData->tObjectComponentType, tNewEntity);

                ptNewObject->tMesh = tGrassMesh;
                ptNewObject->tTransformId = ulId;
                ptNewObject->uFirstSubmesh = 0;
                ptNewObject->uSubmeshCount = 1;
                ptNewObject->tTransform = tNewEntity;

                pl__renderer_add_drawable_objects_to_scene(ptScene, 1, &tNewEntity);
            }
        }

        uSpan = 10;
        fSpacing = 75.0f;
        for(uint32_t i = 0; i < uSpan; i++)
        {
            for(uint32_t j = 0; j < uSpan; j++)
            {

                // Random values in [0, 1]
                float fJitterX = 25.0f * (float)rand() / (float)RAND_MAX;
                float fJitterZ = 25.0f * (float)rand() / (float)RAND_MAX;
                float fRandomAngle = 25.0f * (float)rand() / (float)RAND_MAX;
                float fRandomScale = (float)rand() / (float)RAND_MAX;

                // Random uniform scale (0.7 - 1.3)
                float fScale = 20.0f + fRandomScale * 10.0f;

                // Random Y rotation (assuming quaternion rotation)
                float fAngle = fRandomAngle * 6.28318530718f;

                uint64_t ulId0 = 880080 * (j + 1) + i;
                uint64_t ulId1 = 990080 * (j + 1) + i;

                plEntity tNewEntity0 = gptEcs->create_entity_with_id(ptLibrary, "Grass Cluster", ulId0);
                plEntity tNewEntity1 = gptEcs->create_entity_with_id(ptLibrary, "Grass Cluster", ulId1);

                plTransformComponent* ptNewTransform0 = gptEcs->add_component(ptLibrary, gptTransform->get_ecs_type_key_transform(), tNewEntity0);

                // Randomize position within each grid cell
                ptNewTransform0->tTranslation.x = 5200.0f  + -0.5f * (float)uSpan * fSpacing + (float)i * fSpacing + fJitterX;
                ptNewTransform0->tTranslation.z = 14897.0f + -0.5f * (float)uSpan * fSpacing + (float)j * fSpacing + fJitterZ;
                ptNewTransform0->tScale = (plVec3){fScale, fScale, fScale};
                ptNewTransform0->tRotation = pl__quat_rotation_y(fAngle);

                gptTerrain->sample_height(ptTerrainAsset, ptNewTransform0->tTranslation.x, ptNewTransform0->tTranslation.z, &ptNewTransform0->tTranslation.y);
                ptNewTransform0->tTranslation.y -= 0.5f;

                plTransformComponent* ptNewTransform1 = gptEcs->add_component(ptLibrary, gptTransform->get_ecs_type_key_transform(), tNewEntity1);

                // Randomize position within each grid cell
                ptNewTransform1->tTranslation.x = 5200.0f  + -0.5f * (float)uSpan * fSpacing + (float)i * fSpacing + fJitterX;
                ptNewTransform1->tTranslation.z = 14897.0f + -0.5f * (float)uSpan * fSpacing + (float)j * fSpacing + fJitterZ;
                ptNewTransform1->tScale = (plVec3){fScale, fScale, fScale};
                ptNewTransform1->tRotation = pl__quat_rotation_y(fAngle);

                gptTerrain->sample_height(ptTerrainAsset, ptNewTransform1->tTranslation.x, ptNewTransform1->tTranslation.z, &ptNewTransform1->tTranslation.y);
                ptNewTransform1->tTranslation.y -= 0.5f;


                plObjectComponent* ptNewObject = gptEcs->add_component(ptLibrary, gptData->tObjectComponentType, tNewEntity0);

                ptNewObject->tMesh = tTreeMesh0;
                ptNewObject->tTransformId = ulId0;
                ptNewObject->uFirstSubmesh = 0;
                ptNewObject->uSubmeshCount = 1;
                ptNewObject->tTransform = tNewEntity0;

                pl__renderer_add_drawable_objects_to_scene(ptScene, 1, &tNewEntity0);

                ptNewObject = gptEcs->add_component(ptLibrary, gptData->tObjectComponentType, tNewEntity1);

                ptNewObject->tMesh = tTreeMesh1;
                ptNewObject->tTransformId = ulId1;
                ptNewObject->uFirstSubmesh = 0;
                ptNewObject->uSubmeshCount = 1;
                ptNewObject->tTransform = tNewEntity1;

                pl__renderer_add_drawable_objects_to_scene(ptScene, 1, &tNewEntity1);
            }
        }
        gptTerrain->unload_sampling_data(ptTerrainAsset);

#endif
    }


    pl_renderer_editor_rebuild_scene_bvh(ptScene);
}

void
pl_renderer_destroy_scene(plScene* ptScene)
{
    // The caller must destroy every view first. The view array below is only bookkeeping.
    // Retire scene GPU resources and free renderer caches; ECS and asset storage remain external.

    if(ptScene == NULL)
        return;

    pl__ocean_cleanup(ptScene);
    gptFreeList->cleanup(&ptScene->tTransformFreelist);
    if(ptScene->ptTerrain)
    {
        pl__renderer_terrain_destroy(ptScene->ptTerrain);
    }

    if(gptGfx->is_texture_valid(gptData->ptDevice, ptScene->atSunTransmissionLut[0]))
    {
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->tSkyProbeLut);
        for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
        {
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->atSunTransmissionLut[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->atSunMultiscatterLut[i]);
        }
    }

    for(uint32_t j = 0; j < pl_sb_size(ptScene->sbtDrawableResources); j++)
    {
        if(ptScene->sbtDrawableResources[j].sbtEntities)
        {
            pl_sb_free(ptScene->sbtDrawableResources[j].sbtEntities);
        }
    }

    pl__cloud_release_shadows(ptScene);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->tBrdfLutTexture);
    for(uint32_t j = 0; j < pl_sb_size(ptScene->sbtProbeDataPacks); j++)
    {
        plEnvironmentProbeDataPack* ptProbePack = &ptScene->sbtProbeDataPacks[j];
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->tAlbedoTexture);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->tNormalTexture);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->tAOMetalRoughnessTexture);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->tDepthTexture);


        for(uint32_t i = 0; i < 6; i++)
        {
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->atAlbedoTextureViews[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->atNormalTextureViews[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->atAOMetalRoughnessTextureViews[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbePack->atDepthTextureViews[i]);
            gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbePack->atLightingBindGroup[i]);
        }
    }
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtProbeCaptures); i++)
    {
        plEnvironmentProbeData* ptCapture = &ptScene->sbtProbeCaptures[i];
        if(ptCapture->bBorrowedTextures) // per-frame entries share the owner's raw textures
        {
            ptCapture->tRawOutputTexture = (plTextureHandle){0};
            ptCapture->tRawDistanceTexture = (plTextureHandle){0};
            memset(ptCapture->atRawOutputTextureViews, 0, sizeof(ptCapture->atRawOutputTextureViews));
            ptCapture->tRawOutputMipView = (plTextureHandle){0};
        }
        pl__renderer_probe_destroy_capture(ptCapture);
    }
    pl_sb_free(ptScene->sbtProbeCaptures);

    for(uint32_t j = 0; j < pl_sb_size(ptScene->sbtProbeData); j++)
    {
        plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[j];
        gptStarter->return_staging_buffer(&ptProbe->tDShadowCameraBuffers);
        gptStarter->return_staging_buffer(&ptProbe->tDLightShadowDataBuffer);
        gptStarter->return_staging_buffer(&ptProbe->tSunCameraBuffers);

        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tVisibilityTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tVisibilityTexture);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawDistanceTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawDistanceTexture);
        if(ptProbe->bDiffuse && gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tDiffuseSHTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tDiffuseSHTexture);
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tGGXEnvTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tGGXEnvTexture);

        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tSheenEnvTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tSheenEnvTexture);
        
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawOutputTexture))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawOutputTexture);

        pl_sb_free(ptProbe->sbtDLightShadowData);
        pl_sb_free(ptProbe->sbtSamples); // index 0 owns the sky's (tDefaultProbeData) samples

        for(uint32_t i = 0; i < 6; i++)
        {
            if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->atRawOutputTextureViews[i]))
                gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->atRawOutputTextureViews[i]);
            
        }
        if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawOutputMipView))
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawOutputMipView);

        gptStarter->return_staging_buffer(&ptProbe->tViewBuffer);

        if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tViewBG))
            gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tViewBG);
        if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tGBufferBG))
            gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tGBufferBG);

    }

    for(uint32_t i = 0; i < PL_RENDER_BUCKET_COUNT; i++)
    {
        pl_sb_free(ptScene->asbuRenderBuckets[i]);
    }
    pl_sb_free(ptScene->sbuVisibleDrawables);

    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptStarter->return_staging_buffer(&ptScene->atSceneBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atPointLightBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atSpotLightBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atDynamicSkinBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atTransformBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atProbeSelectionBuffers[i]);
        gptStarter->return_staging_buffer(&ptScene->atPointLightShadowDataBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atSpotLightShadowDataBuffer[i]);
        gptStarter->return_staging_buffer(&ptScene->atShadowCameraBuffers[i]);
        gptStarter->return_staging_buffer(&ptScene->atDirectionLightBuffer[i]);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptScene->atSceneBindGroups[i]);
    }
    gptStarter->return_staging_buffer(&ptScene->tInstanceBuffer);
    gptStarter->return_staging_buffer(&ptScene->tGPUProbeDataBuffers);

    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tMaterialDataBuffer);
    
    for(uint32_t i = 0; i < 6; i++)
    {
        gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->atFilterWorkingBuffers[i]);
    }

    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tVertexBuffer);
    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tIndexBuffer);
    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptScene->tStorageBuffer);

    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->tShadowTexture);
    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->tSunShadowTexture);

    if(ptScene->tSkyboxTexture.uIndex != 0)
    {
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptScene->tSkyboxTexture);
        gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptScene->tSkyboxBindGroup);
    }

    gptResource->clear();

    gptBvh->cleanup(&ptScene->tBvh);
    pl_sb_free(ptScene->sbtDirtyMaterials);
    pl_sb_free(ptScene->sbtDecals);
    pl_sb_free(ptScene->sbtVisibleDrawables0);
    pl_sb_free(ptScene->sbtVisibleDrawables1);
    pl_sb_free(ptScene->sbtProbeDataPacks);
    pl_sb_free(ptScene->sbtBvhAABBs);
    pl_sb_free(ptScene->sbtSunCasterBoundsLS);
    pl_sb_free(ptScene->sbptNodeStack);
    pl_sb_free(ptScene->sbtGPUProbeData);
    pl_sb_free(ptScene->sbuProbeCandidates);
    pl_sb_free(ptScene->sbuProbeSelectionCache);
    pl_sb_free(ptScene->sbtProbeSelectionCenters);
    pl_sb_free(ptScene->sbtProbeData);
    pl_sb_free(ptScene->sbtShadowRects);
    pl_sb_free(ptScene->sbtShadowRectData);
    pl_sb_free(ptScene->sbtShadowViewRects);
    pl_sb_free(ptScene->sbuActiveDrawables);
    pl_sb_free(ptScene->sbtPointLights);
    pl_sb_free(ptScene->sbtSpotLights);
    pl_sb_free(ptScene->sbtDirectionLights);
    pl_sb_free(ptScene->sbtPointLightShadowData);
    pl_sb_free(ptScene->sbtSpotLightShadowData);
    pl_sb_free(ptScene->sbtPointLightData);
    pl_sb_free(ptScene->sbtSpotLightData);
    pl_sb_free(ptScene->sbtDirectionLightData);
    pl_sb_free(ptScene->sbtVertexPosBuffer);
    pl_sb_free(ptScene->sbtVertexDataBuffer);
    pl_sb_free(ptScene->sbuIndexBuffer);
    pl_sb_free(ptScene->sbptMaterialNodes);
    pl_sb_free(ptScene->sbuFreeSkinSlots);
    pl_sb_free(ptScene->sbuFreeProbeDataSlots);
    pl_sb_free(ptScene->sbuFreeDrawableSlots);
    pl_sb_free(ptScene->sbtDrawables);
    pl_sb_free(ptScene->sbtDrawableResources);
    pl_sb_free(ptScene->sbtSkinData);
    pl_sb_free(ptScene->sbtSkinVertexDataBuffer);
    pl_hm_free(&ptScene->tDrawableHashmap);
    pl_hm_free(&ptScene->tMaterialHashmap);
    pl_hm_free(&ptScene->tTextureIndexHashmap);
    pl_hm_free(&ptScene->tCubeTextureIndexHashmap);
    pl_hm_free(&ptScene->tInstanceHashmap);

    gptShaderLibrary->cleanup_library(ptScene->ptShaderLibrary);
    gptFreeList->cleanup(&ptScene->tMaterialFreeList);
    gptFreeList->cleanup(&ptScene->tIndexBufferFreeList);
    gptFreeList->cleanup(&ptScene->tVertexBufferFreeList);
    gptFreeList->cleanup(&ptScene->tStorageBufferFreeList);
    gptFreeList->cleanup(&ptScene->tSkinBufferFreeList);
    gptFreeList->cleanup(&ptScene->tShadowCameraFreeList);
    gptFreeList->cleanup(&ptScene->tInstanceFreelist);

    pl_sb_free(ptScene->sbptViews);

    for(uint32_t i = 0; i < pl_sb_size(gptData->sbptScenes); i++)
    {
        if(gptData->sbptScenes[i] == ptScene)
        {
            pl_sb_del(gptData->sbptScenes, i);
            break;
        }
    }

    PL_FREE(ptScene);
    ptScene = NULL;
}

plView*
pl_renderer_create_view(plScene* ptScene, const plViewDesc* ptDesc)
{

    plView* ptView = PL_ALLOC(sizeof(plView));
    memset(ptView, 0, sizeof(plView));

    ptView->uIndex = pl_sb_size(ptScene->sbptViews);
    pl_sb_push(ptScene->sbptViews, ptView);
    ptView->bFrustumCulling = true;

    // default editor options
    ptView->tOutline.uWidth = 4;
    ptView->bShowSelectedBoundingBox = true;
    ptView->fGridCellSize = 0.025f;
    ptView->fGridMinPixelsBetweenCells = 2.0f;
    ptView->tGridColorThin = (plVec4){0.5f, 0.5f, 0.5f, 1.0f};
    ptView->tGridColorThick = (plVec4){0.75f, 0.75f, 0.75f, 1.0f};

    ptView->ptParentScene = ptScene;
    ptView->tTargetSize.x = (float)ptDesc->uWidth;
    ptView->tTargetSize.y = (float)ptDesc->uHeight;
    ptView->tViewData.tViewportSize.xy = (plVec2){(float)ptDesc->uWidth, (float)ptDesc->uHeight};

    // picking defaults
    ptView->tPicking.tHoveredEntity.uData = 0;
    ptView->tPicking.bRequestPending = false;

    pl__renderer_view_create_textures(ptView);
    pl__renderer_view_create_buffers(ptView);
    pl__renderer_view_create_bindgroups(ptView);
    pl__renderer_view_update_bindgroups(ptView);

    // register debug 3D drawlist
    ptView->pt3DDrawList = gptDraw->request_3d_drawlist(PL_DRAW_LIST_3D_FLAG_NONE);
    ptView->pt3DGizmoDrawList = gptDraw->request_3d_drawlist(PL_DRAW_LIST_3D_FLAG_NONE);
    ptView->pt3DSelectionDrawList = gptDraw->request_3d_drawlist(PL_DRAW_LIST_3D_FLAG_NONE);
    
    return ptView;
}

void
pl_renderer_resize_view(plView* ptView, plVec2 tDimensions)
{
    // Active dimensions change immediately, but main targets grow only past capacity.
    // Bloom is rebuilt lazily after any resize; use the returned max UV when displaying the view.

    plTexture* ptTexture = gptGfx->get_texture(gptData->ptDevice, ptView->tFinalTexture);

    // update offscreen size to match viewport
    ptView->tTargetSize = tDimensions;
    ptView->tViewData.tViewportSize.xy = ptView->tTargetSize;

    for(uint32_t i = 0; i < pl_sb_size(ptView->tBloom.sbtDownChain); i++)
    {
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtDownChain[i]);
        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtUpChain[i]);
    }
    pl_sb_reset(ptView->tBloom.sbtDownChain);
    pl_sb_reset(ptView->tBloom.sbtUpChain);
    ptView->tBloom.uChainLength = 0;
    

    if(tDimensions.x > ptTexture->tDesc.tDimensions.x || tDimensions.y > ptTexture->tDesc.tDimensions.y)
    {
        pl__renderer_view_create_textures(ptView);
        ptView->tFinalTextureBG = gptDraw->create_bind_group_for_texture(ptView->tFinalTexture);
        pl__renderer_view_update_bindgroups(ptView);
    }
}

void
pl_renderer_cleanup(void)
{
    // All views and scenes must already be destroyed. Wait for GPU work to finish
    // before releasing shared descriptor pools and GPU allocators; flush_device is an idle wait.

    pl_temp_allocator_free(&gptData->tTempAllocator);
    gptGfx->cleanup_draw_stream(&gptData->tDrawStream);

    pl_sb_free(gptData->sbptScenes);
    gptStage->cleanup();
    gptGfx->flush_device(gptData->ptDevice);

    gptGfx->cleanup_bind_group_pool(gptData->ptBindGroupPool);
    gptGpuAllocators->cleanup(gptData->ptDevice);
    for(uint32_t i = 0; i < gptGfx->get_frames_in_flight(); i++)
    {
        gptGfx->cleanup_bind_group_pool(gptData->aptTempGroupPools[i]);
    }

    PL_FREE(gptData);
}

//-----------------------------------------------------------------------------
// [SECTION] editor helpers
//-----------------------------------------------------------------------------

void
pl_renderer_editor_reload_scene_shaders(plScene* ptScene)
{
    if(ptScene == NULL)
        return;

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "recreate shaders");

    gptScreenLog->add_message_ex(0, 15.0, PL_COLOR_32_CYAN, 1.0f, "%s", "reloaded shaders");

    gptShaderLibrary->unregister_shaders(ptScene->ptShaderLibrary);
    gptShaderLibrary->unregister_compute_shaders(ptScene->ptShaderLibrary);

    pl__renderer_scene_create_shaders(ptScene);
    pl__renderer_scene_create_compute_shaders(ptScene);

    pl__renderer_load_shaders(ptScene);

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

void
pl_renderer_editor_update_hovered_entity(plView* ptView, plVec2 tOffset, plVec2 tWindowScale)
{
    ptView->tPicking.bRequestPending = true;
    ptView->tPicking.tOffset = tOffset;
    ptView->tPicking.tWindowScale = tWindowScale;
}

bool
pl_renderer_editor_get_hovered_entity(plView* ptView, plEntity* ptEntityOut)
{
    if(ptEntityOut)
        *ptEntityOut = ptView->tPicking.tHoveredEntity;
    bool bNewValue = ptView->tPicking.abResultReady[gptGfx->get_current_frame_index()];
    ptView->tPicking.abResultReady[gptGfx->get_current_frame_index()] = false;
    return bNewValue;
}

//-----------------------------------------------------------------------------
// [SECTION] scene membership removal
//-----------------------------------------------------------------------------

bool
pl_renderer_remove_component_from_scene(plScene* ptScene, plEntity tEntity, plEcsTypeKey tType)
{
    if(tType == gptData->tDecalComponentType)
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtDecals); i++)
        {
            if(ptScene->sbtDecals[i].uData == tEntity.uData)
            {
                pl_sb_del(ptScene->sbtDecals, i);
                return true;
            }
        }
        return false;
    }
    bool bFound = false;

    // Drawables are keyed by (base entity, submesh); the PL_DRAWABLE_OBJECT_KEY
    // entry holds the object's first submesh. Instances share their base
    // entity's drawables & map to it through tInstanceHashmap. Removing a base
    // orphans its instances, which are re-added (one becomes the new base).
    if(tType == gptData->tObjectComponentType)
    {
        plEntity* sbtOrphanedEntities = NULL;
        plEntity tBaseEntity = tEntity;
        bool bChildInstance = false;
        if(pl_hm_has_key(&ptScene->tInstanceHashmap, tEntity.uData))
        {
            bChildInstance = true;
            tBaseEntity.uData = pl_hm_lookup(&ptScene->tInstanceHashmap, tEntity.uData);
            pl_hm_remove(&ptScene->tInstanceHashmap, tEntity.uData);
        }

        const plDrawableKey tKey = {
            .uEntity  = tBaseEntity.uData,
            .uSubmesh = PL_DRAWABLE_OBJECT_KEY
        };

        uint64_t uFirstDrawHash = pl_hm_hash(&tKey, sizeof(plDrawableKey), 0);
        if(pl_hm_has_key(&ptScene->tDrawableHashmap, uFirstDrawHash))
        {
            bFound = true;
            uint32_t uFirstSubmeshIndex = (uint32_t)pl_hm_lookup(&ptScene->tDrawableHashmap, uFirstDrawHash);

            const plDrawableKey tFirstKey = {
                .uEntity  = tBaseEntity.uData,
                .uSubmesh = uFirstSubmeshIndex
            };

            uint64_t uMainDrawHash = pl_hm_hash(&tFirstKey, sizeof(plDrawableKey), 0);
            uint64_t uMainDrawableIndex = pl_hm_lookup(&ptScene->tDrawableHashmap, uMainDrawHash);
            plDrawableResources* ptMainDrawableResources = &ptScene->sbtDrawableResources[uMainDrawableIndex];

            if(!bChildInstance && pl_sb_size(ptMainDrawableResources->sbtEntities) > 0) // need to rebase
            {
                pl_sb_resize(sbtOrphanedEntities, pl_sb_size(ptMainDrawableResources->sbtEntities));
                memcpy(sbtOrphanedEntities, ptMainDrawableResources->sbtEntities, sizeof(plEntity) * pl_sb_size(ptMainDrawableResources->sbtEntities));
            }

            uint32_t uSubmeshCount = ptMainDrawableResources->uSubmeshCount;
            uint32_t uFirstSubmesh = ptMainDrawableResources->uSubmeshIndex;

            for(uint32_t uSubmeshIndex = 0; uSubmeshIndex < uSubmeshCount; uSubmeshIndex++)
            {
                const plDrawableKey tSubmeshKey = {
                    .uEntity  = tBaseEntity.uData,
                    .uSubmesh = uFirstSubmesh + uSubmeshIndex
                };
                uint64_t uDrawHash = pl_hm_hash(&tSubmeshKey, sizeof(plDrawableKey), 0);

                if(pl_hm_has_key(&ptScene->tDrawableHashmap, uDrawHash))
                {

                    uint64_t uDrawableIndex = pl_hm_lookup(&ptScene->tDrawableHashmap, uDrawHash);
                    plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
                    plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];

                    if(bChildInstance)
                    {
                        for(uint32_t i = 0; i < pl_sb_size(ptDrawableResources->sbtEntities); i++)
                        {
                            if(ptDrawableResources->sbtEntities[i].uData == tEntity.uData)
                            {
                                pl_sb_del_swap(ptDrawableResources->sbtEntities, i);
                                ptDrawable->uInstanceCount--;

                                // Reclaim unused slots and refresh offsets if the smaller blocks move.
                                gptFreeList->return_node(&ptScene->tTransformFreelist, ptDrawableResources->ptTransformNode);
                                gptFreeList->return_node(&ptScene->tInstanceFreelist, ptDrawableResources->ptInstanceNode);
                                ptDrawableResources->ptTransformNode = pl__renderer_allocate_node(ptScene, &ptScene->tTransformFreelist, ptDrawable->uInstanceCount);
                                ptDrawableResources->ptInstanceNode = pl__renderer_allocate_node(ptScene, &ptScene->tInstanceFreelist, ptDrawable->uInstanceCount * 6);
                                ptDrawable->uTransformIndex = (uint32_t)ptDrawableResources->ptTransformNode->uOffset;
                                ptDrawable->uInstanceIndex = (uint32_t)ptDrawableResources->ptInstanceNode->uOffset;
                                break;
                            }
                        }

                        ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;
                    }
                    else
                    {

                        if(ptDrawableResources->uSkinIndex != UINT32_MAX)
                        {
                            gptFreeList->return_node(&ptScene->tSkinBufferFreeList, ptScene->sbtSkinData[ptDrawableResources->uSkinIndex].ptFreeListNode);
                            ptScene->sbtSkinData[ptDrawableResources->uSkinIndex].ptFreeListNode = NULL;
                        }

                        gptFreeList->return_node(&ptScene->tTransformFreelist, ptDrawableResources->ptTransformNode);
                        gptFreeList->return_node(&ptScene->tInstanceFreelist, ptDrawableResources->ptInstanceNode);
                        pl__renderer_return_skin_slot(ptScene, ptDrawableResources->uSkinIndex);
                        pl__renderer_return_drawable_slot(ptScene, (uint32_t)uDrawableIndex);
                        pl_hm_remove(&ptScene->tDrawableHashmap, uDrawHash);

                        if(ptDrawableResources->ptIndexBufferNode)  gptFreeList->return_node(&ptScene->tIndexBufferFreeList, ptDrawableResources->ptIndexBufferNode);
                        if(ptDrawableResources->ptVertexBufferNode) gptFreeList->return_node(&ptScene->tVertexBufferFreeList, ptDrawableResources->ptVertexBufferNode);
                        if(ptDrawableResources->ptDataBufferNode)   gptFreeList->return_node(&ptScene->tStorageBufferFreeList, ptDrawableResources->ptDataBufferNode);
                        if(ptDrawableResources->ptSkinBufferNode)   gptFreeList->return_node(&ptScene->tStorageBufferFreeList, ptDrawableResources->ptSkinBufferNode);

                        ptDrawableResources->ptInstanceNode = NULL;  
                        ptDrawableResources->ptTransformNode = NULL;  
                        ptDrawableResources->ptIndexBufferNode = NULL;  
                        ptDrawableResources->ptVertexBufferNode = NULL; 
                        ptDrawableResources->ptDataBufferNode = NULL;   
                        ptDrawableResources->ptSkinBufferNode = NULL;   
                        ptDrawableResources->uSkinIndex = UINT32_MAX;
                        ptDrawableResources->uSubmeshIndex = 0;
                        ptDrawableResources->uSubmeshCount = 0;
                        ptDrawableResources->tEntity.uData = 0;
                        if(ptDrawableResources->sbtEntities)
                        {
                            pl_sb_free(ptDrawableResources->sbtEntities);
                            ptDrawableResources->sbtEntities = NULL;
                        }
                    }
                }
            }
            if(!bChildInstance)
            {
                pl_hm_remove(&ptScene->tDrawableHashmap, uFirstDrawHash);
            }
        }

        if(sbtOrphanedEntities)
        {
            for(uint32_t i = 0; i < pl_sb_size(sbtOrphanedEntities); i++)
            {
                pl_hm_remove(&ptScene->tInstanceHashmap, sbtOrphanedEntities[i].uData);
            }
            pl__renderer_add_drawable_objects_to_scene(ptScene, pl_sb_size(sbtOrphanedEntities), sbtOrphanedEntities);
            pl_sb_free(sbtOrphanedEntities);
        }
    }
    else if(tType == gptData->tLightComponentType)
    {
        const uint32_t uPointLightCount = pl_sb_size(ptScene->sbtPointLights);
        for(uint32_t i = 0; i < uPointLightCount; i++)
        {
            if(ptScene->sbtPointLights[i].tEntity.uData == tEntity.uData)
            {
                if(ptScene->sbtPointLights[i].ptShadowBufferOffset)
                    gptFreeList->return_node(&ptScene->tShadowCameraFreeList, ptScene->sbtPointLights[i].ptShadowBufferOffset);
                pl_sb_del_swap(ptScene->sbtPointLights, i);
                bFound = true;
                break;
            }
        }

        const uint32_t uSpotLightCount = pl_sb_size(ptScene->sbtSpotLights);
        for(uint32_t i = 0; i < uSpotLightCount; i++)
        {
            if(ptScene->sbtSpotLights[i].tEntity.uData == tEntity.uData)
            {
                if(ptScene->sbtSpotLights[i].ptShadowBufferOffset)
                    gptFreeList->return_node(&ptScene->tShadowCameraFreeList, ptScene->sbtSpotLights[i].ptShadowBufferOffset);
                pl_sb_del_swap(ptScene->sbtSpotLights, i);
                bFound = true;
                break;
            }
        }

        const uint32_t uDirLightCount = pl_sb_size(ptScene->sbtDirectionLights);
        for(uint32_t i = 0; i < uDirLightCount; i++)
        {
            if(ptScene->sbtDirectionLights[i].tEntity.uData == tEntity.uData)
            {
                if(ptScene->sbtDirectionLights[i].ptShadowBufferOffset)
                    gptFreeList->return_node(&ptScene->tShadowCameraFreeList, ptScene->sbtDirectionLights[i].ptShadowBufferOffset);
                pl_sb_del_swap(ptScene->sbtDirectionLights, i);
                bFound = true;
                break;
            }
        }
    }
    else if(tType == gptData->tReflectionProbeComponentType || tType == gptData->tDiffuseProbeVolumeComponentType)
    {
        // Release matching entries and compact the array in a single pass.
        const uint32_t uProbeCount = pl_sb_size(ptScene->sbtProbeData);
        uint32_t uKept = 0;
        for(uint32_t i = 0; i < uProbeCount; i++)
        {
            plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[i];
            if(ptProbe->tEntity.uData != tEntity.uData || ptProbe->tComponentType != tType)
            {
                if(uKept != i)
                    ptScene->sbtProbeData[uKept] = *ptProbe;
                uKept++;
                continue;
            }
            {
                pl_sb_free(ptProbe->sbtDLightShadowData);
                pl_sb_free(ptProbe->sbtSamples);

                // free the bindless cube slots so new probes can reuse them
                if(ptProbe->bDiffuse)
                    pl__renderer_return_bindless_texture_index(ptScene, ptProbe->tDiffuseSHTexture);
                if(ptProbe->bReflection)
                    pl__renderer_return_bindless_cube_texture_index(ptScene, ptProbe->tGGXEnvTexture);
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tSheenEnvTexture))
                    pl__renderer_return_bindless_cube_texture_index(ptScene, ptProbe->tSheenEnvTexture);

                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawOutputTexture))
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawOutputTexture);
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tVisibilityTexture))
                {
                    pl__renderer_return_bindless_texture_index(ptScene, ptProbe->tVisibilityTexture);
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tVisibilityTexture);
                }
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tRawDistanceTexture))
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tRawDistanceTexture);
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tDiffuseSHTexture))
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tDiffuseSHTexture);
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tGGXEnvTexture))
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tGGXEnvTexture);
                if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->tSheenEnvTexture))
                    gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->tSheenEnvTexture);

                for(uint32_t j = 0; j < 6; j++)
                {
                    if(gptGfx->is_texture_valid(gptData->ptDevice, ptProbe->atRawOutputTextureViews[j]))
                        gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptProbe->atRawOutputTextureViews[j]);
                }

                if(gptGfx->is_buffer_valid(gptData->ptDevice, ptProbe->tViewBuffer))
                    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptProbe->tViewBuffer);
                if(gptGfx->is_buffer_valid(gptData->ptDevice, ptProbe->tSunCameraBuffers))
                    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptProbe->tSunCameraBuffers);
                if(gptGfx->is_buffer_valid(gptData->ptDevice, ptProbe->tDShadowCameraBuffers))
                    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptProbe->tDShadowCameraBuffers);
                if(gptGfx->is_buffer_valid(gptData->ptDevice, ptProbe->tDLightShadowDataBuffer))
                    gptGfx->queue_buffer_for_deletion(gptData->ptDevice, ptProbe->tDLightShadowDataBuffer);

                if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tViewBG))
                    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tViewBG);
                if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tGBufferBG))
                    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tGBufferBG);
                if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tDShadowBG))
                    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tDShadowBG);
                if(gptGfx->is_bind_group_valid(gptData->ptDevice, ptProbe->tSunCameraBG))
                    gptGfx->queue_bind_group_for_deletion(gptData->ptDevice, ptProbe->tSunCameraBG);

                bFound = true;
            }
        }
        if(uKept < uProbeCount)
            pl_sb_pop_n(ptScene->sbtProbeData, uProbeCount - uKept);
    }

    return bFound;
}

//-----------------------------------------------------------------------------
// [SECTION] scene preparation
//-----------------------------------------------------------------------------

void
pl_renderer_prepare_scene(plScene* ptScene, const plCamera** atCameras, uint32_t uCameraCount)
{
    // Once per scene after begin_frame: synchronize scene data, submit deformation,
    // scene shadows and atmosphere work, then advance probes before any view shadows.
    // bShadowAtlasReady stays false on preparation failure so views retain their previous image.

    ptScene->bShadowAtlasReady = false;
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    ptScene->tInternalFlags = PL_SCENE_INTERNAL_FLAG_ACTIVE | (ptScene->tInternalFlags & (PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY | PL_SCENE_INTERNAL_FLAG_OBJECT_COUNT_DIRTY));
    pl__renderer_update_object_groups(ptScene);
    pl__renderer_prepare_decals(ptScene);

    uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);
    for(uint32_t i = 0; i < uDrawableCount; i++)
    {
        uint32_t uDrawableIndex = ptScene->sbuActiveDrawables[i];
        plDrawable* ptDrawable = &ptScene->sbtDrawables[uDrawableIndex];
        plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
        plEntity tEntity = ptDrawableResources->tEntity;

        plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, tEntity);
        plMesh* ptMainMesh = gptAsset->get_data(ptObject->tMesh);
        plSubmesh* ptMesh = &ptMainMesh->atSubmeshes[ptDrawableResources->uSubmeshIndex];

        plAssetHandle tMaterial = ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[ptDrawableResources->uSubmeshIndex - ptObject->uFirstSubmesh] : ptMesh->tMaterial;
        plMaterial* ptMaterial = gptAsset->get_data(tMaterial);

        const bool bProbe = gptEcs->has_component(ptScene->ptComponentLibrary, gptData->tReflectionProbeComponentType, tEntity) || gptEcs->has_component(ptScene->ptComponentLibrary, gptData->tDiffuseProbeVolumeComponentType, tEntity);
        ptDrawable->tFlags &= ~PL_DRAWABLE_FLAG_PROBE;
        if(bProbe)
        {
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_PROBE;
            if(ptScene->bShowProbes)
                ptObject->tFlags |= PL_OBJECT_FLAGS_RENDERABLE;
            else
                ptObject->tFlags &= ~PL_OBJECT_FLAGS_RENDERABLE;
        }

        if(!bProbe && (ptObject->tFlags & PL_OBJECT_FLAGS_CAST_SHADOW))
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_CASTS_SHADOW;
        else
            ptDrawable->tFlags &= ~PL_DRAWABLE_FLAG_CASTS_SHADOW;

        ptDrawable->tFlags &= ~(PL_DRAWABLE_FLAG_HAS_ALPHA | PL_DRAWABLE_FLAG_PATH_FOLIAGE | PL_DRAWABLE_FLAG_PATH_TRANSMISSION | PL_DRAWABLE_FLAG_PATH_FORWARD | PL_DRAWABLE_FLAG_PATH_DEFERRED);

        bool bForward = ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER;
        bool bFoliage = ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_PBR_METALLIC_ROUGHNESS_FOLIAGE;

        // use forward renderer if material is transparent
        if(ptMaterial->eAlphaMode == PL_MATERIAL_ALPHA_MODE_BLEND)
            bForward = true;

        if(ptMaterial->eAlphaMode != PL_MATERIAL_ALPHA_MODE_OPAQUE)
        {
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_HAS_ALPHA;
        }

        // use forward renderer if material is advanced (can't fit required properties in gbuffer)
        if(
            ptMaterial->eFlags & PL_MATERIAL_FLAG_EMISSIVE ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_CLEARCOAT ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_SHEEN ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_IRIDESCENCE ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_ANISOTROPY ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_TRANSMISSION ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_VOLUME ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_DIFFUSE_TRANSMISSION ||
            ptMaterial->eFlags & PL_MATERIAL_FLAG_DISPERSION ||
            gptAsset->is_valid(ptMaterial->atTextures[PL_MATERIAL_TEXTURE_SLOT_EMISSIVE].tTexture)
        )
            bForward = true;

        // check if transmission textures are required
        if(bFoliage)
        {
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_PATH_FOLIAGE;
        }
        else if(ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER || ptMaterial->eFlags & PL_MATERIAL_FLAG_TRANSMISSION || ptMaterial->eFlags & PL_MATERIAL_FLAG_VOLUME || ptMaterial->eFlags & PL_MATERIAL_FLAG_DIFFUSE_TRANSMISSION)
        {
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_PATH_TRANSMISSION;
            ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED;
        }
        else if(bForward)
        {
            if(ptMaterial->eFlags & PL_MATERIAL_FLAG_SHEEN) // check if sheen is required (additional scene textures)
                ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED;
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_PATH_FORWARD;
        }
        else
            ptDrawable->tFlags |= PL_DRAWABLE_FLAG_PATH_DEFERRED;
    }

    if(ptScene->bDynamicBVH)
        pl_renderer_editor_rebuild_scene_bvh(ptScene);

    if(ptScene->ptTerrain)
        pl__renderer_terrain_prepare(ptScene->ptTerrain);

    // for convenience
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;
    plRenderEnvironment* ptEnvironment = gptAsset->get_data(ptScene->tEnvironment);
    plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);

    // update light CPU side light buffers
    //-----------------------------------------------------------------------------

    const uint32_t uPointLightCount = pl_sb_size(ptScene->sbtPointLights);
    pl_sb_reset(ptScene->sbtPointLightData);
    pl_sb_reset(ptScene->sbtPointLightShadowData);
    for(uint32_t i = 0; i < uPointLightCount; i++)
    {
        plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtPointLights[i].tEntity);

        const plGpuPointLight tLight = {
            .fIntensity       = ptLight->fIntensity,
            .fRange           = ptLight->fRange,
            .tPosition        = ptLight->tPosition,
            .tColor           = ptLight->tColor,
            .iShadowIndex     = (int)pl_sb_size(ptScene->sbtPointLightShadowData),
            .iContactShadow   = !(ptLight->tFlags & PL_LIGHT_FLAG_NO_CONTACT_SHADOWS),
            .iCastShadow      = ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW
        };
        pl_sb_push(ptScene->sbtPointLightData, tLight);

        if(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW)
        {
            pl_sb_add(ptScene->sbtPointLightShadowData);
        }
    }

    const uint32_t uSpotLightCount = pl_sb_size(ptScene->sbtSpotLights);
    pl_sb_reset(ptScene->sbtSpotLightData);
    pl_sb_reset(ptScene->sbtSpotLightShadowData);
    for(uint32_t i = 0; i < uSpotLightCount; i++)
    {
        plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtSpotLights[i].tEntity);
        const plGpuSpotLight tLight = {
            .fIntensity    = ptLight->fIntensity,
            .fRange        = ptLight->fRange,
            .tPosition     = ptLight->tPosition,
            .tDirection    = ptLight->tDirection,
            .tColor        = ptLight->tColor,
            .iShadowIndex  = (int)pl_sb_size(ptScene->sbtSpotLightShadowData),
            .iContactShadow = !(ptLight->tFlags & PL_LIGHT_FLAG_NO_CONTACT_SHADOWS),
            .iCastShadow   = ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW,
            .fInnerConeCos = cosf(ptLight->fInnerConeAngle),
            .fOuterConeCos = cosf(ptLight->fOuterConeAngle),
        };
        pl_sb_push(ptScene->sbtSpotLightData, tLight);

        if(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW)
        {
            pl_sb_add(ptScene->sbtSpotLightShadowData);
        }
    }

    uint32_t uDOffset = 0; // directional light buffer offset (synced across views & probes)
    const uint32_t uDirectionLightCount = pl_sb_size(ptScene->sbtDirectionLights);
    pl_sb_reset(ptScene->sbtDirectionLightData);

    for(uint32_t j = 0; j < pl_sb_size(ptScene->sbptViews); j++)
    {
        pl_sb_reset(ptScene->sbptViews[j]->tShadows.sbtDirectionalData);
    }

    for(uint32_t j = 0; j < pl_sb_size(ptScene->sbtProbeData); j++)
    {
        pl_sb_reset(ptScene->sbtProbeData[j].sbtDLightShadowData);
    }

    for(uint32_t i = 0; i < uDirectionLightCount; i++)
    {
        plLightComponent* ptLight = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tLightComponentType, ptScene->sbtDirectionLights[i].tEntity);

        if(ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW)
        {
            const plGpuDirectionLight tLight = {
                .fIntensity       = ptLight->fIntensity,
                .tDirection       = ptLight->tDirection,
                .tColor           = ptLight->tColor,
                .iShadowIndex     = (int)uDOffset++,
                .iContactShadow   = !(ptLight->tFlags & PL_LIGHT_FLAG_NO_CONTACT_SHADOWS),
                .iCastShadow      = 1,
            };
            pl_sb_push(ptScene->sbtDirectionLightData, tLight);

            for(uint32_t j = 0; j < pl_sb_size(ptScene->sbptViews); j++)
            {
                pl_sb_add(ptScene->sbptViews[j]->tShadows.sbtDirectionalData);
            }

            for(uint32_t j = 0; j < pl_sb_size(ptScene->sbtProbeData); j++)
            {
                pl_sb_add_n(ptScene->sbtProbeData[j].sbtDLightShadowData, 6);
            }
        }
        else
        {
            const plGpuDirectionLight tLight = {
                .fIntensity       = ptLight->fIntensity,
                .tDirection       = ptLight->tDirection,
                .tColor           = ptLight->tColor,
                .iShadowIndex     = 0,
                .iContactShadow   = !(ptLight->tFlags & PL_LIGHT_FLAG_NO_CONTACT_SHADOWS),
                .iCastShadow      = ptLight->tFlags & PL_LIGHT_FLAG_CAST_SHADOW
            };
            pl_sb_push(ptScene->sbtDirectionLightData, tLight);
        }
    }

    // update light GPU side light buffers
    //-----------------------------------------------------------------------------

    if(!pl__renderer_reserve_lighting_buffers(ptScene))
    {
        PL_RENDERER_STAT("renderer / resource growths", ptScene->uResourceGrowthCount);
        PL_LOG_ERROR(gptLog, gptData->uLogChannel, "Unable to grow renderer lighting buffers");
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
        return;
    }

    plBuffer* ptPointLightingBuffer = gptGfx->get_buffer(ptDevice, ptScene->atPointLightBuffer[uFrameIdx]);
    plBuffer* ptSpotLightingBuffer = gptGfx->get_buffer(ptDevice, ptScene->atSpotLightBuffer[uFrameIdx]);
    plBuffer* ptDirectionLightingBuffer = gptGfx->get_buffer(ptDevice, ptScene->atDirectionLightBuffer[uFrameIdx]);
    memcpy(ptPointLightingBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtPointLightData, sizeof(plGpuPointLight) * pl_sb_size(ptScene->sbtPointLightData));
    memcpy(ptSpotLightingBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtSpotLightData, sizeof(plGpuSpotLight) * pl_sb_size(ptScene->sbtSpotLightData));
    memcpy(ptDirectionLightingBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtDirectionLightData, sizeof(plGpuDirectionLight) * pl_sb_size(ptScene->sbtDirectionLightData));

    // check transmission backing textures
    //-----------------------------------------------------------------------------

    // if transmission is required, ensure we have the backing textures needed
    // for the calculations
    if(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED)
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbptViews); i++)
        {
            plView* ptView = ptScene->sbptViews[i];

            if(!gptGfx->is_texture_valid(ptDevice, ptView->tTransmissionTexture))
            {
                PL_LOG_INFO(gptLog, gptData->uLogChannel, "creating required transmission texture");
                const plTextureDesc tRawOutput2TextureDesc = {
                    // resize_view grows textures only after their spare capacity is exhausted.
                    // The snapshot must cover the same capacity as its copy source.
                    .tDimensions   = gptGfx->get_texture(ptDevice, ptView->tRawOutputTexture)->tDesc.tDimensions,
                    .eFormat       = PL_FORMAT_R16G16B16A16_FLOAT,
                    .uLayers       = 1,
                    .uMips         = 0,
                    .eType         = PL_TEXTURE_TYPE_2D,
                    .eUsage        = PL_TEXTURE_USAGE_SAMPLED | PL_TEXTURE_USAGE_COLOR_ATTACHMENT | PL_TEXTURE_USAGE_INPUT_ATTACHMENT | PL_TEXTURE_USAGE_STORAGE,
                    .pcDebugName   = "offscreen transmission"
                };
                gptStarter->create_texture(&tRawOutput2TextureDesc, NULL, 0, &ptView->tTransmissionTexture);
                ptView->tViewData.iTransmissionFrameBufferIndex = pl__renderer_get_bindless_texture_index(ptScene, ptView->tTransmissionTexture);
                plTextureDesc tDepthCopyDesc = gptGfx->get_texture(ptDevice, ptView->tDepthTexture)->tDesc;
                tDepthCopyDesc.pcDebugName = "transmission depth snapshot";
                gptStarter->create_texture(&tDepthCopyDesc, NULL, 0, &ptView->tTransmissionDepthTexture);
                ptView->tViewData.iTransmissionDepthIndex = pl__renderer_get_bindless_texture_index(ptScene, ptView->tTransmissionDepthTexture);
            }
        }
    }
    else // transmission not required, free resources no longer needed
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbptViews); i++)
        {
            plView* ptView = ptScene->sbptViews[i];

            if(gptGfx->is_texture_valid(ptDevice, ptView->tTransmissionTexture))
            {
                PL_LOG_INFO(gptLog, gptData->uLogChannel, "freeing unneeded transmission texture");
                pl__renderer_return_bindless_texture_index(ptScene, ptView->tTransmissionTexture);
                pl__renderer_return_bindless_texture_index(ptScene, ptView->tTransmissionDepthTexture);
                gptGfx->queue_texture_for_deletion(ptDevice, ptView->tTransmissionTexture);
                gptGfx->queue_texture_for_deletion(ptDevice, ptView->tTransmissionDepthTexture);
                ptView->tTransmissionTexture = (plTextureHandle){0};
                ptView->tTransmissionDepthTexture = (plTextureHandle){0};
            }
        }
    }

    // transform & instance buffer updates
    //-----------------------------------------------------------------------------

    // update transform buffers since we are now using indices
    plBuffer* ptTransformBuffer = gptGfx->get_buffer(ptDevice, ptScene->atTransformBuffer[uFrameIdx]);

    const uint32_t uObjectCount = pl_sb_size(ptScene->sbuActiveDrawables);
    const plEcsTypeKey tTransformComponentType = gptTransform->get_ecs_type_key_transform();

    for(uint32_t i = 0; i < uObjectCount; i++)
    {

        plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbuActiveDrawables[i]];
        ptDrawable->bCulled = false;
        plDrawableResources* ptDrawableResources = &ptScene->sbtDrawableResources[ptScene->sbuActiveDrawables[i]];

        plObjectComponent* ptObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);

        // copy transform into proper location in CPU side buffer
        plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptObject->tTransform);
        ((plGpuTransform*)ptTransformBuffer->tMemoryAllocation.pHostMapped)[ptDrawable->uTransformIndex].tTransform = ptTransform->tWorld;

        uint32_t uInstancedEntities = pl_sb_size(ptDrawableResources->sbtEntities);
        for(uint32_t uInstanceIndex = 0; uInstanceIndex < uInstancedEntities; uInstanceIndex++)
        {
            plObjectComponent* ptInstanceObject = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->sbtEntities[uInstanceIndex]);
            plTransformComponent* ptInstanceTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptInstanceObject->tTransform);
            ((plGpuTransform*)ptTransformBuffer->tMemoryAllocation.pHostMapped)[ptDrawable->uTransformIndex + 1 + uInstanceIndex].tTransform = ptInstanceTransform->tWorld;
        }
    }

    // Frame zero refreshes selections after rebuilding the probe array below.
    if(uFrameIdx != 0)
        pl__renderer_update_object_probes(ptScene);

    ptScene->bShadowAtlasReady = pl__renderer_pack_view_shadow_atlas(ptScene) && pl__renderer_pack_shadow_atlas(ptScene);
    // Publish the lifetime total even when atlas preparation fails.
    PL_RENDERER_STAT("renderer / resource growths", ptScene->uResourceGrowthCount);
    if(!ptScene->bShadowAtlasReady)
    {
        PL_PROFILE_END_SAMPLE(gptProfile, 0);
        return;
    }

    // update CPU side scene data
    //-----------------------------------------------------------------------------

    // Derive mutually exclusive fog bits each frame, including active mode changes.
    ptScene->tSceneData.iSceneFlags &= ~(PL_SCENE_FLAG_LINEAR_FOG | PL_SCENE_FLAG_HEIGHT_FOG);
    if(ptSettings->tFog.tFlags & PL_RENDERER_FOG_FLAGS_ACTIVE)
    {
        if(ptSettings->tFog.tMode == PL_RENDERER_FOG_MODE_LINEAR)
            ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_LINEAR_FOG;
        else
            ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_HEIGHT_FOG;
    }
    ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_SHADOWS;
    ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_USE_IBL;
    ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_USE_NORMAL_MAPS;
    ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_PUNCTUAL;
    ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_PCF_SHADOWS;
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_SHADOWS)      ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_SHADOWS;
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED)     ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_USE_IBL;
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NORMAL_MAPPING)  ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_USE_NORMAL_MAPS;
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS) ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_PUNCTUAL;
    if(ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_PCF)                ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_PCF_SHADOWS;
        
    ptScene->tSceneData.iSceneFlags &= ~(PL_SCENE_FLAG_NO_DIFFUSE_PROBES | PL_SCENE_FLAG_NO_REFLECTION_PROBES);
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_DIFFUSE_PROBES) ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_NO_DIFFUSE_PROBES;
    if(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_REFLECTION_PROBES) ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_NO_REFLECTION_PROBES;

    ptScene->tSceneData.iSceneFlags &= ~PL_SCENE_FLAG_SUN_CONTACT_SHADOWS;
    if(!(ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_NO_CONTACT_SHADOWS))
        ptScene->tSceneData.iSceneFlags |= PL_SCENE_FLAG_SUN_CONTACT_SHADOWS;

    ptScene->tSceneData.tContactShadow = (plVec4){
        .x = (ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_CONTACT) && (ptScene->tSceneData.iSceneFlags & PL_SCENE_FLAG_SHADOWS) ? pl_max(0.0f, ptSettings->tShadows.fContactShadowLength) : 0.0f,
        .y = pl_max(0.00001f, ptSettings->tShadows.fContactShadowThickness),
        .z = pl_max(0.0f, ptSettings->tShadows.fContactShadowBias),
        .w = (float)pl_clampu(1u, ptSettings->tShadows.uContactShadowSteps, 64u)
    };

    // atmosphere options

    ptScene->tSceneData.fSunRadius = ptEnvironment->fSunRadius;
    ptScene->tSceneData.planetRadius = ptEnvironment->fPlanetRadius;
    ptScene->tSceneData.tAerialInfo.x = ptEnvironment->fMaxAerialDistance;
    ptScene->tSceneData.tAerialInfo.y = ptEnvironment->fAerialDepthExponent;
    ptScene->tSceneData.tAerialInfo.z = (float)ptEnvironment->uAerialSamplesPerSlice;
    ptScene->tSceneData.tAerialInfo.w = ptEnvironment->fSunIntensity;
    ptScene->tSceneData.tCloudLayer = (plVec4)
    {
        (ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC && (ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_CLOUDS)) ? pl_clampf(0.0f, ptEnvironment->fCloudCoverage, 1.0f) : 0.0f,
        pl_maxf(0.01f, ptEnvironment->fCloudBaseHeight),
        pl_maxf(0.01f, ptEnvironment->fCloudThickness),
        pl_maxf(0.0f, ptEnvironment->fCloudExtinction)
    };
    ptScene->tSceneData.tCloudProfile = (plVec4){ 0.0f, pl_clampf(0.0f, ptEnvironment->fCloudMultiScatter, 1.0f), 0.0f, 0.0f};
    ptScene->tSceneData.tCloudNoise = (plVec4){pl_maxf(0.01f, ptEnvironment->fCloudScale), ptEnvironment->tCloudWind.x, ptEnvironment->tCloudWind.y, (float)pl_clampu(16, ptEnvironment->uCloudSteps, 128)};
    ptScene->tSceneData.fIntensity = ptEnvironment->fSunIntensity;
    ptScene->tSceneData.mieScatteringExponent = ptEnvironment->fMieScatteringExponent;
    ptScene->tSceneData.extinctionMieGround = ptEnvironment->fExtinctionMieGround;
    ptScene->tSceneData.scatteringMieGround = ptEnvironment->fScatteringMieGround;
    ptScene->tSceneData.ozoneExtinction = ptEnvironment->tOzoneExtinction;
    ptScene->tSceneData.extinctionRayleighGround = ptEnvironment->tExtinctionRayleighGround;
    ptScene->tSceneData.scatteringRayleighGround = ptEnvironment->tScatteringRayleighGround;
    ptScene->tSceneData.atmosphereHeight = ptEnvironment->fAtmosphereHeight;

    // The transmission & multiscatter LUTs only depend on the planet & the
    // atmosphere coefficients above, so they are rebuilt (once per frame slot)
    // only when those change.
    const float afSunLutInputs[] = {
        ptScene->tSceneData.planetRadius,
        ptScene->tSceneData.atmosphereHeight,
        ptScene->tSceneData.scatteringMieGround,
        ptScene->tSceneData.extinctionMieGround,
        ptScene->tSceneData.scatteringRayleighGround.x, ptScene->tSceneData.scatteringRayleighGround.y, ptScene->tSceneData.scatteringRayleighGround.z,
        ptScene->tSceneData.extinctionRayleighGround.x, ptScene->tSceneData.extinctionRayleighGround.y, ptScene->tSceneData.extinctionRayleighGround.z,
        ptScene->tSceneData.ozoneExtinction.x,          ptScene->tSceneData.ozoneExtinction.y,          ptScene->tSceneData.ozoneExtinction.z
    };
    const uint64_t uSunLutInputHash = pl_hm_hash(afSunLutInputs, sizeof(afSunLutInputs), 0);
    if(uSunLutInputHash != ptScene->uSunTransmissionLutHash)
    {
        ptScene->uSunTransmissionLutHash = uSunLutInputHash;
        for(uint32_t i = 0; i < PL_MAX_FRAMES_IN_FLIGHT; i++)
            ptScene->abSunTransmissionLutDirty[i] = true;
    }
    ptScene->tSceneData.fAtmosphereConversion = ptEnvironment->fAtmosphereConversion;
    ptScene->tSceneData.bMultiScatter = (bool)(ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_MULTISCATTER) ? 1 : 0;
    ptScene->tSceneData.bCascadeDebug = (bool)(ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_DEBUG_CASCADES) ? 1 : 0;
    ptScene->tSceneData.tColor = ptEnvironment->tSunColor;
    ptScene->tSceneData.tDirection = ptEnvironment->tSunDirection;
    ptScene->tSceneData.iCascadeCount = (int)ptSettings->tShadows.uShadowCascadeCount;

    pl__renderer_update_celestial_lighting(&ptScene->tSceneData, ptEnvironment);

    // Queue changes rather than rebuilding probes while dragging environment controls.
    if(!ptScene->bProbeEnvironmentValid || memcmp(&ptScene->tProbeEnvironment, ptEnvironment, sizeof(*ptEnvironment)) != 0)
    {
        if(!ptScene->bProbeRefreshPending)
            ptScene->dProbeRefreshQueuedTime = gptIO->dTime;
        ptScene->bProbeRefreshPending = true;
        ptScene->dProbeEnvironmentChangeTime = gptIO->dTime;
        ptScene->tProbeEnvironment = *ptEnvironment;
        ptScene->bProbeEnvironmentValid = true;
    }

    ptScene->tSceneData.g_time = (float)gptIO->dTime;
    ptScene->tSceneData.fFogDensity = ptSettings->tFog.fDensity;
    ptScene->tSceneData.fFogHeight = ptSettings->tFog.fHeight;
    ptScene->tSceneData.fFogCutOffDistance = ptSettings->tFog.fCutOffDistance;
    ptScene->tSceneData.fFogMaxOpacity = ptSettings->tFog.fMaxOpacity;
    ptScene->tSceneData.fFogStart = ptSettings->tFog.fStart;
    ptScene->tSceneData.fFogHeightFalloff = pl_maxf(0.0f, ptSettings->tFog.fHeightFalloff);
    ptScene->tSceneData.tFogColor = ptSettings->tFog.tColor;
    ptScene->tSceneData.fFogLinearParam0 = 1.0f / (ptScene->tSceneData.fFogCutOffDistance - ptScene->tSceneData.fFogStart);
    ptScene->tSceneData.fFogLinearParam1 = -ptScene->tSceneData.fFogStart / (ptScene->tSceneData.fFogCutOffDistance - ptScene->tSceneData.fFogStart);
    ptScene->tSceneData.iShadowMapTexIdx = ptScene->uSunShadowAtlasIndex;
    ptScene->tSceneData.iCastShadow = 1;
    ptScene->tSceneData.fFactor = (float)ptSettings->tShadows.uShadowResolution / (float)ptScene->uSunShadowAtlasResolution;

    uint32_t uShadowResolution = (uint32_t)ptScene->sbtShadowViewRects[0].iHeight;
    int iX = ptScene->sbtShadowViewRects[0].iX;
    int iY = ptScene->sbtShadowViewRects[0].iY;
    ptScene->tSceneData.iShadowMapTexIdx = ptScene->uSunShadowAtlasIndex;
    ptScene->tSceneData.fFactor          = (float)uShadowResolution / (float)ptScene->uSunShadowAtlasResolution;
    ptScene->tSceneData.fXOffset         = (float)iX / (float)ptScene->uSunShadowAtlasResolution;
    ptScene->tSceneData.fYOffset         = (float)iY / (float)ptScene->uSunShadowAtlasResolution;

    pl__cloud_shadow_prepare(ptScene, uCameraCount > 0 ? atCameras[0] : NULL);
    plBuffer* ptSceneBuffer = gptGfx->get_buffer(ptDevice, ptScene->atSceneBuffer[uFrameIdx]);
    memcpy(ptSceneBuffer->tMemoryAllocation.pHostMapped, &ptScene->tSceneData, sizeof(plGpuSceneData));
    pl__cloud_shadow_render(ptScene);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~perform skinning~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    plCommandBuffer* ptSkinningCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "scene deformation: ocean and skinning");
    gptGfx->begin_command_recording(ptSkinningCmdBuffer);
    pl__ocean_simulate(ptScene, ptSkinningCmdBuffer);

    const uint32_t uSkinCount = pl_sb_size(ptScene->sbtSkinData);
    plBuffer* ptStagingBuffer = gptGfx->get_buffer(ptDevice, ptScene->atDynamicSkinBuffer[uFrameIdx]);
    for(uint32_t i = 0; i < uSkinCount; i++)
    {
        if(!ptScene->sbtSkinData[i].bActive)
            continue;

        plSkinComponent* ptSkinComponent = gptEcs->get_component(ptScene->ptComponentLibrary, gptSkeleton->get_ecs_type_key_skin(), ptScene->sbtSkinData[i].tEntity);
        plSkin* ptSkin = gptAsset->get_data(ptSkinComponent->tSkin);
        memcpy(&ptStagingBuffer->tMemoryAllocation.pHostMapped[ptScene->sbtSkinData[i].ptFreeListNode->uOffset], ptSkinComponent->_atTextureData, sizeof(plMat4) * ptSkin->uJointCount * 2);
    }

    pl__renderer_perform_skinning(ptSkinningCmdBuffer, ptScene);

    gptGfx->end_command_recording(ptSkinningCmdBuffer);

    const plSubmitInfo tSkinningSubmitInfo = {
        .uWaitSemaphoreCount     = pl_min(2, PL_MAX_FRAMES_IN_FLIGHT),
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore(), gptStarter->get_last_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value(), gptStarter->get_last_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptSkinningCmdBuffer, &tSkinningSubmitInfo);
    gptGfx->return_command_buffer(ptSkinningCmdBuffer);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~generate shadow maps~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // prep
    // Both atlases were packed before recording this frame.
    
    plCommandBuffer* ptShadowCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "point and spot shadows");
    gptGfx->begin_command_recording(ptShadowCmdBuffer);

    plRenderInfo tFirstShadowRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = {.x = (float)ptScene->uShadowAtlasResolution, .y = (float)ptScene->uShadowAtlasResolution}
        },
        .tDepthAttachment = {
            .tTexture        = ptScene->tShadowTexture,
            .eLoadOp         = PL_LOAD_OP_CLEAR,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT,
            .fClearZ         = 0.0f
        }
    };

    gptGfx->begin_render_pass(ptShadowCmdBuffer, &tFirstShadowRenderInfo, NULL);
    gptGfx->push_debug_group(ptShadowCmdBuffer, "Point and Spot Shadows", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

    pl__renderer_generate_shadow_maps(ptShadowCmdBuffer, ptScene, atCameras, uCameraCount);

    gptGfx->pop_debug_group(ptShadowCmdBuffer);
    gptGfx->end_render_pass(ptShadowCmdBuffer);
    gptGfx->end_command_recording(ptShadowCmdBuffer);

    const plSubmitInfo tShadowSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptShadowCmdBuffer, &tShadowSubmitInfo);
    gptGfx->return_command_buffer(ptShadowCmdBuffer);

    plBuffer* ptShadowDataBuffer = gptGfx->get_buffer(ptDevice, ptScene->atPointLightShadowDataBuffer[uFrameIdx]);
    memcpy(ptShadowDataBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtPointLightShadowData, sizeof(plGpuPointLightShadow) * pl_sb_size(ptScene->sbtPointLightShadowData));
    ptShadowDataBuffer = gptGfx->get_buffer(ptDevice, ptScene->atSpotLightShadowDataBuffer[uFrameIdx]);
    memcpy(ptShadowDataBuffer->tMemoryAllocation.pHostMapped, ptScene->sbtSpotLightShadowData, sizeof(plGpuSpotLightShadow) * pl_sb_size(ptScene->sbtSpotLightShadowData));
    
    // atmospheric rendering - sun transmission
    //-----------------------------------------------------------------------------
    if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC && ptScene->abSunTransmissionLutDirty[uFrameIdx])
    {
        plCommandBuffer* ptSunCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "atmosphere transmission and multiscatter LUTs");
        gptGfx->begin_command_recording(ptSunCmdBuffer);

        // must declare resources & how they are used
        plPassResources tPassResources0 = {
            .atTextures = {
                {
                    .eUsage  = PL_TEXTURE_USAGE_STORAGE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                    .eStages = PL_PIPELINE_STAGE_COMPUTE,
                    .tHandle = ptScene->atSunTransmissionLut[uFrameIdx]
                },
                {
                    .eUsage  = PL_TEXTURE_USAGE_STORAGE,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                    .eStages = PL_PIPELINE_STAGE_COMPUTE,
                    .tHandle = ptScene->atSunMultiscatterLut[uFrameIdx]
                }
            }
        };

        // begin compute pass
        gptGfx->begin_compute_pass(ptSunCmdBuffer, &tPassResources0);

        // transmission lut
        plDispatch tDispatch0 = {
            .uGroupCountX = (uint32_t)ceilf(ptSettings->tSky.tTransmissionLutResolution.x / 8.0f),
            .uGroupCountY = (uint32_t)ceilf(ptSettings->tSky.tTransmissionLutResolution.y / 8.0f),
            .uGroupCountZ = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };

        // Integrate atmospheric transmission.
        gptGfx->bind_compute_shader(ptSunCmdBuffer, ptScene->tSunTransmissionLutShader);
        plBindGroupHandle atTransmissionBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptScene->atSunTransmissionBG1[uFrameIdx] };
        gptGfx->bind_compute_bind_groups(ptSunCmdBuffer, ptScene->tSunTransmissionLutShader, 0, PL_ARRAYSIZE(atTransmissionBGs), atTransmissionBGs, 0, NULL);
        gptGfx->dispatch(ptSunCmdBuffer, 1, &tDispatch0);

        plPassResources tPassResources1 = {
            .atTextures = {
                {
                    .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eStages = PL_PIPELINE_STAGE_COMPUTE,
                    .tHandle = ptScene->atSunTransmissionLut[uFrameIdx]
                }
            }
        };

        gptGfx->intra_pass_barrier(ptSunCmdBuffer, PL_PIPELINE_STAGE_COMPUTE,  PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL, &tPassResources1);

        // multiscatter lut
        plDispatch tDispatch1 = {
            .uGroupCountX = (uint32_t)ceilf(ptSettings->tSky.tMultiscatterLutResolution.x / 8.0f),
            .uGroupCountY = (uint32_t)ceilf(ptSettings->tSky.tMultiscatterLutResolution.y / 8.0f),
            .uGroupCountZ = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };

        // Integrate multiple scattering using the transmission LUT.
        gptGfx->bind_compute_shader(ptSunCmdBuffer, ptScene->tSunMultiscatterShader);
        plBindGroupHandle atMultiscatterBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptScene->atSunMultiscatterBG1[uFrameIdx] };
        gptGfx->bind_compute_bind_groups(ptSunCmdBuffer, ptScene->tSunMultiscatterShader, 0, PL_ARRAYSIZE(atMultiscatterBGs), atMultiscatterBGs, 0, NULL);
        gptGfx->dispatch(ptSunCmdBuffer, 1, &tDispatch1);

        // end compute pass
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

        ptScene->abSunTransmissionLutDirty[uFrameIdx] = false;
    }
    
    // update environment probes
    //-----------------------------------------------------------------------------

    PL_RENDERER_STAT("renderer / scenes prepared", 1);
    PL_RENDERER_STAT("renderer / scene active drawables", pl_sb_size(ptScene->sbuActiveDrawables));
    PL_RENDERER_STAT("renderer / scene point lights", pl_sb_size(ptScene->sbtPointLightData));
    PL_RENDERER_STAT("renderer / scene spot lights", pl_sb_size(ptScene->sbtSpotLightData));
    PL_RENDERER_STAT("renderer / scene directional lights", pl_sb_size(ptScene->sbtDirectionLightData));
    PL_RENDERER_STAT("renderer / scene reflection probes", pl_sb_size(ptScene->sbtProbeData));
    PL_RENDERER_STAT("renderer / scene decals", pl_sb_size(ptScene->sbtDecals));

    // Probe records and filtered outputs are shared across frame slots. Advance
    // the scheduler only on slot zero; its sample budget is per invocation, not per displayed frame.
    if(uFrameIdx == 0)
    {
        pl__renderer_probe_update_all(ptScene);
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] view preparation
//-----------------------------------------------------------------------------

void
pl_renderer_prepare_view(plView* ptView, const plCamera* ptCamera)
{
    // Writes this camera's constants and the scene-shared sun/directional shadow image.
    // Render this view before preparing another view of the same scene.

    if(!ptView->ptParentScene->bShadowAtlasReady)
        return;
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    // for convenience
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;

    plScene* ptScene = ptView->ptParentScene;
    plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);

    // update view data
    //-----------------------------------------------------------------------------

    ptView->tViewData.iAOEnabled = ptSettings->tAO.tMode >= PL_RENDERER_AO_SSAO && ptSettings->tAO.tMode <= PL_RENDERER_AO_MSAO && ptSettings->tAO.fStrength > 0.0f && ptSettings->tAO.fRadius > 0.0f && ptView->tTargetSize.x > 0 && ptView->tTargetSize.y > 0;
    ptView->tViewData.iClusterEnabled = ptCamera->fNearZ > 0.0f && ptCamera->fFarZ > ptCamera->fNearZ;
    ptView->tViewData.iClusterPointCount = (int)pl_sb_size(ptScene->sbtPointLightData);
    ptView->tViewData.iClusterSpotCount = (int)pl_sb_size(ptScene->sbtSpotLightData);
    ptView->tViewData.tCameraPos.xyz = ptCamera->tPositionF;
    ptView->tViewData.fCameraRange = ptCamera->fFarZ - ptCamera->fNearZ;
    ptView->tViewData.fCameraNearZ = ptCamera->fNearZ;
    ptView->tViewData.fAspectRatio = ptCamera->fAspectRatio;
    ptView->tViewData.iCameraProjectType = ptCamera->eProjectionType;
    ptView->tViewData.tViewportSize = (plVec4){.xy = ptView->tTargetSize, .ignored0_ = 1.0f, .ignored1_ = 1.0f};
    ptView->tViewData.tCameraProjection[0]     = ptCamera->tProjMat;
    ptView->tViewData.tInvViewMatNoTranslation[0] = ptCamera->tInvViewMatNoTranslation;
    ptView->tViewData.tCameraProjectionInv[0]  = pl_mat4_invert(&ptCamera->tProjMat);
    ptView->tViewData.tCameraViewInv[0]        = ptCamera->tInvViewMat;
    ptView->tViewData.tCameraView[0]           = ptCamera->tViewMat;
    ptView->tViewData.tCameraViewProjection[0] = pl_mul_mat4(&ptCamera->tProjMat, &ptCamera->tViewMat);
    
    plBuffer* ptViewBuffer = gptGfx->get_buffer(ptDevice, ptView->atViewBuffers[uFrameIdx]);
    // Select this frame's cloud outputs before uploading the view constants.
    // The cloud pass fills them before the transmission/water pass samples them.
    ptView->tViewData.tCloudTransportCache = (plVec4){-1, -1, 0, 0};
    const plRenderEnvironment* ptCloudEnvironment = gptAsset->get_data(ptScene->tEnvironment);
    if((ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED) && ptScene->tSceneData.tCloudLayer.x > 0.0f && ptScene->tSceneData.tCloudLayer.w > 0.0f &&
       ptCloudEnvironment->uCloudResolutionDivisor >= 2 && ptView->tTargetSize.x > 0 && ptView->tTargetSize.y > 0)
    {
        pl__cloud_ensure_low_resolution(ptView);
        const bool bTemporal = ptCloudEnvironment->fCloudTemporalBlend > 0.0f && fabsf(ptCamera->tProjMat.d[15]) < 0.5f;
        const plTextureHandle tTransport = bTemporal ? ptView->tClouds.atHistory[ptView->tClouds.uHistoryIndex] : ptView->tClouds.tLowResTexture;
        ptView->tViewData.tCloudTransportCache.x = (float)pl__renderer_get_bindless_texture_index(ptScene, tTransport);
        ptView->tViewData.tCloudTransportCache.y = (float)pl__renderer_get_bindless_texture_index(ptScene, ptView->tClouds.atDistance[ptView->tClouds.uHistoryIndex]);
    }
    memcpy(ptViewBuffer->tMemoryAllocation.pHostMapped, &ptView->tViewData, sizeof(plGpuViewData));

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~generate CSMs~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    plCommandBuffer* ptCSMCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "view sun and directional shadows");
    gptGfx->begin_command_recording(ptCSMCmdBuffer);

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

    gptGfx->begin_render_pass(ptCSMCmdBuffer, &tShadowRenderInfo, NULL);
    
    gptGfx->push_debug_group(ptCSMCmdBuffer, "View Sun and Directional Shadows", (plVec4){0.33f, 0.02f, 0.10f, 1.0f});

    pl__renderer_generate_sun_shadow_map(ptCSMCmdBuffer, ptScene, &ptView->tViewData, ptView->atViewBuffers[uFrameIdx], ptView->tShadows.atSunCameraBuffers[uFrameIdx], ptCamera, ptView->tShadows.atSunBG[uFrameIdx], false);

    plCSMInfo tCSMInfo = {
        .tBindGroup = ptView->tShadows.atDirectionalBG[uFrameIdx],
        .tDShadowCameraBuffer = ptView->tShadows.atDirectionalCameraBuffers[uFrameIdx],
        .tDLightShadowDataBuffer = ptView->tShadows.atDirectionalDataBuffers[uFrameIdx],
        .sbtDLightShadowData = ptView->tShadows.sbtDirectionalData
    };
    pl__renderer_generate_direction_view_map(ptCSMCmdBuffer, ptScene, ptCamera, tCSMInfo);

    gptGfx->producer_barrier(ptCSMCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX, PL_BARRIER_SCOPE_ALL);
    gptGfx->pop_debug_group(ptCSMCmdBuffer);
    gptGfx->end_render_pass(ptCSMCmdBuffer);
    gptGfx->end_command_recording(ptCSMCmdBuffer);

    const plSubmitInfo tCSMSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptCSMCmdBuffer, &tCSMSubmitInfo);
    gptGfx->return_command_buffer(ptCSMCmdBuffer);

    // debug drawing environment probes
    //-----------------------------------------------------------------------------

    if(ptScene->bShowProbes)
    {
        const plEcsTypeKey tTransformComponentType = gptTransform->get_ecs_type_key_transform();
        const uint32_t uProbeCount = pl_sb_size(ptScene->sbtProbeData);
        for(uint32_t uProbeIndex = 1; uProbeIndex < uProbeCount; uProbeIndex++)
        {
            plEnvironmentProbeData* ptProbe = &ptScene->sbtProbeData[uProbeIndex];
            plProbeCaptureSettings* ptProbeComp = pl__renderer_probe_capture(ptScene, ptProbe->tComponentType, ptProbe->tEntity);
            if(ptProbeComp)
            {
                plTransformComponent* ptTransform = gptEcs->get_component(ptScene->ptComponentLibrary, tTransformComponentType, ptProbe->tEntity);

                if(ptScene->bShowProbeRange && ptProbe->auProbeCount[0])
                {
                    plVec3 tExtent;
                    for(uint32_t i = 0; i < 3; i++)
                        tExtent.d[i] = 0.5f * (float)(ptProbe->auProbeCount[i] - 1) * ptProbe->tSpacing.d[i];
                    gptDraw->add_3d_aabb(ptView->pt3DDrawList, pl_sub_vec3(ptTransform->tTranslation, tExtent), pl_add_vec3(ptTransform->tTranslation, tExtent), (plDrawLineOptions){.uColor = PL_COLOR_32_LIGHT_GREY, .fThickness = 0.005f});
                }

                if(ptScene->bShowProbeRange && ptProbe->auProbeCount[0] == 0)
                {
                    plSphere tSphere = {
                        .fRadius = ptProbeComp->fRange,
                        .tCenter = ptTransform->tTranslation
                    };
                    gptDraw->add_3d_sphere(ptView->pt3DDrawList, tSphere, 6, 6, (plDrawLineOptions){.uColor = PL_COLOR_32_LIGHT_GREY, .fThickness = 0.005f});

                }
            }
        }
    }

    // check if bloom mip chain textures are needed
    //-----------------------------------------------------------------------------

    uint32_t uBloomTextureCount = pl_sb_size(ptView->tBloom.sbtDownChain);

    if(ptSettings->tBloom.tFlags & PL_RENDERER_BLOOM_FLAGS_ACTIVE && uBloomTextureCount < ptSettings->tBloom.uChainLength)
    {

        uint32_t uNewTexturesNeeded = ptSettings->tBloom.uChainLength - uBloomTextureCount;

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
    ptView->tBloom.uChainLength = pl_min(ptSettings->tBloom.uChainLength, pl_sb_size(ptView->tBloom.sbtDownChain));

    plRenderEnvironment* ptEnvironment = gptAsset->get_data(ptScene->tEnvironment);
    if(ptEnvironment->eMode & PL_RENDERER_SKY_MODE_REALISTIC)
    {
        plCommandBuffer* ptSunCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "view sky LUT");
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
                    .tHandle = ptView->tAtmosphere.atSkyViewLut[uFrameIdx]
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
        plBindGroupHandle atSkyLutBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atViewBG[uFrameIdx], ptView->tAtmosphere.atSkyViewLutBG[uFrameIdx] };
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

    if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC && ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE)
    {
        plCommandBuffer* ptSunCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "view aerial perspective LUT");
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
                    .tHandle = ptView->tAtmosphere.atAerialLut[uFrameIdx]
                },
                {
                    .eUsage  = PL_TEXTURE_USAGE_SAMPLED,
                    .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                    .eStages = PL_PIPELINE_STAGE_COMPUTE,
                    .tHandle = ptScene->atCloudShadowTexture[uFrameIdx]
                }
            }
        };

        gptGfx->begin_compute_pass(ptSunCmdBuffer, &tPassResources0);
        gptGfx->push_debug_group(ptSunCmdBuffer, "Sky aerial LUT", (plVec4){0.33f, 0.72f, 0.70f, 1.0f});

        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t) * 8);
        uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
        *ptDynamicData = 0; // camera index

        plDispatch tDispatch2 = {
            .uGroupCountX = (uint32_t)ceilf(ptSettings->tSky.tAerialLutResolution.x / 8.0f),
            .uGroupCountY = (uint32_t)ceilf(ptSettings->tSky.tAerialLutResolution.y / 8.0f),
            .uGroupCountZ = 1,
            .uThreadPerGroupX = 8,
            .uThreadPerGroupY = 8,
            .uThreadPerGroupZ = 1
        };

        gptGfx->bind_compute_shader(ptSunCmdBuffer, ptScene->tSkyAerialLutShader);
        plBindGroupHandle atSkyLutBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atViewBG[uFrameIdx], ptView->tAtmosphere.atAerialLutBG[uFrameIdx] };
        gptGfx->bind_compute_bind_groups(ptSunCmdBuffer, ptScene->tSkyAerialLutShader, 0, PL_ARRAYSIZE(atSkyLutBGs), atSkyLutBGs, 1, &tDynamicBinding);

        gptGfx->dispatch(ptSunCmdBuffer, 1, &tDispatch2);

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

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] view rendering
//-----------------------------------------------------------------------------

void
pl_renderer_render_view(plView* ptView, const plRenderViewDesc* ptViewDesc)
{
    // Consumes the immediately prepared view. Culling flags, buckets and draw-stream
    // scratch are reused, so recording views is serial even though their color targets differ.

    if(!ptView->ptParentScene->bShadowAtlasReady)
        return;
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    pl__renderer_render_debug_view(ptView, ptViewDesc);

    const plCamera* ptCamera = ptViewDesc->ptCamera;
    if(ptView->bFreezeCameraNextFrame || !ptView->bFrozenCamera)
    {
        ptView->tCullCamera = *ptCamera;
        ptView->bFreezeCameraNextFrame = false;
    }
    const plCamera* ptCullCamera = ptView->bFrustumCulling ? &ptView->tCullCamera : NULL;

    // for convenience
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();
    plCommandPool* ptCmdPool = gptStarter->get_current_command_pool();
    plDevice*      ptDevice  = gptData->ptDevice;
    plScene*       ptScene   = ptView->ptParentScene;
    plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~culling~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "culling");
    
    const uint32_t uDrawableCount = pl_sb_size(ptScene->sbuActiveDrawables);

    plAtomicCounter* ptCullCounter = NULL;
    
    plCullData tCullData = {
        .ptScene      = ptScene,
    };
    if(ptCullCamera && ptCullCamera->eProjectionType == PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE)
        pl__camera_build_perspective_frustum(ptCullCamera, &tCullData.tFrustum);
    else if(ptCullCamera)
        pl__camera_build_orthographic_frustum(ptCullCamera, &tCullData.tFrustum);
    if(ptCullCamera)
        pl__renderer_prepare_cull_frustum(&tCullData);

    pl_sb_reset(ptScene->sbuVisibleDrawables);
    if(ptCullCamera)
    {
        plJobDesc tJobDesc = {
            .task  = pl__renderer_cull_job,
            .pData = &tCullData
        };

        gptJob->dispatch_batch(uDrawableCount, 0, tJobDesc, &ptCullCounter);
    }
    gptJob->wait_for_counter(ptCullCounter);
    PL_PROFILE_END_SAMPLE(gptProfile, 0); // culling

    //~~~~~~~~~~~~~~~~~~~~~~~~~~binning based on pass type~~~~~~~~~~~~~~~~~~~~~~~~~
    
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "binning");

    for(uint32_t i = 0; i < PL_RENDER_BUCKET_COUNT; i++)
    {
        pl_sb_reset(ptScene->asbuRenderBuckets[i]);
    }

    for(uint32_t i = 0; i < uDrawableCount; i++)
    {
        uint32_t                     uDrawableIndex      = ptScene->sbuActiveDrawables[i];
        plDrawable*                  ptDrawable          = &ptScene->sbtDrawables[uDrawableIndex];
        plDrawableResources*         ptDrawableResources = &ptScene->sbtDrawableResources[uDrawableIndex];
        plObjectComponent*           ptObject            = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tObjectComponentType, ptDrawableResources->tEntity);
        plMesh*                      ptMainMesh          = gptAsset->get_data(ptObject->tMesh);
        plSubmesh*                   ptMesh              = &ptMainMesh->atSubmeshes[ptDrawableResources->uSubmeshIndex];
        plMaterial*                  ptMaterial          = gptAsset->get_data(ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[ptDrawableResources->uSubmeshIndex - ptObject->uFirstSubmesh] : ptMesh->tMaterial);
        bool bVisible = ptCullCamera ? !ptDrawable->bCulled : true;
        if(bVisible)
        {
            // outlined objects
            if(ptObject->tFlags & PL_OBJECT_FLAGS_OUTLINE)
            {
                if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FOLIAGE)
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FOLIAGE_OUTLINE], uDrawableIndex);
                }
                else if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_TRANSMISSION)
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_OUTLINE_TRANSMISSION], uDrawableIndex);
                }
                else if(ptMaterial->eFlags & PL_MATERIAL_FLAG_DOUBLE_SIDED)
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED], uDrawableIndex);
                }
                else
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_OUTLINE], uDrawableIndex);  
                }
                pl_sb_push(ptScene->sbuVisibleDrawables, uDrawableIndex);
            }

            // foliage
            else if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FOLIAGE)
            {
                pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FOLIAGE], uDrawableIndex);
                pl_sb_push(ptScene->sbuVisibleDrawables, uDrawableIndex);
            }

            // deferred objects
            else if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_DEFERRED)
            {
                if(ptMaterial->eFlags & PL_MATERIAL_FLAG_DOUBLE_SIDED)
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED], uDrawableIndex);
                }
                else
                {
                    pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_DEFERRED], uDrawableIndex);
                }
                pl_sb_push(ptScene->sbuVisibleDrawables, uDrawableIndex);
            }

            // forward objects
            else if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_FORWARD)
            {
                if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_HAS_ALPHA)
                {
                    if(ptMaterial->eFlags & PL_MATERIAL_FLAG_DOUBLE_SIDED)
                    {
                        pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED], uDrawableIndex);
                    }
                    else
                    {
                        pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD_TRANSPARENT], uDrawableIndex);
                    }
                }
                else
                {
                    if(ptMaterial->eFlags & PL_MATERIAL_FLAG_DOUBLE_SIDED)
                    {
                        pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED], uDrawableIndex);
                    }
                    else
                    {
                        pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD], uDrawableIndex);
                    }
                }

                pl_sb_push(ptScene->sbuVisibleDrawables, uDrawableIndex);
            }

            // transmission objects
            else if(ptDrawable->tFlags & PL_DRAWABLE_FLAG_PATH_TRANSMISSION)
            {
                pl_sb_push(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_TRANSMISSION], uDrawableIndex);
                pl_sb_push(ptScene->sbuVisibleDrawables, uDrawableIndex);
            }
            
        }
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0); // binning

    // main rendering work
    //-----------------------------------------------------------------------------

    plCommandBuffer* ptSceneCmdBuffer = gptGfx->request_command_buffer(ptCmdPool, "main scene");
    gptGfx->begin_command_recording(ptSceneCmdBuffer);

    if(ptView->tViewData.iClusterEnabled)
    {
        plPassResources tClusterResources = {
            .atBuffers = {
                {
                    .tHandle = ptView->atClusterBuffers[uFrameIdx],
                    .eAccess = PL_PASS_RESOURCE_ACCESS_WRITE,
                    .eStages = PL_SHADER_STAGE_COMPUTE,
                    .eUsage  = PL_BUFFER_USAGE_STORAGE
                }
        }
        };
        plComputeShaderHandle tClusterShader = gptShaderLibrary->get_compute_shader(ptScene->ptShaderLibrary, "cluster_lights", NULL);
        gptGfx->begin_compute_pass(ptSceneCmdBuffer, &tClusterResources);
        gptGfx->bind_compute_shader(ptSceneCmdBuffer, tClusterShader);
        gptGfx->bind_compute_bind_groups(ptSceneCmdBuffer, tClusterShader, 0, 1, &ptView->atViewBG[uFrameIdx], 0, NULL);
        plDispatch tClusterDispatch = {
            .uGroupCountX     = (PL_CLUSTER_X * PL_CLUSTER_Y * PL_CLUSTER_Z + 63) / 64,
            .uGroupCountY     = 1,
            .uGroupCountZ     = 1,
            .uThreadPerGroupX = 64,
            .uThreadPerGroupY = 1,
            .uThreadPerGroupZ = 1
        };
        gptGfx->dispatch(ptSceneCmdBuffer, 1, &tClusterDispatch);
        PL_RENDERER_STAT("renderer / lighting clusters built", PL_CLUSTER_X * PL_CLUSTER_Y * PL_CLUSTER_Z);
        gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
        gptGfx->end_compute_pass(ptSceneCmdBuffer);
        gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
    }

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~main render pass work~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    plRenderInfo tMainRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tRawOutputTexture,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            },
            {
                .tTexture       = ptView->tAlbedoTexture,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 0.0f}
            },
            {
                .tTexture       = ptView->tNormalTexture,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 1.0f}
            },
            {
                .tTexture       = ptView->tAOMetalRoughnessTexture,
                .eLoadOp        = PL_LOAD_OP_CLEAR,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 0.0f}
            }
        },
        .tDepthAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_CLEAR,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
            .fClearZ         = 0.0f
        },
        .tStencilAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_CLEAR,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
            .uClearStencil   = 0
        }
    };

    gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);

    // gbuffer fill
    //-----------------------------------------------------------------------------

    gptGfx->begin_render_pass(ptSceneCmdBuffer, &tMainRenderInfo, NULL);
    gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
    
    const plVec2 tDimensions = ptView->tTargetSize;

    plDrawArea tArea = {
        .ptDrawStream = &gptData->tDrawStream,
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

    if(ptScene->ptTerrain)
    {
        gptGfx->push_debug_group(ptSceneCmdBuffer, "Terrain", (plVec4){0.33f, 0.42f, 0.20f, 1.0f});
        plShaderHandle tTerrainShader = ptScene->tTerrainShader;

        plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptScene->tTerrain);

        if(ptTerrainComp->tFlags & PL_TERRAIN_FLAGS_WIREFRAME || ptScene->bWireframe)
            tTerrainShader = ptScene->tTerrainWireframeShader;

        gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
        gptGfx->bind_shader(ptSceneCmdBuffer, tTerrainShader);
        gptGfx->bind_vertex_buffer(ptSceneCmdBuffer, ptScene->ptTerrain->tVertexBuffer);
        plBindGroupHandle atBindGroups[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atDeferredBG1[uFrameIdx]};
        gptGfx->bind_graphics_bind_groups(
            ptSceneCmdBuffer,
            tTerrainShader,
            0, 2,
            atBindGroups,
            0, NULL
        );

        float fViewportWidth = ptView->tTargetSize.x;
        plTerrainAsset* ptTerrainAsset = gptAsset->get_data(ptScene->ptTerrain->tAsset);
        for(uint32_t i = 0; i < ptTerrainAsset->uElevationZoneCount; i++)
        {
            ptScene->auCurrentFlatMaterial[i] = pl__renderer_get_or_create_material_slot(ptScene, ptTerrainAsset->atElevationZones[i].tFlatMaterial);
            ptScene->auCurrentSteepMaterial[i] = pl__renderer_get_or_create_material_slot(ptScene, ptTerrainAsset->atElevationZones[i].tSteepMaterial);
        }
        
        for(uint32_t i = 0; i < pl_sb_size(ptScene->ptTerrain->sbtChunkFiles); i++)
        {
            pl__render_chunk(ptScene, ptScene->ptTerrain, ptView->bFrozenCamera ? &ptView->tCullCamera : ptCamera, ptSceneCmdBuffer, &ptScene->ptTerrain->sbtChunkFiles[i].tFile.atChunks[0], &ptScene->ptTerrain->sbtChunkFiles[i].tFile, 0, fViewportWidth);
        }

        gptGfx->pop_debug_group(ptSceneCmdBuffer);
    }

    plGbufferFillPassInfo tGbufferFillPassInfo1 = {
        .uGlobalIndex = 0,
        .tBG2         = ptView->atDeferredBG1[uFrameIdx],
        .ptArea       = &tArea,
        .tBucket      = PL_RENDER_BUCKET_DEFERRED,
        .tShader      = ptScene->bWireframe ? ptScene->tGBufferFillWireframeShader : ptScene->tGBufferFillShader
    };
    pl__render_view_gbuffer_fill_pass(ptScene, ptSceneCmdBuffer, &tGbufferFillPassInfo1);

    plGbufferFillPassInfo tGbufferFillPassInfo0 = {
        .uGlobalIndex = 0,
        .tBG2 = ptView->atDeferredBG1[uFrameIdx],
        .ptArea = &tArea,
        .tBucket = PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED,
        .tShader = ptScene->bWireframe ? ptScene->tGBufferFillNoCullWireframeShader : ptScene->tGBufferFillNoCullShader
    };
    pl__render_view_gbuffer_fill_pass(ptScene, ptSceneCmdBuffer, &tGbufferFillPassInfo0);
    
    // Finish depth/normal geometry once for the screen-space effects.
    const bool bAO = ptView->tViewData.iAOEnabled != 0;
    const bool bContactShadows = ptScene->tSceneData.tContactShadow.x > 0.0f && ptScene->tShaderDebugMode == PL_SHADER_DEBUG_MODE_NONE && ptView->tTargetSize.x > 0 && ptView->tTargetSize.y > 0;
    const bool bSSGI = pl__renderer_ssgi_enabled(ptView);
    if(bAO || bContactShadows || bSSGI)
    {
        pl__render_view_forward_depth_normal_pass(ptView, ptSceneCmdBuffer, &tArea);
        gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_BLIT, PL_BARRIER_SCOPE_ALL);
        gptGfx->end_render_pass(ptSceneCmdBuffer);
        if(bContactShadows)
        {
            // Lighting reads an immutable copy; the live depth remains a render attachment.
            gptGfx->begin_compute_pass(ptSceneCmdBuffer, NULL);
            const plImageCopy tDepthCopy = {
                .uSourceExtentX         = (uint32_t)ptView->tTargetSize.x,
                .uSourceExtentY         = (uint32_t)ptView->tTargetSize.y,
                .uSourceExtentZ         = 1,
                .uSourceLayerCount      = 1,
                .uDestinationLayerCount = 1
            };
            gptGfx->copy_texture(ptSceneCmdBuffer, ptView->tDepthTexture, ptView->tContactShadowDepthTexture, 1, &tDepthCopy);
            gptGfx->end_compute_pass(ptSceneCmdBuffer);
        }
        if(bAO)
        {
            const plRendererAOOptions* ptAOOptions = &ptSettings->tAO;
            const int iAOLevels = ptAOOptions->tMode == PL_RENDERER_AO_MSAO ? 3 : 1;
            pl__renderer_ensure_ao_working_textures(ptView, iAOLevels);
            pl__render_view_ao_pass(ptView, ptSceneCmdBuffer, ptAOOptions, iAOLevels);
        }
        for(uint32_t i = 0; i < 4; i++)
            tMainRenderInfo.atColorAttachments[i].eLoadOp = PL_LOAD_OP_LOAD;
        tMainRenderInfo.tDepthAttachment.eLoadOp = PL_LOAD_OP_LOAD;
        tMainRenderInfo.tStencilAttachment.eLoadOp = PL_LOAD_OP_LOAD;
        gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_COMPUTE | PL_PIPELINE_STAGE_BLIT, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_render_pass(ptSceneCmdBuffer, &tMainRenderInfo, NULL);
    }

    if(!bAO && gptGfx->is_texture_valid(gptData->ptDevice, ptView->tAO.atVisibility[0]))
        pl__renderer_release_ao_working_textures(ptView);

    // deferred lighting
    //-----------------------------------------------------------------------------

    const plPassResources tResourceUpdates = {
        .atTextures = {
            {
                .tHandle = ptView->tAlbedoTexture,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
            },
            {
                .tHandle = ptView->tNormalTexture,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
            },
            {
                .tHandle = ptView->tAOMetalRoughnessTexture,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
            },
            {
                .tHandle = ptView->tDepthTexture,
                .eAccess = PL_PASS_RESOURCE_ACCESS_READ,
                .eUsage = PL_TEXTURE_USAGE_INPUT_ATTACHMENT
            }
        }
    };

    gptGfx->intra_pass_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT, PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL, &tResourceUpdates);

    plDeferredLightingPassInfo tDeferredLightingPassInfo = {
        .tBG2 = ptView->tLightingBindGroup,
        .ptArea = &tArea,
        .uProbe = 0,
        .uGlobalIndex = 0,
    };

    if(ptScene->tShaderDebugMode == PL_SHADER_DEBUG_MODE_NONE)
        pl__render_view_deferred_lighting_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tDeferredLightingPassInfo);
    else
        pl__render_view_deferred_lighting_debug_pass(ptView, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx]);

    gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_render_pass(ptSceneCmdBuffer);

    // forward pass
    //-----------------------------------------------------------------------------

    plRenderInfo tForwardRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tRawOutputTexture,
                .eLoadOp        = PL_LOAD_OP_LOAD,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 0.0f}
            }
        },
        .tDepthAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
            .fClearZ         = 0.0f
        },
        .tStencilAttachment = {
            .tTexture        = ptView->tDepthTexture,
            .eLoadOp         = PL_LOAD_OP_LOAD,
            .eStoreOp        = PL_STORE_OP_STORE,
            .eUsage          = PL_TEXTURE_USAGE_INPUT_ATTACHMENT,
            .uClearStencil   = 0
        }
    };

    gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
    gptGfx->begin_render_pass(ptSceneCmdBuffer, &tForwardRenderInfo, NULL);
    gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
    
    gptGfx->push_debug_group(ptSceneCmdBuffer, "Forward Lighting", (plVec4){0.33f, 0.02f, 0.20f, 1.0f});

    // skybox
    plRenderEnvironment* ptEnvironment = gptAsset->get_data(ptScene->tEnvironment);
    if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX && ptScene->tSkyboxTexture.uIndex != 0)
    {
        plMat4 tTransformMat = pl_mat4_translate_vec3(ptCamera->tPositionF);
        pl__render_view_skybox_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tTransformMat, &tArea, 0);
    }
    else if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
    {
        plDynamicBinding tDynamicBinding = pl__allocate_dynamic_data(ptDevice, sizeof(uint32_t) * 16);
        uint32_t* ptDynamicData = (uint32_t*)tDynamicBinding.pcData;
        *ptDynamicData = 0; // camera index
        gptGfx->bind_shader(ptSceneCmdBuffer, ptScene->tSkyShader);
        plBindGroupHandle atSkyBGs[] = {ptScene->atSceneBindGroups[uFrameIdx], ptView->atViewBG[uFrameIdx], ptView->tAtmosphere.atSkyBG[uFrameIdx] };
        gptGfx->bind_graphics_bind_groups(ptSceneCmdBuffer, ptScene->tSkyShader, 0, PL_ARRAYSIZE(atSkyBGs), atSkyBGs, 1, &tDynamicBinding);
        plDraw tDraw = {
            .uInstanceCount = 1,
            .uVertexCount = 3
        };
        gptGfx->draw(ptSceneCmdBuffer, 1, &tDraw);
    }

    const bool bClouds = ptScene->tSceneData.tCloudLayer.x > 0.0f && ptScene->tSceneData.tCloudLayer.w > 0.0f && ptView->tTargetSize.x > 0.0f && ptView->tTargetSize.y > 0.0f;
    const bool bOpaqueComposite = bSSGI || bClouds;

    plForwardPassInfo tForwardPassInfo3 = {
        .tBucket = PL_RENDER_BUCKET_OUTLINE,
        .tShader = ptScene->tOutlineShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0,
        .iAlphaFilter = bOpaqueComposite ? 1 : 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo3);

    plForwardPassInfo tForwardPassInfo2 = {
        .tBucket = PL_RENDER_BUCKET_OUTLINE_DOUBLE_SIDED,
        .tShader = ptScene->tOutlineNoCullShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0,
        .iAlphaFilter = bOpaqueComposite ? 1 : 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo2);

    plForwardPassInfo tForwardPassInfo22 = {
        .tBucket = PL_RENDER_BUCKET_FOLIAGE_OUTLINE,
        .tShader = ptScene->tOutlineNoCullShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0,
        .iAlphaFilter = bOpaqueComposite ? 1 : 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo22);

    plForwardPassInfo tForwardPassInfo1 = {
        .tBucket = PL_RENDER_BUCKET_FORWARD,
        .tShader = ptScene->bWireframe ? ptScene->tForwardWireframeShader : ptScene->tForwardShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo1);

    plForwardPassInfo tForwardPassInfo0 = {
        .tBucket = PL_RENDER_BUCKET_FORWARD_DOUBLE_SIDED,
        .tShader = ptScene->bWireframe ? ptScene->tForwardNoCullWireframeShader : ptScene->tForwardNoCullShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo0);

    plForwardPassInfo tForwardPassInfo7 = {
        .tBucket = PL_RENDER_BUCKET_FOLIAGE,
        .tShader = ptScene->tFoliageShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo7);


    // Finish opaque lighting before GI and clouds. Water and other transparency
    // blend over this result; the later transmission snapshot includes clouds.
    if(bOpaqueComposite)
    {
        gptGfx->pop_debug_group(ptSceneCmdBuffer);
        gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_ALL, PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
        gptGfx->end_render_pass(ptSceneCmdBuffer);
        if(bSSGI)
            pl__render_view_ssgi_pass(ptView, ptSceneCmdBuffer);
        if(bClouds)
            pl__render_view_cloud_pass(ptView, ptSceneCmdBuffer);
        gptGfx->consumer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_COMPUTE, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_FRAGMENT, PL_BARRIER_SCOPE_ALL);
        gptGfx->begin_render_pass(ptSceneCmdBuffer, &tForwardRenderInfo, NULL);
        gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
        gptGfx->push_debug_group(ptSceneCmdBuffer, "Forward Blended Materials", (plVec4){0.33f, 0.02f, 0.20f, 1.0f});
        // Selected blended objects share outline buckets with opaque objects.
        tForwardPassInfo3.iAlphaFilter = 2;
        tForwardPassInfo2.iAlphaFilter = 2;
        tForwardPassInfo22.iAlphaFilter = 2;
        pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo3);
        pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo2);
        pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo22);
    }

    plForwardPassInfo tForwardPassInfo4 = {
        .tBucket = PL_RENDER_BUCKET_FORWARD_TRANSPARENT,
        .tShader = ptScene->bWireframe ? ptScene->tForwardWireframeTransparent : ptScene->tForwardTransparent,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo4);

    plForwardPassInfo tForwardPassInfo6 = {
        .tBucket = PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED,
        .tShader = ptScene->bWireframe ? ptScene->tForwardNoCullWireframeTransparent : ptScene->tForwardNoCullTransparent,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo6);

    gptGfx->pop_debug_group(ptSceneCmdBuffer);

    // end main render pass
    gptGfx->producer_barrier(ptSceneCmdBuffer, PL_PIPELINE_STAGE_FRAGMENT | PL_PIPELINE_STAGE_VERTEX, PL_PIPELINE_STAGE_VERTEX | PL_PIPELINE_STAGE_COMPUTE, PL_BARRIER_SCOPE_ALL);
    gptGfx->end_render_pass(ptSceneCmdBuffer);

    if(!bSSGI)
        pl__render_view_ssgi_pass(ptView, ptSceneCmdBuffer);

    // blit for transmission
    //-----------------------------------------------------------------------------

    // if transmission is required, we will blit whole screen to
    // offscreen texture used for transmission calculations.
    // The separation of the command buffers is just for sync
    // purposes & should probably be reworked soon.
    if(ptView->ptParentScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED)
    {
        gptGfx->end_command_recording(ptSceneCmdBuffer);

        const plSubmitInfo tScenePreSubmitInfo = {
            .uSignalSemaphoreCount   = 1,
            .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
            .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
        };
        gptGfx->submit_command_buffer(ptSceneCmdBuffer, &tScenePreSubmitInfo);
        gptGfx->return_command_buffer(ptSceneCmdBuffer);

        ptSceneCmdBuffer = pl__render_view_full_screen_blit(ptView);
        PL_RENDERER_STAT("renderer / transmission snapshots", 1);
        PL_RENDERER_STAT("renderer / transmission snapshot pixels", (double)ptView->tTargetSize.x * ptView->tTargetSize.y);
    }

    // secondary render pass work (transmission & post processing effects)
    //-----------------------------------------------------------------------------

    plRenderInfo tTransparentRenderInfo = {
        .tRenderArea = {
            .tMin = {0},
            .tMax = ptView->tTargetSize
        },
        .atColorAttachments = {
            {
                .tTexture       = ptView->tRawOutputTexture,
                .eLoadOp        = PL_LOAD_OP_LOAD,
                .eStoreOp       = PL_STORE_OP_STORE,
                .eUsage         = PL_TEXTURE_USAGE_COLOR_ATTACHMENT,
                .tClearColor    = {0.0f, 0.0f, 0.0f, 0.0f}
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

    gptGfx->begin_render_pass(ptSceneCmdBuffer, &tTransparentRenderInfo, NULL);
    gptGfx->set_depth_bias(ptSceneCmdBuffer, 0.0f, 0.0f, 0.0f);
    
    if(pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_TRANSMISSION]) > 0)
        pl__render_view_transmission_pass(ptView, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx]);

    plForwardPassInfo tForwardPassInfo5 = {
        .tBucket = PL_RENDER_BUCKET_OUTLINE_TRANSMISSION,
        .tShader = ptScene->tOutlineNoCullShader,
        .ptArea = &tArea,
        .uGlobalIndex = 0
    };
    pl__render_view_forward_pass(ptScene, ptSceneCmdBuffer, ptView->atViewBG[uFrameIdx], &tForwardPassInfo5);
    

    if(ptScene->bShowProbes)
        pl__render_view_probe_debug_pass(ptView, ptSceneCmdBuffer, ptCamera);

    if(ptView->bShowGrid)
        pl__render_view_grid_pass(ptView, ptSceneCmdBuffer, ptCamera);

    gptGfx->end_render_pass(ptSceneCmdBuffer);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~entity selection~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    if(ptView->tPicking.bRequestPending)
        pl__render_view_pick_pass(ptView, ptView->atViewBG[uFrameIdx], ptSceneCmdBuffer);

    // finished core rendering work (mostly separating command buffers for sync purposes)
    gptGfx->end_command_recording(ptSceneCmdBuffer);

    const plSubmitInfo tSceneSubmitInfo = {
        .uWaitSemaphoreCount     = 1,
        .atWaitSemaphores        = {gptStarter->get_current_timeline_semaphore()},
        .auWaitSemaphoreValues   = {gptStarter->get_current_timeline_value()},
        .uSignalSemaphoreCount   = 1,
        .atSignalSemaphores      = {gptStarter->get_current_timeline_semaphore()},
        .auSignalSemaphoreValues = {gptStarter->increment_current_timeline_value()}
    };
    gptGfx->submit_command_buffer(ptSceneCmdBuffer, &tSceneSubmitInfo);
    gptGfx->return_command_buffer(ptSceneCmdBuffer);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~jump flood outline work~~~~~~~~~~~~~~~~~~~~~~~~~~~

    pl__render_view_uv_pass(ptView);
    pl__render_view_jfa_pass(ptView);
    pl__render_view_outline_pass(ptView);

    //~~~~~~~~~~~~~~~~~~~~~~~~~~~~~post processing work~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    // need at least 2 levels: the apply pass reads the result of the upsample chain
    if(ptSettings->tBloom.tFlags & PL_RENDERER_BLOOM_FLAGS_ACTIVE && ptView->tBloom.uChainLength >= 2)
        pl__render_view_bloom_pass(ptView);
    else if(!(ptSettings->tBloom.tFlags & PL_RENDERER_BLOOM_FLAGS_ACTIVE))
    {
        for(uint32_t i = 0; i < pl_sb_size(ptView->tBloom.sbtDownChain); i++)
        {
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtDownChain[i]);
            gptGfx->queue_texture_for_deletion(gptData->ptDevice, ptView->tBloom.sbtUpChain[i]);
        }
        pl_sb_reset(ptView->tBloom.sbtDownChain);
        pl_sb_reset(ptView->tBloom.sbtUpChain);
        ptView->tBloom.uChainLength = 0;
    }

    // TODO: move before outline
    if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC && ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE)
        pl__render_view_aerial_pass(ptView);

    pl__render_view_tonemap_pass(ptView);
    if(ptSettings->bFXAAEnabled)
        pl__render_view_fxaa_pass(ptView);

    // Draw regular debug lists, then gizmos and overlays, after all post-processing
    // so bloom, fog, tonemapping and FXAA do not alter their colors or edges.
    pl__render_view_debug_pass(ptView, ptCamera, ptCullCamera);

    // View workload totals (drawables are instanced batches, not unique objects).
    PL_RENDERER_STAT("renderer / views rendered", 1);
    PL_RENDERER_STAT("renderer / view pixels", (double)ptView->tTargetSize.x * ptView->tTargetSize.y);
    PL_RENDERER_STAT("renderer / view drawable candidates", uDrawableCount);
    PL_RENDERER_STAT("renderer / view visible drawables", pl_sb_size(ptScene->sbuVisibleDrawables));
    PL_RENDERER_STAT("renderer / view rejected drawables", uDrawableCount - pl_sb_size(ptScene->sbuVisibleDrawables));
    double dInstances = 0.0;
    double dTriangles = 0.0;
    for(uint32_t i = 0; i < pl_sb_size(ptScene->sbuVisibleDrawables); i++)
    {
        const plDrawable* ptDrawable = &ptScene->sbtDrawables[ptScene->sbuVisibleDrawables[i]];
        dInstances += ptDrawable->uInstanceCount;
        dTriangles += (double)ptDrawable->uTriangleCount * ptDrawable->uInstanceCount;
    }
    // Geometry counted once per view, excluding shadow/probe/depth redraws.
    PL_RENDERER_STAT("renderer / view visible instances", dInstances);
    PL_RENDERER_STAT("renderer / view visible triangles", dTriangles);
    PL_RENDERER_STAT("renderer / view transmission drawables", pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_TRANSMISSION]) + pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_OUTLINE_TRANSMISSION]));
    PL_RENDERER_STAT("renderer / view foliage drawables", pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FOLIAGE]) + pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FOLIAGE_OUTLINE]));
    PL_RENDERER_STAT("renderer / view blended drawables", pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD_TRANSPARENT]) + pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_FORWARD_TRANSPARENT_DOUBLE_SIDED]));

    // update stats
    static double* pdVisibleOpaqueObjects = NULL;
    static double* pdVisibleTransparentObjects = NULL;

    // recording draw call stats
    *gptData->pdDrawCalls += 1.0;
    
    for(uint32_t i = 0; i < PL_RENDER_BUCKET_COUNT; i++)
    {
        *gptData->pdDrawCalls += (double)pl_sb_size(ptScene->asbuRenderBuckets[i]);
    }

    if(!pdVisibleOpaqueObjects)
    {
        pdVisibleOpaqueObjects = gptStats->get_counter("visible deferred objects");
        pdVisibleTransparentObjects = gptStats->get_counter("visible forward objects");
    }

    const uint32_t uDeferred = pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_DEFERRED]) + pl_sb_size(ptScene->asbuRenderBuckets[PL_RENDER_BUCKET_DEFERRED_DOUBLE_SIDED]);
    *pdVisibleOpaqueObjects += (double)uDeferred;
    *pdVisibleTransparentObjects += (double)(pl_sb_size(ptScene->sbuVisibleDrawables) - uDeferred);

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] terrain inspection
//-----------------------------------------------------------------------------

const plTerrainChunkFile*
pl_renderer_get_terrain_chunk_file(const plScene* ptScene, uint32_t uIndex)
{
    if(!ptScene || !ptScene->ptTerrain || uIndex >= pl_sb_size(ptScene->ptTerrain->sbtChunkFiles))
        return NULL;
    return &ptScene->ptTerrain->sbtChunkFiles[uIndex].tFile;
}

//-----------------------------------------------------------------------------
// [SECTION] renderer tools UI
//-----------------------------------------------------------------------------

static void
pl__renderer_draw_tools(void)
{
    // Called before frame uploads so tool edits and shader reloads affect this frame.
    for(uint32_t uSceneIndex = 0; uSceneIndex < pl_sb_size(gptData->sbptScenes); uSceneIndex++)
    {
        plScene* ptScene = gptData->sbptScenes[uSceneIndex];

        if(ptScene->bToolShowDrawables)
        {
            if(gptUI->begin_window("Drawables", &ptScene->bToolShowDrawables, 0))
            {
                const plVec2 tWindowSize = gptUI->get_window_size();
                const plVec2 tWindowPos = gptUI->get_window_pos();
                const plVec2 tCursorPos = gptUI->get_cursor_pos();
                gptUI->layout_dynamic(tWindowSize.y - (tCursorPos.y - tWindowPos.y) - 15.0f, 2);
                static uint32_t uSelectedDrawable = UINT32_MAX;
                if(gptUI->begin_child("Drawables", 0, 0))
                {
                    plUiClipper tClipper = {(uint32_t)pl_sb_size(ptScene->sbuActiveDrawables)};
                    while(gptUI->step_clipper(&tClipper))
                    {
                        for(uint32_t i = tClipper.uDisplayStart; i < tClipper.uDisplayEnd; i++)
                        {
                            plDrawableResources* ptDrawableResource = &ptScene->sbtDrawableResources[ptScene->sbuActiveDrawables[i]];
                            plTagComponent* ptTag = gptEcs->get_component(ptScene->ptComponentLibrary, gptEcs->get_ecs_type_key_tag(), ptDrawableResource->tEntity);
                            char acBuffer[64] = {0};
                            if(ptTag)
                            {
                                pl_snprintf(acBuffer, 64, "Drawable: %d %s", ptScene->sbuActiveDrawables[i], ptTag->pcName);
                            }
                            else
                            {
                                pl_snprintf(acBuffer, 64, "Drawable: %d", ptScene->sbuActiveDrawables[i]);
                            }
                            bool bValue = ptScene->sbuActiveDrawables[i] == uSelectedDrawable;
                            if(gptUI->selectable(acBuffer, &bValue, 0))
                            {
                                if(bValue)
                                    uSelectedDrawable = ptScene->sbuActiveDrawables[i];
                                else
                                    uSelectedDrawable = UINT32_MAX;
                            }
                        }

                    }
                    gptUI->end_child();
                }
                if(gptUI->begin_child("Drawables Info", 0, 0))
                {
                    if(uSelectedDrawable != UINT32_MAX)
                    {
                        plDrawable* ptDrawable = &ptScene->sbtDrawables[uSelectedDrawable];
                        plDrawableResources* ptDrawableResource = &ptScene->sbtDrawableResources[uSelectedDrawable];
                        plTagComponent* ptTag = gptEcs->get_component(ptScene->ptComponentLibrary, gptEcs->get_ecs_type_key_tag(), ptDrawableResource->tEntity);

                        gptUI->separator_text("Object");
                        if(ptTag && ptTag->pcName)
                            gptUI->labeled_text("Name", "%s", ptTag->pcName);

                        gptUI->separator_text("Drawable");
                        gptUI->labeled_text("uDataOffset", "%u", ptDrawable->uDataOffset);
                        gptUI->labeled_text("uVertexOffset", "%u", ptDrawable->uVertexOffset);
                        gptUI->labeled_text("uMaterialIndex", "%u", ptDrawable->uMaterialIndex);
                        gptUI->labeled_text("uIndexOffset", "%u", ptDrawable->uIndexOffset);
                        gptUI->labeled_text("uTriangleCount", "%u", ptDrawable->uTriangleCount);
                        gptUI->labeled_text("uInstanceCount", "%u", ptDrawable->uInstanceCount);
                        gptUI->labeled_text("uTransformIndex", "%u", ptDrawable->uTransformIndex);
                        gptUI->labeled_text("uInstanceIndex", "%u", ptDrawable->uInstanceIndex);

                        gptUI->separator_text("Drawable Resources");
                        gptUI->labeled_text("uSubmeshIndex", "%u", ptDrawableResource->uSubmeshIndex);
                        gptUI->labeled_text("uSubmeshCount", "%u", ptDrawableResource->uSubmeshCount);
                        gptUI->labeled_text("uSkinIndex", "%u", ptDrawableResource->uSkinIndex);
                        gptUI->labeled_text("tEntity", "%u, %u", ptDrawableResource->tEntity.uIndex, ptDrawableResource->tEntity.uGeneration);
                        gptUI->labeled_text("Entity Count", "%u", pl_sb_size(ptDrawableResource->sbtEntities));
                    }
                    gptUI->end_child();
                }
                gptUI->end_window();
            }
        }

    }

    static const char* apcShaderDebugModeText[] = {
        "None",
        "Base Color",
        "Metallic",
        "Roughness",
        "Alpha",
        "Emissive",
        "Occlusion",
        "Shading Normal",
        "Texture Normal",
        "Geometry Normal",
        "Geometry Tangent",
        "Geometry Bitangent",
        "UV 0",
        "Clearcoat",
        "Clearcoat Roughness",
        "Clearcoat Normal",
        "Sheen Color",
        "Sheen Roughness",
        "Iridescence Factor",
        "Iridescence Thickness",
        "Anisotropy Strength",
        "Anisotropy Direction",
        "Transmission Strength",
        "Volume Thickness",
        "Diffuse Transmission Strength",
        "Diffuse Transmission Color",
        "Probe Selection",
        "Probe Visibility",
    };

    if(gptUI->begin_window("Renderer", &gptData->bShowTools, 0))
    {
        const float pfRatios[] = {1.0f};
        gptUI->layout_row(PL_UI_LAYOUT_ROW_TYPE_DYNAMIC, 0.0f, 1, pfRatios);

        gptUI->separator_text("Main Window");
        const plSwapchainInfo tSwapInfo = gptGfx->get_swapchain_info(gptStarter->get_swapchain());
        bool bVSync = tSwapInfo.bVSync;
        bool bMSAA = tSwapInfo.eSampleCount > 1;
        if(gptUI->checkbox("VSync", &bVSync))
        {
            if(bVSync) gptStarter->activate_vsync();
            else       gptStarter->deactivate_vsync();
        }
        if(gptGfx->get_device_info(gptData->ptDevice)->eMaxSampleCount > 1)
        {
            if(gptUI->checkbox("Main-window MSAA", &bMSAA))
            {
                if(bMSAA) gptStarter->activate_msaa();
                else      gptStarter->deactivate_msaa();
            }
        }
        else
            gptUI->text("Main-window MSAA unavailable on this device.");
        gptUI->labeled_text("Active samples", "%u", (uint32_t)tSwapInfo.eSampleCount);
        gptUI->text("MSAA applies to the main window, not offscreen scene rendering.");
        gptUI->separator_text("Scenes");

        for(uint32_t uSceneIndex = 0; uSceneIndex < pl_sb_size(gptData->sbptScenes); uSceneIndex++)
        {
            plScene* ptScene = gptData->sbptScenes[uSceneIndex];
            bool bReloadShaders = false;
            if(gptUI->tree_node_f("Scene: %u", PL_UI_TREE_NODE_FLAGS_DEFAULT_OPEN, uSceneIndex))
            {
                if(!(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_ACTIVE))
                    continue;

                gptUI->checkbox("Show Probes", &ptScene->bShowProbes);
                gptUI->checkbox("Show Probe Ranges", &ptScene->bShowProbeRange);
                if(ptScene->bShowProbes)
                {
                    gptUI->checkbox("Show Probe Lighting", &ptScene->bShowProbeLighting);
                    gptUI->slider_float("Probe Display Radius", &ptScene->fProbeDisplayRadius, 0.05f, 1.0f, 0);
                    gptUI->text("%s", ptScene->bShowProbeLighting ? "Diffuse spheres show SH lighting; amber samples are pending." : "Diffuse samples shown as position markers.");
                }
                gptUI->checkbox("Dynamic BVH", &ptScene->bDynamicBVH);
                gptUI->checkbox("Wireframe", &ptScene->bWireframe);


                gptUI->layout_static(0.0f, 200.0f, 1);

                if(gptUI->button("Reload Shaders"))
                    bReloadShaders = true;

                gptUI->layout_dynamic(0.0f, 1);

                bool abShaderDebugMode[PL_ARRAYSIZE(apcShaderDebugModeText)] = {0};
                abShaderDebugMode[ptScene->tShaderDebugMode] = true;
                if(gptUI->begin_combo("Shader Debug Mode", apcShaderDebugModeText[ptScene->tShaderDebugMode], PL_UI_COMBO_FLAGS_HEIGHT_REGULAR))
                {
                    plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);
                    for(uint32_t i = 0; i < PL_ARRAYSIZE(apcShaderDebugModeText); i++)
                    {
                        if(gptUI->selectable(apcShaderDebugModeText[i], &abShaderDebugMode[i], 0))
                        {
                            if(i == 0)
                                ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_SIMPLE;
                            else
                                ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_NONE;
                            ptScene->tShaderDebugMode = i;
                            gptUI->close_current_popup();
                            bReloadShaders = true;

                        }
                    }
                    gptUI->end_combo();
                }

                gptUI->separator_text("Probe Selection Table");
                if(ptScene->tShaderDebugMode == PL_SHADER_DEBUG_PROBE_VISIBILITY)
                    gptUI->text("First visibility volume: red = blocked, green = visible, blue = unavailable.");
                const plProbeSelectionTable* ptTable = &ptScene->tProbeSelections;
                gptUI->labeled_text("Local entries (latest frame)", "%u / %u", ptTable->uCount >= 3 ? ptTable->uCount - 3 : 0, PL_MAX_PROBE_SELECTION_INDEX - 2);
                gptUI->labeled_text("Peak local entries (scene lifetime)", "%u", ptTable->uPeakEntries);
                gptUI->labeled_text("Overflow requests (latest frame)", "%u", ptTable->uOverflowRequests);
                gptUI->labeled_text("Invalid requests (latest frame)", "%u", ptTable->uInvalidRequests);
                if(ptTable->uOverflowRequests || ptTable->uInvalidRequests)
                    gptUI->labeled_text("WARNING", "Some selections fell back; inspect magenta in Probe Selection mode.");
                if(ptScene->tShaderDebugMode == PL_SHADER_DEBUG_PROBE_SELECTION)
                {
                    gptUI->labeled_text("Colors", "Nearest local probe; gray = sky; black = no probes");
                    gptUI->labeled_text("Magenta", "Capacity overflow or invalid selection");
                }

                gptUI->separator_text("Tools");
                gptUI->checkbox("Drawables", &ptScene->bToolShowDrawables);



                gptUI->separator_text("Views");

                for(uint32_t uViewIndex = 0; uViewIndex < pl_sb_size(ptScene->sbptViews); uViewIndex++)
                {
                    plView* ptView = ptScene->sbptViews[uViewIndex];
                    if(gptUI->tree_node_f("View: %u", PL_UI_TREE_NODE_FLAGS_DEFAULT_OPEN, uViewIndex))
                    {
                        gptUI->checkbox("Show Origin", &ptView->bShowOrigin);
                        gptUI->checkbox("Show Grid", &ptView->bShowGrid);
                        gptUI->checkbox("Show Lights", &ptView->bDrawLightsDebug);
                        gptUI->checkbox("Show Bounding Boxes", &ptView->bDrawBoundingBoxesDebug);
                        gptUI->checkbox("Show Names", &ptView->bDrawObjectNames);
                        gptUI->checkbox("Show BVH", &ptView->bDrawBvhDebug);
                        gptUI->checkbox("Selected Bounding Box", &ptView->bShowSelectedBoundingBox);
                        gptUI->checkbox("Frustum Culling", &ptView->bFrustumCulling);
                        if(gptUI->checkbox("Freeze Culling", &ptView->bFrozenCamera))
                        {
                            if(ptView->bFrozenCamera)
                                ptView->bFreezeCameraNextFrame = true;
                        }
                        gptUI->slider_uint("Outline Width", &ptView->tOutline.uWidth, 2, 50, 0);
                        gptUI->tree_pop();
                    }
                }

                if(bReloadShaders)
                {
                    pl_renderer_editor_reload_scene_shaders(ptScene);
                }
                gptUI->tree_pop();
            }
        }



        gptUI->end_window();
    }
}

//-----------------------------------------------------------------------------
// [SECTION] frame begin
//-----------------------------------------------------------------------------

bool
pl_renderer_begin_frame(void)
{
    // Call after Starter has acquired a reusable graphics frame slot, before scene/view work.
    // Queued drawlist references and transient descriptors from the previous use are reset here.

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    for(uint32_t i = 0; i < pl_sb_size(gptData->sbptScenes); i++)
    {
        plScene* ptScene = gptData->sbptScenes[i];
        for(uint32_t j = 0; j < pl_sb_size(ptScene->sbptViews); j++)
        {
            pl_sb_reset(ptScene->sbptViews[j]->sbptQueuedDrawlists);
            pl_sb_reset(ptScene->sbptViews[j]->sbptQueuedOverlayDrawlists);
        }
    }

    plDevice* ptDevice = gptData->ptDevice;

    gptStage->flush();
    gptGfx->reset_bind_group_pool(gptData->aptTempGroupPools[gptGfx->get_current_frame_index()]);
    gptData->tCurrentDynamicDataBlock = gptGfx->allocate_dynamic_data_block(gptData->ptDevice);

    if(gptData->bShowTools)
        pl__renderer_draw_tools();

    // perform GPU buffer updates
    const uint32_t uFrameIdx = gptGfx->get_current_frame_index();

    // Discover decal materials before the existing material/texture upload pass.
    for(uint32_t i = 0; i < pl_sb_size(gptData->sbptScenes); i++)
    {
        if(gptData->sbptScenes[i]->tInternalFlags & PL_SCENE_INTERNAL_FLAG_ACTIVE)
            pl__renderer_prepare_decal_materials(gptData->sbptScenes[i]);
    }

    // Material & instance buffer updates overwrite GPU data that frames still in
    // flight may read, so wait for the GPU to go idle when either is pending.
    bool bFullFlushNeeded = false;

    for(uint32_t uSceneIndex = 0; uSceneIndex < pl_sb_size(gptData->sbptScenes); uSceneIndex++)
    {
        plScene* ptScene = gptData->sbptScenes[uSceneIndex];
        if(!(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_ACTIVE))
            continue;

        plRenderSettings* ptSettings = gptAsset->get_data(ptScene->tSettings);
        if(ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT)
        {
            if(!ptScene->bMultiViewport)
            {
                ptScene->bMultiViewport = true;
                ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;
            }
        }
        else if(ptScene->bMultiViewport)
        {
            ptScene->bMultiViewport = false;
            ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;
        }

        if(pl_sb_size(ptScene->sbtDirtyMaterials) > 0)
        {
            bFullFlushNeeded = true;
            break;
        }

        if(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY)
        {
            bFullFlushNeeded = true;
            break;
        }
    }

    // Materials and shadow-instance data are shared across frame slots; wait for
    // both timelines before overwriting them. Per-slot buffers alone do not need this drain.
    if(bFullFlushNeeded)
    {
        gptGfx->wait_semaphore(ptDevice, gptStarter->get_current_timeline_semaphore(), gptStarter->get_current_timeline_value());
        gptGfx->wait_semaphore(ptDevice, gptStarter->get_last_timeline_semaphore(), gptStarter->get_last_timeline_value());
    }

    for(uint32_t uSceneIndex = 0; uSceneIndex < pl_sb_size(gptData->sbptScenes); uSceneIndex++)
    {
        plScene* ptScene = gptData->sbptScenes[uSceneIndex];
        if(!(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_ACTIVE))
            continue;

        plRenderEnvironment* ptEnvironment = gptAsset->get_data(ptScene->tEnvironment);
        if(ptScene->tFlags & PL_RENDERER_SCENE_FLAGS_SKY_LUTS_DIRTY)
        {
            pl__renderer_scene_create_sky_luts_textures(ptScene);
            pl__renderer_scene_update_sky_luts_bindgroups(ptScene);
        }

        if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX && ptScene->tFlags & PL_RENDERER_SCENE_FLAGS_SKYBOX_DIRTY)
        {
            if(gptGfx->is_texture_valid(ptDevice, ptScene->tSkyboxTexture))
                gptGfx->queue_texture_for_deletion(ptDevice, ptScene->tSkyboxTexture);
            plTextureAsset* ptSkyboxTexture = gptAsset->get_data(ptEnvironment->tSkyboxTexture);
            pl__renderer_scene_load_skybox_from_panorama(ptScene, ptSkyboxTexture->pcSourceFile, ptEnvironment->uSkyboxResolution);
            ptScene->tFlags &= ~PL_RENDERER_SCENE_FLAGS_SKYBOX_DIRTY;
            ptScene->tFlags |= PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY;
        }
        

        if(pl_sb_size(ptScene->sbtDirtyMaterials) > 0)
        {
            PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "update material");

            const uint32_t uMaterialCount = pl_sb_size(ptScene->sbtDirtyMaterials);
            for(uint32_t i = 0; i < uMaterialCount; i++)
            {
                plAssetHandle tMaterial = ptScene->sbtDirtyMaterials[i];

                const plMaterial tSanitizedMaterial = gptMaterial->sanitize(*(plMaterial*)gptAsset->get_data(tMaterial));
                const plMaterial* ptMaterial = &tSanitizedMaterial;
                uint32_t uMaterialIndex = pl__renderer_get_or_create_material_slot(ptScene, tMaterial);

                plFreeListNode* ptNode = ptScene->sbptMaterialNodes[uMaterialIndex];

                plGpuMaterial tGPUMaterial = {0};
                tGPUMaterial.fMetallicFactor           = ptMaterial->fMetalness;
                tGPUMaterial.fRoughnessFactor          = ptMaterial->fRoughness;
                tGPUMaterial.tBaseColorFactor          = ptMaterial->tBaseColor;
                tGPUMaterial.tEmissiveFactor           = ptMaterial->tEmissiveColor;
                tGPUMaterial.fAlphaCutoff              = ptMaterial->fAlphaCutoff;
                tGPUMaterial.fClearcoatFactor          = ptMaterial->tClearcoat.fFactor;
                tGPUMaterial.fClearcoatRoughnessFactor = ptMaterial->tClearcoat.fRoughness;
                tGPUMaterial.fSheenRoughnessFactor     = ptMaterial->tSheen.fRoughness;
                tGPUMaterial.fNormalMapStrength        = ptMaterial->fNormalMapStrength;
                tGPUMaterial.fEmissiveStrength         = ptMaterial->fEmissiveStrength;
                tGPUMaterial.tSheenColorFactor         = ptMaterial->tSheen.tColor;
                tGPUMaterial.fIridescenceFactor        = ptMaterial->tIridescence.fFactor;
                tGPUMaterial.fIridescenceIor           = ptMaterial->tIridescence.fIor;
                tGPUMaterial.fIridescenceThicknessMin  = ptMaterial->tIridescence.fThicknessMin;
                tGPUMaterial.fIridescenceThicknessMax  = ptMaterial->tIridescence.fThicknessMax;
                tGPUMaterial.tAnisotropy.x             = cosf(ptMaterial->tAnisotropy.fRotation);
                tGPUMaterial.tAnisotropy.y             = sinf(ptMaterial->tAnisotropy.fRotation);
                tGPUMaterial.tAnisotropy.z             = ptMaterial->tAnisotropy.fStrength;
                tGPUMaterial.fOcclusionStrength        = ptMaterial->fOcclusionStrength;
                tGPUMaterial.eAlphaMode                = ptMaterial->eAlphaMode;
                tGPUMaterial.iMaterialFlags            = ptMaterial->eFlags;
                if(ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER)
                    tGPUMaterial.iMaterialFlags |= PL_MATERIAL_SHADER_FLAG_WATER;
                pl__ocean_update_material(ptScene, tMaterial, ptMaterial, &tGPUMaterial.tWater);
                const plMaterialWater tWater = ptMaterial->tWater;
                tGPUMaterial.tWater.tSwell0 = (plVec4){tWater.fAmplitude0, tWater.fWavelength0, tWater.fSpeed0, tWater.fHeading0};
                tGPUMaterial.tWater.tSwell1 = (plVec4){tWater.fAmplitude1, tWater.fWavelength1, tWater.fSpeed1, tWater.fHeading1};
                tGPUMaterial.tWater.tDetail = (plVec4){tWater.fDetailScale, tWater.fDetailSpeed, tWater.fFoamSpeed, tWater.fFoamScale};
                tGPUMaterial.tWater.tShore = (plVec4){tWater.fShoreStrength, tWater.fShoreDepth, tWater.fShoreRayStart, tWater.fShoreRayEnd};
                tGPUMaterial.tWater.tCaps = (plVec4){tWater.fWhitecapStrength, tWater.fCrestStart, tWater.fCrestFull, tWater.fSlopeStart};
                tGPUMaterial.tWater.tAppearance = (plVec4){tWater.fSlopeFull, tWater.fMinRoughness, tWater.fFoamRoughness, tWater.fFoamNormalFlatten};
                tGPUMaterial.tWater.tAbsorption = (plVec4){tWater.fAbsorptionRed, tWater.fAbsorptionGreen, tWater.fAbsorptionBlue, tWater.fAbsorptionDistance};
                tGPUMaterial.tWater.tScattering = (plVec4){tWater.fScatteringRed, tWater.fScatteringGreen, tWater.fScatteringBlue, tWater.fScatteringStrength};
                tGPUMaterial.tWater.tDistortion = (plVec4){tWater.fDistortionStrength, tWater.fMaxDistortionPixels, 0.0f, 0.0f};
                tGPUMaterial.tWater.tOptics = (plVec4){tWater.fMaxPath, tWater.fScatteringDirection, tWater.fEdgeFade, tWater.fIntersectionFade};
                tGPUMaterial.tWater.tFoamColorDebug = (plVec4){tWater.fFoamRed, tWater.fFoamGreen, tWater.fFoamBlue, tWater.fDebugView};
                tGPUMaterial.fTransmissionFactor       = ptMaterial->tTransmission.fFactor;
                tGPUMaterial.fThickness                = ptMaterial->tVolume.fThickness;
                tGPUMaterial.fAttenuationDistance      = ptMaterial->tVolume.fAttenuationDistance;
                tGPUMaterial.tAttenuationColor         = ptMaterial->tVolume.tAttenuationColor;
                tGPUMaterial.fDispersion               = ptMaterial->tDispersion.fDispersion;
                tGPUMaterial.fIor                      = ptMaterial->fIor;
                tGPUMaterial.fDiffuseTransmission      = ptMaterial->tDiffuseTransmission.fFactor;
                tGPUMaterial.tDiffuseTransmissionColor = ptMaterial->tDiffuseTransmission.tColor;

                const int iDummyIndex = (int)pl__renderer_get_bindless_texture_index(ptScene, gptData->tDummyTexture);
                for(uint32_t uTextureIndex = 0; uTextureIndex < PL_MATERIAL_TEXTURE_SLOT_COUNT; uTextureIndex++)
                {
                    tGPUMaterial.aiTextureUVSet[uTextureIndex] = (int)ptMaterial->atTextures[uTextureIndex].uUVSet;

                    // UV transform: translation * rotation * scale (stored in a mat4 for alignment)
                    const float fSin = sinf(ptMaterial->atTextures[uTextureIndex].fRotation);
                    const float fCos = cosf(ptMaterial->atTextures[uTextureIndex].fRotation);
                    plMat3 tRotation = pl_create_mat3_diag(fCos, fCos, 1.0f);
                    tRotation.x12 = fSin;
                    tRotation.x21 = -fSin;

                    const plMat3 tScale = pl_create_mat3_diag(ptMaterial->atTextures[uTextureIndex].tScale.x, ptMaterial->atTextures[uTextureIndex].tScale.y, 1.0f);

                    plMat3 tTranslation = pl_create_mat3_diag(1.0f, 1.0f, 1.0f);
                    tTranslation.x13 = ptMaterial->atTextures[uTextureIndex].tOffset.x;
                    tTranslation.x23 = ptMaterial->atTextures[uTextureIndex].tOffset.y;

                    plMat3 tTransform = pl_mul_mat3(&tRotation, &tScale);
                    tTransform = pl_mul_mat3(&tTranslation, &tTransform);
                    plMat4 tFinalTransform = pl_identity_mat4();
                    memcpy(&tFinalTransform.col[0], &tTransform.col[0], sizeof(plVec3));
                    memcpy(&tFinalTransform.col[1], &tTransform.col[1], sizeof(plVec3));
                    memcpy(&tFinalTransform.col[2], &tTransform.col[2], sizeof(plVec3));

                    tGPUMaterial.atTextureTransforms[uTextureIndex] = tFinalTransform;

                    if(gptAsset->is_valid(ptMaterial->atTextures[uTextureIndex].tTexture))
                    {
                        plTextureAsset* ptTextureAsset = gptAsset->get_data(ptMaterial->atTextures[uTextureIndex].tTexture);
                        plResourceHandle tTextureResource = gptResource->load(ptTextureAsset->pcSourceFile, PL_RESOURCE_LOAD_FLAG_BLOCK_COMPRESSED);
                        plTextureHandle tValidTexture = gptResource->get_texture(tTextureResource);
                        tGPUMaterial.aiTextureIndices[uTextureIndex] = (int)pl__renderer_get_bindless_texture_index(ptScene, tValidTexture);
                        tGPUMaterial.iTextureMappingFlags |= 1 << uTextureIndex;
                    }
                    else
                    {
                        tGPUMaterial.aiTextureIndices[uTextureIndex] = iDummyIndex;
                    }
                }

                gptStage->stage_buffer_upload(ptScene->tMaterialDataBuffer,
                    ptNode->uOffset,
                    &tGPUMaterial,
                    sizeof(plGpuMaterial));


                if(ptMaterial->eFlags & PL_MATERIAL_FLAG_SHEEN)
                    ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_SHEEN_REQUIRED;

                if(ptMaterial->eFlags & PL_MATERIAL_FLAG_TRANSMISSION || ptMaterial->eFlags & PL_MATERIAL_FLAG_VOLUME || ptMaterial->eFlags & PL_MATERIAL_FLAG_DIFFUSE_TRANSMISSION)
                    ptScene->tInternalFlags |= PL_SCENE_INTERNAL_FLAG_TRANSMISSION_REQUIRED;

                gptStage->flush();
            }
            pl_sb_reset(ptScene->sbtDirtyMaterials);
            PL_PROFILE_END_SAMPLE(gptProfile, 0);
        }

        if(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_OBJECT_COUNT_DIRTY)
        {
            ptScene->tInternalFlags &= ~PL_SCENE_INTERNAL_FLAG_OBJECT_COUNT_DIRTY;

            // free CPU buffers (keep drawable list since it contains per-drawable metadata like material index and mesh info)
            pl_sb_free(ptScene->sbtVertexPosBuffer);
            pl_sb_free(ptScene->sbtVertexDataBuffer);
            pl_sb_free(ptScene->sbuIndexBuffer);
            pl_sb_free(ptScene->sbtSkinVertexDataBuffer);
        }

        if(ptScene->tInternalFlags & PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY)
        {
            pl__renderer_update_instance_buffer(ptScene);
            ptScene->tInternalFlags &= ~PL_SCENE_INTERNAL_FLAG_INSTANCE_BUFFER_DIRTY;
        }

        for(uint32_t uViewIndex = 0; uViewIndex < pl_sb_size(ptScene->sbptViews); uViewIndex++)
        {
            plView* ptView = ptScene->sbptViews[uViewIndex];

            if(ptScene->tFlags & PL_RENDERER_SCENE_FLAGS_SKY_LUTS_DIRTY)
            {
                pl__renderer_view_create_sky_luts_textures(ptView);
                pl__renderer_view_update_sky_luts_bindgroups(ptView);
            }

            // this frame slot's pick pass has finished on the GPU; read its result
            if(ptView->tPicking.abReadbackPending[uFrameIdx])
            {
                PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, "Picking Retrieval");
                
                plBuffer* ptPickBuffer = gptGfx->get_buffer(ptDevice, ptView->tPicking.atReadbackBuffers[uFrameIdx]);
                const uint32_t uNewID = *(uint32_t*)ptPickBuffer->tMemoryAllocation.pHostMapped;
                plEntity tNewEntity = gptEcs->get_current_entity(ptScene->ptComponentLibrary, (plEntity){.uIndex = uNewID});
                ptView->tPicking.tHoveredEntity = tNewEntity;

                ptView->tPicking.abReadbackPending[uFrameIdx] = false;
                ptView->tPicking.abResultReady[uFrameIdx] = true;
                memset(ptPickBuffer->tMemoryAllocation.pHostMapped, 0, sizeof(uint32_t) * 2);
        
                PL_PROFILE_END_SAMPLE(gptProfile, 0);
            }
        }

        ptScene->tFlags &= ~PL_RENDERER_SCENE_FLAGS_SKY_LUTS_DIRTY;
    }

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return true;
}

//-----------------------------------------------------------------------------
// [SECTION] drawlist queues & view output
//-----------------------------------------------------------------------------

plDrawList3D*
pl_renderer_debug_get_drawlist(plView* ptView)
{
    return ptView->pt3DDrawList;
}

plDrawList3D*
pl_renderer_editor_get_gizmo_drawlist(plView* ptView)
{
    return ptView->pt3DGizmoDrawList;
}

void
pl_renderer_queue_drawlist(plView* ptView, plDrawList3D* ptDrawlist, bool bOverlay)
{
    if(!ptView || !ptDrawlist)
        return;
    if(bOverlay)
        pl_sb_push(ptView->sbptQueuedOverlayDrawlists, ptDrawlist);
    else
        pl_sb_push(ptView->sbptQueuedDrawlists, ptDrawlist);
}

plBindGroupHandle
pl_renderer_get_view_color_bind_group(plView* ptView, plVec2* ptMaxUVOut)
{
    if(ptMaxUVOut)
    {
        plTexture* ptTexture = gptGfx->get_texture(gptData->ptDevice, ptView->tFinalTexture);
        *ptMaxUVOut = (plVec2){ptView->tTargetSize.x / ptTexture->tDesc.tDimensions.x, ptView->tTargetSize.y / ptTexture->tDesc.tDimensions.y};
    }
    return ptView->tFinalTextureBG;
}

//-----------------------------------------------------------------------------
// [SECTION] asset serialization
//-----------------------------------------------------------------------------

static bool
pl__renderer_serialize_environment(const char* pcName, const void* pEnvironment, plAssetEncoding eEncoding)
{
    if(eEncoding == PL_ASSET_ENCODING_BINARY)
        return false;

    const plRenderEnvironment* ptEnvironment = pEnvironment;
    const char* pcMode = NULL;
    switch(ptEnvironment->eMode)
    {
        case PL_RENDERER_SKY_MODE_NONE:      pcMode = "none"; break;
        case PL_RENDERER_SKY_MODE_SKYBOX:    pcMode = "skybox"; break;
        case PL_RENDERER_SKY_MODE_REALISTIC: pcMode = "realistic"; break;
        default: return false;
    }

    plJsonObject* ptRoot = gptJson->new_root_object("root");
    gptJson->add_string_member(ptRoot, "format", "plenvironment");
    gptJson->add_uint32_member(ptRoot, "version", 1);

    plJsonObject* ptSun = gptJson->add_member(ptRoot, "sun");
    gptJson->add_float_array(ptSun, "color", ptEnvironment->tSunColor.d, 3);
    gptJson->add_float_array(ptSun, "direction", ptEnvironment->tSunDirection.d, 3);
    gptJson->add_float_member(ptSun, "intensity", ptEnvironment->fSunIntensity);
    gptJson->add_bool_member(ptSun, "cast_shadows", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_SHADOWS);
    gptJson->add_bool_member(ptSun, "contact_shadows", !(ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_NO_CONTACT_SHADOWS));
    gptJson->add_bool_member(ptSun, "show_visualizer", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_SHOW_VISUALIZER);
    gptJson->add_bool_member(ptSun, "debug_cascades", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_DEBUG_CASCADES);

    plJsonObject* ptSky = gptJson->add_member(ptRoot, "sky");
    gptJson->add_string_member(ptSky, "mode", pcMode);
    if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX)
    {
        plJsonObject* ptSkybox = gptJson->add_member(ptSky, "skybox");
        const char* pcTexture = gptAsset->get_path(ptEnvironment->tSkyboxTexture);
        gptJson->add_string_member(ptSkybox, "texture", pcTexture ? pcTexture : "");
        gptJson->add_uint32_member(ptSkybox, "resolution", ptEnvironment->uSkyboxResolution);
    }
    else if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
    {
        plJsonObject* ptRealistic = gptJson->add_member(ptSky, "realistic");
        gptJson->add_float_member(ptRealistic, "atmosphere_scale", ptEnvironment->fAtmosphereConversion);
        gptJson->add_float_member(ptRealistic, "sun_radius", ptEnvironment->fSunRadius);
        gptJson->add_float_member(ptRealistic, "planet_radius", ptEnvironment->fPlanetRadius);
        gptJson->add_float_member(ptRealistic, "atmosphere_height", ptEnvironment->fAtmosphereHeight);
        gptJson->add_float_member(ptRealistic, "mie_scattering", ptEnvironment->fScatteringMieGround);
        gptJson->add_float_member(ptRealistic, "mie_extinction", ptEnvironment->fExtinctionMieGround);
        gptJson->add_float_member(ptRealistic, "mie_exponent", ptEnvironment->fMieScatteringExponent);
        gptJson->add_float_array(ptRealistic, "rayleigh_scattering", ptEnvironment->tScatteringRayleighGround.d, 3);
        gptJson->add_float_array(ptRealistic, "rayleigh_extinction", ptEnvironment->tExtinctionRayleighGround.d, 3);
        gptJson->add_float_array(ptRealistic, "ozone_extinction", ptEnvironment->tOzoneExtinction.d, 3);
        gptJson->add_bool_member(ptRealistic, "multiscatter", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_MULTISCATTER);

        plJsonObject* ptNight = gptJson->add_member(ptRealistic, "night");
        gptJson->add_bool_member(ptNight, "enabled", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_NIGHT_SKY);
        gptJson->add_float_member(ptNight, "star_intensity", ptEnvironment->fStarIntensity);
        gptJson->add_float_member(ptNight, "star_rotation", ptEnvironment->fStarRotation);
        gptJson->add_float_member(ptNight, "moon_phase", ptEnvironment->fMoonPhase);
        gptJson->add_float_member(ptNight, "moon_intensity", ptEnvironment->fMoonIntensity);
        gptJson->add_float_member(ptNight, "moon_radius", ptEnvironment->fMoonRadius);
        gptJson->add_bool_member(ptNight, "moonlight_enabled", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_MOONLIGHT);
        gptJson->add_float_member(ptNight, "moonlight_intensity", ptEnvironment->fMoonlightIntensity);
        gptJson->add_float_array(ptNight, "moonlight_color", ptEnvironment->tMoonlightColor.d, 3);

        plJsonObject* ptClouds = gptJson->add_member(ptRealistic, "clouds");
        gptJson->add_bool_member(ptClouds, "enabled", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_CLOUDS);
        gptJson->add_float_member(ptClouds, "multiple_scattering", ptEnvironment->fCloudMultiScatter);
        gptJson->add_float_member(ptClouds, "temporal_blend", ptEnvironment->fCloudTemporalBlend);
        gptJson->add_float_member(ptClouds, "coverage", ptEnvironment->fCloudCoverage);
        gptJson->add_float_member(ptClouds, "base_height", ptEnvironment->fCloudBaseHeight);
        gptJson->add_float_member(ptClouds, "thickness", ptEnvironment->fCloudThickness);
        gptJson->add_float_member(ptClouds, "extinction", ptEnvironment->fCloudExtinction);
        gptJson->add_float_member(ptClouds, "scale", ptEnvironment->fCloudScale);
        gptJson->add_float_array(ptClouds, "wind", ptEnvironment->tCloudWind.d, 2);
        gptJson->add_uint32_member(ptClouds, "steps", ptEnvironment->uCloudSteps);
        gptJson->add_uint32_member(ptClouds, "resolution_divisor", ptEnvironment->uCloudResolutionDivisor);

        plJsonObject* ptAerial = gptJson->add_member(ptRealistic, "aerial_perspective");
        gptJson->add_bool_member(ptAerial, "enabled", ptEnvironment->eFlags & PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE);
        gptJson->add_float_member(ptAerial, "max_distance", ptEnvironment->fMaxAerialDistance);
        gptJson->add_float_member(ptAerial, "depth_exponent", ptEnvironment->fAerialDepthExponent);
        gptJson->add_uint32_member(ptAerial, "samples_per_slice", ptEnvironment->uAerialSamplesPerSlice);
    }

    uint32_t uBufferSize = 0;
    gptJson->write(ptRoot, NULL, &uBufferSize);
    char* pcBuffer = PL_ALLOC(uBufferSize);
    gptJson->write(ptRoot, pcBuffer, &uBufferSize);

    gptVfs->register_file(pcName, false);
    plVfsFileHandle tFileHandle = gptVfs->open_file(pcName, PL_VFS_FILE_MODE_WRITE);
    bool bResult = false;
    if(gptVfs->is_file_valid(tFileHandle))
    {
        bResult = gptVfs->write_file(tFileHandle, pcBuffer, uBufferSize) == uBufferSize;
        gptVfs->close_file(tFileHandle);
    }
    PL_FREE(pcBuffer);
    gptJson->unload(&ptRoot);
    return bResult;
}

static bool
pl__renderer_deserialize_environment(const char* pcName, void* pEnvironment)
{
    plRenderEnvironment* ptEnvironment = pEnvironment;
    ptEnvironment->eFlags &= ~(PL_RENDERER_SKY_FLAGS_NO_CONTACT_SHADOWS | PL_RENDERER_SKY_FLAGS_CLOUDS);
    // Defaults for environments authored before clouds were available.
    ptEnvironment->fCloudMultiScatter = 1.0f;
    ptEnvironment->fCloudTemporalBlend = 0.9f;
    ptEnvironment->fCloudCoverage = 0.55f;
    ptEnvironment->fCloudBaseHeight = 1.5f;
    ptEnvironment->fCloudThickness = 2.5f;
    ptEnvironment->fCloudExtinction = 12.0f;
    ptEnvironment->fCloudScale = 0.65f;
    ptEnvironment->tCloudWind = (plVec2){0.01f, 0.003f};
    ptEnvironment->uCloudSteps = 64;
    ptEnvironment->uCloudResolutionDivisor = 2;

    // Existing realistic environments gain a night sky without asset migration.
    ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_NIGHT_SKY;
    ptEnvironment->fStarIntensity = 1.0f;
    ptEnvironment->fStarRotation = 0.0f;
    ptEnvironment->fMoonPhase = 0.5f;
    ptEnvironment->fMoonIntensity = 1.0f;
    ptEnvironment->fMoonRadius = 0.01356f;
    ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_MOONLIGHT;
    ptEnvironment->fMoonlightIntensity = 0.03f;
    ptEnvironment->tMoonlightColor = (plVec3){0.9f, 0.93f, 1.0f};


    if(!gptVfs->does_file_exist(pcName))
        return false;

    plVfsFileHandle tFileHandle = gptVfs->open_file(pcName, PL_VFS_FILE_MODE_READ);

    plAssetFileHeader tAssetHeader = {0};
    gptVfs->read_file_stream(tFileHandle, sizeof(plAssetFileHeader), 1, &tAssetHeader);

    if(tAssetHeader.uMagic == PL_ASSET_MAGIC)
    {
        PL_ASSERT(false && "binary environment serialization not implemented");
    }
    else // json
    {
        char acTempBuffer[256] = {0};

        gptVfs->set_file_stream_position(tFileHandle, 0);
        size_t szJsonFileSize = gptVfs->get_file_size_str(pcName);
        uint8_t* puFileBuffer = (uint8_t*)PL_ALLOC(szJsonFileSize + 1);
        memset(puFileBuffer, 0, szJsonFileSize + 1);
        
        gptVfs->read_file(tFileHandle, puFileBuffer, &szJsonFileSize);

        plJsonObject* ptRoot = NULL;
        gptJson->load((const char*)puFileBuffer, &ptRoot);

        plJsonObject* ptJsonSun = gptJson->member(ptRoot, "sun");
        if(ptJsonSun)
        {
            ptEnvironment->eFlags &= ~(PL_RENDERER_SKY_FLAGS_SHOW_VISUALIZER | PL_RENDERER_SKY_FLAGS_DEBUG_CASCADES);
            if(gptJson->bool_member(ptJsonSun, "show_visualizer", false))
                ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_SHOW_VISUALIZER;
            if(gptJson->bool_member(ptJsonSun, "debug_cascades", false))
                ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_DEBUG_CASCADES;
            gptJson->float_array_member(ptJsonSun, "color", ptEnvironment->tSunColor.d, NULL);
            gptJson->float_array_member(ptJsonSun, "direction", ptEnvironment->tSunDirection.d, NULL);
            ptEnvironment->fSunIntensity = gptJson->float_member(ptJsonSun, "intensity", 1.0f);
            if(!gptJson->bool_member(ptJsonSun, "contact_shadows", true))
                ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_NO_CONTACT_SHADOWS;
            if(gptJson->bool_member(ptJsonSun, "cast_shadows", false))
            {
                ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_SHADOWS;
            }
            else
            {
                ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_SHADOWS;
            }
        }

        plJsonObject* ptJsonSky = gptJson->member(ptRoot, "sky");
        if(ptJsonSky)
        {
            gptJson->string_member(ptJsonSky, "mode", acTempBuffer, 256);
            if     (acTempBuffer[0] == 's') ptEnvironment->eMode = PL_RENDERER_SKY_MODE_SKYBOX;
            else if(acTempBuffer[0] == 'r') ptEnvironment->eMode = PL_RENDERER_SKY_MODE_REALISTIC;
            else if(acTempBuffer[0] == 'n') ptEnvironment->eMode = PL_RENDERER_SKY_MODE_NONE;

            if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_SKYBOX)
            {
                plJsonObject* ptJsonSkybox = gptJson->member(ptJsonSky, "skybox");
                if(ptJsonSkybox)
                {
                    gptJson->string_member(ptJsonSkybox, "texture", acTempBuffer, 256);
                    ptEnvironment->tSkyboxTexture = gptAsset->load(acTempBuffer);
                    ptEnvironment->uSkyboxResolution = gptJson->uint32_member(ptJsonSkybox, "resolution", 1024);
                }
            }
            else if(ptEnvironment->eMode == PL_RENDERER_SKY_MODE_REALISTIC)
            {
                plJsonObject* ptJsonRealistic = gptJson->member(ptJsonSky, "realistic");
                if(ptJsonRealistic)
                {
                    ptEnvironment->fAtmosphereConversion = gptJson->float_member(ptJsonRealistic, "atmosphere_scale", 0.001f);
                    ptEnvironment->fSunRadius = gptJson->float_member(ptJsonRealistic, "sun_radius", 0.00465f);
                    ptEnvironment->fPlanetRadius = gptJson->float_member(ptJsonRealistic, "planet_radius", 6371.0f);
                    ptEnvironment->fAtmosphereHeight = gptJson->float_member(ptJsonRealistic, "atmosphere_height", 100.0f);

                    ptEnvironment->fScatteringMieGround = gptJson->float_member(ptJsonRealistic, "mie_scattering", 0.006f);
                    ptEnvironment->fExtinctionMieGround = gptJson->float_member(ptJsonRealistic, "mie_extinction", 0.00666f);
                    ptEnvironment->fMieScatteringExponent = gptJson->float_member(ptJsonRealistic, "mie_exponent", 0.76f);

                    gptJson->float_array_member(ptJsonRealistic, "rayleigh_scattering", ptEnvironment->tScatteringRayleighGround.d, NULL);
                    gptJson->float_array_member(ptJsonRealistic, "rayleigh_extinction", ptEnvironment->tExtinctionRayleighGround.d, NULL);
                    gptJson->float_array_member(ptJsonRealistic, "ozone_extinction", ptEnvironment->tOzoneExtinction.d, NULL);

                    if(gptJson->bool_member(ptJsonRealistic, "multiscatter", true))
                    {
                        ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_MULTISCATTER;
                    }
                    else
                    {
                        ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_MULTISCATTER;
                    }
                    
                    plJsonObject* ptJsonNight = gptJson->member(ptJsonRealistic, "night");
                    if(ptJsonNight)
                    {
                        if(!gptJson->bool_member(ptJsonNight, "enabled", true))
                            ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_NIGHT_SKY;
                        ptEnvironment->fStarIntensity = gptJson->float_member(ptJsonNight, "star_intensity", 1.0f);
                        ptEnvironment->fStarRotation = gptJson->float_member(ptJsonNight, "star_rotation", 0.0f);
                        ptEnvironment->fMoonPhase = gptJson->float_member(ptJsonNight, "moon_phase", 0.5f);
                        ptEnvironment->fMoonIntensity = gptJson->float_member(ptJsonNight, "moon_intensity", 1.0f);
                        ptEnvironment->fMoonRadius = gptJson->float_member(ptJsonNight, "moon_radius", 0.01356f);
                        if(!gptJson->bool_member(ptJsonNight, "moonlight_enabled", true))
                            ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_MOONLIGHT;
                        ptEnvironment->fMoonlightIntensity = gptJson->float_member(ptJsonNight, "moonlight_intensity", 0.03f);
                        gptJson->float_array_member(ptJsonNight, "moonlight_color", ptEnvironment->tMoonlightColor.d, NULL);
                    }

                    plJsonObject* ptJsonClouds = gptJson->member(ptJsonRealistic, "clouds");
                    if(ptJsonClouds)
                    {
                        if(gptJson->bool_member(ptJsonClouds, "enabled", false))
                            ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_CLOUDS;
                        else
                            ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_CLOUDS;
                        ptEnvironment->fCloudMultiScatter = gptJson->float_member(ptJsonClouds, "multiple_scattering", 1.0f);
                        ptEnvironment->fCloudTemporalBlend = gptJson->float_member(ptJsonClouds, "temporal_blend", 0.9f);
                        ptEnvironment->fCloudCoverage = gptJson->float_member(ptJsonClouds, "coverage", 0.55f);
                        ptEnvironment->fCloudBaseHeight = gptJson->float_member(ptJsonClouds, "base_height", 1.5f);
                        ptEnvironment->fCloudThickness = gptJson->float_member(ptJsonClouds, "thickness", 2.5f);
                        ptEnvironment->fCloudExtinction = gptJson->float_member(ptJsonClouds, "extinction", 12.0f);
                        ptEnvironment->fCloudScale = gptJson->float_member(ptJsonClouds, "scale", 0.65f);
                        gptJson->float_array_member(ptJsonClouds, "wind", ptEnvironment->tCloudWind.d, NULL);
                        ptEnvironment->uCloudSteps = gptJson->uint32_member(ptJsonClouds, "steps", 64);
                        ptEnvironment->uCloudResolutionDivisor = gptJson->uint32_member(ptJsonClouds, "resolution_divisor", 2);
                    }

                    plJsonObject* ptJsonAerial = gptJson->member(ptJsonRealistic, "aerial_perspective");
                    if(ptJsonAerial)
                    {
                        ptEnvironment->fMaxAerialDistance = gptJson->float_member(ptJsonAerial, "max_distance", 10.0f);
                        ptEnvironment->fAerialDepthExponent = gptJson->float_member(ptJsonAerial, "depth_exponent", 2.0f);
                        ptEnvironment->uAerialSamplesPerSlice = gptJson->uint32_member(ptJsonAerial, "samples_per_slice", 8);

                        if(gptJson->bool_member(ptJsonAerial, "enabled", true))
                        {
                            ptEnvironment->eFlags |= PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE;
                        }
                        else
                        {
                            ptEnvironment->eFlags &= ~PL_RENDERER_SKY_FLAGS_AERIAL_PERSPECTIVE;
                        }
                    }
                }
            }
        }
        gptJson->unload(&ptRoot);
        PL_FREE(puFileBuffer);
    }

    gptVfs->close_file(tFileHandle);
    return true;
}

static bool
pl__renderer_serialize_settings(const char* pcName, const void* pSettings, plAssetEncoding eEncoding)
{
    if(eEncoding == PL_ASSET_ENCODING_BINARY) return false;
    const plRenderSettings* ptSettings = pSettings;
    plJsonObject* ptRoot = gptJson->new_root_object("root");
    gptJson->add_string_member(ptRoot, "format", "plrenderer");
    gptJson->add_uint32_member(ptRoot, "version", 1);

    plJsonObject* ptLighting = gptJson->add_member(ptRoot, "lighting");
    gptJson->add_bool_member(ptLighting, "image_based", ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED);
    gptJson->add_bool_member(ptLighting, "normal_mapping", ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NORMAL_MAPPING);
    gptJson->add_bool_member(ptLighting, "punctual_lights", ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS);
    gptJson->add_bool_member(ptLighting, "shadows", !(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_SHADOWS));
    gptJson->add_bool_member(ptLighting, "diffuse_probes", !(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_DIFFUSE_PROBES));
    gptJson->add_bool_member(ptLighting, "reflection_probes", !(ptSettings->tLighting.tFlags & PL_RENDERER_LIGHTING_FLAGS_NO_REFLECTION_PROBES));

    plJsonObject* ptSky = gptJson->add_member(ptRoot, "sky");
    gptJson->add_float_array(ptSky, "sky_lut_resolution", ptSettings->tSky.tSkyLutResolution.d, 2);
    gptJson->add_float_array(ptSky, "transmission_lut_resolution", ptSettings->tSky.tTransmissionLutResolution.d, 2);
    gptJson->add_float_array(ptSky, "multiscatter_lut_resolution", ptSettings->tSky.tMultiscatterLutResolution.d, 2);
    gptJson->add_float_array(ptSky, "aerial_lut_resolution", ptSettings->tSky.tAerialLutResolution.d, 3);

    plJsonObject* ptShadows = gptJson->add_member(ptRoot, "shadows");
    gptJson->add_float_member(ptShadows, "max_range", ptSettings->tShadows.fMaxShadowRange);
    gptJson->add_float_member(ptShadows, "constant_bias", ptSettings->tShadows.fConstantDepthBias);
    gptJson->add_float_member(ptShadows, "slope_bias", ptSettings->tShadows.fSlopeDepthBias);
    gptJson->add_uint32_member(ptShadows, "resolution", ptSettings->tShadows.uShadowResolution);
    gptJson->add_uint32_member(ptShadows, "cascade_count", ptSettings->tShadows.uShadowCascadeCount);
    gptJson->add_float_member(ptShadows, "contact_length", ptSettings->tShadows.fContactShadowLength);
    gptJson->add_float_member(ptShadows, "contact_thickness", ptSettings->tShadows.fContactShadowThickness);
    gptJson->add_float_member(ptShadows, "contact_bias", ptSettings->tShadows.fContactShadowBias);
    gptJson->add_uint32_member(ptShadows, "contact_steps", ptSettings->tShadows.uContactShadowSteps);
    gptJson->add_bool_member(ptShadows, "contact_shadows", ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_CONTACT);
    gptJson->add_bool_member(ptShadows, "pcf", ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_PCF);
    gptJson->add_bool_member(ptShadows, "multiviewport", ptSettings->tShadows.tFlags & PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT);

    plJsonObject* ptFXAA = gptJson->add_member(ptRoot, "fxaa");
    gptJson->add_bool_member(ptFXAA, "enabled", ptSettings->bFXAAEnabled);

    plJsonObject* ptAO = gptJson->add_member(ptRoot, "ambient_occlusion");
    gptJson->add_float_member(ptAO, "radius", ptSettings->tAO.fRadius);
    gptJson->add_float_member(ptAO, "strength", ptSettings->tAO.fStrength);
    gptJson->add_float_member(ptAO, "bias", ptSettings->tAO.fBias);

    plJsonObject* ptSSGI = gptJson->add_member(ptRoot, "ssgi");
    gptJson->add_bool_member(ptSSGI, "enabled", ptSettings->tSSGI.bEnabled);
    gptJson->add_float_member(ptSSGI, "strength", ptSettings->tSSGI.fStrength);
    gptJson->add_float_member(ptSSGI, "radius", ptSettings->tSSGI.fRadius);
    gptJson->add_float_member(ptSSGI, "thickness", ptSettings->tSSGI.fThickness);
    gptJson->add_uint32_member(ptSSGI, "ray_count", ptSettings->tSSGI.uRayCount);
    gptJson->add_uint32_member(ptSSGI, "step_count", ptSettings->tSSGI.uStepCount);

    plJsonObject* ptBloom = gptJson->add_member(ptRoot, "bloom");
    gptJson->add_float_member(ptBloom, "radius", ptSettings->tBloom.fRadius);
    gptJson->add_float_member(ptBloom, "strength", ptSettings->tBloom.fStrength);
    gptJson->add_uint32_member(ptBloom, "chain_length", ptSettings->tBloom.uChainLength);
    gptJson->add_bool_member(ptBloom, "enabled", ptSettings->tBloom.tFlags & PL_RENDERER_BLOOM_FLAGS_ACTIVE);

    plJsonObject* ptFog = gptJson->add_member(ptRoot, "fog");
    gptJson->add_bool_member(ptFog, "enabled", ptSettings->tFog.tFlags & PL_RENDERER_FOG_FLAGS_ACTIVE);
    gptJson->add_float_member(ptFog, "start", ptSettings->tFog.fStart);
    gptJson->add_float_member(ptFog, "cutoff_distance", ptSettings->tFog.fCutOffDistance);
    gptJson->add_float_array(ptFog, "color", ptSettings->tFog.tColor.d, 3);
    gptJson->add_float_member(ptFog, "density", ptSettings->tFog.fDensity);
    gptJson->add_float_member(ptFog, "height", ptSettings->tFog.fHeight);
    gptJson->add_float_member(ptFog, "max_opacity", ptSettings->tFog.fMaxOpacity);
    gptJson->add_float_member(ptFog, "height_falloff", ptSettings->tFog.fHeightFalloff);

    plJsonObject* ptTonemap = gptJson->add_member(ptRoot, "tonemap");
    gptJson->add_float_member(ptTonemap, "exposure", ptSettings->tTonemap.fExposure);
    gptJson->add_float_member(ptTonemap, "brightness", ptSettings->tTonemap.fBrightness);
    gptJson->add_float_member(ptTonemap, "contrast", ptSettings->tTonemap.fContrast);
    gptJson->add_float_member(ptTonemap, "saturation", ptSettings->tTonemap.fSaturation);

    // Adding siblings may relocate the root's member storage.
    ptAO = gptJson->member(ptRoot, "ambient_occlusion");
    ptFog = gptJson->member(ptRoot, "fog");
    gptJson->add_string_member(ptAO, "mode", ptSettings->tAO.tMode == PL_RENDERER_AO_SSAO ? "ssao" :
        ptSettings->tAO.tMode == PL_RENDERER_AO_HBAO ? "hbao" : ptSettings->tAO.tMode == PL_RENDERER_AO_MSAO ? "msao" : "none");
    gptJson->add_string_member(ptFog, "mode", ptSettings->tFog.tMode == PL_RENDERER_FOG_MODE_LINEAR ? "linear" : "exponential");
    const char* pcTonemap = "pbr_neutral";
    switch(ptSettings->tTonemap.tMode)
    {
        case PL_TONEMAP_MODE_SIMPLE: pcTonemap = "simple"; break;
        case PL_TONEMAP_MODE_REINHARD: pcTonemap = "reinhard"; break;
        case PL_TONEMAP_MODE_ACES_NARKOWICZ: pcTonemap = "aces_narkowicz"; break;
        case PL_TONEMAP_MODE_ACES_HILL: pcTonemap = "aces_hill"; break;
        case PL_TONEMAP_MODE_ACES_HILL_EXPOSURE_BOOST: pcTonemap = "aces_hill_exposure_boost"; break;
        default: break;
    }
    gptJson->add_string_member(ptTonemap, "mode", pcTonemap);

    uint32_t uSize = 0;
    gptJson->write(ptRoot, NULL, &uSize);
    char* pcBuffer = PL_ALLOC((size_t)uSize + 1);
    memset(pcBuffer, 0, (size_t)uSize + 1);
    gptJson->write(ptRoot, pcBuffer, &uSize);
    plVfsFileHandle tFile = gptVfs->open_file(pcName, PL_VFS_FILE_MODE_WRITE);
    bool bOk = gptVfs->is_file_valid(tFile);
    if(bOk)
    {
        bOk = gptVfs->write_file(tFile, pcBuffer, uSize) == uSize;
        gptVfs->close_file(tFile);
    }
    PL_FREE(pcBuffer);
    gptJson->unload(&ptRoot);
    return bOk;
}

static bool
pl__renderer_deserialize_settings(const char* pcName, void* pSettings)
{
    plRenderSettings* ptSettings = pSettings;
    ptSettings->tAO = (plRendererAOOptions){.fRadius = 0.5f, .fStrength = 1.0f, .fBias = 0.05f};
    // A missing sky block must not create zero-sized atmospheric lookup textures.
    ptSettings->tSky.tSkyLutResolution = (plVec2){200.0f, 100.0f};
    ptSettings->tSky.tTransmissionLutResolution = (plVec2){256.0f, 256.0f};
    ptSettings->tSky.tMultiscatterLutResolution = (plVec2){64.0f, 64.0f};
    ptSettings->tSky.tAerialLutResolution = (plVec3){128.0f, 128.0f, 32.0f};

    if(!gptVfs->does_file_exist(pcName))
        return false;

    plVfsFileHandle tFileHandle = gptVfs->open_file(pcName, PL_VFS_FILE_MODE_READ);

    plAssetFileHeader tAssetHeader = {0};
    gptVfs->read_file_stream(tFileHandle, sizeof(plAssetFileHeader), 1, &tAssetHeader);

    if(tAssetHeader.uMagic == PL_ASSET_MAGIC)
    {
        PL_ASSERT(false && "binary environment serialization not implemented");
    }
    else // json
    {
        char acTempBuffer[256] = {0};

        gptVfs->set_file_stream_position(tFileHandle, 0);
        size_t szJsonFileSize = gptVfs->get_file_size_str(pcName);
        uint8_t* puFileBuffer = (uint8_t*)PL_ALLOC(szJsonFileSize + 1);
        memset(puFileBuffer, 0, szJsonFileSize + 1);
        
        gptVfs->read_file(tFileHandle, puFileBuffer, &szJsonFileSize);

        plJsonObject* ptRoot = NULL;
        gptJson->load((const char*)puFileBuffer, &ptRoot);

        plJsonObject* ptJsonLighting = gptJson->member(ptRoot, "lighting");
        if(ptJsonLighting)
        {
            if(gptJson->bool_member(ptJsonLighting, "image_based", false))
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED;
            else
                ptSettings->tLighting.tFlags &= ~PL_RENDERER_LIGHTING_FLAGS_IMAGE_BASED;

            ptSettings->tLighting.tFlags &= ~(PL_RENDERER_LIGHTING_FLAGS_NO_DIFFUSE_PROBES | PL_RENDERER_LIGHTING_FLAGS_NO_REFLECTION_PROBES);
            if(!gptJson->bool_member(ptJsonLighting, "diffuse_probes", true))
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_NO_DIFFUSE_PROBES;
            if(!gptJson->bool_member(ptJsonLighting, "reflection_probes", true))
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_NO_REFLECTION_PROBES;

            if(gptJson->bool_member(ptJsonLighting, "normal_mapping", true))
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_NORMAL_MAPPING;
            else
                ptSettings->tLighting.tFlags &= ~PL_RENDERER_LIGHTING_FLAGS_NORMAL_MAPPING;

            if(gptJson->bool_member(ptJsonLighting, "punctual_lights", true))
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS;
            else
                ptSettings->tLighting.tFlags &= ~PL_RENDERER_LIGHTING_FLAGS_PUNCTUAL_LIGHTS;

            if(gptJson->bool_member(ptJsonLighting, "shadows", true))
                ptSettings->tLighting.tFlags &= ~PL_RENDERER_LIGHTING_FLAGS_NO_SHADOWS;
            else
                ptSettings->tLighting.tFlags |= PL_RENDERER_LIGHTING_FLAGS_NO_SHADOWS;     
        }

        plJsonObject* ptJsonSky = gptJson->member(ptRoot, "sky");
        if(ptJsonSky)
        {
            gptJson->float_array_member(ptJsonSky, "sky_lut_resolution", ptSettings->tSky.tSkyLutResolution.d, NULL);
            gptJson->float_array_member(ptJsonSky, "transmission_lut_resolution", ptSettings->tSky.tTransmissionLutResolution.d, NULL);
            gptJson->float_array_member(ptJsonSky, "multiscatter_lut_resolution", ptSettings->tSky.tMultiscatterLutResolution.d, NULL);
            gptJson->float_array_member(ptJsonSky, "aerial_lut_resolution", ptSettings->tSky.tAerialLutResolution.d, NULL);
        }

        plJsonObject* ptJsonShadows = gptJson->member(ptRoot, "shadows");
        if(ptJsonShadows)
        {
            ptSettings->tShadows.fMaxShadowRange = gptJson->float_member(ptJsonShadows, "max_range", 100.0f);
            ptSettings->tShadows.fConstantDepthBias = gptJson->float_member(ptJsonShadows, "constant_bias", -1.25f);
            ptSettings->tShadows.fSlopeDepthBias = gptJson->float_member(ptJsonShadows, "slope_bias", -1.0f);
            ptSettings->tShadows.uShadowResolution = gptJson->uint32_member(ptJsonShadows, "resolution", 2048);
            ptSettings->tShadows.uShadowCascadeCount = gptJson->uint32_member(ptJsonShadows, "cascade_count", 4);
            ptSettings->tShadows.fContactShadowLength = gptJson->float_member(ptJsonShadows, "contact_length", 0.3f);
            ptSettings->tShadows.fContactShadowThickness = gptJson->float_member(ptJsonShadows, "contact_thickness", 0.05f);
            ptSettings->tShadows.fContactShadowBias = gptJson->float_member(ptJsonShadows, "contact_bias", 0.01f);
            ptSettings->tShadows.uContactShadowSteps = gptJson->uint32_member(ptJsonShadows, "contact_steps", 16);
            if(gptJson->bool_member(ptJsonShadows, "contact_shadows", false))
                ptSettings->tShadows.tFlags |= PL_RENDERER_SHADOW_FLAGS_CONTACT;
            else
                ptSettings->tShadows.tFlags &= ~PL_RENDERER_SHADOW_FLAGS_CONTACT;

            if(gptJson->bool_member(ptJsonShadows, "pcf", true))
                ptSettings->tShadows.tFlags |= PL_RENDERER_SHADOW_FLAGS_PCF;
            else
                ptSettings->tShadows.tFlags &= ~PL_RENDERER_SHADOW_FLAGS_PCF;

            if(gptJson->bool_member(ptJsonShadows, "multiviewport", true))
                ptSettings->tShadows.tFlags |= PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT;
            else
                ptSettings->tShadows.tFlags &= ~PL_RENDERER_SHADOW_FLAGS_MULTI_VIEWPORT;
        }

        plJsonObject* ptJsonFXAA = gptJson->member(ptRoot, "fxaa");
        ptSettings->bFXAAEnabled = ptJsonFXAA && gptJson->bool_member(ptJsonFXAA, "enabled", false);

        plJsonObject* ptJsonAO = gptJson->member(ptRoot, "ambient_occlusion");
        if(ptJsonAO)
        {
            char acMode[32] = {0};
            gptJson->string_member(ptJsonAO, "mode", acMode, 32);
            if(strcmp(acMode, "ssao") == 0)      ptSettings->tAO.tMode = PL_RENDERER_AO_SSAO;
            else if(strcmp(acMode, "hbao") == 0) ptSettings->tAO.tMode = PL_RENDERER_AO_HBAO;
            else if(strcmp(acMode, "msao") == 0) ptSettings->tAO.tMode = PL_RENDERER_AO_MSAO;
            ptSettings->tAO.fRadius   = gptJson->float_member(ptJsonAO, "radius", 0.5f);
            ptSettings->tAO.fStrength = gptJson->float_member(ptJsonAO, "strength", 1.0f);
            ptSettings->tAO.fBias     = gptJson->float_member(ptJsonAO, "bias", 0.05f);
        }

        ptSettings->tSSGI = (plRendererSSGIOptions){false, 1.0f, 2.0f, 0.15f, 8, 12};
        plJsonObject* ptJsonSSGI = gptJson->member(ptRoot, "ssgi");
        if(ptJsonSSGI)
        {
            ptSettings->tSSGI.bEnabled = gptJson->bool_member(ptJsonSSGI, "enabled", false);
            ptSettings->tSSGI.fStrength = gptJson->float_member(ptJsonSSGI, "strength", 1.0f);
            ptSettings->tSSGI.fRadius = gptJson->float_member(ptJsonSSGI, "radius", 2.0f);
            ptSettings->tSSGI.fThickness = gptJson->float_member(ptJsonSSGI, "thickness", 0.15f);
            ptSettings->tSSGI.uRayCount = gptJson->uint32_member(ptJsonSSGI, "ray_count", 8);
            ptSettings->tSSGI.uStepCount = gptJson->uint32_member(ptJsonSSGI, "step_count", 16);
        }

        plJsonObject* ptJsonBloom = gptJson->member(ptRoot, "bloom");
        if(ptJsonBloom)
        {
            ptSettings->tBloom.fRadius = gptJson->float_member(ptJsonBloom, "radius", 1.5f);
            ptSettings->tBloom.fStrength = gptJson->float_member(ptJsonBloom, "strength", 0.05f);
            ptSettings->tBloom.uChainLength = gptJson->uint32_member(ptJsonBloom, "chain_length", 5);

            if(gptJson->bool_member(ptJsonBloom, "enabled", false))
                ptSettings->tBloom.tFlags |= PL_RENDERER_BLOOM_FLAGS_ACTIVE;
            else
                ptSettings->tBloom.tFlags &= ~PL_RENDERER_BLOOM_FLAGS_ACTIVE;
        }

        plJsonObject* ptJsonFog = gptJson->member(ptRoot, "fog");
        if(ptJsonFog)
        {
            if(gptJson->bool_member(ptJsonFog, "enabled", false))
                ptSettings->tFog.tFlags |= PL_RENDERER_FOG_FLAGS_ACTIVE;
            else
                ptSettings->tFog.tFlags &= ~PL_RENDERER_FOG_FLAGS_ACTIVE;

            gptJson->string_member(ptJsonFog, "mode", acTempBuffer, 256);
            if     (acTempBuffer[0] == 'e') ptSettings->tFog.tMode = PL_RENDERER_FOG_MODE_EXPONENTIAL;
            else if(acTempBuffer[0] == 'l') ptSettings->tFog.tMode = PL_RENDERER_FOG_MODE_LINEAR;

            ptSettings->tFog.fStart = gptJson->float_member(ptJsonFog, "start", 1.0f);
            ptSettings->tFog.fCutOffDistance = gptJson->float_member(ptJsonFog, "cutoff_distance", 1000.0f);
            gptJson->float_array_member(ptJsonFog, "color", ptSettings->tFog.tColor.d, NULL);

            ptSettings->tFog.fDensity = gptJson->float_member(ptJsonFog, "density", 0.1f);
            ptSettings->tFog.fHeight = gptJson->float_member(ptJsonFog, "height", 0.0f);
            ptSettings->tFog.fMaxOpacity = gptJson->float_member(ptJsonFog, "max_opacity", 0.1f);
            ptSettings->tFog.fHeightFalloff = gptJson->float_member(ptJsonFog, "height_falloff", 0.1f);
        }

        plJsonObject* ptJsonTonemap = gptJson->member(ptRoot, "tonemap");
        if(ptJsonTonemap)
        {
            // pbr_neutral
            // simple
            // reinhard
            // aces_narkowicz
            // aces_hill
            // aces_hill_exposure_boost
            gptJson->string_member(ptJsonTonemap, "mode", acTempBuffer, 256);
            if     (acTempBuffer[0] == 's') ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_SIMPLE;
            else if(acTempBuffer[0] == 'r') ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_REINHARD;
            else if(acTempBuffer[0] == 'p') ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_KHRONOS_PBR_NEUTRAL;
            else if(acTempBuffer[0] == 'a')
            {
                if     (acTempBuffer[5] == 'n')  ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_ACES_NARKOWICZ;
                else if(acTempBuffer[10] == 'e') ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_ACES_HILL_EXPOSURE_BOOST;
                else                             ptSettings->tTonemap.tMode = PL_TONEMAP_MODE_ACES_HILL;
            }

            ptSettings->tTonemap.fExposure = gptJson->float_member(ptJsonTonemap, "exposure", 1.0f);
            ptSettings->tTonemap.fBrightness = gptJson->float_member(ptJsonTonemap, "brightness", 0.0f);
            ptSettings->tTonemap.fContrast = gptJson->float_member(ptJsonTonemap, "contrast", 1.0f);
            ptSettings->tTonemap.fSaturation= gptJson->float_member(ptJsonTonemap, "saturation", 1.0f);
        }

        PL_FREE(puFileBuffer);
        gptJson->unload(&ptRoot);
    }

    gptVfs->close_file(tFileHandle);
    return true;
}

//-----------------------------------------------------------------------------
// [SECTION] asset invalidation & object updates
//-----------------------------------------------------------------------------

void
pl_renderer_update_scene_asset(plScene* ptScene, plAssetHandle tMaterial)
{
    plAssetTypeKey tType =  gptAsset->get_type_key(tMaterial);
    if(tType == gptMaterial->get_asset_type_key())
    {
        pl_sb_push(ptScene->sbtDirtyMaterials, tMaterial);
    }
    else if(tType == gptData->tAssetTypeKeyEnvironment)
    {
        ptScene->tFlags |= PL_RENDERER_SCENE_FLAGS_ALL_PROBES_DIRTY;
        ptScene->tFlags |= PL_RENDERER_SCENE_FLAGS_SKY_LUTS_DIRTY;
    }
}

void
pl_renderer_editor_rebuild_scene_bvh(plScene* ptScene)
{
    plObjectComponent* ptComponents = NULL;
    const uint32_t uObjectCount = gptEcs->get_components(ptScene->ptComponentLibrary, gptData->tObjectComponentType, (void**)&ptComponents, NULL);

    pl_sb_resize(ptScene->sbtBvhAABBs, uObjectCount);
    for(uint32_t j = 0; j < uObjectCount; j++)
    {
        plObjectComponent* ptObject = &ptComponents[j];
        ptScene->sbtBvhAABBs[j] = ptObject->tAABB;
    }

    gptBvh->build(&ptScene->tBvh, ptScene->sbtBvhAABBs, uObjectCount);

    pl_sb_reset(ptScene->sbtBvhAABBs); 
}

static void
pl__object_update_job(plInvocationData tInvoData, void* pData, void* pGroupSharedMemory)
{
    plComponentLibrary* ptLibrary = pData;

    plObjectComponent* ptComponents = NULL;
    const plEntity* ptEntities = NULL;
    gptEcs->get_components(ptLibrary, gptData->tObjectComponentType, (void**)&ptComponents, &ptEntities);

    if(!gptEcs->is_entity_valid(ptLibrary, ptEntities[tInvoData.uGlobalIndex]))
    {
        return;
    }

    plObjectComponent* ptObject = &ptComponents[tInvoData.uGlobalIndex];
    plTransformComponent* ptTransform = gptEcs->get_component(ptLibrary,gptTransform->get_ecs_type_key_transform(), ptObject->tTransform);
    plMesh* ptMesh = gptAsset->get_data(ptObject->tMesh);
    plSkinComponent* ptSkinComponent = gptEcs->get_component(ptLibrary, gptSkeleton->get_ecs_type_key_skin(), ptEntities[tInvoData.uGlobalIndex]);

    plMat4 tTransform = ptTransform->tWorld;

    // calculate AABB
    ptObject->tAABB.tMax = (plVec3){-FLT_MAX, -FLT_MAX, -FLT_MAX};
    ptObject->tAABB.tMin = (plVec3){FLT_MAX, FLT_MAX, FLT_MAX};
    
    // world-space AABB of all submeshes (each local AABB's 8 corners transformed)
    for(uint32_t uSubmesh = 0; uSubmesh < ptObject->uSubmeshCount; uSubmesh++)
    {
        const plAABB* ptLocal = &ptMesh->atSubmeshes[ptObject->uFirstSubmesh + uSubmesh].tAABB;
        const plVec3 atCorners[] = {
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMin.x, ptLocal->tMin.y, ptLocal->tMin.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMax.x, ptLocal->tMin.y, ptLocal->tMin.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMax.x, ptLocal->tMax.y, ptLocal->tMin.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMin.x, ptLocal->tMax.y, ptLocal->tMin.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMin.x, ptLocal->tMin.y, ptLocal->tMax.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMax.x, ptLocal->tMin.y, ptLocal->tMax.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMax.x, ptLocal->tMax.y, ptLocal->tMax.z}),
            pl_mul_mat4_vec3(&tTransform, (plVec3){ptLocal->tMin.x, ptLocal->tMax.y, ptLocal->tMax.z}),
        };
        
        for(uint32_t i = 0; i < 8; i++)
        {
            if(atCorners[i].x > ptObject->tAABB.tMax.x) ptObject->tAABB.tMax.x = atCorners[i].x;
            if(atCorners[i].y > ptObject->tAABB.tMax.y) ptObject->tAABB.tMax.y = atCorners[i].y;
            if(atCorners[i].z > ptObject->tAABB.tMax.z) ptObject->tAABB.tMax.z = atCorners[i].z;
            if(atCorners[i].x < ptObject->tAABB.tMin.x) ptObject->tAABB.tMin.x = atCorners[i].x;
            if(atCorners[i].y < ptObject->tAABB.tMin.y) ptObject->tAABB.tMin.y = atCorners[i].y;
            if(atCorners[i].z < ptObject->tAABB.tMin.z) ptObject->tAABB.tMin.z = atCorners[i].z;
        }
    }

    // Vertex-displaced water can move beyond the authored flat mesh bounds.
    // Match the maximum summed swell amplitudes across water submeshes.
    float fWaterDisplacement = 0.0f;
    float fWaterHorizontal = 0.0f;
    for(uint32_t uSubmesh = 0; uSubmesh < ptObject->uSubmeshCount; uSubmesh++)
    {
        plAssetHandle tMaterial = ptObject->atMaterialOverrides ? ptObject->atMaterialOverrides[uSubmesh] : ptMesh->atSubmeshes[ptObject->uFirstSubmesh + uSubmesh].tMaterial;
        plMaterial* ptMaterial = gptAsset->get_data(tMaterial);
        if(ptMaterial && ptMaterial->eMaterialModel == PL_MATERIAL_MODEL_WATER)
        {
            const plMaterialWater tWater = gptMaterial->sanitize(*ptMaterial).tWater;
            const float fHeight = tWater.iWaveMode == PL_WATER_WAVE_MODE_FFT ? tWater.fFftHeight : tWater.fAmplitude0 + tWater.fAmplitude1;
            const float fHorizontal = tWater.iWaveMode == PL_WATER_WAVE_MODE_FFT ? fHeight * tWater.fFftChoppiness : (tWater.iWaveMode == PL_WATER_WAVE_MODE_GERSTNER ? fHeight * tWater.fGerstnerSteepness : 0.0f);
            fWaterDisplacement = pl_max(fWaterDisplacement, fHeight);
            fWaterHorizontal = pl_max(fWaterHorizontal, fHorizontal);
        }
    }

    ptObject->tAABB.tMin.x -= fWaterHorizontal;
    ptObject->tAABB.tMin.z -= fWaterHorizontal;
    ptObject->tAABB.tMax.x += fWaterHorizontal;
    ptObject->tAABB.tMax.z += fWaterHorizontal;
    ptObject->tAABB.tMin.y -= fWaterDisplacement;
    ptObject->tAABB.tMax.y += fWaterDisplacement;

    // merge
    if(ptSkinComponent)
    {
        if(ptSkinComponent->tAABB.tMin.x < ptObject->tAABB.tMin.x) ptObject->tAABB.tMin.x = ptSkinComponent->tAABB.tMin.x;
        if(ptSkinComponent->tAABB.tMin.y < ptObject->tAABB.tMin.y) ptObject->tAABB.tMin.y = ptSkinComponent->tAABB.tMin.y;
        if(ptSkinComponent->tAABB.tMin.z < ptObject->tAABB.tMin.z) ptObject->tAABB.tMin.z = ptSkinComponent->tAABB.tMin.z;
        if(ptSkinComponent->tAABB.tMax.x > ptObject->tAABB.tMax.x) ptObject->tAABB.tMax.x = ptSkinComponent->tAABB.tMax.x;
        if(ptSkinComponent->tAABB.tMax.y > ptObject->tAABB.tMax.y) ptObject->tAABB.tMax.y = ptSkinComponent->tAABB.tMax.y;
        if(ptSkinComponent->tAABB.tMax.z > ptObject->tAABB.tMax.z) ptObject->tAABB.tMax.z = ptSkinComponent->tAABB.tMax.z;
    }
}

void
pl_renderer_run_object_update_system(plComponentLibrary* ptLibrary)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);
    
    plObjectComponent* ptComponents = NULL;
    const uint32_t uComponentCount = gptEcs->get_components(ptLibrary, gptData->tObjectComponentType, (void**)&ptComponents, NULL);

    plAtomicCounter* ptCounter = NULL;
    plJobDesc tJobDesc = {
        .task = pl__object_update_job,
        .pData = ptLibrary
    };
    gptJob->dispatch_batch(uComponentCount, 0, tJobDesc, &ptCounter);
    gptJob->wait_for_counter(ptCounter);

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] ECS component callbacks
//-----------------------------------------------------------------------------

static void
pl__ecs_object_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plObjectComponent* ptComponent = pComponent;
    if(gptAsset->is_valid(ptComponent->tMesh))
    {
        gptJson->add_string_member(ptJson, "mesh", gptAsset->get_path(ptComponent->tMesh));
        gptJson->add_uint32_member(ptJson, "first_submesh", ptComponent->uFirstSubmesh);
        gptJson->add_uint32_member(ptJson, "submesh_count", ptComponent->uSubmeshCount);
    }
    gptJson->add_uint64_member(ptJson, "transform", ptComponent->tTransformId);
    gptJson->add_bool_member(ptJson, "casts_shadow", ptComponent->tFlags & PL_OBJECT_FLAGS_CAST_SHADOW);
    gptJson->add_bool_member(ptJson, "receives_shadow", ptComponent->tFlags & PL_OBJECT_FLAGS_RECEIVE_SHADOW);
    gptJson->add_bool_member(ptJson, "renderable", ptComponent->tFlags & PL_OBJECT_FLAGS_RENDERABLE);

    if(ptComponent->atMaterialOverrides)
    {
        const char** ppcMaterials = PL_ALLOC(sizeof(const char*) * ptComponent->uSubmeshCount);
        memset(ppcMaterials, 0, sizeof(const char*) * ptComponent->uSubmeshCount);

        for(uint32_t i = 0; i < ptComponent->uSubmeshCount; i++)
        {
            ppcMaterials[i] = gptAsset->get_path(ptComponent->atMaterialOverrides[i]);
        }
        gptJson->add_string_array(ptJson, "material_overrides", ppcMaterials, ptComponent->uSubmeshCount);
        PL_FREE(ppcMaterials);
    }
}

static bool
pl__ecs_object_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plObjectComponent* ptComponent = pComponent;
    ptComponent->atMaterialOverrides = NULL;

    char acTempBuffer0[1024] = {0};

    gptJson->string_member(ptJson, "mesh", acTempBuffer0, 1024);
    ptComponent->tMesh = gptAsset->load(acTempBuffer0);
    if(!gptAsset->is_valid(ptComponent->tMesh))
        return false;
    ptComponent->uFirstSubmesh = gptJson->uint32_member(ptJson, "first_submesh", 0);
    ptComponent->uSubmeshCount = gptJson->uint32_member(ptJson, "submesh_count", 1);

    ptComponent->tTransformId = gptJson->uint64_member(ptJson, "transform", 0);

    ptComponent->tFlags = PL_OBJECT_FLAGS_NONE;

    if(gptJson->bool_member(ptJson, "receives_shadow", true)) ptComponent->tFlags |= PL_OBJECT_FLAGS_RECEIVE_SHADOW;
    if(gptJson->bool_member(ptJson, "casts_shadow", true)) ptComponent->tFlags |= PL_OBJECT_FLAGS_CAST_SHADOW;
    if(gptJson->bool_member(ptJson, "renderable", true)) ptComponent->tFlags |= PL_OBJECT_FLAGS_RENDERABLE;

    uint32_t uMaterialOverrideCount = 0;
    uint32_t uLongestString = 0;
    gptJson->string_array_member(ptJson, "material_overrides", NULL, &uMaterialOverrideCount, &uLongestString);

    if(uMaterialOverrideCount > 0)
    {
        char** ppcMaterials = PL_ALLOC(uMaterialOverrideCount * sizeof(char*));
        memset(ppcMaterials, 0, uMaterialOverrideCount * sizeof(char*));

        for(uint32_t i = 0; i < uMaterialOverrideCount; i++)
        {
            ppcMaterials[i] = PL_ALLOC(uLongestString + 1);
            memset(ppcMaterials[i], 0, uLongestString + 1);
        }
        gptJson->string_array_member(ptJson, "material_overrides", ppcMaterials, &uMaterialOverrideCount, &uLongestString);

        ptComponent->atMaterialOverrides = PL_ALLOC(sizeof(plAssetHandle) * uMaterialOverrideCount);
        memset(ptComponent->atMaterialOverrides, 0, sizeof(plAssetHandle) * uMaterialOverrideCount);

        for(uint32_t i = 0; i < uMaterialOverrideCount; i++)
        {
            ptComponent->atMaterialOverrides[i] = gptAsset->load(ppcMaterials[i]);
            PL_FREE(ppcMaterials[i]);
        }
        PL_FREE(ppcMaterials);
    }

    return true;
}

static void
pl__ecs_object_destroy(void* pComponent, const plComponentLibrary* ptLibrary)
{
    plObjectComponent* ptComponent = pComponent;
    if(ptComponent->atMaterialOverrides)
    {
        PL_FREE(ptComponent->atMaterialOverrides);
        ptComponent->atMaterialOverrides = NULL;
    }
}

static void
pl__ecs_object_clone(const void* pSrc, plComponentLibrary* ptSrcLib, void* pDest, plComponentLibrary* ptDestLib)
{
    const plObjectComponent* ptSrcComponent = pSrc;
    plObjectComponent* ptDestComponent = pDest;

    *ptDestComponent = *ptSrcComponent;

    if(ptSrcComponent->atMaterialOverrides)
    {
        ptDestComponent->atMaterialOverrides = PL_ALLOC(sizeof(plAssetHandle) * ptSrcComponent->uSubmeshCount);
        memset(ptDestComponent->atMaterialOverrides, 0, sizeof(plAssetHandle) * ptSrcComponent->uSubmeshCount);
        memcpy(ptDestComponent->atMaterialOverrides, ptSrcComponent->atMaterialOverrides, sizeof(plAssetHandle) * ptSrcComponent->uSubmeshCount);
    }
}

static void
pl__ecs_object_resolve(plComponentLibrary* ptLibrary, plEntityId tEntityId, plHashMap64* ptHashmap, void* pComponent)
{
    plObjectComponent* ptComponent = pComponent;
    if(ptHashmap)
    {
        plEntityId tOldTransformID = ptComponent->tTransformId;
        ptComponent->tTransformId = pl_hm_lookup(ptHashmap, tOldTransformID);
    }
    
    ptComponent->tTransform = gptEcs->get_entity_by_id(ptLibrary, ptComponent->tTransformId);
}

static void
pl__ecs_light_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plLightComponent* ptComponent = pComponent;
    if(ptComponent->tType == PL_LIGHT_TYPE_SPOT)
    {
        gptJson->add_string_member(ptJson, "type", "spot");
        gptJson->add_float_member(ptJson, "inner_cone_angle", ptComponent->fInnerConeAngle);
        gptJson->add_float_member(ptJson, "outer_cone_angle", ptComponent->fOuterConeAngle);
        gptJson->add_float_member(ptJson, "radius", ptComponent->fRadius);
        gptJson->add_float_array(ptJson, "position", ptComponent->tPosition.d, 3);
        gptJson->add_float_array(ptJson, "direction", ptComponent->tDirection.d, 3);
    }
    else if(ptComponent->tType == PL_LIGHT_TYPE_POINT)
    {
        gptJson->add_string_member(ptJson, "type", "point");
        gptJson->add_float_array(ptJson, "position", ptComponent->tPosition.d, 3);
        gptJson->add_float_member(ptJson, "radius", ptComponent->fRadius);
    }
    else if(ptComponent->tType == PL_LIGHT_TYPE_DIRECTIONAL)
    {
        gptJson->add_string_member(ptJson, "type", "direction");
        gptJson->add_float_array(ptJson, "direction", ptComponent->tDirection.d, 3);
    }
    gptJson->add_uint32_member(ptJson, "shadow_resolution", ptComponent->uShadowResolution);
    gptJson->add_float_member(ptJson, "intensity", ptComponent->fIntensity);
    gptJson->add_float_member(ptJson, "range", ptComponent->fRange);
    gptJson->add_bool_member(ptJson, "casts_shadow", ptComponent->tFlags & PL_LIGHT_FLAG_CAST_SHADOW);
    gptJson->add_bool_member(ptJson, "contact_shadows", !(ptComponent->tFlags & PL_LIGHT_FLAG_NO_CONTACT_SHADOWS));
    gptJson->add_bool_member(ptJson, "visualizer", ptComponent->tFlags & PL_LIGHT_FLAG_VISUALIZER);
    gptJson->add_float_array(ptJson, "color", ptComponent->tColor.d, 3);
}

static bool
pl__ecs_light_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plLightComponent* ptComponent = pComponent;

    char acTempBuffer0[1024] = {0};

    gptJson->string_member(ptJson, "type", acTempBuffer0, 1024);

    if(acTempBuffer0[0] == 'd')
    {
        ptComponent->tType = PL_LIGHT_TYPE_DIRECTIONAL;
    }
    else if(acTempBuffer0[0] == 'p')
    {
        ptComponent->tType = PL_LIGHT_TYPE_POINT;
    }
    else if(acTempBuffer0[0] == 's')
    {
        ptComponent->tType = PL_LIGHT_TYPE_SPOT;
    }

    ptComponent->fIntensity = gptJson->float_member(ptJson, "intensity", 1.0f);
    ptComponent->fRadius = gptJson->float_member(ptJson, "radius", 0.025f);
    ptComponent->fRange = gptJson->float_member(ptJson, "range", 10.0f);
    ptComponent->fInnerConeAngle = gptJson->float_member(ptJson, "inner_cone_angle", 0.0f);
    ptComponent->fOuterConeAngle = gptJson->float_member(ptJson, "outer_cone_angle", 0.392699f);
    ptComponent->uShadowResolution = gptJson->uint32_member(ptJson, "shadow_resolution", 512);

    gptJson->float_array_member(ptJson, "direction", ptComponent->tDirection.d, NULL);
    gptJson->float_array_member(ptJson, "color", ptComponent->tColor.d, NULL);
    gptJson->float_array_member(ptJson, "position", ptComponent->tPosition.d, NULL);

    if(gptJson->bool_member(ptJson, "contact_shadows", true))
        ptComponent->tFlags &= ~PL_LIGHT_FLAG_NO_CONTACT_SHADOWS;
    else
        ptComponent->tFlags |= PL_LIGHT_FLAG_NO_CONTACT_SHADOWS;
    if(gptJson->bool_member(ptJson, "casts_shadow", true)) ptComponent->tFlags |= PL_LIGHT_FLAG_CAST_SHADOW;
    if(gptJson->bool_member(ptJson, "visualizer", true))   ptComponent->tFlags |= PL_LIGHT_FLAG_VISUALIZER;

    return true;
}

static void
pl__ecs_environment_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plEnvironmentComponent* ptComponent = pComponent;

    gptJson->add_string_member(ptJson, "environment", gptAsset->get_path(ptComponent->tEnvironment));
}

static bool
pl__ecs_environment_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plEnvironmentComponent* ptComponent = pComponent;

    char acTempBuffer0[1024] = {0};
    gptJson->string_member(ptJson, "environment", acTempBuffer0, 1024);
    ptComponent->tEnvironment = gptAsset->load(acTempBuffer0);

    return true;
}

static void
pl__ecs_renderer_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plRendererComponent* ptComponent = pComponent;

    gptJson->add_string_member(ptJson, "renderer", gptAsset->get_path(ptComponent->tRenderer));
}

static bool
pl__ecs_renderer_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plRendererComponent* ptComponent = pComponent;

    char acTempBuffer0[1024] = {0};
    gptJson->string_member(ptJson, "renderer", acTempBuffer0, 1024);
    ptComponent->tRenderer = gptAsset->load(acTempBuffer0);
    return true;
}

static void
pl__ecs_probe_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plProbeCaptureSettings* ptComponent = pComponent;

    if(gptAsset->is_valid(ptComponent->tBakedProbe))
        gptJson->add_string_member(ptJson, "baked_probe", gptAsset->get_path(ptComponent->tBakedProbe));
    gptJson->add_uint32_member(ptJson, "resolution", ptComponent->uResolution);
    gptJson->add_uint32_member(ptJson, "samples", ptComponent->uSamples);
    gptJson->add_uint32_member(ptJson, "interval", ptComponent->uInterval);
    gptJson->add_float_member(ptJson, "range", ptComponent->fRange);
    gptJson->add_float_member(ptJson, "capture_range", ptComponent->fCaptureRange);
    gptJson->add_bool_member(ptJson, "parallax_correction_box", (ptComponent->tFlags & PL_PROBE_FLAGS_PARALLAX_CORRECTION_BOX) != 0);

    if(ptComponent->tFlags & PL_PROBE_FLAGS_REALTIME)
        gptJson->add_bool_member(ptJson, "realtime", true);
    else
        gptJson->add_bool_member(ptJson, "realtime", false);

    if(ptComponent->tFlags & PL_PROBE_FLAGS_INCLUDE_SKY)
        gptJson->add_bool_member(ptJson, "include_sky", true);
    else
        gptJson->add_bool_member(ptJson, "include_sky", false);
}

static bool
pl__ecs_probe_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plProbeCaptureSettings* ptComponent = pComponent;

    char acPath[PL_MAX_PATH_LENGTH] = {0};
    gptJson->string_member(ptJson, "baked_probe", acPath, sizeof(acPath));
    ptComponent->tBakedProbe = acPath[0] ? gptAsset->load(acPath) : (plAssetHandle){0};
    ptComponent->fRange = pl_maxf(0.5f, gptJson->float_member(ptJson, "range", ptComponent->fRange));
    ptComponent->fCaptureRange = gptJson->float_member(ptJson, "capture_range", ptComponent->fCaptureRange);
    ptComponent->uResolution = gptJson->uint32_member(ptJson, "resolution", ptComponent->uResolution);
    ptComponent->uSamples = gptJson->uint32_member(ptJson, "samples", 128);
    ptComponent->uInterval = gptJson->uint32_member(ptJson, "interval", 1);
    ptComponent->tFlags = PL_PROBE_FLAGS_DIRTY;
    if(gptJson->bool_member(ptJson, "parallax_correction_box", false)) ptComponent->tFlags |= PL_PROBE_FLAGS_PARALLAX_CORRECTION_BOX;
    if(gptJson->bool_member(ptJson, "include_sky", false)) ptComponent->tFlags |= PL_PROBE_FLAGS_INCLUDE_SKY;
    if(gptJson->bool_member(ptJson, "realtime", false))    ptComponent->tFlags |= PL_PROBE_FLAGS_REALTIME;
    return true;
}

static void
pl__ecs_terrain_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plTerrainComponent* ptComponent = pComponent;
    gptJson->add_string_member(ptJson, "terrain", gptAsset->get_path(ptComponent->tTerrain));
    gptJson->add_float_member(ptJson, "tau", ptComponent->fTau);
    gptJson->add_float_member(ptJson, "slope_start", ptComponent->fSlopeStart);
    gptJson->add_float_member(ptJson, "slope_end", ptComponent->fSlopeEnd);
    gptJson->add_float_member(ptJson, "depth_bias", ptComponent->fTerrainShadowConstantDepthBias);
    gptJson->add_float_member(ptJson, "slope_depth_bias", ptComponent->fTerrainShadowSlopeDepthBias);
    gptJson->add_bool_member(ptJson, "wireframe", ptComponent->tFlags & PL_TERRAIN_FLAGS_WIREFRAME);
    gptJson->add_bool_member(ptJson, "show_levels", ptComponent->tFlags & PL_TERRAIN_FLAGS_SHOW_LEVELS);
}

static bool
pl__ecs_terrain_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plTerrainComponent* ptComponent = pComponent;
    char acTempBuffer0[1024] = {0};
    gptJson->string_member(ptJson, "terrain", acTempBuffer0, 1024);
    ptComponent->fTau = gptJson->float_member(ptJson, "tau", 0.2f);
    ptComponent->fSlopeStart = gptJson->float_member(ptJson, "slope_start", 0.0f);
    ptComponent->fSlopeEnd = gptJson->float_member(ptJson, "slope_end", 0.45f);
    ptComponent->fTerrainShadowConstantDepthBias = gptJson->float_member(ptJson, "depth_bias", -100.0f);
    ptComponent->fTerrainShadowSlopeDepthBias = gptJson->float_member(ptJson, "slope_depth_bias", -10.0f);
    if(gptJson->bool_member(ptJson, "wireframe", false)) ptComponent->tFlags |= PL_TERRAIN_FLAGS_WIREFRAME;
    if(gptJson->bool_member(ptJson, "show_levels", false)) ptComponent->tFlags |= PL_TERRAIN_FLAGS_SHOW_LEVELS;

    ptComponent->tTerrain = gptAsset->load(acTempBuffer0);
    plTerrainAsset* ptTerrain = gptAsset->get_data(ptComponent->tTerrain);
    gptTerrain->process(ptTerrain);

    return true;
}

static void
pl__ecs_reflection_probe_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plReflectionProbeComponent* ptProbe = pComponent;
    pl__ecs_probe_serialize(&ptProbe->tSettings, ptLibrary, tEntityId, ptJson);
}

static bool
pl__ecs_reflection_probe_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plReflectionProbeComponent* ptProbe = pComponent;
    return pl__ecs_probe_deserialize(ptJson, ptLibrary, tEntityId, &ptProbe->tSettings);
}

static void
pl__ecs_probe_volume_serialize(void* pComponent, const plComponentLibrary* ptLibrary, plEntityId tEntityId, plJsonObject* ptJson)
{
    plDiffuseProbeVolumeComponent* ptVolume = pComponent;
    pl__ecs_probe_serialize(&ptVolume->tCapture, ptLibrary, tEntityId, ptJson);
    gptJson->add_float_array(ptJson, "spacing", ptVolume->tSpacing.d, 3);
    gptJson->add_uint32_array(ptJson, "probe_count", ptVolume->auProbeCount, 3);
    gptJson->add_bool_member(ptJson, "visibility", ptVolume->bVisibility);
    gptJson->add_float_member(ptJson, "normal_bias", ptVolume->fNormalBias);
}

static bool
pl__ecs_probe_volume_deserialize(plJsonObject* ptJson, plComponentLibrary* ptLibrary, plEntityId tEntityId, void* pComponent)
{
    plDiffuseProbeVolumeComponent* ptVolume = pComponent;
    pl__ecs_probe_deserialize(ptJson, ptLibrary, tEntityId, &ptVolume->tCapture);
    uint32_t uSpacingCount = 0;
    uint32_t uProbeCount = 0;
    gptJson->float_array_member(ptJson, "spacing", NULL, &uSpacingCount);
    gptJson->uint32_array_member(ptJson, "probe_count", NULL, &uProbeCount);
    if((uSpacingCount && uSpacingCount != 3) || (uProbeCount && uProbeCount != 3))
        return false;
    gptJson->float_array_member(ptJson, "spacing", ptVolume->tSpacing.d, NULL);
    gptJson->uint32_array_member(ptJson, "probe_count", ptVolume->auProbeCount, NULL);
    ptVolume->bVisibility = gptJson->bool_member(ptJson, "visibility", false);
    ptVolume->fNormalBias = pl_maxf(0.0f, gptJson->float_member(ptJson, "normal_bias", 0.05f));
    return true;
}

//-----------------------------------------------------------------------------
// [SECTION] ECS component registration
//-----------------------------------------------------------------------------

void
pl_renderer_register_ecs_components(void)
{
    const plComponentDesc tDesc = {
        .pcName = "decal",
        .szSize = sizeof(plDecalComponent),
        .serialize = pl__ecs_decal_serialize,
        .deserialize = pl__ecs_decal_deserialize,
    };
    static const plDecalComponent tDefault = {
        .tMaterial = {UINT32_MAX, UINT32_MAX},
        .fOpacity = 1.0f,
        .fNormalCutoff = 0.1f,
        .bEnabled = true,
    };
    gptData->tDecalComponentType = gptEcs->register_type(tDesc, &tDefault);
    const plComponentDesc tObjectDesc = {
        .pcName = "object",
        .szSize = sizeof(plObjectComponent),
        .serialize = pl__ecs_object_serialize,
        .deserialize = pl__ecs_object_deserialize,
        .resolve = pl__ecs_object_resolve,
        .destroy = pl__ecs_object_destroy,
        .clone = pl__ecs_object_clone,
    };

    static const plObjectComponent tObjectComponentDefault = {
        .tFlags     = PL_OBJECT_FLAGS_RENDERABLE | PL_OBJECT_FLAGS_CAST_SHADOW,
        .tMesh      = {UINT32_MAX, UINT32_MAX},
        .tTransform = {UINT32_MAX, UINT32_MAX},
        .uFirstSubmesh = 0,
        .uSubmeshCount = 1,
        .atMaterialOverrides = NULL
    };
    gptData->tObjectComponentType = gptEcs->register_type(tObjectDesc, &tObjectComponentDefault);

    const plComponentDesc tLightDesc = {
        .pcName = "light",
        .szSize = sizeof(plLightComponent),
        .serialize = pl__ecs_light_serialize,        
        .deserialize = pl__ecs_light_deserialize        
    };

    static const plLightComponent tLightComponentDefault = {
        .tPosition           = {0.0f, 0.0f, 0.0f},
        .tColor              = {1.0f, 1.0f, 1.0f},
        .tDirection          = {0.0f, -1.0f, 0.0f},
        .fIntensity          = 1.0f,
        .fRange              = 5.0f,
        .fRadius             = 0.025f,
        .fInnerConeAngle     = 0.0f,
        .fOuterConeAngle     = PL_PI_4 * 0.5f,
        .tType               = PL_LIGHT_TYPE_DIRECTIONAL,
        .tFlags              = 0,
    };
    gptData->tLightComponentType = gptEcs->register_type(tLightDesc, &tLightComponentDefault);

    const plComponentDesc tProbeDesc = {
        .pcName      = "reflection_probe",
        .szSize      = sizeof(plReflectionProbeComponent),
        .serialize   = pl__ecs_reflection_probe_serialize,
        .deserialize = pl__ecs_reflection_probe_deserialize,
    };

    static const plProbeCaptureSettings tProbeDefaultSettings = {
        .tBakedProbe = {0},
        .fRange      = 10.0f,
        .uResolution = 128,
        .uSamples    = 128,
        .uInterval   = 1,
        .tFlags      = PL_PROBE_FLAGS_DIRTY
    };
    const plReflectionProbeComponent tProbeDefaultComponent = {
        .tSettings = tProbeDefaultSettings
    };
    gptData->tReflectionProbeComponentType = gptEcs->register_type(tProbeDesc, &tProbeDefaultComponent);

    plComponentDesc tDiffuseProbeDesc = tProbeDesc;
    tDiffuseProbeDesc.pcName = "diffuse_probe_volume";
    tDiffuseProbeDesc.szSize = sizeof(plDiffuseProbeVolumeComponent);
    tDiffuseProbeDesc.serialize = pl__ecs_probe_volume_serialize;
    tDiffuseProbeDesc.deserialize = pl__ecs_probe_volume_deserialize;
    plDiffuseProbeVolumeComponent tDiffuseProbeDefault = {
        .tCapture     = tProbeDefaultSettings,
        .tSpacing     = {4.0f, 4.0f, 4.0f},
        .auProbeCount = {4, 2, 4},
        .bVisibility  = true,
        .fNormalBias  = 0.05f
    };
    tDiffuseProbeDefault.tCapture.uResolution = 32;
    tDiffuseProbeDefault.tCapture.fCaptureRange = 100.0f;
    tDiffuseProbeDefault.tCapture.fRange = 2.0f;
    gptData->tDiffuseProbeVolumeComponentType = gptEcs->register_type(tDiffuseProbeDesc, &tDiffuseProbeDefault);

    const plComponentDesc tTerrainDesc = {
        .pcName = "terrain",
        .szSize = sizeof(plTerrainComponent),
        .serialize = pl__ecs_terrain_serialize,
        .deserialize = pl__ecs_terrain_deserialize,
    };

    static const plTerrainComponent tTerrainDefaultComponent = {
        0
    };
    gptData->tTerrainComponentType = gptEcs->register_type(tTerrainDesc, &tTerrainDefaultComponent);

    const plComponentDesc tEnvironmentDesc = {
        .pcName = "environment",
        .szSize = sizeof(plEnvironmentComponent),
        .serialize = pl__ecs_environment_serialize,
        .deserialize = pl__ecs_environment_deserialize,
    };
    gptData->tEnvironmentComponentType = gptEcs->register_type(tEnvironmentDesc, NULL);

    const plComponentDesc tRendererDesc = {
        .pcName = "renderer",
        .szSize = sizeof(plRendererComponent),
        .serialize = pl__ecs_renderer_serialize,
        .deserialize = pl__ecs_renderer_deserialize,
    };
    gptData->tRendererComponentType = gptEcs->register_type(tRendererDesc, NULL);
}

//-----------------------------------------------------------------------------
// [SECTION] light updates
//-----------------------------------------------------------------------------

void
pl_renderer_run_light_update_system(plComponentLibrary* ptLibrary)
{
    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    plLightComponent* ptComponents = NULL;
    const plEntity* ptEntities = NULL;
    const uint32_t uComponentCount = gptEcs->get_components(ptLibrary, gptData->tLightComponentType, (void**)&ptComponents, &ptEntities);

    const plEcsTypeKey tTransformKey = gptTransform->get_ecs_type_key_transform();
    for(uint32_t i = 0; i < uComponentCount; i++)
    {
        plEntity tEntity = ptEntities[i];
        if(gptEcs->has_component(ptLibrary, tTransformKey, tEntity))
        {
            plLightComponent* ptLight = &ptComponents[i];
            plTransformComponent* ptTransform = gptEcs->get_component(ptLibrary, tTransformKey, tEntity);
            ptLight->tPosition = ptTransform->tWorld.col[3].xyz;

            // Lights use the transform's world +Z axis, including parent rotation.
            plVec3 tForward = ptTransform->tWorld.col[2].xyz;
            if(ptLight->tType != PL_LIGHT_TYPE_POINT && pl_length_sqr_vec3(tForward) > 0.0f)
                ptLight->tDirection = pl_norm_vec3(tForward);
        }
    }
    PL_PROFILE_END_SAMPLE(gptProfile, 0);
}

//-----------------------------------------------------------------------------
// [SECTION] asset registration & type keys
//-----------------------------------------------------------------------------

void
pl_renderer_register_asset_types(void)
{
    static const plAssetTypeDesc tDesc0 = {
        .pcName          = "Environment",
        .pcFileExtension = "plenvironment",
        .szSize          = sizeof(plRenderEnvironment),
        .serialize       = pl__renderer_serialize_environment,
        .deserialize     = pl__renderer_deserialize_environment,
    };
    gptData->tAssetTypeKeyEnvironment = gptAsset->register_type(tDesc0);

    static const plAssetTypeDesc tDesc1 = {
        .pcName          = "Renderer",
        .pcFileExtension = "plrenderer",
        .szSize          = sizeof(plRenderSettings),
        .serialize       = pl__renderer_serialize_settings,
        .deserialize     = pl__renderer_deserialize_settings,
    };
    gptData->tAssetTypeKeySettings = gptAsset->register_type(tDesc1);
    const plAssetTypeDesc tProbeDesc = {
        .pcName           = "Probe",
        .szSize           = sizeof(plProbeAsset),
        .pcFileExtension  = "plprobe",
        .eDefaultEncoding = PL_ASSET_ENCODING_BINARY,
        .cleanup          = pl__probe_asset_cleanup,
        .serialize        = pl__probe_asset_serialize,
        .deserialize      = pl__probe_asset_deserialize
    };
    gptData->tAssetTypeKeyProbe = gptAsset->register_type(tProbeDesc);
}

plAssetTypeKey
pl_renderer_get_asset_type_key_environment(void)
{
    return gptData->tAssetTypeKeyEnvironment;
}

plAssetTypeKey
pl_renderer_get_asset_type_key_settings(void)
{
    return gptData->tAssetTypeKeySettings;
}

//-----------------------------------------------------------------------------
// [SECTION] scene membership dispatch
//-----------------------------------------------------------------------------

void
pl_renderer_add_component_to_scene(plScene* ptScene, plEntity tEntity, plEcsTypeKey tType)
{
    if(!gptEcs->has_component(ptScene->ptComponentLibrary, tType, tEntity))
        return;

    if(tType == gptData->tDecalComponentType)
    {
        for(uint32_t i = 0; i < pl_sb_size(ptScene->sbtDecals); i++)
            if(ptScene->sbtDecals[i].uData == tEntity.uData)
                return;
        pl_sb_push(ptScene->sbtDecals, tEntity);
    }
    else if(tType == gptData->tObjectComponentType)
        pl__renderer_add_drawable_objects_to_scene(ptScene, 1, &tEntity);
    else if(tType == gptData->tLightComponentType)
        pl__renderer_add_lights_to_scene(ptScene, 1, &tEntity);
    else if(tType == gptData->tReflectionProbeComponentType || tType == gptData->tDiffuseProbeVolumeComponentType)
        pl__renderer_add_probes_to_scene(ptScene, 1, &tEntity, tType);
}

void
pl_renderer_add_entity_to_scene(plScene* ptScene, plEntity tEntity)
{
    pl_renderer_add_component_to_scene(ptScene, tEntity, gptData->tDecalComponentType);
    pl_renderer_add_component_to_scene(ptScene, tEntity, gptData->tObjectComponentType);
    pl_renderer_add_component_to_scene(ptScene, tEntity, gptData->tLightComponentType);
    pl_renderer_add_component_to_scene(ptScene, tEntity, gptData->tReflectionProbeComponentType);
    pl_renderer_add_component_to_scene(ptScene, tEntity, gptData->tDiffuseProbeVolumeComponentType);
}

bool
pl_renderer_remove_entity_from_scene(plScene* ptScene, plEntity tObject)
{
    bool bFound = false;
    if(pl_renderer_remove_component_from_scene(ptScene, tObject, gptData->tDecalComponentType))
        bFound = true;

    // check if object
    if(pl_renderer_remove_component_from_scene(ptScene, tObject, gptData->tObjectComponentType))
        bFound = true;

    // check if light
    if(pl_renderer_remove_component_from_scene(ptScene, tObject, gptData->tLightComponentType))
        bFound = true;

    if(pl_renderer_remove_component_from_scene(ptScene, tObject, gptData->tReflectionProbeComponentType))
        bFound = true;

    if(pl_renderer_remove_component_from_scene(ptScene, tObject, gptData->tDiffuseProbeVolumeComponentType))
        bFound = true;

    return bFound;
}

//-----------------------------------------------------------------------------
// [SECTION] extension loading
//-----------------------------------------------------------------------------

void
pl_load_renderer_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{
    plRendererI tApi0 = {0};
    tApi0.get_ecs_type_key_decal                     = pl_renderer_get_type_key_decal;
    tApi0.initialize                                 = pl_renderer_initialize;
    tApi0.cleanup                                    = pl_renderer_cleanup;
    tApi0.create_scene                               = pl_renderer_create_scene;
    tApi0.destroy_scene                              = pl_renderer_destroy_scene;
    tApi0.create_view                                = pl_renderer_create_view;
    tApi0.destroy_view                               = pl_renderer_destroy_view;
    tApi0.begin_frame                                = pl_renderer_begin_frame;
    tApi0.queue_drawlist                             = pl_renderer_queue_drawlist;
    tApi0.prepare_scene                              = pl_renderer_prepare_scene;
    tApi0.prepare_view                               = pl_renderer_prepare_view;
    tApi0.render_view                                = pl_renderer_render_view;
    tApi0.get_view_color_bind_group                  = pl_renderer_get_view_color_bind_group;
    tApi0.resize_view                                = pl_renderer_resize_view;
    tApi0.set_scene_flags                            = pl_renderer_set_scene_flags;
    tApi0.load_component_library                     = pl_renderer_load_component_library;
    tApi0.get_scene_flags                            = pl_renderer_get_scene_flags;
    tApi0.register_asset_types                       = pl_renderer_register_asset_types;
    tApi0.get_asset_type_key_probe                   = pl_renderer_get_asset_type_key_probe;
    tApi0.bake_probe                                 = pl_renderer_bake_probe;
    tApi0.get_asset_type_key_environment             = pl_renderer_get_asset_type_key_environment;
    tApi0.get_asset_type_key_settings                = pl_renderer_get_asset_type_key_settings;
    tApi0.update_scene_asset                         = pl_renderer_update_scene_asset;
    tApi0.get_ecs_type_key_terrain                   = pl_renderer_get_type_key_terrain;
    tApi0.get_ecs_type_key_light                     = pl_renderer_get_type_key_light;
    tApi0.get_ecs_type_key_reflection_probe          = pl_renderer_get_type_key_reflection_probe;
    tApi0.get_ecs_type_key_diffuse_probe_volume      = pl_renderer_get_type_key_diffuse_probe_volume;
    tApi0.get_ecs_type_key_environment               = pl_renderer_get_type_key_environment;
    tApi0.get_ecs_type_key_renderer                  = pl_renderer_get_type_key_renderer;
    tApi0.run_light_update_system                    = pl_renderer_run_light_update_system;
    tApi0.get_ecs_type_key_object                    = pl_renderer_get_type_key_object;
    tApi0.run_object_update_system                   = pl_renderer_run_object_update_system;
    tApi0.register_ecs_components                    = pl_renderer_register_ecs_components;
    tApi0.get_drawlist                               = pl_renderer_debug_get_drawlist;
    tApi0.update_hovered_entity                      = pl_renderer_editor_update_hovered_entity;
    tApi0.get_hovered_entity                         = pl_renderer_editor_get_hovered_entity;
    tApi0.reload_scene_shaders                       = pl_renderer_editor_reload_scene_shaders;
    tApi0.get_gizmo_drawlist                         = pl_renderer_editor_get_gizmo_drawlist;
    tApi0.rebuild_scene_bvh                          = pl_renderer_editor_rebuild_scene_bvh;
    tApi0.get_terrain_chunk_file                     = pl_renderer_get_terrain_chunk_file;
    tApi0.add_entity_to_scene                        = pl_renderer_add_entity_to_scene;
    tApi0.add_component_to_scene                     = pl_renderer_add_component_to_scene;
    tApi0.remove_entity_from_scene                   = pl_renderer_remove_entity_from_scene;
    tApi0.remove_component_from_scene                = pl_renderer_remove_component_from_scene;

    pl_set_api(ptApiRegistry, plRendererI, &tApi0);

    // core apis
    #ifndef PL_UNITY_BUILD
        gptDataRegistry     = pl_get_api_latest(ptApiRegistry, plDataRegistryI);
        gptIOI              = pl_get_api_latest(ptApiRegistry, plIOI);
        gptImage            = pl_get_api_latest(ptApiRegistry, plImageI);
        gptMemory           = pl_get_api_latest(ptApiRegistry, plMemoryI);
        gptGpuAllocators    = pl_get_api_latest(ptApiRegistry, plGPUAllocatorsI);
        gptIO               = gptIOI->get_io();
        gptStats            = pl_get_api_latest(ptApiRegistry, plStatsI);
        gptImage            = pl_get_api_latest(ptApiRegistry, plImageI);
        gptJob              = pl_get_api_latest(ptApiRegistry, plJobI);
        gptProfile          = pl_get_api_latest(ptApiRegistry, plProfileI);
        gptLog              = pl_get_api_latest(ptApiRegistry, plLogI);
        gptRect             = pl_get_api_latest(ptApiRegistry, plRectPackI);
        gptEcs              = pl_get_api_latest(ptApiRegistry, plEcsI);
        gptCamera           = pl_get_api_latest(ptApiRegistry, plCameraI);
        gptCameraEcs        = pl_get_api_latest(ptApiRegistry, plCameraEcsI);
        gptDraw             = pl_get_api_latest(ptApiRegistry, plDrawI);
        gptGfx              = pl_get_api_latest(ptApiRegistry, plGraphicsI);
        gptResource         = pl_get_api_latest(ptApiRegistry, plResourceI);
        gptShader           = pl_get_api_latest(ptApiRegistry, plShaderI);
        gptConsole          = pl_get_api_latest(ptApiRegistry, plConsoleI);
        gptScreenLog        = pl_get_api_latest(ptApiRegistry, plScreenLogI);
        gptBvh              = pl_get_api_latest(ptApiRegistry, plBVHI);
        gptAnimation        = pl_get_api_latest(ptApiRegistry, plAnimationI);
        gptMesh             = pl_get_api_latest(ptApiRegistry, plMeshI);
        gptShaderLibrary    = pl_get_api_latest(ptApiRegistry, plShaderLibraryI);
        gptVfs              = pl_get_api_latest(ptApiRegistry, plVfsI);
        gptStarter          = pl_get_api_latest(ptApiRegistry, plStarterI);
        gptMaterial         = pl_get_api_latest(ptApiRegistry, plMaterialI);
        gptTerrain          = pl_get_api_latest(ptApiRegistry, plTerrainI);
        gptStage            = pl_get_api_latest(ptApiRegistry, plStageI);
        gptFreeList         = pl_get_api_latest(ptApiRegistry, plFreeListI);
        gptCollision        = pl_get_api_latest(ptApiRegistry, plCollisionI);
        gptImageOps         = pl_get_api_latest(ptApiRegistry, plImageOpsI);
        gptScript           = pl_get_api_latest(ptApiRegistry, plScriptI);
        gptGjk              = pl_get_api_latest(ptApiRegistry, plGjkI);
        gptUI               = pl_get_api_latest(ptApiRegistry, plUiI);
        gptAsset            = pl_get_api_latest(ptApiRegistry, plAssetI);
        gptTransform        = pl_get_api_latest(ptApiRegistry, plTransformI);
        gptSkeleton         = pl_get_api_latest(ptApiRegistry, plSkeletonI);
        gptTexture          = pl_get_api_latest(ptApiRegistry, plTextureI);
        gptJson             = pl_get_api_latest(ptApiRegistry, plJsonI);
    #endif

    if(bReload)
    {
        gptData = gptDataRegistry->get_data("renderer data");
    }   
}

void
pl_unload_renderer_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{
    if(bReload)
        return;
        
    const plRendererI* ptApi0 = pl_get_api_latest(ptApiRegistry, plRendererI);
    ptApiRegistry->remove_api(ptApi0);
}

//-----------------------------------------------------------------------------
// [SECTION] unity
//-----------------------------------------------------------------------------

#ifndef PL_UNITY_BUILD

    #define PL_MEMORY_IMPLEMENTATION
    #include "pl_memory.h"
    #undef PL_MEMORY_IMPLEMENTATION

    #ifdef PL_USE_STB_SPRINTF
        #define STB_SPRINTF_IMPLEMENTATION
        #include "stb_sprintf.h"
        #undef STB_SPRINTF_IMPLEMENTATION
    #endif

    #define PL_STRING_IMPLEMENTATION
    #include "pl_string.h"
    #undef PL_STRING_IMPLEMENTATION

#endif
