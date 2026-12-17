#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

#include "pl_bg_scene.inc"

//-----------------------------------------------------------------------------
// [SECTION] bind group 1
//-----------------------------------------------------------------------------

layout(set = 1, binding = 0) readonly buffer _plCameraInfo
{
    plGpuShadowCamera atCameras[];
} tCameraInfo;

layout(set = 1, binding = 1) readonly buffer _plInstanceInfo
{
    plShadowInstanceBufferData atData[];
} plInstanceInfo;

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(std140, set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynShadow tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------

// output
layout(location = 0) in struct plShaderIn {
    vec2 tUV;
} tShaderIn;

//-----------------------------------------------------------------------------
// [SECTION] helpers
//-----------------------------------------------------------------------------

vec4 getBaseColor(vec4 u_ColorFactor)
{
    vec4 baseColor = vec4(1);

    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS))
    {
        // baseColor = u_BaseColorFactor;
        baseColor = u_ColorFactor;
    }

    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS) && bool(iTextureMappingFlags & PL_HAS_BASE_COLOR_MAP))
    if(bool(tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex].iTextureMappingFlags & PL_HAS_BASE_COLOR_MAP))
    {
        plGpuMaterial material = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex];
        baseColor *= texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_BASE_COLOR])], tSamplerLinearRepeat), tShaderIn.tUV);
    }
    return baseColor;
}

//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main() 
{
    vec4 tBaseColor = getBaseColor(
        tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex].tBaseColorFactor);

    // Blended materials (e.g. dirt decals hugging walls) must not cast solid shadows;
    // otherwise thin overlays only millimeters off a surface shadow it in the
    // small near cascades, where texels are finer than the depth bias.
    int iAlphaMode = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex].eAlphaMode;
    if(iAlphaMode == PL_SHADER_ALPHA_MODE_MASK || iAlphaMode == PL_SHADER_ALPHA_MODE_BLEND)
    {
        if(tBaseColor.a <  tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex].fAlphaCutoff)
        {
            discard;
        }
        tBaseColor.a = 1.0;
    }
}