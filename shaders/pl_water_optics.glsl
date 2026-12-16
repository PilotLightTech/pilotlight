#ifndef PL_WATER_OPTICS_GLSL
#define PL_WATER_OPTICS_GLSL

#include "pl_sky.inc"

// Light transport through the water column.
struct plWaterVolume
{
    vec3 transmittance;
    vec3 scattering;
};

// Normalized Henyey-Greenstein phase. Positive g favors travel in the incoming
// photon's direction (looking toward the sun produces forward scattering).
float
pl_water_phase(float cosine, float directionality)
{
    float g = clamp(directionality, -0.9, 0.9);
    float denominator = max(1.0 + g*g - 2.0*g*clamp(cosine, -1.0, 1.0), 0.0001);
    return (1.0 - g*g) / (12.56637061436 * denominator * sqrt(denominator));
}

vec3
pl_water_absorption(vec3 colorAtDistance, float distance)
{
    return -log(clamp(colorAtDistance, vec3(0.0001), vec3(1.0))) / max(distance, 0.001);
}

// Integral of exp(-extinction * s) from the interface to the bed.
// Near the shore use the Taylor expansion to avoid losing small differences.
vec3
pl_water_integral(vec3 extinction, float distance, vec3 transmission)
{
    vec3 opticalDepth = extinction * distance;
    vec3 integral = (vec3(1.0) - transmission) / max(extinction, vec3(1e-8));
    for(int i = 0; i < 3; i++)
        if(opticalDepth[i] < 0.001)
            integral[i] = distance * (1.0 - 0.5 * opticalDepth[i] + opticalDepth[i]*opticalDepth[i] / 6.0);
    return integral;
}

struct plWaterLight
{
    vec3 reflection;
    vec3 ambient;
    vec3 sun;
    float sunPathRatio;
};

// The bed snapshot already contains its own lighting. For in-scattering
// attenuate direct light on both legs, from the interface to the scattering
// point and back to the eye. Approximate diffuse sky light as uniform.
plWaterVolume
pl_water_integrate(plGpuWater water, float distance, plWaterLight light)
{
    vec3 scattering = water.tScattering.rgb * water.tScattering.a;
    vec3 extinction = pl_water_absorption(water.tAbsorption.rgb, water.tAbsorption.a) + scattering;
    vec3 transmission = exp(-extinction * distance);
    vec3 source = light.ambient * pl_water_integral(extinction, distance, transmission);
    if(any(greaterThan(light.sun, vec3(0.0))))
    {
        vec3 bothLegs = extinction * (1.0 + light.sunPathRatio);
        source += light.sun * pl_water_integral(bothLegs, distance, exp(-bothLegs * distance));
    }
    return plWaterVolume(transmission, max(source, vec3(0.0)) * scattering);
}

vec3
pl_water_composite(vec3 background, vec3 reflection, plWaterVolume volume, float fresnel, vec3 fogScatter, vec3 fogTransmission)
{
    vec3 transmission = (1.0 - fresnel) * volume.transmittance;
    // Background already contains atmospheric fog. Add only the missing fog
    // share, rather than fogging the transmitted background a second time.
    return transmission * background + fogTransmission * (reflection + (1.0 - fresnel) * volume.scattering) + (vec3(1.0) - transmission) * fogScatter;
}

// Screen-space refraction against the opaque snapshot (reverse Z).
float
pl_water_refraction_texel(ivec2 pixel)
{
    pixel = clamp(pixel, ivec2(0), ivec2(tViewInfo.tData.tViewportSize.xy) - 1);
    return texelFetch(sampler2D(at2DTextures[nonuniformEXT(tViewInfo.tData.iTransmissionDepthIndex)], tSamplerNearestClamp), pixel, 0).r;
}

float
pl_water_depth_gradient(float before, float center, float after)
{
    if(before <= 0.0)
        return after > 0.0 ? after - center : 0.0;
    if(after <= 0.0)
        return center - before;
    float backward = center - before, forward = after - center;
    return abs(backward) < abs(forward) ? backward : forward;
}

vec3
pl_water_depth_position(vec2 pixel, float depth, mat4 inverseProjection, vec2 viewport)
{
    vec4 p = inverseProjection * vec4(pixel / viewport * 2.0 - 1.0, depth, 1.0);
    return p.xyz / p.w;
}

vec2
pl_water_distortion_offset(vec3 normalDeltaView, float ior, float strength, float maxPixels)
{
    // No constant IOR displacement, and no division by grazing view angles.
    vec2 offset = -normalDeltaView.xy * (4.0 * strength * maxPixels * (1.0 - 1.0 / max(ior, 1.0)));
    return offset * min(1.0, maxPixels / max(length(offset), 0.0001));
}

float
pl_water_distortion_confidence(vec2 candidate, vec2 original, float depth, vec2 gradient, vec3 surface, vec3 interfaceNormal, mat4 inverseProjection, vec2 viewport, float threshold)
{
    if(any(lessThan(candidate, vec2(0.5))) || any(greaterThan(candidate, viewport - 0.5)))
        return 0.0;

    // Check the complete bilinear color footprint so a valid depth sample cannot
    // drag foreground color across the waterline or an object's silhouette.
    ivec2 corner = ivec2(floor(candidate - 0.5));
    float confidence = 1.0;
    for(int y = 0; y < 2; y++)
    for(int x = 0; x < 2; x++)
    {
        vec2 pixel = vec2(corner + ivec2(x,y)) + 0.5;
        float actual = pl_water_refraction_texel(corner + ivec2(x,y));
        float expected = depth + dot(gradient, pixel - original);
        if(actual <= 0.0 || expected <= 0.0)
            return 0.0;
        vec3 position = pl_water_depth_position(pixel, actual, inverseProjection, viewport);
        if(dot(position - surface, interfaceNormal) > 0.0)
            return 0.0;
        vec3 plane = pl_water_depth_position(pixel, expected, inverseProjection, viewport);
        float error = length(position - plane);
        confidence = min(confidence, 1.0 - smoothstep(threshold * 0.25, threshold, error));
        // Subsequent taps can only lower confidence. Zero already rejects it.
        if(confidence <= 0.0)
            return 0.0;
    }
    return confidence;
}

vec2
pl_water_distort(vec2 pixel, vec2 offset, vec3 surface, vec3 interfaceNormal, mat4 inverseProjection,
                 vec2 viewport, float maxDistance, float edgeFade, float intersectionFade, out vec3 toBed)
{
    float depth = pl_water_refraction_texel(ivec2(pixel));
    // Treat sky or a foreground hit as an unresolved bed at the path limit.
    toBed = -interfaceNormal * maxDistance;
    if(depth <= 0.0)
        return pixel;
    vec3 background = pl_water_depth_position(pixel, depth, inverseProjection, viewport);
    if(dot(background - surface, interfaceNormal) > 0.0)
        return pixel;
    toBed = background - surface;
    float pathLength = min(length(toBed), maxDistance);
    if(length(offset) < 0.0001)
        return pixel;
    vec2 edge = min(pixel, viewport - pixel);
    offset *= smoothstep(0.0, max(edgeFade, 0.001), min(edge.x, edge.y));
    offset *= smoothstep(0.0, max(intersectionFade, 0.001), pathLength);
    ivec2 texel = ivec2(pixel);
    vec2 gradient = vec2(
        pl_water_depth_gradient(pl_water_refraction_texel(texel-ivec2(1,0)), depth, pl_water_refraction_texel(texel+ivec2(1,0))),
        pl_water_depth_gradient(pl_water_refraction_texel(texel-ivec2(0,1)), depth, pl_water_refraction_texel(texel+ivec2(0,1))));
    float threshold = max(0.01, max(intersectionFade, pathLength * 0.05));
    float confidence = 1.0;
    ivec2 previousCorner = ivec2(-2);
    // Validate the path as well as its endpoint: don't jump across thin objects.
    for(int i = 1; i <= 4; i++)
    {
        vec2 stepPixel = pixel + offset * (float(i) / 4.0);
        if(any(lessThan(stepPixel, vec2(0.5))) || any(greaterThan(stepPixel, viewport - 0.5)))
            return pixel;
        ivec2 corner = ivec2(floor(stepPixel - 0.5));
        // Confidence depends on the four texel centers, not the subpixel
        // coordinate. Short offsets often revisit the same footprint.
        if(any(notEqual(corner, previousCorner)))
            confidence = min(confidence, pl_water_distortion_confidence(stepPixel, pixel, depth, gradient, surface, interfaceNormal, inverseProjection, viewport, threshold));
        previousCorner = corner;
        // Preserve the original undistorted bed position on rejection.
        if(confidence <= 0.0)
            return pixel;
    }

    vec2 candidate = pixel + offset * confidence;
    // Full confidence leaves the endpoint unchanged; the fourth path tap
    // already validated its complete bilinear footprint.
    if(confidence < 1.0 && pl_water_distortion_confidence(candidate, pixel, depth, gradient, surface, interfaceNormal, inverseProjection, viewport, threshold) <= 0.0)
        return pixel;

    // Use the same accepted coordinate for color and absorption. Reconstruct
    // within the texel on its local plane rather than using stair-stepped depth.
    ivec2 c = ivec2(candidate);
    float d = pl_water_refraction_texel(c);
    vec2 g = vec2(
        pl_water_depth_gradient(pl_water_refraction_texel(c-ivec2(1,0)), d, pl_water_refraction_texel(c+ivec2(1,0))),
        pl_water_depth_gradient(pl_water_refraction_texel(c-ivec2(0,1)), d, pl_water_refraction_texel(c+ivec2(0,1))));

    d += dot(g, candidate - (vec2(c) + 0.5));
    if(d <= 0.0)
        return pixel;
    toBed = pl_water_depth_position(candidate, d, inverseProjection, viewport) - surface;
    return candidate;
}

vec3
pl_water_refraction(vec3 normal, vec3 view, vec3 ray, float ior, out float pathLength, plGpuWater water)
{
    vec2 pixel = gl_FragCoord.xy;
    vec2 viewport = tViewInfo.tData.tViewportSize.xy;
    int colorIndex = tViewInfo.tData.iTransmissionFrameBufferIndex;
    vec2 colorSize = vec2(textureSize(sampler2D(at2DTextures[nonuniformEXT(colorIndex)], tSamplerLinearClamp), 0));
    vec3 surface = pl_water_view_position(pixel, gl_FragCoord.z);
    vec3 referenceNormal = vec3(0.0, view.y >= 0.0 ? 1.0 : -1.0, 0.0);
    mat3 toView = mat3(tViewInfo.tData.tCameraView[0]);
    ior = max(ior, 1.0);
    vec2 offset = pl_water_distortion_offset(toView * (normal - referenceNormal), ior, water.tDistortion.x, water.tDistortion.y);
    if(dot(ray, ray) < 0.001)
        offset = vec2(0.0);
    vec3 toBed;
    vec3 up = toView * referenceNormal;
    vec2 samplePixel = pl_water_distort(pixel, offset, surface, up, tViewInfo.tData.tCameraProjectionInv[0],
        viewport, water.tOptics.x, water.tOptics.z, water.tOptics.w, toBed);
    pathLength = min(length(toBed), water.tOptics.x);
    if(view.y >= 0.0)
    {
        // A grazing screen ray can see a long stretch of shallow bottom.
        // Approximate it as locally horizontal and measure the refracted leg.
        // At long ranges the sampled bed is too far away for this assumption.
        float depth = max(0.0, -dot(toBed, up));
        float refractedLength = min(depth / max(-ray.y, 0.05), water.tOptics.x);
        pathLength = mix(refractedLength, pathLength, smoothstep(0.5, 1.0, pathLength / water.tOptics.x));
    }
    samplePixel = clamp(samplePixel, vec2(0.5), viewport - 0.5);
    return textureLod(sampler2D(at2DTextures[nonuniformEXT(colorIndex)], tSamplerLinearClamp), samplePixel / colorSize, 0.0).rgb;
}

// Reflected sky, distant haze and foreground clouds.
// Use the same camera altitude and horizon mapping as pl_sky.frag. The
// LUT excludes the solar disk, which direct specular already accounts for.
vec3
pl_water_sky(vec3 direction)
{
    int index = tViewInfo.tData.iSkyViewLutIndex;
    float radius = tGpuScene.tData.planetRadius;
    float altitude = max(tViewInfo.tData.tCameraPos.y * tGpuScene.tData.fAtmosphereConversion, 0.0);
    float height = radius + altitude + max(radius * 1e-7, 1e-6);
    ivec2 size = textureSize(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), 0);
    // Longitude is undefined at the zenith.
    if(dot(direction.xz, direction.xz) < 1e-12)
        direction.x = 1e-6;
    vec2 uv = pl_to_sky_lut(direction, size, height, radius);
    return textureLod(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), uv, 0.0).rgb;
}

// The aerial post-pass handles the first segment, up to its LUT limit.
// For the remaining ocean ray, estimate mean extinction at its midpoint
// and approach the current sky radiance along this azimuth.
vec3
pl_water_far_air(vec3 color, vec3 view, float distance)
{
    float scale = tGpuScene.tData.fAtmosphereConversion;
    float extra = distance * scale - tGpuScene.tData.tAerialInfo.x;
    if(extra <= 0.0)
        return color;
    float height = max(0.0, tShaderIn.tWorldPosition.y * scale + 0.5 * extra * view.y);
    vec3 extinction = pl_calculate_coefficients(height, tGpuScene.tData).tExtinction;
    vec3 horizon = vec3(-view.x, 0.0, -view.z);
    if(dot(horizon, horizon) < 1e-8)
        return color;
    return mix(pl_water_sky(horizon), color, exp(-extinction * extra));
}

// Reconstruct the same rays used by half-resolution cloud integration. Depth
// zero means sky; source depth is saved with the cloud sample, not read from a
// depth buffer that later forward passes may have modified.
void
pl_water_cloud_ray(vec2 pixel, float depth, out vec3 origin, out vec3 ray, out float distance)
{
    mat4 invProjection = tViewInfo.tData.tCameraProjectionInv[0];
    mat4 invView = tViewInfo.tData.tCameraViewInv[0];
    vec2 ndc = pixel / tViewInfo.tData.tViewportSize.xy * 2.0 - 1.0;
    vec4 nearH = invProjection * vec4(ndc, 1.0, 1.0);
    vec3 nearView = nearH.xyz / nearH.w;
    bool perspective = abs(tViewInfo.tData.tCameraProjection[0][3][3]) < 0.5;
    ray = normalize(mat3(invView) * (perspective ? nearView : vec3(0,0,1)));
    vec3 worldOrigin = perspective ? tViewInfo.tData.tCameraPos.xyz : (invView * vec4(nearView, 1.0)).xyz;
    float scale = max(tGpuScene.tData.fAtmosphereConversion, 1e-7);
    origin = worldOrigin * scale + vec3(0, tGpuScene.tData.planetRadius, 0);
    distance = 1e30;
    if(depth > 0.0)
    {
        vec4 point = invProjection * vec4(ndc, depth, 1.0);
        vec3 world = (invView * vec4(point.xyz / point.w, 1.0)).xyz;
        distance = max(dot(world - worldOrigin, ray) * scale, 0.0);
    }
}

bool
pl_water_cached_cloud(out vec4 transport)
{
    transport = vec4(0,0,0,1);
    if(tGpuScene.tData.tCloudLayer.x <= 0.0 || tGpuScene.tData.tCloudLayer.w <= 0.0)
        return true;
    int colorIndex = int(tViewInfo.tData.tCloudTransportCache.x);
    int depthIndex = int(tViewInfo.tData.tCloudTransportCache.y);
    if(colorIndex < 0 || depthIndex < 0) return false;
    vec3 origin, ray;
    float surfaceDistance;
    pl_water_cloud_ray(gl_FragCoord.xy, gl_FragCoord.z, origin, ray, surfaceDistance);
    float radius = tGpuScene.tData.planetRadius;
    vec2 layer = tGpuScene.tData.tCloudLayer.yz;
    float end = cloudTransportRayEnd(origin, ray, radius, layer.x, layer.y);
    if(end == 0.0) return true;
    if(!cloudTransportDepthsCover(end, surfaceDistance, 1e30)) return false;

    ivec2 viewport = ivec2(tViewInfo.tData.tViewportSize.xy);
    ivec2 lowSize = (viewport + 1) / 2;
    float centerDepth = texelFetch(sampler2D(at2DTextures[nonuniformEXT(tViewInfo.tData.iTransmissionDepthIndex)], tSamplerNearestClamp), ivec2(gl_FragCoord.xy), 0).r;
    // Match the main composite's sample centers, clamping, and depth weights.
    vec2 coordinate = (floor(gl_FragCoord.xy) - 1.0) * 0.5;
    ivec2 base = ivec2(floor(coordinate));
    vec2 fraction = fract(coordinate);
    vec4 sum = vec4(0);
    float totalWeight = 0.0;
    for(int y = 0; y < 2; y++)
    {
        for(int x = 0; x < 2; x++)
        {
            float weight = (x == 0 ? 1.0 - fraction.x : fraction.x) * (y == 0 ? 1.0 - fraction.y : fraction.y);
            if(weight <= 0.0)
                continue;
            ivec2 p = clamp(base + ivec2(x,y), ivec2(0), lowSize - 1);
            float depth = texelFetch(sampler2D(at2DTextures[nonuniformEXT(depthIndex)], tSamplerNearestClamp), p, 0).g;
            if((centerDepth > 0.0) != (depth > 0.0))
                continue;
            float difference = abs(depth - centerDepth) / max(max(depth, centerDepth), 1e-8);
            weight *= exp(-difference * 80.0);
            if(weight <= 0.0)
                continue;
            vec2 source = vec2(min(p * 2 + 1, viewport - 1)) + 0.5;
            float opaqueDistance, tapSurfaceDistance;
            pl_water_cloud_ray(source, gl_FragCoord.z, origin, ray, tapSurfaceDistance);
            pl_water_cloud_ray(source, depth, origin, ray, opaqueDistance);
            float tapEnd = cloudTransportRayEnd(origin, ray, radius, layer.x, layer.y);
            // Reject the whole lookup if a contributing sample integrated an
            // incomplete layer or includes clouds beyond the water surface.
            if(!cloudTransportDepthsCover(tapEnd, tapSurfaceDistance, opaqueDistance))
                return false;
            sum += weight * texelFetch(sampler2D(at2DTextures[nonuniformEXT(colorIndex)], tSamplerNearestClamp), p, 0);
            totalWeight += weight;
        }
    }
    if(totalWeight < 1e-5)
        return false;
    transport = sum / totalWeight;
    transport.a = clamp(transport.a, 0.0, 1.0);
    return true;
}

// Use the same interface for surface reflections and transmission.
// refract returns zero for total internal reflection.
void
pl_water_interface(vec3 v, float NdotV, float ior, float f0, inout plWaterSurface surface)
{
    surface.ior = max(ior, 1.0);
    surface.ray = refract(-v, surface.normal, v.y >= 0.0 ? 1.0 / surface.ior : surface.ior);
    surface.fresnel = dot(surface.ray, surface.ray) < 0.001 ? 1.0 : pl_fresnel_schlick(f0, NdotV);
}

// The forward pass has already applied the sun's shadow and cloud visibility.
void
pl_water_sun(plWaterSurface surface, vec3 v, vec3 l, float entryCosine, float f0,
             float directionality, vec3 irradiance, inout plWaterLight light)
{
    vec3 n = surface.normal;
    vec3 incident = refract(-l, v.y >= 0.0 ? n : -n, 1.0 / surface.ior);
    float entry = 1.0 - pl_fresnel_schlick(f0, entryCosine);
    vec3 outgoing = v.y >= 0.0 ? -surface.ray : v;
    light.sunPathRatio = abs(dot(n, outgoing)) / max(abs(dot(n, incident)), 0.05);
    light.sun = irradiance * entry * pl_water_phase(dot(incident, outgoing), directionality);
}

// Probe captures have no opaque snapshot. Evaluate the deep-water limit.
vec3
pl_water_probe_color(plGpuWater water, plWaterSurface surface, plWaterLight light, vec3 litFoam)
{
    plWaterVolume deepWater = pl_water_integrate(water, water.tOptics.x, light);
    return mix(light.reflection + (1.0 - surface.fresnel) * deepWater.scattering, litFoam, surface.foam);
}

// The snapshot already includes fog and foreground clouds. Debug channels
// bypass the final cascade tint and cloud composite in the forward pass.
vec4
pl_water_resolve(plGpuWater water, plWaterSurface surface, plWaterLight light, vec3 v, float distanceToEye,
                 vec3 litFoam, vec4 surfaceCloud, vec3 fogScatter, vec3 fogTransmission, out bool debugView)
{
    float pathLength;
    vec3 transmitted = pl_water_refraction(surface.normal, v, surface.ray, surface.ior, pathLength, water);
    plWaterVolume volume = pl_water_integrate(water, pathLength, light);
    bool ocean = tObjectInfo.tData.fWaterClipmapStep > 0.0 && v.y > 0.0;
    // Open water has no transmitted background where the bed ends.
    if(ocean)
        volume.transmittance *= 1.0 - smoothstep(0.75, 1.0, pathLength / water.tOptics.x);

    int channel = int(water.tFoamColorDebug.w);
    debugView = true;
    if(channel == 4) return vec4(transmitted, 1.0);
    if(channel == 5) return vec4(light.reflection, 1.0);
    if(channel == 6)
    {
        vec3 coverage = mix(vec3(1.0) - (1.0 - surface.fresnel) * volume.transmittance, vec3(1.0), surface.foam);
        return vec4(coverage, 1.0);
    }
    if(channel == 7) return vec4(volume.transmittance, 1.0);
    if(channel == 8) return vec4(volume.scattering, 1.0);
    debugView = false;

    // Undo foreground cloud transport before the shared composite restores it.
    vec3 behindCloud = max(transmitted - surfaceCloud.rgb, vec3(0.0)) / max(surfaceCloud.a, 0.005);
    vec3 color = pl_water_composite(behindCloud, light.reflection, volume, surface.fresnel, fogScatter, fogTransmission);
    color = mix(color, litFoam, surface.foam);
    if(ocean && tViewInfo.tData.iSkyViewLutIndex >= 0 && bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_AERIAL_PERSPECTIVE))
        color = pl_water_far_air(color, v, distanceToEye);
    return vec4(color, 1.0);
}

#endif // PL_WATER_OPTICS_GLSL
