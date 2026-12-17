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
layout(location = 1) in vec4 aInfo;
layout(location = 2) in vec3 aPosOther;
layout(location = 3) in uint aColor;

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

    // clip space
    vec4 tCurrentProj = projectPosition(aPos);
    vec4 tOtherProj   = projectPosition(aPosOther);

    // NDC space
    vec2 tCurrentNDC = tCurrentProj.xy / tCurrentProj.w;
    vec2 tOtherNDC = tOtherProj.xy / tOtherProj.w;

    // correct for aspect
    tCurrentNDC.x *= tObjectInfo.fAspect;
    tOtherNDC.x *= tObjectInfo.fAspect;

    // normal of line (B - A)
    vec2 dir = aInfo.z * normalize(tOtherNDC - tCurrentNDC);
    vec2 normal = vec2(-dir.y, dir.x);

    // extrude from center & correct aspect ratio
    normal *= aInfo.y / 2.0;
    normal.x /= tObjectInfo.fAspect;

    // offset by the direction of this point in the pair (-1 or 1)
    vec4 offset = vec4(normal * aInfo.x, 0.0, 0.0);
    gl_Position = tCurrentProj + offset;
}