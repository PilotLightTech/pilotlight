#ifndef PL_CLOUD_TRANSPORT_GLSL
#define PL_CLOUD_TRANSPORT_GLSL

#include "pl_math.glsl"
#include "pl_cloud_math.glsl"

// Only world-anchored effects need the origin again. Scale into atmosphere
// units before adding the receiver offset.
vec3
pl_atmosphere_position(vec3 relative, float scale)
{
    return tViewInfo.tData.tOrigin.tHigh.xyz * scale + (relative + tViewInfo.tData.tOrigin.tLow.xyz) * scale;
}

// Attenuate direct celestial light. Trace from the receiver rather than projecting
// a camera-centered mask, so terrain, meshes and foliage share world-fixed shadows.
float cloudLightTransmissionTrace(vec3 relativePosition, vec3 sun)
{
    vec4 layer = tGpuScene.tData.tCloudLayer;
    if(layer.x <= 0.0 || layer.w <= 0.0) return 1.0;
    float directionLength = length(sun);
    if(directionLength < 1e-6) return 1.0;
    sun /= directionLength;
    float radius = tGpuScene.tData.planetRadius;
    vec3 origin = pl_atmosphere_position(relativePosition, max(tGpuScene.tData.fAtmosphereConversion, 1e-7)) + vec3(0.0, radius, 0.0);
    // No artificial camera-distance cutoff: a high layer still shadows ground.
    float maxDistance = 2.0 * (radius + layer.y + layer.z);
    vec2 planet = cloudSphere(origin, sun, radius);
    if(cloudForwardHit(planet)) maxDistance = min(maxDistance, planet.x);
    vec2 ranges[2];
    if(!cloudShellIntervals(origin, sun, radius + layer.y, radius + layer.y + layer.z, maxDistance, ranges))
        return 1.0;
    float opticalDepth = 0.0;
    for(int interval = 0; interval < 2; interval++)
    {
        float distance2 = ranges[interval].y - ranges[interval].x;
        if(distance2 <= 0.0)
            continue;
        // Do not spend samples on the empty distance from the ground to the
        // cloud base. Grazing sun rays use extra samples through the layer.
        float steps = cloudSampleCount(16.0, distance2, tGpuScene.tData.tCloudNoise.x, 64.0);
        for(int i = 0; i < 64; i++)
        {
            if(float(i) >= steps) break;
            float a = float(i) / steps * distance2;
            float b = min(float(i + 1) / steps, 1.0) * distance2;
            float ds = b - a;
            vec3 p = origin + sun * (ranges[interval].x + (a + b) * 0.5);
            // Exactly the visible density, including erosion and wind.
            opticalDepth += cloudDensity(p, true) * layer.w * ds;
            if(opticalDepth >= 8.0)
                return exp(-8.0);
        }
    }
    return exp(-opticalDepth);
}

// Returns negative outside the cached footprint. Atmosphere-space coordinates
// retain world altitude (the planet-radius offset is not part of the transform).
float
cloudCachedOpticalDepth(vec3 position)
{
    if(tGpuScene.tData.tCloudShadowCenter.w < 0.0) return -1.0;
    vec3 delta = position - tGpuScene.tData.tCloudShadowCenter.xyz;
    vec2 uv = vec2(dot(delta, tGpuScene.tData.tCloudShadowRight.xyz) / tGpuScene.tData.tCloudShadowRight.w, dot(delta, tGpuScene.tData.tCloudShadowUp.xyz) / tGpuScene.tData.tCloudShadowUp.w) * 0.5 + 0.5;
    if(any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
        return -1.0;
    int index = int(tGpuScene.tData.tCloudShadowCenter.w);
    ivec2 size = textureSize(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), 0);
    float slices = float(size.y / size.x);
    uv = clamp(uv, vec2(0.5 / float(size.x)), vec2(1.0 - 0.5 / float(size.x)));
    float depth = (dot(delta, tGpuScene.tData.tCloudShadowForward.xyz) / tGpuScene.tData.tCloudShadowForward.w * 0.5 + 0.5) * slices;
    if(depth <= 0.0)
        return 0.0;
    depth = min(depth, slices);
    float boundary = floor(depth);
    float lower = clamp(boundary - 1.0, 0.0, slices - 1.0);
    float upper = min(boundary, slices - 1.0);
    float a = boundary < 1.0 ? 0.0 : textureLod(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), vec2(uv.x, cloudAtlasSliceY(uv.y, lower, slices, float(size.x))), 0.0).r;
    float b = textureLod(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), vec2(uv.x, cloudAtlasSliceY(uv.y, upper, slices, float(size.x))), 0.0).r;
    return cloudInterpolateOpticalDepth(depth, a, b);
}

float
cloudSunTransmission(vec3 relativePosition)
{
    if(tGpuScene.tData.tCloudLayer.x <= 0.0 || tGpuScene.tData.tCloudLayer.w <= 0.0)
        return 1.0;
    float depth = cloudCachedOpticalDepth(pl_atmosphere_position(relativePosition, max(tGpuScene.tData.fAtmosphereConversion, 1e-7)));
    // Distant probes/receivers retain correct shadows outside the main-view cache.
    return depth >= 0.0 ? exp(-depth) : cloudLightTransmissionTrace(relativePosition, -tGpuScene.tData.tDirection);
}

float
cloudPhase(float mu, float g)
{
    float d = max(1.0 + g*g - 2.0*g*mu, 0.001);
    return (1.0 - g * g) * inversesqrt(d) / (4.0 * PL_PI * d);
}

float
cloudLightDepth(vec3 p, vec3 sun, bool useCache)
{
    float cachedDepth = useCache ? cloudCachedOpticalDepth(p - vec3(0.0, tGpuScene.tData.planetRadius, 0.0)) : -1.0;
    if(cachedDepth >= 0.0)
        return cachedDepth;
    float outer = tGpuScene.tData.planetRadius + tGpuScene.tData.tCloudLayer.y + tGpuScene.tData.tCloudLayer.z;
    float distanceToExit = min(max(cloudSphere(p, sun, outer).y, 0.0), 30.0);
    float opticalDepth = 0.0;
    // Quadratic spacing resolves nearby occluders while covering a long
    // slanted path at sunset. Coarser density keeps nested marching bounded.
    for(int j = 0; j < 6; j++)
    {
        float a = float(j) / 6.0, b = float(j + 1) / 6.0;
        float start = a*a * distanceToExit, end = b*b * distanceToExit;
        opticalDepth += cloudDensity(p + sun * (start + end) * 0.5, false) * (end - start);
    }
    return opticalDepth * tGpuScene.tData.tCloudLayer.w;
}

// Radiance and transmittance from the camera to an endpoint. Distance is
// in atmosphere units; shared by the background and transparent surface passes.
vec4
cloudIntegrateTransport(vec3 relativeOrigin, vec3 ray, float maxDistance, float sampleOffset, out float cloudDistance)
{
    cloudDistance = 0.0;
    if(tGpuScene.tData.tCloudLayer.x <= 0.0 || tGpuScene.tData.tCloudLayer.w <= 0.0 || maxDistance <= 0.0)
        return vec4(0.0, 0.0, 0.0, 1.0);
    float scale = max(tGpuScene.tData.fAtmosphereConversion, 1e-7);
    float radius = tGpuScene.tData.planetRadius;
    vec3 origin = pl_atmosphere_position(relativeOrigin, scale) + vec3(0.0, radius, 0.0);
    maxDistance = min(maxDistance, 80.0);
    vec2 planet = cloudSphere(origin, ray, radius);
    if(length(origin) <= radius + 0.0001 && dot(origin, ray) < 0.0)
        return vec4(0.0, 0.0, 0.0, 1.0);
    if(cloudForwardHit(planet))
    {
        maxDistance = min(maxDistance, planet.x);
    }

    float innerRadius = radius + tGpuScene.tData.tCloudLayer.y;
    vec2 ranges[2];
    if(!cloudShellIntervals(origin, ray, innerRadius, innerRadius + tGpuScene.tData.tCloudLayer.z, maxDistance, ranges))
        return vec4(0.0, 0.0, 0.0, 1.0);
    vec3 directions[2] = vec3[2](-tGpuScene.tData.tSunDirection.xyz, tGpuScene.tData.tMoonDirection.xyz);
    vec3 lightRadiance[2] = vec3[2](tGpuScene.tData.tSunRadiance.rgb, tGpuScene.tData.tMoonlight.rgb);
    vec3 phases[2];
    for(int light = 0; light < 2; light++)
    {
        float mu = dot(ray, directions[light]);
        // Three effective scattering orders share one optical-depth lookup.
        phases[light] = vec3(
            mix(cloudPhase(mu, -0.2), cloudPhase(mu, 0.65), 0.85),
            mix(cloudPhase(mu, -0.1), cloudPhase(mu, 0.325), 0.85),
            mix(cloudPhase(mu, -0.05), cloudPhase(mu, 0.1625), 0.85));
        phases[light].yz *= tGpuScene.tData.tCloudProfile.y * vec2(0.5, 0.25);
    }
    int shadowLight = tGpuScene.tData.tSunDirection.w > 0.5 ? 1 : 0;
    vec3 radiance = vec3(0.0);
    float transmittance = 1.0;
    for(int interval = 0; interval < 2; interval++)
    {
        float intervalLength = ranges[interval].y - ranges[interval].x;
        if(intervalLength <= 0.0)
            continue;
        // Keep quadratic march segments short enough for the main density
        // octaves; the authored count remains a quality floor.
        float steps = cloudViewSampleCount(tGpuScene.tData.tCloudNoise.w, intervalLength, tGpuScene.tData.tCloudNoise.x, 256.0);
        for(int i = 0; i < 256; i++)
        {
            if(float(i) >= steps || transmittance < 0.005)
                break;
            float a = cloudSampleBoundary(float(i), steps, intervalLength);
            float b = cloudSampleBoundary(float(i + 1), steps, intervalLength);
            float ds = b - a;
            // Midpoints for non-temporal paths; stratified samples for temporal sky.
            float distance = ranges[interval].x + mix(a, b, sampleOffset);
            vec3 p = origin + ray * distance;
            float density = cloudDensity(p, true);
            if(density <= 0.001)
                continue;
            vec3 up = normalize(p);
            float height = clamp((length(p) - innerRadius) / tGpuScene.tData.tCloudLayer.z, 0.0, 1.0);
            vec3 source = vec3(0.0);
            for(int light = 0; light < 2; light++)
            {
                if(!any(greaterThan(lightRadiance[light], vec3(0.0))))
                    continue;
                vec3 toLight = directions[light];
                float elevation = dot(up, toLight);
                vec2 planetHit = cloudSphere(p, toLight, radius);
                vec3 direct = vec3(0.0);
                if(!cloudForwardHit(planetHit))
                {
                    // The shared cache belongs only to the main light. During
                    // twilight, trace the other source rather than reuse wrong shadows.
                    float depth = cloudLightDepth(p, toLight, light == shadowLight);
                    vec3 transmission = exp(-tGpuScene.tData.extinctionRayleighGround * 8.0 / max(elevation, 0.04));
                    direct = transmission * dot(phases[light], exp(-depth * vec3(1.0, 0.5, 0.25)));
                }
                vec3 ambient = vec3(0.035, 0.055, 0.09) * mix(0.35, 1.0, height) * smoothstep(-0.15, 0.2, elevation);
                source += lightRadiance[light] * (direct + ambient);
            }
            float segmentT = exp(-density * tGpuScene.tData.tCloudLayer.w * ds);
            cloudDistance += transmittance * (1.0 - segmentT) * distance;
            radiance += transmittance * (1.0 - segmentT) * source;
            transmittance *= segmentT;
        }
    }
    cloudDistance /= max(1.0 - transmittance, 1e-6);
    return vec4(radiance, transmittance);
}

vec4
cloudIntegrateTransport(vec3 relativeOrigin, vec3 ray, float maxDistance)
{
    float unusedDistance;
    return cloudIntegrateTransport(relativeOrigin, ray, maxDistance, 0.5, unusedDistance);
}

vec4
cloudSurfaceTransport(vec3 relativePosition, uint cameraIndex)
{
    if(tGpuScene.tData.tCloudLayer.x <= 0.0 || tGpuScene.tData.tCloudLayer.w <= 0.0)
        return vec4(0.0, 0.0, 0.0, 1.0);
    mat4 view = tViewInfo.tData.tCameraView[cameraIndex];
    mat4 invView = tViewInfo.tData.tCameraViewInv[cameraIndex];
    vec3 relativeOrigin = vec3(0.0);
    if(abs(tViewInfo.tData.tCameraProjection[cameraIndex][3][3]) >= 0.5)
    {
        // Orthographic rays start on the near plane, not at the camera center.
        vec3 viewPosition = (view * vec4(relativePosition, 1.0)).xyz;
        vec4 nearH = tViewInfo.tData.tCameraProjectionInv[cameraIndex] * vec4(0.0, 0.0, 1.0, 1.0);
        relativeOrigin = (invView * vec4(viewPosition.xy, nearH.z / nearH.w, 1.0)).xyz;
    }
    vec3 delta = relativePosition - relativeOrigin;
    float distanceToSurface = length(delta);
    if(distanceToSurface <= 1e-6)
        return vec4(0.0, 0.0, 0.0, 1.0);
    return cloudIntegrateTransport(relativeOrigin, delta / distanceToSurface,
        distanceToSurface * max(tGpuScene.tData.fAtmosphereConversion, 1e-7));
}
#endif
