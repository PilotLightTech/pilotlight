/*
   pl_renderer_terrain.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] terrain residency state
// [SECTION] residency declarations & helpers
// [SECTION] creation & destruction
// [SECTION] residency
// [SECTION] terrain traversal & rendering
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_renderer_internal.h"

#define PL_REQUEST_QUEUE_SIZE 100

//-----------------------------------------------------------------------------
// [SECTION] terrain residency state
//-----------------------------------------------------------------------------

// basic types
typedef struct _plTerrainResidencyNode plTerrainResidencyNode;

// pending upload request (pooled in plTerrain::atRequests, queued FIFO)
typedef struct _plTerrainResidencyNode
{
    plTerrainResidencyNode* ptNext;
    plTerrainResidencyNode* ptPrev;
    plTerrainChunk*         ptChunk;
    uint64_t                uFrameRequested;
} plTerrainResidencyNode;

typedef struct _plChunkFileData
{
    plTerrainChunkFile tFile;
    char               acPakFileName[256];
} plChunkFileData;

typedef struct _plTerrain
{
    plRenderAttachmentInfo    tAttachmentInfo;
    plChunkFileData*          sbtChunkFiles;
    plAssetHandle             tAsset;
    plVec2                    tTopLeftGlobal;
    plVec2                    tBottomRightGlobal;
    uint32_t                  uTileCount;
    plTerrainProcessTileInfo* atTiles;
    
    // residency: queued chunks; at most one request is attempted per scene preparation
    plTerrainResidencyNode tRequestQueue; // sentinel; ptNext is the head
    plTerrainResidencyNode atRequests[PL_REQUEST_QUEUE_SIZE];
    uint32_t*              sbuFreeRequests; // free slots in atRequests

    // LRU of resident chunks (front = most recently drawn), used for eviction
    plTerrainChunk tReplacementQueue; // sentinel; ptNext is the head

    // GPU pools; chunk geometry is suballocated with free lists

    plBufferHandle tIndexBuffer;
    plFreeList     tIndexBufferManager;
    
    plBufferHandle tVertexBuffer;
    plFreeList     tVertexBufferManager;
} plTerrain;

//-----------------------------------------------------------------------------
// [SECTION] residency declarations & helpers
//-----------------------------------------------------------------------------

// rendering
static void pl__handle_residency             (plTerrain*);
static void pl__request_residency            (plTerrain*, plTerrainChunk*);
static void pl__touch_chunk                  (plTerrain*, plTerrainChunk*);
static void pl__make_unresident              (plTerrain*, plTerrainChunk*);
static void pl__remove_from_replacement_queue(plTerrain*, plTerrainChunk*);

static void pl__free_chunk_until(plTerrain*, uint64_t uIndexBytesNeeded, uint64_t uVertexBytesNeeded);

// true when none of the chunk's children are resident (safe to evict without
// leaving resident children under an unresident parent)
static inline bool
pl__is_leaf_resident(const plTerrainChunk* ptChunk)
{
    if (!ptChunk->aptChildren[0]) return true; // no children in tree
    return !(ptChunk->aptChildren[0]->ptIndexHole ||
             ptChunk->aptChildren[1]->ptIndexHole ||
             ptChunk->aptChildren[2]->ptIndexHole ||
             ptChunk->aptChildren[3]->ptIndexHole);
}

static inline bool
pl__chunk_is_resident(const plTerrainChunk* ptChunk)
{
    return ptChunk && ptChunk->ptIndexHole && ptChunk->ptVertexHole && ptChunk->uIndexCount != 0;
}

// moves the head request to the back of the queue (used when it can't fit
// yet, so other requests get a turn)
static void
pl__defer_residency_head(plTerrain* ptTerrain)
{
    plTerrainResidencyNode* ptHead = ptTerrain->tRequestQueue.ptNext;
    plTerrainResidencyNode* ptTail;
    if (!ptHead || !ptHead->ptNext)
        return;
    ptTerrain->tRequestQueue.ptNext = ptHead->ptNext;
    ptHead->ptNext->ptPrev = NULL;
    ptTail = ptTerrain->tRequestQueue.ptNext;
    while (ptTail->ptNext)
        ptTail = ptTail->ptNext;
    ptTail->ptNext = ptHead;
    ptHead->ptPrev = ptTail;
    ptHead->ptNext = NULL;
}

//-----------------------------------------------------------------------------
// [SECTION] creation & destruction
//-----------------------------------------------------------------------------

static bool
pl__renderer_terrain_load_chunk_file(plTerrain* ptTerrain, const char* pcPath)
{
    plChunkFileData tChunkFileData = {0};
    uint32_t uChunkFileID = pl_sb_size(ptTerrain->sbtChunkFiles);

    if (!gptTerrain->load_chunk_file(pcPath, &tChunkFileData.tFile, uChunkFileID))
        return false;

    for(uint32_t i = 0; i < tChunkFileData.tFile.uChunkCount; i++)
    {
        tChunkFileData.tFile.atChunks[i].uIndex = i;
        tChunkFileData.tFile.atChunks[i].tUVScale.x = 1.0f;
        tChunkFileData.tFile.atChunks[i].tUVScale.y = 1.0f;
    }
    pl_sb_push(ptTerrain->sbtChunkFiles, tChunkFileData);
    return true;
}

static plTerrain*
pl__renderer_terrain_create(plCommandBuffer* ptCmdBuffer, plAssetHandle tAsset)
{
    // Owns loaded chunk trees, request/LRU bookkeeping and GPU geometry pools.
    // The asset handle is a reference; uploaded chunks suballocate the two pools.

    plTerrain* ptTerrain = PL_ALLOC(sizeof(plTerrain));
    memset(ptTerrain, 0, sizeof(plTerrain));

    ptTerrain->tAttachmentInfo = gptData->tMainAttachmentInfo;
    ptTerrain->tAsset = tAsset;

    pl_sb_resize(ptTerrain->sbuFreeRequests, PL_REQUEST_QUEUE_SIZE);

    for(uint32_t i = 0; i < PL_REQUEST_QUEUE_SIZE; i++) 
    {
        ptTerrain->sbuFreeRequests[i] = i;
    }

    // Keep minimum allocations and the pool tail on whole vertex boundaries.
    const uint64_t uVertexStride = sizeof(plTerrainVertex);
    const uint64_t uVertexCapacity = (536870912ull / uVertexStride) * uVertexStride;
    const uint64_t uVertexMinimum = ((256 + uVertexStride - 1) / uVertexStride) * uVertexStride;
    gptFreeList->create(uVertexCapacity, uVertexMinimum, &ptTerrain->tVertexBufferManager);
    gptFreeList->create(268435456 * 2, 256, &ptTerrain->tIndexBufferManager);

    const plBufferDesc tVertexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_VERTEX | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = ptTerrain->tVertexBufferManager.uSize,
        .pcDebugName = "terrain vertex buffer"
    };
    gptStarter->create_buffer(&tVertexBufferDesc, NULL, &ptTerrain->tVertexBuffer);

    // create index buffer
    const plBufferDesc tIndexBufferDesc = {
        .eUsage      = PL_BUFFER_USAGE_INDEX | PL_BUFFER_USAGE_TRANSFER,
        .szByteSize  = ptTerrain->tIndexBufferManager.uSize,
        .pcDebugName = "terrain index buffer"
    };
    gptStarter->create_buffer(&tIndexBufferDesc, NULL, &ptTerrain->tIndexBuffer);

    plTerrainAsset* ptTerrainAsset = gptAsset->get_data(tAsset);    

    const float fRawWidth = (float)(ptTerrainAsset->uSize * ptTerrainAsset->uHorizontalTiles) * ptTerrainAsset->fMetersPerPixel;
    const float fRawHeight = (float)(ptTerrainAsset->uSize * ptTerrainAsset->uVerticalTiles) * ptTerrainAsset->fMetersPerPixel;
    const float fStartX = ptTerrainAsset->tCenter.x - 0.5f * fRawWidth;
    const float fStartZ = ptTerrainAsset->tCenter.z - 0.5f * fRawHeight;

    // world-space XZ extents of the whole tile grid
    ptTerrain->tTopLeftGlobal.x = fStartX;
    ptTerrain->tTopLeftGlobal.y = fStartZ;
    ptTerrain->tBottomRightGlobal.x = fStartX + fRawWidth;
    ptTerrain->tBottomRightGlobal.y = fStartZ + fRawHeight;

    // one preprocessed chunk file per heightmap tile (see pl_terrain_ext)
    for(uint32_t i = 0; i < ptTerrainAsset->uTileCount; i++)
    {
        const char* pcAssetPath = gptAsset->get_path(ptTerrainAsset->atTiles[i].tHeightmap);

        char acFileNameOnly[256] = {0};
        pl_str_get_file_name_only(pcAssetPath, acFileNameOnly, 256);

        char acCacheFile[256] = {0};
        pl_sprintf(acCacheFile, "/cache/terrain/%s.chu", acFileNameOnly);

        pl__renderer_terrain_load_chunk_file(ptTerrain, acCacheFile);
    }

    ptTerrain->atTiles = PL_ALLOC(sizeof(plTerrainProcessTileInfo) * ptTerrainAsset->uTileCount);
    memset(ptTerrain->atTiles, 0, sizeof(plTerrainProcessTileInfo) * ptTerrainAsset->uTileCount);
    memcpy(ptTerrain->atTiles, ptTerrainAsset->atTiles, sizeof(plTerrainProcessTileInfo) * ptTerrainAsset->uTileCount);
    ptTerrain->uTileCount = ptTerrainAsset->uTileCount;

    // roots first; finer levels are requested by traversal as needed
    for(uint32_t i = 0; i < pl_sb_size(ptTerrain->sbtChunkFiles); i++)
        pl__request_residency(ptTerrain, &ptTerrain->sbtChunkFiles[i].tFile.atChunks[0]);
    return ptTerrain;
}

static void
pl__renderer_terrain_destroy(plTerrain* ptTerrain)
{
    // Invalidates borrowed chunk-file/tree pointers immediately. GPU pool deletion is deferred.

    plDevice* ptDevice = gptData->ptDevice;

    for(uint32_t i = 0; i < pl_sb_size(ptTerrain->sbtChunkFiles); i++)
    {
        gptTerrain->unload_chunk_file(&ptTerrain->sbtChunkFiles[i].tFile);
        PL_FREE(ptTerrain->sbtChunkFiles[i].tFile.atChunks);
        ptTerrain->sbtChunkFiles[i].tFile.atChunks = NULL;
        ptTerrain->sbtChunkFiles[i].tFile.uChunkCount = 0;
        ptTerrain->sbtChunkFiles[i].tFile.fMaxBaseError = 0.0f;
        ptTerrain->sbtChunkFiles[i].tFile.iTreeDepth = 0;
    }

    PL_FREE(ptTerrain->atTiles);
    ptTerrain->atTiles = NULL;

    // cleanup our resources
    gptGfx->queue_buffer_for_deletion(ptDevice, ptTerrain->tVertexBuffer);
    gptGfx->queue_buffer_for_deletion(ptDevice, ptTerrain->tIndexBuffer);
    gptFreeList->cleanup(&ptTerrain->tVertexBufferManager);
    gptFreeList->cleanup(&ptTerrain->tIndexBufferManager);

    pl_sb_free(ptTerrain->sbuFreeRequests);
    pl_sb_free(ptTerrain->sbtChunkFiles);
    PL_FREE(ptTerrain);
}

//-----------------------------------------------------------------------------
// [SECTION] residency
//-----------------------------------------------------------------------------

static inline bool
pl__all_children_resident(plTerrainChunk* ptChunk)
{
    for(uint32_t i = 0; i < 4; i++)
    {
        if(!pl__chunk_is_resident(ptChunk->aptChildren[i]))
            return false;
    }
    return true;
}

// Free from LRU tail until we have at least the requested bytes for BOTH pools.
// Never evict level 0, and never evict non-leaves (chunks with resident children).
static void
pl__free_chunk_until(plTerrain* ptTerrain, uint64_t uIndexBytesNeeded, uint64_t uVertexBytesNeeded)
{
    // Walk to tail (oldest / least-recently-used)
    plTerrainChunk* ptTail = ptTerrain->tReplacementQueue.ptNext;
    if(!ptTail)
    {
        PL_LOG_WARN(gptLog, gptData->uLogChannelTerrain, "Couldn't free chunks (replacement list empty)");
        return;
    }

    while (ptTail->ptNext)
        ptTail = ptTail->ptNext;

    uint64_t uFreedIndexBytes = 0;
    uint64_t uFreedVertexBytes = 0;

    // strictly leaf, non-root, LRU -> MRU until enough bytes; ptPrev is saved
    // first because eviction unlinks the chunk from the list
    plTerrainChunk* ptChunk = ptTail;
    while(ptChunk)
    {
        plTerrainChunk* ptPrev = ptChunk->ptPrev;

        if(pl__chunk_is_resident(ptChunk) && ptChunk->ptParent != NULL && pl__is_leaf_resident(ptChunk))
        {
            uFreedIndexBytes += ptChunk->ptIndexHole->uSize;
            uFreedVertexBytes += ptChunk->ptVertexHole->uSize;

            pl__make_unresident(ptTerrain, ptChunk);

            if(uFreedIndexBytes >= uIndexBytesNeeded && uFreedVertexBytes >= uVertexBytesNeeded)
                return;
        }

        ptChunk = ptPrev;
    }

    // If we reached here, nothing could be evicted (only root is resident)
    PL_LOG_WARN(gptLog, gptData->uLogChannelTerrain, "Eviction failed: only root or no resident chunks available");
}

static void
pl__remove_from_residency_queue(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    plTerrainResidencyNode* ptCurrentRequest = ptTerrain->tRequestQueue.ptNext;

    plTerrainResidencyNode* ptExistingRequest = NULL;

    while(ptCurrentRequest)
    {
        if(ptCurrentRequest->ptChunk == ptChunk)
        {
            ptExistingRequest = ptCurrentRequest;
            break;
        }
        ptCurrentRequest = ptCurrentRequest->ptNext;
    }

    if(ptExistingRequest)
    {
        // unlink & return the slot to the pool
        if(ptExistingRequest->ptPrev)
            ptExistingRequest->ptPrev->ptNext = ptExistingRequest->ptNext;
        else
            ptTerrain->tRequestQueue.ptNext = ptExistingRequest->ptNext;

        if(ptExistingRequest->ptNext)
            ptExistingRequest->ptNext->ptPrev = ptExistingRequest->ptPrev;

        uint32_t uIndex = (uint32_t)(ptExistingRequest - &ptTerrain->atRequests[0]);
        memset(ptExistingRequest, 0, sizeof(*ptExistingRequest));
        pl_sb_push(ptTerrain->sbuFreeRequests, uIndex);
    }
}

// Called by prepare_scene: attempt one queued request. View/shadow traversal
// queues missing chunks; resident parents cover children while uploads are pending.
static void
pl__renderer_terrain_prepare(plTerrain* ptTerrain)
{
    if(ptTerrain->tRequestQueue.ptNext)
    {
        gptScreenLog->add_message_ex(294, 10.0, PL_COLOR_32_YELLOW, 1.0f, "Stream Active");
        pl__handle_residency(ptTerrain);
    }
    else
    {
        gptScreenLog->add_message_ex(294, 10.0, PL_COLOR_32_RED, 1.0f, "Stream Inactive");
    }
}

static void
pl__make_unresident(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    pl__remove_from_residency_queue(ptTerrain, ptChunk);
    pl__remove_from_replacement_queue(ptTerrain, ptChunk);
    if(pl__chunk_is_resident(ptChunk))
    {
        PL_LOG_DEBUG(gptLog, gptData->uLogChannelTerrain, "Made chunk unresident");
        if(ptChunk->ptIndexHole)
            gptFreeList->return_node(&ptTerrain->tIndexBufferManager, ptChunk->ptIndexHole);
        if(ptChunk->ptVertexHole)
            gptFreeList->return_node(&ptTerrain->tVertexBufferManager, ptChunk->ptVertexHole);
        ptChunk->uIndexCount = 0;
        ptChunk->uLastFrameUsed = 0;
        ptChunk->ptIndexHole = NULL;
        ptChunk->ptVertexHole = NULL;
        if(ptChunk->aptChildren[0] != NULL)
        {
            pl__make_unresident(ptTerrain, ptChunk->aptChildren[0]);
            pl__make_unresident(ptTerrain, ptChunk->aptChildren[1]);
            pl__make_unresident(ptTerrain, ptChunk->aptChildren[2]);
            pl__make_unresident(ptTerrain, ptChunk->aptChildren[3]);
        }
    }
}

// Reads one chunk's mesh from a chunk file. Every size & index is validated
// against the file size & GPU pool capacity since the file comes from disk.
static bool
pl__read_chunk_mesh(const char* pcPath, size_t szLocation, uint64_t uMaxVertexBytes, uint64_t uMaxIndexBytes,
                    plTerrainVertex** pptVertices, uint32_t** ppuIndices, uint32_t* puVertexCount, uint32_t* puIndexCount)
{
    FILE* ptFile = NULL;
    plTerrainVertex* ptVertices = NULL;
    uint32_t* puIndices = NULL;
    uint32_t uVertices = 0, uIndices = 0;
    uint64_t uVertexBytes, uIndexBytes, uRemaining;
    const size_t szHeader = sizeof(plVec3) * 2 + sizeof(int) * 4;
    long lFileSize;
    bool bOK = false;

    *pptVertices = NULL;
    *ppuIndices = NULL;
    *puVertexCount = *puIndexCount = 0;
    if (!pcPath || szHeader > (size_t)LONG_MAX || szLocation > (size_t)LONG_MAX - szHeader)
        return false;

    ptFile = fopen(pcPath, "rb");
    if (!ptFile || fseek(ptFile, 0, SEEK_END) != 0)
        goto cleanup;

    lFileSize = ftell(ptFile);
    if (lFileSize < 0 || (uint64_t)lFileSize < (uint64_t)szLocation + szHeader)
        goto cleanup;

    uRemaining = (uint64_t)lFileSize - szLocation - szHeader;
    if (fseek(ptFile, (long)(szLocation + szHeader), SEEK_SET) != 0 || uRemaining < sizeof(uint32_t) || fread(&uVertices, sizeof(uVertices), 1, ptFile) != 1)
        goto cleanup;
        
    uRemaining -= sizeof(uint32_t);
    uVertexBytes = (uint64_t)uVertices * sizeof(plTerrainVertex);
    if (uVertices == 0 || uVertexBytes > uMaxVertexBytes || uVertexBytes > (uint64_t)SIZE_MAX || uVertexBytes > uRemaining || uRemaining - uVertexBytes < sizeof(uint32_t))
        goto cleanup;

    ptVertices = PL_ALLOC((size_t)uVertexBytes);
    if (fread(ptVertices, 1, (size_t)uVertexBytes, ptFile) != (size_t)uVertexBytes)
        goto cleanup;
    uRemaining -= uVertexBytes;

    if (fread(&uIndices, sizeof(uIndices), 1, ptFile) != 1)
        goto cleanup;

    uRemaining -= sizeof(uint32_t);
    uIndexBytes = (uint64_t)uIndices * sizeof(uint32_t);
    if (uIndices == 0 || uIndexBytes > uMaxIndexBytes || uIndexBytes > (uint64_t)SIZE_MAX || uIndexBytes > uRemaining)
        goto cleanup;

    puIndices = PL_ALLOC((size_t)uIndexBytes);
    if (fread(puIndices, 1, (size_t)uIndexBytes, ptFile) != (size_t)uIndexBytes)
        goto cleanup;

    for (uint32_t i = 0; i < uIndices; ++i)
    {
        if (puIndices[i] >= uVertices)
            goto cleanup;
    }
    bOK = true;

    cleanup:
        if (ptFile)
            fclose(ptFile);
        if (!bOK)
        {
            if (ptVertices) PL_FREE(ptVertices);
            if (puIndices) PL_FREE(puIndices);
            return false;
        }
        *pptVertices = ptVertices;
        *ppuIndices = puIndices;
        *puVertexCount = uVertices;
        *puIndexCount = uIndices;
        return true;
}

// Uploads the request at the head of the queue (one chunk per frame), evicting
// least recently drawn leaves when the GPU pools are full.
static void
pl__handle_residency(plTerrain* ptTerrain)
{
    plTerrainResidencyNode* ptCurrentRequest = ptTerrain->tRequestQueue.ptNext;

    if(ptCurrentRequest)
    {
        plTerrainChunk* ptChunk = ptCurrentRequest->ptChunk;

        plTerrainVertex* ptVertices = NULL;
        uint32_t* puIndices = NULL;
        uint32_t uVertexCount = 0;
        uint32_t uIndexCount = 0;

        if (ptChunk->uFileID >= pl_sb_size(ptTerrain->sbtChunkFiles) || !pl__read_chunk_mesh(ptTerrain->sbtChunkFiles[ptChunk->uFileID].tFile.acFile,
                ptChunk->szFileLocation, ptTerrain->tVertexBufferManager.uSize, ptTerrain->tIndexBufferManager.uSize,
                &ptVertices, &puIndices, &uVertexCount, &uIndexCount))
        {
            // unreadable/invalid chunk: drop the request (traversal may request it again)
            pl__remove_from_residency_queue(ptTerrain, ptChunk);
            return;
        }

        // bytes needed for this chunk
        const uint64_t uIndexBytes = (uint64_t)uIndexCount * sizeof(uint32_t);
        const uint64_t uVertexBytes = (uint64_t)uVertexCount * sizeof(plTerrainVertex);

        plFreeListNode* ptIndexHole = gptFreeList->get_node(&ptTerrain->tIndexBufferManager, uIndexBytes);
        plFreeListNode* ptVertexHole = gptFreeList->get_node(&ptTerrain->tVertexBufferManager, uVertexBytes);

        if (!ptIndexHole || !ptVertexHole)
        {
            if (ptIndexHole) gptFreeList->return_node(&ptTerrain->tIndexBufferManager, ptIndexHole);
            if (ptVertexHole) gptFreeList->return_node(&ptTerrain->tVertexBufferManager, ptVertexHole);

            // Free enough for BOTH pools and try again
            pl__free_chunk_until(ptTerrain, uIndexBytes, uVertexBytes);

            ptIndexHole = gptFreeList->get_node(&ptTerrain->tIndexBufferManager, uIndexBytes);
            ptVertexHole = gptFreeList->get_node(&ptTerrain->tVertexBufferManager, uVertexBytes);
        }

        if (!ptIndexHole || !ptVertexHole)
        {
            if (ptIndexHole) gptFreeList->return_node(&ptTerrain->tIndexBufferManager, ptIndexHole);
            if (ptVertexHole) gptFreeList->return_node(&ptTerrain->tVertexBufferManager, ptVertexHole);

            PL_FREE(ptVertices);
            PL_FREE(puIndices);
            PL_LOG_WARN(gptLog, gptData->uLogChannelTerrain, "No Memory (post-eviction)");
            pl__defer_residency_head(ptTerrain);
            return;
        }

        ptChunk->ptIndexHole = ptIndexHole;
        ptChunk->ptVertexHole = ptVertexHole;
        ptChunk->uIndexCount  = uIndexCount;

        // destination offsets
        const uint64_t uIndexFinalOffset = ptChunk->ptIndexHole->uOffset;
        const uint64_t uVertexFinalOffset = ptChunk->ptVertexHole->uOffset;

        // copy memory to mapped staging buffer
        gptStage->stage_buffer_upload(ptTerrain->tIndexBuffer, uIndexFinalOffset, puIndices, uIndexBytes);
        gptStage->stage_buffer_upload(ptTerrain->tVertexBuffer, uVertexFinalOffset, ptVertices, uVertexBytes);
        gptStage->flush();

        PL_FREE(ptVertices);
        PL_FREE(puIndices);

        pl__remove_from_residency_queue(ptTerrain, ptCurrentRequest->ptChunk);
        pl__touch_chunk(ptTerrain, ptChunk);

        PL_LOG_DEBUG(gptLog, gptData->uLogChannelTerrain, "Made chunk resident");
    }
}

static inline void
pl__lru_unlink(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    if (!ptChunk->bInReplacementList) return;
    if (ptChunk->ptPrev) ptChunk->ptPrev->ptNext = ptChunk->ptNext;
    else                 ptTerrain->tReplacementQueue.ptNext = ptChunk->ptNext;
    if (ptChunk->ptNext) ptChunk->ptNext->ptPrev = ptChunk->ptPrev;
    ptChunk->ptPrev = ptChunk->ptNext = NULL;
    ptChunk->bInReplacementList = false;
}

static inline void
pl__lru_push_front(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    ptChunk->ptPrev = NULL;
    ptChunk->ptNext = ptTerrain->tReplacementQueue.ptNext;
    if (ptChunk->ptNext) ptChunk->ptNext->ptPrev = ptChunk;
    ptTerrain->tReplacementQueue.ptNext = ptChunk;
    ptChunk->bInReplacementList = true;
}

// marks a chunk as most recently used
static void
pl__touch_chunk(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    if (!ptChunk) return;
    ptChunk->uLastFrameUsed = gptIOI->get_io()->ulFrameCount;

    pl__lru_unlink(ptTerrain, ptChunk);
    pl__lru_push_front(ptTerrain, ptChunk);
}

static void
pl__remove_from_replacement_queue(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    pl__lru_unlink(ptTerrain, ptChunk);
}

// queues a chunk for upload (no-op if resident or already queued)
static void
pl__request_residency(plTerrain* ptTerrain, plTerrainChunk* ptChunk)
{
    plTerrainResidencyNode* ptNode = NULL;
    plTerrainResidencyNode* ptTail = NULL;
    uint32_t uSlot = 0;
    uint64_t uFrame = 0;

    if (!ptChunk)
        return;

    if (ptChunk->ptIndexHole && ptChunk->ptVertexHole && ptChunk->uIndexCount != 0)
        return;

    uFrame = gptIOI->get_io()->ulFrameCount;
    for(ptNode = ptTerrain->tRequestQueue.ptNext; ptNode; ptNode = ptNode->ptNext)
    {
        if (ptNode->ptChunk == ptChunk)
        {
            ptNode->uFrameRequested = uFrame;
            return;
        }
        ptTail = ptNode;
    }

    // Keep admitted work. Traversal retries unadmitted work next frame.
    if (pl_sb_size(ptTerrain->sbuFreeRequests) == 0)
        return;

    uSlot = pl_sb_pop(ptTerrain->sbuFreeRequests);
    ptNode = &ptTerrain->atRequests[uSlot];
    ptNode->ptChunk = ptChunk;
    ptNode->uFrameRequested = uFrame;
    ptNode->ptPrev = ptTail;
    ptNode->ptNext = NULL;
    if (ptTail)
        ptTail->ptNext = ptNode;
    else
        ptTerrain->tRequestQueue.ptNext = ptNode;
}

//-----------------------------------------------------------------------------
// [SECTION] terrain traversal & rendering
//-----------------------------------------------------------------------------

// Chunked LOD traversal: draws this chunk, or recurses into its children when
// the projected geometric error (fRho, in pixels) exceeds the terrain's tau &
// all four children are resident. Missing chunks are requested as they're found.
static void
pl__render_chunk_recursive(plScene* ptScene, plTerrain* ptTerrain, const plCamera* ptCamera, plCommandBuffer* ptCmdBuffer, plTerrainChunk* ptChunk, plTerrainChunkFile* ptFile, uint32_t uGlobalIndex, const plFrustum* ptFrustum, float fK)
{
    PL_ASSERT(ptChunk != NULL);

    plAABB tAABB = {
        .tMin = ptChunk->tMinBound,
        .tMax = ptChunk->tMaxBound
    };


    if(!gptGjk->pen(pl_gjk_support_aabb, &tAABB, pl_gjk_support_frustum, ptFrustum, NULL))
        return;

    plVec3 tClosestPoint = gptCollision->point_closest_point_aabb(ptCamera->tPositionF, tAABB);
    float fDistance = fabsf(pl_length_vec3(pl_sub_vec3(tClosestPoint, ptCamera->tPositionF)));

    pl__request_residency(ptTerrain, ptChunk);

    if(ptChunk->ptIndexHole == NULL)
        return;
    
    // screen-space error: fRho = error * fK / distance (fK = pixels per unit at distance 1)

    float fGeometricError = ptFile->fMaxBaseError * (float)ptChunk->uLevel;
    float fRho = fGeometricError * fK / fDistance;

    plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptScene->tTerrain);
    plTerrainAsset* ptAsset = gptAsset->get_data(ptTerrain->tAsset);

    float fTauSubdivide = ptTerrainComp->fTau;
    bool bChildrenResident = pl__all_children_resident(ptChunk);

    static plVec3 atColors[] = {
        { 0.1f, 0.0f, 0.0f},
        { 0.0f, 0.1f, 0.0f},
        { 0.0f, 0.0f, 0.1f},
        { 0.1f, 0.1f, 0.0f},
        { 0.1f, 0.0f, 0.1f},
        { 0.0f, 0.1f, 0.1f},
        { 0.1f, 0.1f, 0.1f},
        { 0.4f, 0.1f, 0.1f},
        { 0.4f, 0.0f, 0.0f},
        { 0.0f, 0.4f, 0.0f},
        { 0.0f, 0.0f, 0.4f},
        { 0.4f, 0.4f, 0.0f},
        { 0.4f, 0.0f, 0.4f},
        { 0.0f, 0.4f, 0.4f},
        { 0.4f, 0.4f, 0.4f},
        { 0.3f, 0.4f, 0.4f}
    };
    uint32_t uDebugColorSlot = 0;

    if(ptTerrainComp->tFlags & PL_TERRAIN_FLAGS_SHOW_TILES)
    {
        uint32_t uDepth = ptFile->iTreeDepth - 1 - ptChunk->uLevel;
        uint32_t uGridSize = 1u << uDepth;

        uint32_t uX = (uint32_t)roundf(ptChunk->fX * (float)uGridSize);
        uint32_t uY = (uint32_t)roundf(ptChunk->fY * (float)uGridSize);

        uDebugColorSlot = (uX * 3u + uY * 5u + ptChunk->uLevel * 7u) % 16u;
    }

    // draw this chunk unless it is too coarse & its children can replace it
    if(!bChildrenResident || fRho <= fTauSubdivide)
    {
        plDevice* ptDevice = gptData->ptDevice;
        plDynamicBinding tDynamicBinding =  pl__allocate_dynamic_data(ptDevice, sizeof(plGpuDynTerrainData));
        
        plGpuDynTerrainData tDynamic = {0};
        tDynamic.uProbeSelection = pl__renderer_intern_probe_selection(ptScene, pl__renderer_select_probes(ptScene, pl_mul_vec3_scalarf(pl_add_vec3(ptChunk->tMinBound, ptChunk->tMaxBound), 0.5f)));

        tDynamic.iLevel = (int)ptChunk->uLevel;
        tDynamic.tDebugColor = (plVec4){1.0f, 1.0f, 1.0f, 1.0f};
        if(ptTerrainComp->tFlags & PL_TERRAIN_FLAGS_SHOW_LEVELS)
        {
            tDynamic.tFlags |= PL_TERRAIN_SHADER_FLAGS_SHOW_DEBUG_COLOR;
            tDynamic.tDebugColor.rgb = atColors[ptChunk->uLevel % 16];
        }

        if(ptTerrainComp->tFlags & PL_TERRAIN_FLAGS_SHOW_TILES)
        {
            tDynamic.tFlags |= PL_TERRAIN_SHADER_FLAGS_SHOW_DEBUG_COLOR;
            tDynamic.tDebugColor.rgb = atColors[uDebugColorSlot];
        }

        tDynamic.tUVInfo.xy       = ptChunk->tUVScale;
        tDynamic.tUVInfo.zw       = ptChunk->tUVOffset;
        tDynamic.iPointLightCount = pl_sb_size(ptScene->sbtPointLights);
        tDynamic.iSpotLightCount = pl_sb_size(ptScene->sbtSpotLights);
        tDynamic.iDirectionLightCount = pl_sb_size(ptScene->sbtDirectionLights);
        tDynamic.uGlobalIndex = uGlobalIndex;
        tDynamic.fSlopeStart = ptTerrainComp->fSlopeStart;
        tDynamic.fSlopeEnd = ptTerrainComp->fSlopeEnd;
        
        uint32_t uZoneCount = ptAsset->uElevationZoneCount;
        size_t szZoneCapacity = sizeof(tDynamic.atElevationZones) / sizeof(tDynamic.atElevationZones[0]);

        if (!ptAsset->atElevationZones)
            uZoneCount = 0;
        if ((size_t)uZoneCount > szZoneCapacity)
            uZoneCount = (uint32_t)szZoneCapacity;
        tDynamic.iZoneCount = (int)uZoneCount;

        for(uint32_t i = 0; i < uZoneCount; i++)
        {
            tDynamic.atElevationZones[i].tElevation.x = ptAsset->atElevationZones[i].fMinElevation;
            tDynamic.atElevationZones[i].tElevation.y = ptAsset->atElevationZones[i].fMaxElevation;
            tDynamic.atElevationZones[i].tElevation.z = ptAsset->atElevationZones[i].fBlendSize;
            tDynamic.atElevationZones[i].iFlatMaterialIndex = (int)ptScene->auCurrentFlatMaterial[i];
            tDynamic.atElevationZones[i].iSteepMaterialIndex = (int)ptScene->auCurrentSteepMaterial[i];
        }

        plGpuDynTerrainData* ptDynamic = (plGpuDynTerrainData*)tDynamicBinding.pcData;
        memcpy(ptDynamic, &tDynamic, sizeof(plGpuDynTerrainData));
        gptGfx->bind_graphics_bind_groups(ptCmdBuffer, ptScene->tTerrainShader, 0, 0, NULL, 1, &tDynamicBinding);

        PL_ASSERT(ptChunk->ptVertexHole->uOffset % sizeof(plTerrainVertex) == 0);

        const plDrawIndex tDraw = {
            .uInstanceCount = 1,
            .uIndexCount    = ptChunk->uIndexCount,
            .uVertexStart   = (uint32_t)(ptChunk->ptVertexHole->uOffset / sizeof(plTerrainVertex)),
            .uIndexStart    = (uint32_t)(ptChunk->ptIndexHole->uOffset / sizeof(uint32_t)),
            .tIndexBuffer   = ptTerrain->tIndexBuffer
        };

        gptGfx->draw_indexed(ptCmdBuffer, 1, &tDraw);
        *gptData->pdDrawCalls += 1;

        pl__touch_chunk(ptTerrain, ptChunk);

        // too coarse: request the children so traversal can refine next time
        if(fRho > fTauSubdivide)
        {
            for(uint32_t i = 0; i < 4; i++)
            {
                if(ptChunk->aptChildren[i])
                    pl__request_residency(ptTerrain, ptChunk->aptChildren[i]);
            }
        }
    }
    else
    {
        // Descend into children
        for(uint32_t i = 0; i < 4; i++)
            pl__render_chunk_recursive(ptScene, ptTerrain, ptCamera, ptCmdBuffer, ptChunk->aptChildren[i], ptFile, uGlobalIndex, ptFrustum, fK);
    }
}

// same traversal as pl__render_chunk_recursive() but for an orthographic shadow camera
// (constant screen-space scale) & depth only
static void
pl__render_chunk_shadow_recursive(plScene* ptScene, plTerrain* ptTerrain, const plCamera* ptCamera,
    plCommandBuffer* ptCmdBuffer, plTerrainChunk* ptChunk, plTerrainChunkFile* ptFile, uint32_t uGlobalIndex,
    const plFrustum* ptFrustum, float fPixelsPerWorldUnit)
{
    PL_ASSERT(ptChunk != NULL);

    plAABB tAABB = {
        .tMin = ptChunk->tMinBound,
        .tMax = ptChunk->tMaxBound
    };


    if(!gptGjk->pen(pl_gjk_support_aabb, &tAABB, pl_gjk_support_frustum, ptFrustum, NULL))
        return;

    pl__request_residency(ptTerrain, ptChunk);

    if(ptChunk->ptIndexHole == NULL)
        return;

    plTerrainComponent* ptTerrainComp = gptEcs->get_component(ptScene->ptComponentLibrary, gptData->tTerrainComponentType, ptScene->tTerrain);

    // Geometric error is measured in world units.
    float fGeometricError = ptFile->fMaxBaseError * (float)ptChunk->uLevel;

    const float fRho = fGeometricError * fPixelsPerWorldUnit;
    const float fTauSubdivide = ptTerrainComp->fTau;
    const bool bChildrenResident = pl__all_children_resident(ptChunk);

    if(!bChildrenResident || fRho <= fTauSubdivide)
    {
        const plDrawIndex tDraw = {
            .uIndexCount    = ptChunk->uIndexCount,
            .uVertexStart   = (uint32_t)(ptChunk->ptVertexHole->uOffset / sizeof(plTerrainVertex)),
            .uIndexStart    = (uint32_t)(ptChunk->ptIndexHole->uOffset / sizeof(uint32_t)),
            .tIndexBuffer   = ptTerrain->tIndexBuffer,
            .uInstanceCount = 1
        };

        gptGfx->draw_indexed(ptCmdBuffer, 1, &tDraw);
        *gptData->pdDrawCalls += 1;

        pl__touch_chunk(ptTerrain, ptChunk);

        if(fRho > fTauSubdivide)
        {
            for(uint32_t i = 0; i < 4; i++)
            {
                if(ptChunk->aptChildren[i])
                    pl__request_residency(ptTerrain, ptChunk->aptChildren[i]);
            }
        }
    }
    else
    {
        for(uint32_t i = 0; i < 4; i++)
        {
            if(ptChunk->aptChildren[i])
                pl__render_chunk_shadow_recursive(ptScene, ptTerrain, ptCamera, ptCmdBuffer, ptChunk->aptChildren[i], ptFile, uGlobalIndex, ptFrustum, fPixelsPerWorldUnit);
        }
    }
}

// Reuse camera invariants throughout each terrain root traversal.
static void
pl__render_chunk(plScene* ptScene, plTerrain* ptTerrain, const plCamera* ptCamera, plCommandBuffer* ptCmdBuffer, plTerrainChunk* ptChunk, plTerrainChunkFile* ptFile, uint32_t uGlobalIndex, float fViewportWidth)
{
    plFrustum tFrustum = {0};
    if(ptCamera->eProjectionType == PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE)
        pl__camera_build_perspective_frustum(ptCamera, &tFrustum);
    else
        pl__camera_build_orthographic_frustum(ptCamera, &tFrustum);
    const float fHorizontalFieldOfView = 2.0f * atanf(tanf(0.5f * ptCamera->fYFov) * ptCamera->fAspectRatio);
    const float fK = fViewportWidth / (2.0f * tanf(0.5f * fHorizontalFieldOfView));
    pl__render_chunk_recursive(ptScene, ptTerrain, ptCamera, ptCmdBuffer, ptChunk, ptFile, uGlobalIndex, &tFrustum, fK);
}

static void
pl__render_chunk_shadow(plScene* ptScene, plTerrain* ptTerrain, const plCamera* ptCamera, plCommandBuffer* ptCmdBuffer, plTerrainChunk* ptChunk, plTerrainChunkFile* ptFile, uint32_t uGlobalIndex, float fShadowViewportWidth, float fShadowViewportHeight)
{
    plFrustum tFrustum = {0};
    if(ptCamera->eProjectionType == PL_CAMERA_PROJECTION_TYPE_PERSPECTIVE)
        pl__camera_build_perspective_frustum(ptCamera, &tFrustum);
    else
        pl__camera_build_orthographic_frustum(ptCamera, &tFrustum);
    const float fPixelsPerWorldUnit = pl_maxf(0.5f * fShadowViewportWidth * fabsf(ptCamera->tProjMat.col[0].x), 0.5f * fShadowViewportHeight * fabsf(ptCamera->tProjMat.col[1].y));
    pl__render_chunk_shadow_recursive(ptScene, ptTerrain, ptCamera, ptCmdBuffer, ptChunk, ptFile, uGlobalIndex, &tFrustum, fPixelsPerWorldUnit);
}
