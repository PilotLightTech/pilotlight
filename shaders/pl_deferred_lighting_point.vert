#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

/*
   gbuffer_fill.vert
*/

/*
Index of this file:
// [SECTION] includes
// [SECTION] specialization constants
// [SECTION] bind group 0
// [SECTION] bind group 1
// [SECTION] dynamic bind group
// [SECTION] input & output
// [SECTION] entry
*/

//-----------------------------------------------------------------------------
// [SECTION] includes
//-----------------------------------------------------------------------------

#include "pl_bg_scene.inc"
#include "pl_bg_view.inc"
#include "pl_math.glsl"

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynDeferredLighting tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------

// input
layout(location = 0) in vec3 inPos;


//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main() 
{

    vec4 inPosition  = vec4(inPos, 1.0);

    mat4 tTransform = mat4(0);
    const plGpuPointLight tLight = tPointLightInfo.atData[tObjectInfo.tData.iLightIndex];
    tTransform = mat4(
        tLight.fRange, 0.0, 0.0, 0.0,
        0.0, tLight.fRange, 0.0, 0.0,
        0.0, 0.0, tLight.fRange, 0.0,
        pl_relative_position(tLight.tPosition, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz), 1.0);
    
    vec4 pos = tTransform * inPosition;
    gl_Position = tViewInfo.tData.tCameraViewProjection[tObjectInfo.tData.uGlobalIndex] * pos;
}