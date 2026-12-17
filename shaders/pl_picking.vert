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

layout(std140, set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynPick tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------

// input
layout(location = 0) in vec3 inPos;

// output
layout(location = 0) flat out struct plShaderOut {
    vec2 tMousePos;
    uint uID;
} tShaderOut;

//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main()
{
    vec4 inPosition  = vec4(inPos, 1.0);
    mat4 model = pl_relative_model(tObjectInfo.tData.tModel, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz);
    vec4 pos = model * inPosition;
    if(tObjectInfo.tData.fWaterClipmapStep > 0.0)
    {
        vec2 p;
        plGpuWater water = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex].tWater;
        pos = vec4(pl_water_clipmap_position(inPos, tObjectInfo.tData.fWaterClipmapStep, model[3].y,
            tGpuScene.tData.g_time, water, p), 1);
    }
    gl_Position = tViewInfo.tData.tCameraViewProjection[0] * pos;
    tShaderOut.uID = tObjectInfo.tData.uID;
    tShaderOut.tMousePos = tObjectInfo.tData.tMousePos.xy;
}