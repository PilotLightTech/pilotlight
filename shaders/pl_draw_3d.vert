#version 450 core

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    mat4 tMVP;
    vec4 tOriginHigh;
    vec4 tOriginLow;
    float fAspect;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input
//-----------------------------------------------------------------------------

layout(location = 0) in vec3 aPos;
layout(location = 1) in uint aColor;

//-----------------------------------------------------------------------------
// [SECTION] output
//-----------------------------------------------------------------------------

layout(location = 0) out struct { vec4 Color; } Out;

vec4
projectPosition(vec3 position)
{
    precise vec3 relative = (position - tObjectInfo.tOriginHigh.xyz) - tObjectInfo.tOriginLow.xyz;
    return tObjectInfo.tMVP * vec4(relative, 1.0);
}

void main()
{
    Out.Color = unpackUnorm4x8(aColor);
    gl_Position = projectPosition(aPos);
}