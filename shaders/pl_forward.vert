#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

#include "pl_bg_scene.inc"
#include "pl_bg_view.inc"
#include "pl_math.glsl"
#include "pl_water.glsl"

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynForwardData tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------


// input
layout(location = 0) in vec3 inPos;

// output
layout(location = 0) out plShaderOut {
    vec3 tRelativePosition;
    vec3 tViewPosition;
    vec2 tUV[2];
    vec4 tColor;
    vec3 tWorldNormal;
    mat3 tTBN;
    mat4 tModel; 
    flat uvec4 tSelectedProbes;
    flat uint uProbeSelection;
    vec2 tWaterPosition; // undisplaced camera-relative XZ for wave normals
} tShaderIn;

//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main()
{

    tShaderIn.uProbeSelection = tTransformBuffer.atTransform[gl_InstanceIndex].uProbeSelection;
    plGpuProbeSelection probes = tProbeSelections.atData[tShaderIn.uProbeSelection & ~PL_PROBE_SELECTION_FALLBACK_FLAG];
    tShaderIn.tSelectedProbes = uvec4(probes.iProbe0, probes.iProbe1, probes.iProbe2, probes.iCount);
    const int iDataStride = 4;

    vec4 inPosition  = vec4(inPos, 1.0);
    mat4 tTransform = pl_relative_model(tTransformBuffer.atTransform[gl_InstanceIndex].tTransform, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz);
    plGpuMaterial material = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex];

    // Clipmap buffers contain positions only, with no scene vertex attributes.
    if(tObjectInfo.tData.fWaterClipmapStep > 0.0)
    {
        vec3 position = pl_water_clipmap_position(inPos, tObjectInfo.tData.fWaterClipmapStep, tTransform[3].y,
            tGpuScene.tData.g_time, material.tWater, tShaderIn.tWaterPosition);
        tShaderIn.tRelativePosition = position;
        tShaderIn.tWorldNormal = vec3(0, 1, 0);
        tShaderIn.tTBN = mat3(vec3(1, 0, 0), vec3(0, 0, 1), tShaderIn.tWorldNormal);
        // Material UVs still follow the world grid when the camera moves.
        tShaderIn.tUV[0] = tViewInfo.tData.tOrigin.tHigh.xz + (tViewInfo.tData.tOrigin.tLow.xz + tShaderIn.tWaterPosition);
        tShaderIn.tUV[1] = tShaderIn.tUV[0];
        tShaderIn.tColor = vec4(1);
        tShaderIn.tModel = mat4(1);
        tShaderIn.tViewPosition = (tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * vec4(position, 1)).xyz;
        gl_Position = tViewInfo.tData.tCameraViewProjection[tObjectInfo.tData.uGlobalIndex] * vec4(position, 1);
        return;
    }
    
    // offset = offset into current mesh + offset into global buffer
    const uint iVertexDataOffset = iDataStride * (gl_VertexIndex - tObjectInfo.tData.iVertexOffset) + tObjectInfo.tData.iDataOffset;

    vec3 inNormal = tVertexBuffer.atVertexData[iVertexDataOffset + 0].xyz;
    vec4 inTangent = tVertexBuffer.atVertexData[iVertexDataOffset + 1];
    vec2 inTexCoord0 = tVertexBuffer.atVertexData[iVertexDataOffset + 2].xy;
    vec2 inTexCoord1 = tVertexBuffer.atVertexData[iVertexDataOffset + 2].zw;
    vec4 inColor = tVertexBuffer.atVertexData[iVertexDataOffset + 3];

    tShaderIn.tWorldNormal = normalize((tTransform * vec4(normalize(inNormal), 0.0)).xyz);

    vec3 tangent = normalize(inTangent.xyz);
    vec3 WorldTangent = mat3(tTransform) * tangent;
    vec3 WorldBitangent = cross(normalize(inNormal), tangent) * inTangent.w;
    WorldBitangent = mat3(tTransform) * WorldBitangent;
    tShaderIn.tTBN = mat3(WorldTangent, WorldBitangent, tShaderIn.tWorldNormal);


    vec4 pos = tTransform * inPosition;
    tShaderIn.tWaterPosition = pos.xz / pos.w;
    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_WATER))
        pos.xyz += pl_water_displacement(tShaderIn.tWaterPosition, tGpuScene.tData.g_time, material.tWater) * pos.w;
    tShaderIn.tRelativePosition = pos.xyz / pos.w;
    gl_Position = tViewInfo.tData.tCameraViewProjection[tObjectInfo.tData.uGlobalIndex] * pos;
    tShaderIn.tUV[0] = inTexCoord0;
    tShaderIn.tUV[1] = inTexCoord1;
    tShaderIn.tColor = inColor;
    tShaderIn.tModel = tTransform;
    tShaderIn.tViewPosition = (tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * pos).xyz;
}
