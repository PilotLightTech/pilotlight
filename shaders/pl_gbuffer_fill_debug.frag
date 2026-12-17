#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

/*
   gbuffer_fill.frag
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] specialization constants
// [SECTION] bind group 0
// [SECTION] bind group 1
// [SECTION] dynamic bind group
// [SECTION] input & output
// [SECTION] helpers
// [SECTION] entry
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_bg_scene.inc"
#define PL_GBUFFER_VIEW
#include "pl_bg_view.inc"
#include "pl_probe.glsl"

//-----------------------------------------------------------------------------
// [SECTION] specialication constants
//-----------------------------------------------------------------------------

layout(constant_id = 0) const int tShaderDebugMode = 0;

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynData tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------

layout(location = 0) out vec4 outFinal;
layout(location = 1) out vec4 outAlbedo;
layout(location = 2) out vec2 outNormal;
layout(location = 3) out vec4 outAOMetalnessRoughness;

// output
layout(location = 0) in plShaderOut {
    vec3 tRelativePosition;
    vec4 tViewPosition;
    vec2 tUV[2];
    vec4 tColor;
    vec3 tWorldNormal;
    mat3 tTBN;
    flat uint uProbeSelection;
    vec2 tWaterPosition; // undisplaced camera-relative XZ for wave normals
} tShaderIn;

#include "pl_math.glsl"
#include "pl_decals.glsl"
#define PL_INCLUDE_MATERIAL_FUNCTIONS
#include "pl_material_info.glsl"


//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main() 
{
    
    plGpuMaterial material = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex];
    vec4 tBaseColor = getBaseColor(material.tBaseColorFactor, material.aiTextureUVSet[PL_TEXTURE_BASE_COLOR], tObjectInfo.tData.iMaterialIndex);
    tBaseColor.rgb = pl_apply_decals(tBaseColor.rgb, tShaderIn.tRelativePosition, tShaderIn.tWorldNormal);

    if(material.eAlphaMode == PL_SHADER_ALPHA_MODE_OPAQUE)
    {
        tBaseColor.a = 1.0;
    }
    
    MaterialInfo materialInfo;
    materialInfo.f0_dielectric = vec3(0.04);
    materialInfo.baseColor = tBaseColor.rgb;
    
    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS))
    {
        materialInfo = getMetallicRoughnessInfo(materialInfo, material.fMetallicFactor, material.fRoughnessFactor, tObjectInfo.tData.iMaterialIndex);
    }

    materialInfo.perceptualRoughness = clamp(materialInfo.perceptualRoughness, 0.0, 1.0);
    materialInfo.metallic = clamp(materialInfo.metallic, 0.0, 1.0);

    // Roughness is authored as perceptual roughness; as is convention,
    // convert to material roughness by squaring the perceptual roughness.
    materialInfo.alphaRoughness = materialInfo.perceptualRoughness * materialInfo.perceptualRoughness;
    
    // Anything less than 2% is physically impossible and is instead considered to be shadowing. Compare to "Real-Time-Rendering" 4th editon on page 325.
    materialInfo.f90 = vec3(1.0);
    materialInfo.f90_dielectric = materialInfo.f90;

    // ambient occlusion
    float ao = 1.0;
    if(bool(material.iTextureMappingFlags & PL_HAS_OCCLUSION_MAP))
    {
        ao = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_OCCLUSION])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_OCCLUSION, tObjectInfo.tData.iMaterialIndex)).r;
        ao = (1.0 + material.fOcclusionStrength * (ao - 1.0)); 
    }


    // fill g-buffer
    outAlbedo = tBaseColor;
    NormalInfo tNormalInfo = pl_get_normal_info(tObjectInfo.tData.iMaterialIndex);
    outNormal = vec2(0);
    outFinal = vec4(0);
    outAOMetalnessRoughness = vec4(ao, materialInfo.metallic, materialInfo.perceptualRoughness, float(tShaderIn.uProbeSelection & ~PL_PROBE_SELECTION_FALLBACK_FLAG));
    

    // In case of missing data for a debug view, render a checkerboard.
    if(tShaderDebugMode != PL_SHADER_DEBUG_BASE_COLOR)
    {
        outAlbedo = vec4(1.0);
        {
            float frequency = 0.02;
            float gray = 0.9;

            vec2 v1 = step(0.5, fract(frequency * gl_FragCoord.xy));
            vec2 v2 = step(0.5, vec2(1.0) - fract(frequency * gl_FragCoord.xy));
            outAlbedo.rgb *= gray + v1.x * v1.y + v2.x * v2.y;
        }
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_BASE_COLOR)
    {
        outAlbedo = tBaseColor;
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_SHADING_NORMAL)
    {
        outAlbedo.rgb = vec3((1.0 + tNormalInfo.n) / 2.0);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_METALLIC)
    {
        outAlbedo.rgb = vec3(materialInfo.metallic);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_ROUGHNESS)
    {
        outAlbedo.rgb = vec3(materialInfo.perceptualRoughness);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_ALPHA)
    {
        outAlbedo.rgb = vec3(tBaseColor.a);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_OCCLUSION)
    {
        outAlbedo.rgb = vec3(ao);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_UV0)
    {
        outAlbedo.rgb = vec3(tShaderIn.tUV[0], 0.0);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_GEOMETRY_NORMAL)
    {
        outAlbedo.rgb = vec3((1.0 + tNormalInfo.ng) / 2.0);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_GEOMETRY_TANGENT)
    {
        outAlbedo.rgb = vec3((1.0 + tNormalInfo.t) / 2.0);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_GEOMETRY_BITANGENT)
    {
        outAlbedo.rgb = vec3((1.0 + tNormalInfo.b) / 2.0);
    }

    if(tShaderDebugMode == PL_SHADER_DEBUG_TEXTURE_NORMAL)
    {
        if(bool(material.iTextureMappingFlags & PL_HAS_NORMAL_MAP))
        {
            outAlbedo.rgb = (tNormalInfo.ntex + 1.0) / 2.0;
        }
    }
    if(tShaderDebugMode == PL_SHADER_DEBUG_PROBE_SELECTION)
        outAlbedo = vec4(pl_probe_debug_color(tShaderIn.uProbeSelection), 1.0);
    if(tShaderDebugMode == PL_SHADER_DEBUG_PROBE_VISIBILITY)
        outAlbedo = vec4(pl_probe_visibility_debug(tShaderIn.uProbeSelection, tShaderIn.tRelativePosition, tNormalInfo.n), 1.0);
}
