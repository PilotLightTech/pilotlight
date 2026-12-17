#version 460 core

#include "pl_shader_interop_renderer.h"

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynGrid tData;
} tObjectInfo;

layout (location=0) out vec2 uv;

const vec3 pos[4] = vec3[4](
  vec3(-1.0, 0.0, -1.0),
  vec3( 1.0, 0.0, -1.0),
  vec3( 1.0, 0.0,  1.0),
  vec3(-1.0, 0.0,  1.0)
);

const int indices[6] = int[6](
  0, 1, 2, 2, 3, 0
);

void main()
{
  int idx = indices[gl_VertexIndex];
  vec3 position = pos[idx] * tObjectInfo.tData.fGridSize;

  position.y = -tObjectInfo.tData.fCameraYPos;

  gl_Position = tObjectInfo.tData.tCameraViewProjection * vec4(position, 1.0);
  uv = position.xz;
}