#version 460 core

#include "pl_shader_interop_renderer.h"

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynGrid tData;
} tObjectInfo;

layout (location=0) in vec2 uv;
layout (location=0) out vec4 fragColor;

float
pl_log10(float x)
{
  return log(x) / log(10.0);
}

float
satf(float x)
{
  return clamp(x, 0.0, 1.0);
}

vec2
satv(vec2 x)
{
  return clamp(x, vec2(0.0), vec2(1.0));
}

float
max2(vec2 v)
{
  return max(v.x, v.y);
}

vec4
gridColor(vec2 uv)
{
  vec2 dudv = vec2(
    length(vec2(dFdx(uv.x), dFdy(uv.x))),
    length(vec2(dFdx(uv.y), dFdy(uv.y)))
  );

  float lodLevel = max(0.0, pl_log10((length(dudv) * tObjectInfo.tData.fGridMinPixelsBetweenCells) / tObjectInfo.tData.fGridCellSize) + 1.0);
  float lodFade = fract(lodLevel);

  // cell sizes for lod0, lod1 and lod2
  float lod0 = tObjectInfo.tData.fGridCellSize * pow(10.0, floor(lodLevel));
  float lod1 = lod0 * 10.0;
  float lod2 = lod1 * 10.0;

  // each anti-aliased line covers up to 4 pixels
  dudv *= 2.0;

  // set grid coordinates to the centers of anti-aliased lines for subsequent alpha calculations
  uv += dudv * 0.5;
  vec2 high = vec2(tObjectInfo.tData.fCameraXPos, tObjectInfo.tData.fCameraZPos);
  vec2 low = vec2(tObjectInfo.tData.fCameraXLow, tObjectInfo.tData.fCameraZLow);
  vec2 local = uv + low;

  // calculate absolute distances to cell line centers for each lod and pick max X/Y to get coverage alpha value
  float lod0a = max2( vec2(1.0) - abs(satv(mod(local + mod(high, lod0), lod0) / dudv) * 2.0 - vec2(1.0)) );
  float lod1a = max2( vec2(1.0) - abs(satv(mod(local + mod(high, lod1), lod1) / dudv) * 2.0 - vec2(1.0)) );
  float lod2a = max2( vec2(1.0) - abs(satv(mod(local + mod(high, lod2), lod2) / dudv) * 2.0 - vec2(1.0)) );

  vec3 view_dir = normalize(tObjectInfo.tData.tViewDirection.xyz);
  // float op_gracing = 1.0 - pow(1.0 - abs(dot(view_dir, vec3(0.0, 1.0, 0.0))), 16);
  float op_gracing = satf(abs(dot(view_dir, vec3(0.0, 1.0, 0.0))) + 0.25f);
  // float op_gracing = 1.0;

  // blend between falloff colors to handle LOD transition
  vec4 c = lod2a > 0.0 ? tObjectInfo.tData.tGridColorThick : lod1a > 0.0 ? mix(tObjectInfo.tData.tGridColorThick, tObjectInfo.tData.tGridColorThin, lodFade) : tObjectInfo.tData.tGridColorThin;

  // calculate opacity falloff based on distance to grid extents
  float opacityFalloff = (1.0 - satf(length(uv) / tObjectInfo.tData.fGridSize));
  opacityFalloff *= op_gracing;

  // blend between LOD level alphas and scale with opacity falloff
  c.a *= (lod2a > 0.0 ? lod2a : lod1a > 0.0 ? lod1a : (lod0a * (1.0-lodFade))) * opacityFalloff;

  return c;
}

void main()
{
  fragColor = gridColor(uv);
}