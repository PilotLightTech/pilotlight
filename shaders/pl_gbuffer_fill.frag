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

    if(material.eAlphaMode == PL_SHADER_ALPHA_MODE_MASK)
    {
        if(tBaseColor.a <  material.fAlphaCutoff)
        {
            discard;
        }
        tBaseColor.a = 1.0;
    }


    // fill g-buffer
    outAlbedo = tBaseColor;
    {
        NormalInfo tNormalInfo = pl_get_normal_info(tObjectInfo.tData.iMaterialIndex);
        outNormal = Encode(tNormalInfo.n);
    }
    outAOMetalnessRoughness = vec4(ao, materialInfo.metallic, materialInfo.perceptualRoughness, float(tShaderIn.uProbeSelection & ~PL_PROBE_SELECTION_FALLBACK_FLAG));
    // outFinal = vec4(0, 0, 0, 1);
}
