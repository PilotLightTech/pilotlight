#ifndef PL_WATER_GLSL
#define PL_WATER_GLSL

#include "pl_shader_interop_renderer.h"

#ifdef PL_WATER_FRAGMENT

// Reconstruct the opaque view position from a pixel in the active viewport.
vec3
pl_water_view_position(vec2 pixel, float depth)
{
    vec2 ndc = pixel / tViewInfo.tData.tViewportSize.xy * 2.0 - 1.0;
    vec4 p = tViewInfo.tData.tCameraProjectionInv[0] * vec4(ndc, depth, 1.0);
    return p.xyz / p.w;
}

// Shore foam, whitecaps and distant wave slopes share the same noise.
float
pl_water_foam_hash(ivec2 cell)
{
    // Hash lattice coordinates with integer arithmetic. Float/fract hashes
    // amplify rounding differences (including fused multiply-add contraction)
    // between a cell's corner and the same corner evaluated by its neighbor.
    // That breaks value-noise continuity and exposes entire rows of cells.
    uvec2 p = uvec2(cell);
    uint h = p.x * 0x8da6b343u ^ p.y * 0xd8163841u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return float(h >> 8) * (1.0 / 16777216.0);
}

float
pl_water_noise(vec2 p)
{
    ivec2 cell = ivec2(floor(p));
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(pl_water_foam_hash(cell), pl_water_foam_hash(cell + ivec2(1, 0)), f.x), mix(pl_water_foam_hash(cell + ivec2(0, 1)), pl_water_foam_hash(cell + ivec2(1, 1)), f.x), f.y);
}

#endif

// Forward and picking vertices share the same displacement and clipmap math.
#include "pl_water_waves.glsl"

#ifdef PL_WATER_FRAGMENT
#include "pl_water_foam.glsl"

// The forward pass evaluates geometry first, then fills the optical fields
// once the material textures have supplied the final IOR and reflectance.
struct plWaterSurface
{
    vec3 normal;
    float foam;
    float slopeVariance;
    float ior;
    vec3 ray;
    float fresnel;
};

#include "pl_water_optics.glsl"

plWaterSurface
pl_water_surface(plGpuWater water, float normalStrength, vec3 v, float distanceToEye, bool probe)
{
    float time = tGpuScene.tData.g_time;
    vec2 position = tShaderIn.tWaterPosition;
    float slopeVariance = 0.0;
    vec3 surfaceNormal;
    mat2 pixelSteps;
    float capSupport;
    float detailWeight = 1.0;
    if(water.tWaves.x == 2.0)
    {
        // Compute the footprint on the undisplaced plane before fetching
        // the gradients. This stays stable as the clipmap changes levels.
        pixelSteps = pl_water_pixel_differentials(vec3(0,1,0));
        surfaceNormal = pl_water_fft_normal(position, time,
            distanceToEye, water, pixelSteps, capSupport, detailWeight, slopeVariance);
    }
    else
    {
        vec3 displacement, dx, dz;
        pl_water_analytic_frame(position, time, water, displacement, dx, dz);
        vec3 normal = cross(dz, dx);
        surfaceNormal = length(normal) > 0.00001 ? normalize(normal) : vec3(0,1,0);
        capSupport = pl_water_crest_support(-normal.xz / max(abs(normal.y), 0.05), displacement.y,
            water.tSwell0.x + water.tSwell1.x,
            vec4(water.tCaps.yzw, water.tAppearance.x));
        pixelSteps = pl_water_pixel_differentials(surfaceNormal);
    }
    vec3 n = pl_water_normal(position, time,
        normalStrength, water, surfaceNormal, pixelSteps, detailWeight, slopeVariance);
    float foam = pl_water_foam_coverage(water, tShaderIn.tWorldPosition, time, pixelSteps, capSupport, v.y > 0.0, probe);
    n = normalize(mix(n, vec3(0.0, 1.0, 0.0), foam * water.tAppearance.w));
    if(v.y < 0.0)
        n = -n;
    else
    {
        // A steep wave normal can reflect the sky lookup back into the water.
        // Mirror that ray above the horizon and recover the matching normal
        // so Fresnel and refraction use the same surface as the reflection.
        vec3 reflected = reflect(-v, n);
        if(reflected.y < 0.0)
        {
            reflected.y = -reflected.y;
            n = normalize(v + reflected);
        }
    }
    return plWaterSurface(n, foam, slopeVariance, 1.0, vec3(0.0), 0.0);
}

// Keep the foam BRDF lookup independent of the variance used for water glints.
void
pl_water_roughness(plGpuWater water, plWaterSurface surface, inout float perceptualRoughness, out float fresnelRoughness)
{
    float roughness = max(perceptualRoughness, water.tAppearance.y);
    fresnelRoughness = mix(roughness, water.tAppearance.z, surface.foam);
    if(surface.slopeVariance > 0.0)
    {
        // Approximate the widening of isotropic GGX with the mean
        // per-axis slope variance. GGX alpha is perceptual roughness^2.
        float alpha = roughness * roughness;
        roughness = sqrt(sqrt(min(1.0, alpha * alpha + 0.5 * surface.slopeVariance)));
    }
    perceptualRoughness = mix(roughness, water.tAppearance.z, surface.foam);
}

float
pl_water_debug_depth(float shoreDepth)
{
    int depthIndex = tViewInfo.tData.iTransmissionDepthIndex;
    float depth = texelFetch(sampler2D(at2DTextures[nonuniformEXT(depthIndex)], tSamplerNearestClamp), ivec2(gl_FragCoord.xy), 0).r;
    vec3 bed = pl_water_view_position(gl_FragCoord.xy, max(depth, 0.0000001));
    vec3 surface = pl_water_view_position(gl_FragCoord.xy, gl_FragCoord.z);
    vec3 delta = mat3(tViewInfo.tData.tCameraViewInv[0]) * (bed - surface);
    return clamp(-delta.y / shoreDepth, 0.0, 1.0);
}

#endif // PL_WATER_FRAGMENT

#endif // PL_WATER_GLSL
