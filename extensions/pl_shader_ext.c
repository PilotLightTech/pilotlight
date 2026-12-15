/*
   pl_shader_ext.c
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] global data & APIs
// [SECTION] implementation
// [SECTION] script loading
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl.h"

// libs
#include "pl_string.h"
#include "pl_memory.h"
#define PL_MATH_INCLUDE_FUNCTIONS
#include "pl_math.h"

// extensions
#include "pl_shader_ext.h"
#include "pl_graphics_ext.h"
#include "pl_platform_ext.h" // file api
#include "pl_log_ext.h"
#include "pl_profile_ext.h"
#include "pl_screen_log_ext.h"
#include "pl_vfs_ext.h"
#include "pl_string_intern_ext.h"
#include "pl_shader_interop_cpu.h"

static const plMemoryI*  gptMemory = NULL;
#define PL_ALLOC(x)      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
#define PL_REALLOC(x, y) gptMemory->tracked_realloc((x), (y), __FILE__, __LINE__)
#define PL_FREE(x)       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)

#ifndef PL_DS_ALLOC
    #define PL_DS_ALLOC(x)                      gptMemory->tracked_realloc(NULL, (x), __FILE__, __LINE__)
    #define PL_DS_ALLOC_INDIRECT(x, FILE, LINE) gptMemory->tracked_realloc(NULL, (x), FILE, LINE)
    #define PL_DS_FREE(x)                       gptMemory->tracked_realloc((x), 0, __FILE__, __LINE__)
#endif

static const plLogI*          gptLog       = NULL;
static const plScreenLogI*    gptScreenLog = NULL;
static const plVfsI*          gptVfs       = NULL;
static const plStringInternI* gptString    = NULL;
static const plProfileI*      gptProfile    = NULL;
static const plLibraryI*      gptLibrary    = NULL;

#include "pl_ds.h"

// external
#ifndef PL_OFFLINE_SHADERS_ONLY
#include "shaderc/shaderc.h"

#ifdef PL_INCLUDE_SPIRV_CROSS
#include "spirv_cross/spirv_cross_c.h"
#endif

#endif

//-----------------------------------------------------------------------------
// [SECTION] global data & APIs
//-----------------------------------------------------------------------------

#ifndef PL_OFFLINE_SHADERS_ONLY
#ifdef PL_INCLUDE_SPIRV_CROSS
static spvc_context tSpirvCtx;
#endif
#endif

#define PL_SHADER_CACHE_VERSION 1

typedef struct _plShaderContext
{
    plTempAllocator tTempAllocator;
    plTempAllocator tTempAllocator2;
    uint8_t**       sbptShaderBytecodeCache;
    plShaderOptions tDefaultShaderOptions;
    bool            bInitialized;
    uint64_t        uLogChannel;

    plStringRepository* ptStringRepo;

    // Modules loaded this session, by cache key (see pl__shader_cache_key). Code is
    // owned by sbptShaderBytecodeCache or the SPIR-V Cross context.
    plHashMap64     tModuleHashmap;
    plShaderModule* sbtModules;

    #ifndef PL_OFFLINE_SHADERS_ONLY
    // Created on first compile and kept: releasing the last shaderc compiler shuts
    // glslang down, and reinitializing it costs ~50 ms per compile.
    shaderc_compiler_t tCompiler;
    #endif
} plShaderContext;

static plShaderContext* gptShaderCtx = NULL;

//-----------------------------------------------------------------------------
// [SECTION] implementation
//-----------------------------------------------------------------------------

plVec2
template_vert(plVertexShaderBuiltIns tBuiltIns, plDescriptorSet* atDescriptorSets, const void* pVertexDataIn, plVaryingData* ptVaryingDataOut) 
{
    return (plVec2){0};
}

plVec4
template_frag(plPixelShaderBuiltIns tBuiltIns, plDescriptorSet* atDescriptorSets, const plVaryingData* ptVaryingDataIn)
{
    return (plVec4){1.0f, 1.0f, 1.0f, 1.0f};
}

#ifndef PL_OFFLINE_SHADERS_ONLY

static shaderc_include_result*
pl_shaderc_include_resolve_fn(void* pUserData, const char* pcRequestedSource, int iType, const char* pcRequestingSource, size_t szIncludeDepth)
{
    plShaderOptions* ptOptions = pUserData;
    const char** apcIncludeDirectories = ptOptions ? ptOptions->apcIncludeDirectories : gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories;
    const uint32_t uIncludeDirectoriesCount = ptOptions ? ptOptions->_uIncludeDirectoriesCount : gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount;

    shaderc_include_result* ptResult = pl_temp_allocator_alloc(&gptShaderCtx->tTempAllocator, sizeof(shaderc_include_result));
    ptResult->user_data = ptOptions;
    ptResult->source_name = pcRequestedSource;
    ptResult->source_name_length = strlen(pcRequestedSource);

    bool bFound = false;
    for(uint32_t i = 0; i < uIncludeDirectoriesCount; i++)
    {
        char* pcFullSourcePath = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator, "%s%s", apcIncludeDirectories[i], pcRequestedSource);

        if(gptVfs->does_file_exist(pcFullSourcePath))
        {
            size_t szShaderSize = gptVfs->get_file_size_str(pcFullSourcePath);
            uint8_t* puVertexShaderCode = pl_temp_allocator_alloc(&gptShaderCtx->tTempAllocator, szShaderSize);
            plVfsFileHandle tHandle = gptVfs->open_file(pcFullSourcePath, PL_VFS_FILE_MODE_READ);
            gptVfs->read_file(tHandle, puVertexShaderCode, &szShaderSize);
            gptVfs->close_file(tHandle);
            ptResult->content = (const char*)puVertexShaderCode;
            ptResult->content_length = szShaderSize;
            bFound = true;
            break;
        }
    }

    return bFound ? ptResult : NULL;

}

static void
pl_shaderc_include_result_release_fn(void* pUserData, shaderc_include_result* ptIncludeResult)
{
    
}

static void
pl_spvc_error_callback(void* pUserData, const char* pcError)
{
    printf("SPIR-V Cross Error: %s\n", pcError);
}

#endif

// Finds the source in the option directories (allocated from tTempAllocator2);
// falls back to the name itself. NULL when neither exists.
static const char*
pl__shader_locate(const char* pcShader, const plShaderOptions* ptOptions)
{
    for(uint32_t i = 0; i < ptOptions->_uDirectoriesCount; i++)
    {
        const char* pcLocatedShader = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator2, "%s%s", ptOptions->apcDirectories[i], pcShader);
        if(gptVfs->does_file_exist(pcLocatedShader))
            return pcLocatedShader;
    }
    return gptVfs->does_file_exist(pcShader) ? pcShader : NULL;
}

#ifndef PL_CPU_BACKEND

// Hashes everything that determines the compiled module: the source, every file it
// #includes (resolved like pl_shaderc_include_resolve_fn), the macros, and the options
// that change code generation. Includes inside inactive #if blocks are hashed too,
// which only makes the key more conservative.
static uint64_t
pl__shader_cache_key(const char* pcLocatedShader, const char* pcEntryFunc, const plShaderOptions* ptOptions)
{
    const int iVersion = PL_SHADER_CACHE_VERSION;
    const plShaderFlags tOutputFlags = ptOptions->eFlags & (PL_SHADER_FLAGS_INCLUDE_DEBUG | PL_SHADER_FLAGS_METAL_OUTPUT | PL_SHADER_FLAGS_SPIRV_OUTPUT);
    uint64_t uKey = pl_hm_hash(&iVersion, sizeof(iVersion), 0);
    uKey = pl_hm_hash(&tOutputFlags, sizeof(tOutputFlags), uKey);
    uKey = pl_hm_hash(&ptOptions->eOptimizationLevel, sizeof(ptOptions->eOptimizationLevel), uKey);
    uKey = pl_hm_hash_str(pcEntryFunc, uKey);
    for(uint32_t i = 0; i < PL_MAX_SHADER_MACRO_DEFINITIONS; i++)
    {
        if(ptOptions->atMacroDefinitions[i].pcName == NULL)
            break;
        uKey = pl_hm_hash_str(ptOptions->atMacroDefinitions[i].pcName, uKey);
        uKey = pl_hm_hash_str(ptOptions->atMacroDefinitions[i].pcValue, uKey);
    }

    // breadth-first over the include graph, each file once
    const char** sbpcFiles = NULL;
    pl_sb_push(sbpcFiles, pcLocatedShader);
    for(uint32_t uFile = 0; uFile < pl_sb_size(sbpcFiles); uFile++)
    {
        size_t szSize = gptVfs->get_file_size_str(sbpcFiles[uFile]);
        char* pcSource = PL_ALLOC(szSize + 1);
        plVfsFileHandle tHandle = gptVfs->open_file(sbpcFiles[uFile], PL_VFS_FILE_MODE_READ);
        gptVfs->read_file(tHandle, pcSource, &szSize);
        gptVfs->close_file(tHandle);
        pcSource[szSize] = 0;

        uKey = pl_hm_hash_str(sbpcFiles[uFile], uKey);
        uKey = pl_hm_hash(pcSource, szSize, uKey);

        const char* pcNextLine = pcSource;
        while(pcNextLine)
        {
            const char* pcCursor = pcNextLine;
            pcNextLine = strchr(pcNextLine, '\n');
            if(pcNextLine)
                pcNextLine++;

            while(*pcCursor == ' ' || *pcCursor == '\t')
                pcCursor++;

            if(*pcCursor++ != '#')
                continue;

            while(*pcCursor == ' ' || *pcCursor == '\t')
                pcCursor++;

            if(strncmp(pcCursor, "include", 7) != 0)
                continue;

            pcCursor += 7;

            while(*pcCursor == ' ' || *pcCursor == '\t')
                pcCursor++;

            if(*pcCursor != '"' && *pcCursor != '<')
                continue;

            const char cClose = *pcCursor == '"' ? '"' : '>';
            const char* pcNameStart = ++pcCursor;

            while(*pcCursor && *pcCursor != cClose && *pcCursor != '\n')
                pcCursor++;

            if(*pcCursor != cClose)
                continue;

            const char* pcName = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator, "%.*s", (int)(pcCursor - pcNameStart), pcNameStart);
            for(uint32_t i = 0; i < ptOptions->_uIncludeDirectoriesCount; i++)
            {
                const char* pcPath = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator, "%s%s", ptOptions->apcIncludeDirectories[i], pcName);
                if(!gptVfs->does_file_exist(pcPath))
                    continue;
                bool bSeen = false;
                for(uint32_t j = 0; j < pl_sb_size(sbpcFiles); j++)
                {
                    if(pl_str_equal(sbpcFiles[j], pcPath))
                    {
                        bSeen = true;
                        break;
                    }
                }
                if(!bSeen)
                {
                    pl_sb_push(sbpcFiles, pcPath);
                }
                break;
            }
        }
        PL_FREE(pcSource);
    }
    pl_sb_free(sbpcFiles);
    pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator);
    return uKey;
}

#endif // PL_CPU_BACKEND

void
pl_shader_cleanup(void)
{
    pl_temp_allocator_free(&gptShaderCtx->tTempAllocator);
    pl_temp_allocator_free(&gptShaderCtx->tTempAllocator2);
    gptString->destroy_repository(gptShaderCtx->ptStringRepo);
}

bool
pl_shader_initialize(const plShaderOptions* ptShaderOptions)
{

    if(gptShaderCtx->bInitialized)
        return true;

    PL_PROFILE_BEGIN_SAMPLE(gptProfile, 0, __FUNCTION__);

    gptShaderCtx->ptStringRepo = gptString->create_repository();

    plLogExtChannelInit tLogInit = {
        .tType = PL_LOG_CHANNEL_TYPE_BUFFER | PL_LOG_CHANNEL_TYPE_CONSOLE
    };
    gptShaderCtx->uLogChannel = gptLog->add_channel("Shader", tLogInit);
    gptShaderCtx->bInitialized = true;
    gptShaderCtx->tDefaultShaderOptions.eOptimizationLevel = ptShaderOptions->eOptimizationLevel;
    gptShaderCtx->tDefaultShaderOptions.eFlags = ptShaderOptions->eFlags;
    if(ptShaderOptions->eFlags & PL_SHADER_FLAGS_AUTO_OUTPUT)
    {
        #ifdef PL_CPU_BACKEND
        #elif defined(PL_METAL_BACKEND)
            gptShaderCtx->tDefaultShaderOptions.eFlags |= PL_SHADER_FLAGS_METAL_OUTPUT;
        #elif defined(PL_VULKAN_BACKEND)
            gptShaderCtx->tDefaultShaderOptions.eFlags |= PL_SHADER_FLAGS_SPIRV_OUTPUT;
        #endif
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_INCLUDE_DEBUG)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_INCLUDE_DEBUG");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_ALWAYS_COMPILE)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_ALWAYS_COMPILE");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_NEVER_CACHE)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_NEVER_CACHE");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_METAL_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_METAL_OUTPUT");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_SPIRV_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_SPIRV_OUTPUT");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_AUTO_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized flag PL_SHADER_FLAGS_AUTO_OUTPUT");
    }

    gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[0] = gptString->intern_ex("./", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[1] = gptString->intern_ex("/shaders/", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount = 2;

    gptShaderCtx->tDefaultShaderOptions.apcDirectories[0] = gptString->intern_ex("./", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions.apcDirectories[1] = gptString->intern_ex("/shaders/", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions._uDirectoriesCount = 2;

    if(ptShaderOptions)
    {
        for(uint32_t i = 0; i < PL_MAX_SHADER_INCLUDE_DIRECTORIES; i++)
        {
            if(ptShaderOptions->apcIncludeDirectories[i])
            {
                gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[i + 2] = gptString->intern_ex(ptShaderOptions->apcIncludeDirectories[i], gptShaderCtx->ptStringRepo);
                PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "initialized include directory \"%s\"", ptShaderOptions->apcIncludeDirectories[i]);
            }
            else
                break;
            gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount++;
        }

        for(uint32_t i = 0; i < PL_MAX_SHADER_DIRECTORIES; i++)
        {
            if(ptShaderOptions->apcDirectories[i])
            {
                gptShaderCtx->tDefaultShaderOptions.apcDirectories[i + 2] = gptString->intern_ex(ptShaderOptions->apcDirectories[i], gptShaderCtx->ptStringRepo);
                PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "initialized directory \"%s\"", ptShaderOptions->apcDirectories[i]);
            }
            else
                break;
            gptShaderCtx->tDefaultShaderOptions._uDirectoriesCount++;
        }

        for(uint32_t i = 0; i < PL_MAX_SHADER_MACRO_DEFINITIONS; i++)
        {
            if(ptShaderOptions->atMacroDefinitions[i].pcName)
            {
                gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcName = gptString->intern_ex(ptShaderOptions->atMacroDefinitions[i].pcName, gptShaderCtx->ptStringRepo);
                gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcValue = gptString->intern_ex(ptShaderOptions->atMacroDefinitions[i].pcValue, gptShaderCtx->ptStringRepo);
                PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "added definition: %s = %s", ptShaderOptions->atMacroDefinitions[i].pcName, ptShaderOptions->atMacroDefinitions[i].pcValue);
            }
            else
                break;
            gptShaderCtx->tDefaultShaderOptions._uMacroDefinitionCount++;
        }
    }
    
    #ifndef PL_OFFLINE_SHADERS_ONLY
    #ifdef PL_INCLUDE_SPIRV_CROSS
    spvc_context_create(&tSpirvCtx);
    spvc_context_set_error_callback(tSpirvCtx, pl_spvc_error_callback, NULL);
    PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "initialized SPIRV cross");
    gptScreenLog->add_message_ex(0, 5.0, PL_COLOR_32_CYAN, 1.0f, "%s", "initialized SPIR-V Cross");
    #endif
    #endif

    PL_PROFILE_END_SAMPLE(gptProfile, 0);
    return true;
}

const plShaderOptions*
pl_shader_get_options(void)
{
    if(!gptShaderCtx->bInitialized)
        return NULL;
    return &gptShaderCtx->tDefaultShaderOptions;
}

void
pl_shader_set_options(const plShaderOptions* ptShaderOptions)
{

    if(!gptShaderCtx->bInitialized)
        return;

    gptShaderCtx->tDefaultShaderOptions.eOptimizationLevel = ptShaderOptions->eOptimizationLevel;
    gptShaderCtx->tDefaultShaderOptions.eFlags = ptShaderOptions->eFlags;
    if(ptShaderOptions->eFlags & PL_SHADER_FLAGS_AUTO_OUTPUT)
    {
        #ifdef PL_CPU_BACKEND
        #elif defined(PL_METAL_BACKEND)
            gptShaderCtx->tDefaultShaderOptions.eFlags |= PL_SHADER_FLAGS_METAL_OUTPUT;
        #elif defined(PL_VULKAN_BACKEND)
            gptShaderCtx->tDefaultShaderOptions.eFlags |= PL_SHADER_FLAGS_SPIRV_OUTPUT;
        #endif
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_INCLUDE_DEBUG)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_INCLUDE_DEBUG");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_ALWAYS_COMPILE)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_ALWAYS_COMPILE");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_NEVER_CACHE)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_NEVER_CACHE");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_METAL_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_METAL_OUTPUT");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_SPIRV_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_SPIRV_OUTPUT");
    }

    if(gptShaderCtx->tDefaultShaderOptions.eFlags & PL_SHADER_FLAGS_AUTO_OUTPUT)
    {
        PL_LOG_INFO(gptLog, gptShaderCtx->uLogChannel, "set flag PL_SHADER_FLAGS_AUTO_OUTPUT");
    }

    for(uint32_t i = 0; i < PL_MAX_SHADER_INCLUDE_DIRECTORIES; i++)
    {
        // gptString->remove(gptShaderCtx->ptStringRepo, gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[i]);
        gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[i] = NULL;
    }
    for(uint32_t i = 0; i < PL_MAX_SHADER_DIRECTORIES; i++)
    {
        // gptString->remove(gptShaderCtx->ptStringRepo, gptShaderCtx->tDefaultShaderOptions.apcDirectories[i]);
        gptShaderCtx->tDefaultShaderOptions.apcDirectories[i] = NULL;
    }
    for(uint32_t i = 0; i < PL_MAX_SHADER_MACRO_DEFINITIONS; i++)
    {
        // gptString->remove(gptShaderCtx->ptStringRepo, gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcName);
        // gptString->remove(gptShaderCtx->ptStringRepo, gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcValue);
        gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcName = NULL;
        gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[i].pcValue = NULL;
    }

    gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[0] = gptString->intern_ex("./", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount = 1;

    gptShaderCtx->tDefaultShaderOptions.apcDirectories[0] = gptString->intern_ex("./", gptShaderCtx->ptStringRepo);
    gptShaderCtx->tDefaultShaderOptions._uDirectoriesCount = 1;
    
    gptShaderCtx->tDefaultShaderOptions._uMacroDefinitionCount = 0;

    if(ptShaderOptions)
    {
        for(uint32_t i = 0; i < PL_MAX_SHADER_INCLUDE_DIRECTORIES; i++)
        {
            if(ptShaderOptions->apcIncludeDirectories[i])
            {
                bool bDuplicate = false;
                for(uint32_t j = 0; j < PL_MAX_SHADER_INCLUDE_DIRECTORIES; j++)
                {
                    if(gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[j])
                    {
                        if(pl_str_equal(gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[j], ptShaderOptions->apcIncludeDirectories[i]))
                        {
                            bDuplicate = true;
                            break;
                        }
                    }
                    else
                    {
                        break;
                    }
                }
                if(!bDuplicate)
                {
                    gptShaderCtx->tDefaultShaderOptions.apcIncludeDirectories[gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount] = gptString->intern_ex(ptShaderOptions->apcIncludeDirectories[i], gptShaderCtx->ptStringRepo);
                    PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "set include directory \"%s\"", ptShaderOptions->apcIncludeDirectories[i]);
                    gptShaderCtx->tDefaultShaderOptions._uIncludeDirectoriesCount++;
                }
            }
            else
                break;
        }

        for(uint32_t i = 0; i < PL_MAX_SHADER_DIRECTORIES; i++)
        {
            if(ptShaderOptions->apcDirectories[i])
            {
                bool bDuplicate = false;
                for(uint32_t j = 0; j < PL_MAX_SHADER_DIRECTORIES; j++)
                {
                    if(gptShaderCtx->tDefaultShaderOptions.apcDirectories[j])
                    {
                        if(pl_str_equal(gptShaderCtx->tDefaultShaderOptions.apcDirectories[j], ptShaderOptions->apcDirectories[i]))
                        {
                            bDuplicate = true;
                            break;
                        }
                    }
                    else
                        break;
                }
                if(!bDuplicate)
                {
                    gptShaderCtx->tDefaultShaderOptions.apcDirectories[gptShaderCtx->tDefaultShaderOptions._uDirectoriesCount] = gptString->intern_ex(ptShaderOptions->apcDirectories[i], gptShaderCtx->ptStringRepo);
                    gptShaderCtx->tDefaultShaderOptions._uDirectoriesCount++;
                    PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "set directory \"%s\"", ptShaderOptions->apcDirectories[i]);
                }
            }
            else
                break;
            
        }

        for(uint32_t i = 0; i < PL_MAX_SHADER_MACRO_DEFINITIONS; i++)
        {
            if(ptShaderOptions->atMacroDefinitions[i].pcName)
            {
                bool bDuplicate = false;
                for(uint32_t j = 0; j < PL_MAX_SHADER_MACRO_DEFINITIONS; j++)
                {
                    if(gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[j].pcName)
                    {
                        if(pl_str_equal(gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[j].pcName, ptShaderOptions->atMacroDefinitions[i].pcName))
                        {
                            bDuplicate = true;
                            break;
                        }
                    }
                    else
                        break;
                }
                if(!bDuplicate)
                {
                    gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[gptShaderCtx->tDefaultShaderOptions._uMacroDefinitionCount].pcName = gptString->intern_ex(ptShaderOptions->atMacroDefinitions[i].pcName, gptShaderCtx->ptStringRepo);
                    gptShaderCtx->tDefaultShaderOptions.atMacroDefinitions[gptShaderCtx->tDefaultShaderOptions._uMacroDefinitionCount].pcValue = gptString->intern_ex(ptShaderOptions->atMacroDefinitions[i].pcValue, gptShaderCtx->ptStringRepo);
                    gptShaderCtx->tDefaultShaderOptions._uMacroDefinitionCount++;
                    PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "added definition: %s = %s", ptShaderOptions->atMacroDefinitions[i].pcName, ptShaderOptions->atMacroDefinitions[i].pcValue);
                }
            }
            else
                break;
            
        }
    }
}

void
pl_shader_write_to_disk(const char* pcShader, const plShaderModule* ptModule)
{
    plVfsFileHandle tHandle = gptVfs->open_file(pcShader, PL_VFS_FILE_MODE_WRITE);
    gptVfs->write_file(tHandle, ptModule->puCode, ptModule->szCodeSize);
    gptVfs->close_file(tHandle);
    PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "write shader to disk \"%s\"", pcShader);
}

plShaderModule
pl_shader_read_from_disk(const char* pcShader, const char* pcEntryFunc)
{
    plShaderModule tModule = {0};
    if(pcShader && gptVfs->does_file_exist(pcShader))
    {
        tModule.szCodeSize = gptVfs->get_file_size_str(pcShader);
        plVfsFileHandle tHandle = gptVfs->open_file(pcShader, PL_VFS_FILE_MODE_READ);
        tModule.puCode = PL_ALLOC(tModule.szCodeSize + 1);
        memset(tModule.puCode, 0, tModule.szCodeSize + 1);
        gptVfs->read_file(tHandle, tModule.puCode, &tModule.szCodeSize);
        gptVfs->close_file(tHandle);
        pl_sb_push(gptShaderCtx->sbptShaderBytecodeCache, tModule.puCode);
        tModule.pcEntryFunc = pcEntryFunc;
    }
    PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "read shader from disk \"%s\", %s", pcShader, tModule.szCodeSize > 0 ? "SUCCESS" : "FAIL");
    return tModule;
}

plShaderModule
pl_shader_compile_glsl(const char* pcShader, const char* pcEntryFunc, plShaderOptions* ptOptions)
{

    plShaderModule tModule = {0};

    PL_LOG_DEBUG_F(gptLog, gptShaderCtx->uLogChannel, "try to compile: \"%s\"", pcShader);

    #ifndef PL_OFFLINE_SHADERS_ONLY
    if(gptShaderCtx->tCompiler == NULL)
        gptShaderCtx->tCompiler = shaderc_compiler_initialize();
    shaderc_compiler_t tCompiler = gptShaderCtx->tCompiler;
    shaderc_compile_options_t tShaderRcOptions = shaderc_compile_options_initialize();

    if(ptOptions && ptOptions != &gptShaderCtx->tDefaultShaderOptions)
    {
        ptOptions->_uIncludeDirectoriesCount = 0;
        ptOptions->_uDirectoriesCount = 0;
        for(uint32_t i = 0; i < PL_MAX_SHADER_INCLUDE_DIRECTORIES; i++)
        {
            if(ptOptions->apcIncludeDirectories[i])
                ptOptions->_uIncludeDirectoriesCount++;
            else
                break;
        }
        for(uint32_t i = 0; i < PL_MAX_SHADER_DIRECTORIES; i++)
        {
            if(ptOptions->apcDirectories[i])
                ptOptions->_uDirectoriesCount++;
            else
                break;
        }
    }

    shaderc_compile_options_set_include_callbacks(tShaderRcOptions, pl_shaderc_include_resolve_fn, pl_shaderc_include_result_release_fn, ptOptions);
    pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator);

    if(ptOptions == NULL)
        ptOptions = &gptShaderCtx->tDefaultShaderOptions;

    const char* pcLocatedShader = pl__shader_locate(pcShader, ptOptions);
    if(pcLocatedShader == NULL)
    {
        PL_LOG_WARN_F(gptLog, gptShaderCtx->uLogChannel, "shader not found: \"%s\"", pcShader);
        shaderc_compile_options_release(tShaderRcOptions);
        pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
        return tModule;
    }
    PL_LOG_DEBUG_F(gptLog, gptShaderCtx->uLogChannel, "found shader: \"%s\"", pcLocatedShader);
        
    // Metal argument buffers use the complete engine bind-group layout.
    // Keep inactive bindings through SPIR-V optimization so SPIRV-Cross can
    // retain them with MSL_FORCE_ACTIVE_ARGUMENT_BUFFER_RESOURCES below.
    if(ptOptions->eFlags & PL_SHADER_FLAGS_METAL_OUTPUT)
        shaderc_compile_options_set_preserve_bindings(tShaderRcOptions, true);

    switch(ptOptions->eOptimizationLevel)
    {

        case PL_SHADER_OPTIMIZATION_SIZE:
            shaderc_compile_options_set_optimization_level(tShaderRcOptions, shaderc_optimization_level_size);
            break;
        case PL_SHADER_OPTIMIZATION_PERFORMANCE:
            shaderc_compile_options_set_optimization_level(tShaderRcOptions, shaderc_optimization_level_performance);
            break;
        
        case PL_SHADER_OPTIMIZATION_NONE:
        default:
            shaderc_compile_options_set_optimization_level(tShaderRcOptions, shaderc_optimization_level_zero);
            break;
    }

    if(ptOptions->eFlags & PL_SHADER_FLAGS_INCLUDE_DEBUG)
        shaderc_compile_options_set_generate_debug_info(tShaderRcOptions);

    shaderc_compile_options_add_macro_definition(tShaderRcOptions, "PL_SHADER_CODE", 14, "1", 1);

    for(uint32_t i = 0; i < PL_MAX_SHADER_MACRO_DEFINITIONS; i++)
    {
        if(ptOptions->atMacroDefinitions[i].pcName == NULL)
            break;

        shaderc_compile_options_add_macro_definition(tShaderRcOptions,
            ptOptions->atMacroDefinitions[i].pcName,
            strlen(ptOptions->atMacroDefinitions[i].pcName),
            ptOptions->atMacroDefinitions[i].pcValue,
            strlen(ptOptions->atMacroDefinitions[i].pcValue));
    }

    // shaderc_compile_options_set_forced_version_profile(tOptions, 450, shaderc_profile_core);
    
    size_t szShaderSize = gptVfs->get_file_size_str(pcLocatedShader);
    uint8_t* puShaderCode = PL_ALLOC(szShaderSize);
    memset(puShaderCode, 0, szShaderSize);
    plVfsFileHandle tHandle = gptVfs->open_file(pcLocatedShader, PL_VFS_FILE_MODE_READ);
    gptVfs->read_file(tHandle, puShaderCode, &szShaderSize);
    pl_sb_push(gptShaderCtx->sbptShaderBytecodeCache, puShaderCode);
    gptVfs->close_file(tHandle);

    char acExtension[64] = {0};
    pl_str_get_file_extension(pcShader, acExtension, 64);

    shaderc_shader_kind tShaderKind = 0;
    if(acExtension[0] == 'c')
    {
        shaderc_compile_options_add_macro_definition(tShaderRcOptions, "PL_COMPUTE_CODE", 15, "1", 1);
        tShaderKind = shaderc_glsl_compute_shader;
    }
    else if(acExtension[0] == 'f')
    {
        shaderc_compile_options_add_macro_definition(tShaderRcOptions, "PL_FRAGMENT_CODE", 16, "1", 1);
        tShaderKind = shaderc_glsl_fragment_shader;
    }
    else if(acExtension[0] == 'v')
    {
        shaderc_compile_options_add_macro_definition(tShaderRcOptions, "PL_VERTEX_CODE", 14, "1", 1);
        tShaderKind = shaderc_glsl_vertex_shader;
    }
    else
    {
        PL_ASSERT("unknown glsl shader type");
    }

    shaderc_compilation_result_t tresult = shaderc_compile_into_spv(
        tCompiler,
        (const char*)puShaderCode,
        szShaderSize,
        tShaderKind,
        pcLocatedShader,
        pcEntryFunc,
        tShaderRcOptions);

    size_t uNumErrors = shaderc_result_get_num_errors(tresult);
    if(uNumErrors)
    {
        gptScreenLog->add_message_ex(0, 30.0, PL_COLOR_32_RED, 1.25f,"\"%s\" compilation errors: \"%s\"", pcShader, shaderc_result_get_error_message(tresult));
        PL_LOG_ERROR_F(gptLog, gptShaderCtx->uLogChannel, "\"%s\" compilation errors: \"%s\"", pcShader, shaderc_result_get_error_message(tresult));
        tModule.szCodeSize = 0;
        tModule.puCode = NULL;
        tModule.pcEntryFunc = NULL;
    }
    else
    {
        gptScreenLog->add_message_ex(0, 3.0, PL_COLOR_32_CYAN, 1.0f, "compiled: \"%s\"", pcShader);
        PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "compiled: \"%s\"", pcShader);
        tModule.szCodeSize = shaderc_result_get_length(tresult);
        tModule.puCode = PL_ALLOC(tModule.szCodeSize);
        memcpy(tModule.puCode, shaderc_result_get_bytes(tresult), tModule.szCodeSize);
        pl_sb_push(gptShaderCtx->sbptShaderBytecodeCache, tModule.puCode);
        tModule.pcEntryFunc = pcEntryFunc;
    }
    shaderc_result_release(tresult);
    shaderc_compile_options_release(tShaderRcOptions);

    #ifdef PL_INCLUDE_SPIRV_CROSS
    if(ptOptions->eFlags & PL_SHADER_FLAGS_METAL_OUTPUT)
    {
        PL_LOG_INFO_F(gptLog, gptShaderCtx->uLogChannel, "cross compiling \"%s\" to MSL", pcShader);
        if(tShaderKind == shaderc_glsl_vertex_shader)
        {
            spvc_parsed_ir ir = NULL;
            spvc_context_parse_spirv(tSpirvCtx, (const SpvId*)tModule.puCode, tModule.szCodeSize / sizeof(SpvId) , &ir);

            spvc_compiler tMslCompiler;
            spvc_context_create_compiler(tSpirvCtx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &tMslCompiler);

            spvc_compiler_options tOptions;
            spvc_compiler_create_compiler_options(tMslCompiler, &tOptions);

            spvc_compiler_options_set_uint(tOptions, SPVC_COMPILER_OPTION_MSL_VERSION, 30000);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ARGUMENT_BUFFERS, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_FLIP_VERTEX_Y, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_FORCE_ACTIVE_ARGUMENT_BUFFER_RESOURCES, true);

            spvc_compiler_rename_entry_point(tMslCompiler, tModule.pcEntryFunc, "vertex_main", SpvExecutionModelVertex);

            const spvc_reflected_resource *list = NULL;
            spvc_resources resources = NULL;
            size_t count = 0;
            spvc_compiler_create_shader_resources(tMslCompiler, &resources);
            spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, &list, &count);

            for (size_t i = 0; i < count; i++)
            {
                if(spvc_compiler_get_decoration(tMslCompiler, list[i].id, SpvDecorationDescriptorSet) == 3)
                {
                    spvc_compiler_msl_add_inline_uniform_block(tMslCompiler, 3, 0);
                    break;
                }
            }

            spvc_compiler_install_compiler_options(tMslCompiler, tOptions);
            spvc_compiler_compile(tMslCompiler, (const char**)&tModule.puCode);
        }
        else if(tShaderKind == shaderc_glsl_fragment_shader)
        {
            spvc_parsed_ir ir = NULL;
            spvc_context_parse_spirv(tSpirvCtx, (const SpvId*)tModule.puCode, tModule.szCodeSize / sizeof(SpvId) , &ir);

            spvc_compiler tMslCompiler;
            spvc_context_create_compiler(tSpirvCtx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &tMslCompiler);

            spvc_compiler_options tOptions;
            spvc_compiler_create_compiler_options(tMslCompiler, &tOptions);

            spvc_compiler_options_set_uint(tOptions, SPVC_COMPILER_OPTION_MSL_VERSION, 30000);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ARGUMENT_BUFFERS, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_FORCE_ACTIVE_ARGUMENT_BUFFER_RESOURCES, true);

            spvc_compiler_rename_entry_point(tMslCompiler, tModule.pcEntryFunc, "fragment_main", SpvExecutionModelFragment);

            const spvc_reflected_resource *list = NULL;
            spvc_resources resources = NULL;
            size_t count = 0;
            spvc_compiler_create_shader_resources(tMslCompiler, &resources);
            spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, &list, &count);

            for (size_t i = 0; i < count; i++)
            {
                if(spvc_compiler_get_decoration(tMslCompiler, list[i].id, SpvDecorationDescriptorSet) == 3)
                {
                    spvc_compiler_msl_add_inline_uniform_block(tMslCompiler, 3, 0);
                    break;
                }
            }

            spvc_compiler_install_compiler_options(tMslCompiler, tOptions);
            spvc_compiler_compile(tMslCompiler, (const char**)&tModule.puCode);
        }
        else if(tShaderKind == shaderc_glsl_compute_shader)
        {
            spvc_parsed_ir ir = NULL;
            spvc_context_parse_spirv(tSpirvCtx, (const SpvId*)tModule.puCode, tModule.szCodeSize / sizeof(SpvId) , &ir);

            spvc_compiler tMslCompiler;
            spvc_context_create_compiler(tSpirvCtx, SPVC_BACKEND_MSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &tMslCompiler);

            spvc_compiler_options tOptions;
            spvc_compiler_create_compiler_options(tMslCompiler, &tOptions);

            spvc_compiler_options_set_uint(tOptions, SPVC_COMPILER_OPTION_MSL_VERSION, 30000);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ARGUMENT_BUFFERS, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_ENABLE_DECORATION_BINDING, true);
            spvc_compiler_options_set_bool(tOptions, SPVC_COMPILER_OPTION_MSL_FORCE_ACTIVE_ARGUMENT_BUFFER_RESOURCES, true);

            spvc_compiler_rename_entry_point(tMslCompiler, tModule.pcEntryFunc, "kernel_main", SpvExecutionModelGLCompute);

            const spvc_reflected_resource *list = NULL;
            spvc_resources resources = NULL;
            size_t count = 0;
            spvc_compiler_create_shader_resources(tMslCompiler, &resources);
            spvc_resources_get_resource_list_for_type(resources, SPVC_RESOURCE_TYPE_UNIFORM_BUFFER, &list, &count);

            for (size_t i = 0; i < count; i++)
            {
                if(spvc_compiler_get_decoration(tMslCompiler, list[i].id, SpvDecorationDescriptorSet) == 3)
                {
                    spvc_compiler_msl_add_inline_uniform_block(tMslCompiler, 3, 0);
                    break;
                }
            }

            spvc_compiler_install_compiler_options(tMslCompiler, tOptions);
            spvc_compiler_compile(tMslCompiler, (const char**)&tModule.puCode);
        }
        if(tModule.puCode)
            tModule.szCodeSize = strlen((const char*)tModule.puCode);
    }
    #endif // PL_INCLUDE_SPIRV_CROSS
    pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
    #endif // PL_OFFLINE_SHADERS_ONLY
    return tModule;
}

plShaderModule
pl_shader_load_glsl(const char* pcShader, const char* pcEntryFunc, const char* pcFile, plShaderOptions* ptOptions)
{
    PL_LOG_DEBUG_F(gptLog, gptShaderCtx->uLogChannel, "try to load: \"%s\"", pcShader);

    if(ptOptions && ptOptions != &gptShaderCtx->tDefaultShaderOptions)
    {
        ptOptions->_uIncludeDirectoriesCount = 0;
        ptOptions->_uDirectoriesCount = 0;
        for(uint32_t i = 0; i < PL_MAX_SHADER_INCLUDE_DIRECTORIES; i++)
        {
            if(ptOptions->apcIncludeDirectories[i])
                ptOptions->_uIncludeDirectoriesCount++;
            else
                break;
        }
        for(uint32_t i = 0; i < PL_MAX_SHADER_DIRECTORIES; i++)
        {
            if(ptOptions->apcDirectories[i])
                ptOptions->_uDirectoriesCount++;
            else
                break;
        }

        if(ptOptions->eFlags & PL_SHADER_FLAGS_AUTO_OUTPUT)
        {
            #ifdef PL_CPU_BACKEND
            #elif defined(PL_METAL_BACKEND)
                ptOptions->eFlags |= PL_SHADER_FLAGS_METAL_OUTPUT;
            #elif defined(PL_VULKAN_BACKEND)
                ptOptions->eFlags |= PL_SHADER_FLAGS_SPIRV_OUTPUT;
            #endif
        }
    }

    if(ptOptions == NULL)
        ptOptions = &gptShaderCtx->tDefaultShaderOptions;

    plShaderModule tModule = {0};

    // #define PL_CPU_BACKEND
    #ifdef PL_CPU_BACKEND

    char pcFileNameOnly[128] = {0};
    pl_str_get_file_name_only(pcShader, pcFileNameOnly, 128);
    size_t szLength = strlen(pcShader);

    const char* pcLibraryName = NULL;
    const char* pcFunctionName = NULL;
    if(pcShader[szLength - 1] == 't')
    {
        pcLibraryName = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator2, "%s_vert", pcFileNameOnly);
        pcFunctionName = "main_vert";
    }
    else if(pcShader[szLength - 1] == 'g')
    {
        pcLibraryName = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator2, "%s_frag", pcFileNameOnly);
        pcFunctionName = "main_frag";
    }
    else if(pcShader[szLength - 1] == 'p')
    {
        pcLibraryName = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator2, "%s_comp", pcFileNameOnly);
        pcFunctionName = "main_comp";
    }

    plLibraryDesc tLibraryDesc = {
        .pcName = pcLibraryName
    };
    plSharedLibrary* ptShaderLibrary = NULL;
    plLibraryResult tLibraryResult = gptLibrary->load(tLibraryDesc, &ptShaderLibrary);

    if(tLibraryResult == PL_LIBRARY_RESULT_SUCCESS)
        tModule.puCode = (uint8_t*)gptLibrary->load_function(ptShaderLibrary, pcFunctionName);
    else if(pcShader[szLength - 1] == 't')
        tModule.puCode = (uint8_t*)template_vert;
    else if(pcShader[szLength - 1] == 'g')
        tModule.puCode = (uint8_t*)template_vert;
    else if(pcShader[szLength - 1] == 'p')
        tModule.puCode = (uint8_t*)template_vert;

    #else

    const char* pcFileNameOnly = pl_str_get_file_name(pcShader, NULL, 0);
    const char* pcExtension = "spv";
    if(ptOptions->eFlags & PL_SHADER_FLAGS_METAL_OUTPUT)
        pcExtension = "metal";
    const bool bUseCache = !(ptOptions->eFlags & PL_SHADER_FLAGS_ALWAYS_COMPILE);

    // An explicit file, or a precompiled module shipped beside the sources, is used as-is.
    const char* pcPrecompiled = pcFile;
    for(uint32_t i = 0; pcPrecompiled == NULL && i < ptOptions->_uDirectoriesCount; i++)
    {
        const char* pcCandidate = pl_temp_allocator_sprintf(&gptShaderCtx->tTempAllocator2, "%s%s.%s", ptOptions->apcDirectories[i], pcFileNameOnly, pcExtension);
        if(gptVfs->does_file_exist(pcCandidate))
            pcPrecompiled = pcCandidate;
    }
    if(pcPrecompiled && bUseCache)
    {
        PL_LOG_DEBUG_F(gptLog, gptShaderCtx->uLogChannel, "precompiled shader found: \"%s\"", pcPrecompiled);
        tModule = pl_shader_read_from_disk(pcPrecompiled, pcEntryFunc);
        if(tModule.szCodeSize > 0)
        {
            pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
            return tModule;
        }
    }

    // Otherwise reuse a module from this session or from /cache/shaders, keyed on the
    // source, its includes and the options, so edits and option changes miss the cache.
    const char* pcLocatedShader = pl__shader_locate(pcShader, ptOptions);
    if(pcLocatedShader == NULL)
    {
        tModule = pl_shader_compile_glsl(pcShader, pcEntryFunc, ptOptions); // reports the missing file
        pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
        return tModule;
    }
    const uint64_t uKey = pl__shader_cache_key(pcLocatedShader, pcEntryFunc, ptOptions);

    uint64_t uModuleIndex = 0;
    if(bUseCache && pl_hm_has_key_ex(&gptShaderCtx->tModuleHashmap, uKey, &uModuleIndex))
    {
        tModule = gptShaderCtx->sbtModules[uModuleIndex];
        tModule.pcEntryFunc = pcEntryFunc;
        pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
        return tModule;
    }

    char acCacheFile[1024] = {0};
    pl_snprintf(acCacheFile, sizeof(acCacheFile), "/cache/shaders/%s.%016llx.%s", pcFileNameOnly, (unsigned long long)uKey, pcExtension);
    if(bUseCache && gptVfs->does_file_exist(acCacheFile))
        tModule = pl_shader_read_from_disk(acCacheFile, pcEntryFunc);

    if(tModule.szCodeSize == 0)
    {
        tModule = pl_shader_compile_glsl(pcShader, pcEntryFunc, ptOptions);
        if(!(ptOptions->eFlags & PL_SHADER_FLAGS_NEVER_CACHE) && tModule.szCodeSize > 0)
            pl_shader_write_to_disk(acCacheFile, &tModule);
    }

    if(bUseCache && tModule.szCodeSize > 0)
    {
        pl_hm_insert(&gptShaderCtx->tModuleHashmap, uKey, pl_sb_size(gptShaderCtx->sbtModules));
        pl_sb_push(gptShaderCtx->sbtModules, tModule);
    }
    #endif
    pl_temp_allocator_reset(&gptShaderCtx->tTempAllocator2);
    return tModule;
}

//-----------------------------------------------------------------------------
// [SECTION] script loading
//-----------------------------------------------------------------------------

void
pl_load_shader_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{
    const plShaderI tApi = {
        .initialize     = pl_shader_initialize,
        .cleanup        = pl_shader_cleanup,
        .set_options    = pl_shader_set_options,
        .get_options    = pl_shader_get_options,
        .load_glsl      = pl_shader_load_glsl,
        .compile_glsl   = pl_shader_compile_glsl,
        .write_to_disk  = pl_shader_write_to_disk,
        .read_from_disk = pl_shader_read_from_disk,
    };
    pl_set_api(ptApiRegistry, plShaderI, &tApi);

    gptLog = pl_get_api_latest(ptApiRegistry, plLogI);
    gptMemory = pl_get_api_latest(ptApiRegistry, plMemoryI);
    gptScreenLog = pl_get_api_latest(ptApiRegistry, plScreenLogI);
    gptVfs = pl_get_api_latest(ptApiRegistry, plVfsI);
    gptProfile = pl_get_api_latest(ptApiRegistry, plProfileI);
    gptString = pl_get_api_latest(ptApiRegistry, plStringInternI);
    gptLibrary = pl_get_api_latest(ptApiRegistry, plLibraryI);

    const plDataRegistryI* ptDataRegistry = pl_get_api_latest(ptApiRegistry, plDataRegistryI);
    if(bReload)
    {
        gptShaderCtx = ptDataRegistry->get_data("plShaderContext");

        #ifndef PL_OFFLINE_SHADERS_ONLY
        // The compiler belongs to the previous library's shaderc/glslang state; this
        // library creates its own on the next compile.
        gptShaderCtx->tCompiler = NULL;

        #ifdef PL_INCLUDE_SPIRV_CROSS
        tSpirvCtx = *(spvc_context*)ptDataRegistry->get_data("spvc_context");
        #endif
        #endif
    }
    else // first load
    {
        static plShaderContext gtShaderCtx = {0};
        gptShaderCtx = &gtShaderCtx;
        ptDataRegistry->set_data("plShaderContext", gptShaderCtx);

        #ifndef PL_OFFLINE_SHADERS_ONLY
        #ifdef PL_INCLUDE_SPIRV_CROSS
        ptDataRegistry->set_data("spvc_context", &tSpirvCtx);
        #endif
        #endif
    }
}

void
pl_unload_shader_ext(plApiRegistryI* ptApiRegistry, bool bReload)
{

    if(bReload)
        return;
        
    const plShaderI* ptApi = pl_get_api_latest(ptApiRegistry, plShaderI);
    ptApiRegistry->remove_api(ptApi);
        
    #ifndef PL_OFFLINE_SHADERS_ONLY
    #ifdef PL_INCLUDE_SPIRV_CROSS
    spvc_context_destroy(tSpirvCtx);
    #endif
    if(gptShaderCtx->tCompiler)
        shaderc_compiler_release(gptShaderCtx->tCompiler);
    gptShaderCtx->tCompiler = NULL;
    #endif
    pl_hm_free(&gptShaderCtx->tModuleHashmap);
    pl_sb_free(gptShaderCtx->sbtModules);
    for(uint32_t i = 0; i < pl_sb_size(gptShaderCtx->sbptShaderBytecodeCache); i++)
    {
        PL_FREE(gptShaderCtx->sbptShaderBytecodeCache[i]);
    }
    pl_sb_free(gptShaderCtx->sbptShaderBytecodeCache);
    gptShaderCtx = NULL;
}

#define PL_STRING_IMPLEMENTATION
#include "pl_string.h"
#undef PL_STRING_IMPLEMENTATION

#define PL_MEMORY_IMPLEMENTATION
#include "pl_memory.h"
#undef PL_MEMORY_IMPLEMENTATION

#ifdef PL_USE_STB_SPRINTF
    #define STB_SPRINTF_IMPLEMENTATION
    #include "stb_sprintf.h"
    #undef STB_SPRINTF_IMPLEMENTATION
#endif
