#ifndef PL_WATER_GLSL
#define PL_WATER_GLSL

#include "pl_shader_interop_renderer.h"

// Shared by the FFT gradient pass and the analytic fragment path.
float
pl_water_crest_support(vec2 slope, float height, float amplitude, vec4 thresholds)
{
    float crest = smoothstep(thresholds.x, max(thresholds.y, thresholds.x + 0.0001), height / max(amplitude, 0.0001));
    float steepness = smoothstep(thresholds.z, max(thresholds.w, thresholds.z + 0.0001), length(slope));
    return crest * steepness;
}

// The FFT gradient pass only needs the crest test above.
#ifndef PL_OCEAN_GRADIENT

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
// Keep the wave lattice stationary without forming a large absolute vertex.
// Reduce the phase of whole tiles separately from the local displacement.
float
pl_water_phase_offset(vec2 position, vec2 direction, float k, float scale)
{
    const float tau = 6.28318530718;
    vec2 high = tViewInfo.tData.tOrigin.tHigh.xz;
    vec2 tile = round(high / 256.0);
    vec2 local = (high - tile * 256.0) + tViewInfo.tData.tOrigin.tLow.xz;
    vec2 cycles = direction * (k * 256.0 / (scale * tau));
    float offset = fract(dot(tile, cycles - round(cycles))) * tau;
    return offset + k * dot(position + local / scale, direction);
}

// Horizontal water in world units. Keep the long swells shared by both stages.
vec3
pl_water_swell(vec2 position, vec2 direction, float wavelength, float amplitude, float time)
{
    float k = 6.28318530718 / wavelength;
    vec2 across = vec2(-direction.y, direction.x);
    float bendK = k / 3.7;
    float bendPhase = pl_water_phase_offset(position, across, bendK, 1.0) - time * 0.017 + wavelength * 0.013;
    float phase = pl_water_phase_offset(position, direction, k, 1.0) - sqrt(9.81 * k) * time + 0.8 * sin(bendPhase);
    vec2 gradient = k * direction + 0.8 * bendK * cos(bendPhase) * across;
    return vec3(gradient * (amplitude * cos(phase)), amplitude * sin(phase));
}

// xy = height gradient, z = height. Bounds use the sum of material amplitudes.
vec3
pl_water_legacy_surface(vec2 position, float time, plGpuWater water)
{
    vec2 direction0 = vec2(cos(radians(water.tSwell0.w)), sin(radians(water.tSwell0.w)));
    vec2 direction1 = vec2(cos(radians(water.tSwell1.w)), sin(radians(water.tSwell1.w)));
    return pl_water_swell(position, direction0, water.tSwell0.y, water.tSwell0.x, time * water.tSwell0.z) + pl_water_swell(position, direction1, water.tSwell1.y, water.tSwell1.x, time * water.tSwell1.z);
}

// Displaced position and its tangents with respect to the undisplaced XZ plane.
void
pl_water_gerstner_wave(vec2 p, float time, vec4 wave, float q, inout vec3 displacement, inout vec3 dx, inout vec3 dz)
{
    vec2 d = vec2(cos(radians(wave.w)), sin(radians(wave.w)));
    float k = 6.28318530718 / wave.y;
    float phase = pl_water_phase_offset(p, d, k, 1.0) - sqrt(9.81 * k) * time * wave.z;
    float s = sin(phase), c = cos(phase);
    displacement += vec3(q * wave.x * d.x * c, wave.x * s, q * wave.x * d.y * c);
    vec3 derivative = vec3(-q * wave.x * d.x * s, wave.x * c, -q * wave.x * d.y * s) * k;
    dx += derivative * d.x;
    dz += derivative * d.y;
}

void
pl_water_gerstner_frame(vec2 p, float time, plGpuWater water, out vec3 displacement, out vec3 dx, out vec3 dz)
{
    displacement = vec3(0); dx = vec3(1,0,0); dz = vec3(0,0,1);
    float totalSlope = 6.28318530718 * (water.tSwell0.x / water.tSwell0.y + water.tSwell1.x / water.tSwell1.y);
    float q = water.tWaves.y / max(1.0, totalSlope);
    pl_water_gerstner_wave(p, time, water.tSwell0, q, displacement, dx, dz);
    pl_water_gerstner_wave(p, time, water.tSwell1, q, displacement, dx, dz);
}

// Displacement and gradient samples must use the same world-anchored
// phase for each cascade, even when the camera crosses a patch boundary.
vec2
pl_water_fft_uv(vec2 p, float patchSize, float resolution)
{
    vec2 offset = mod(tViewInfo.tData.tOrigin.tHigh.xz, patchSize) + tViewInfo.tData.tOrigin.tLow.xz;
    return (p + offset) / patchSize + vec2(0.5 / resolution);
}

// A pitch of zero keeps full displacement on a fixed mesh. Clipmap pixels
// on either side of a seam use the same pitch from world-space distance.
vec3
pl_water_fft_displacement(vec2 p, plGpuWater water, float pitch)
{
    vec3 displacement = vec3(0.0);
    float resolution = water.tWaves.y;
    for(int i = 0; i < int(water.tWaves.w); i++)
    {
        plGpuOceanCascade cascade = water.atOcean[i];
        float texel = cascade.fPatchSize / resolution;
        float weight = 1.0 - smoothstep(texel, 4.0 * texel, pitch);
        if(weight <= 0.0)
            continue;
        vec2 uv = pl_water_fft_uv(p, cascade.fPatchSize, resolution);
        displacement += weight * textureLod(sampler2D(at2DTextures[nonuniformEXT(cascade.iDisplacement)],
                                                     tSamplerLinearRepeat), uv, 0.0).xyz;
    }
    return displacement;
}

void
pl_water_analytic_frame(vec2 p, float time, plGpuWater water, out vec3 displacement, out vec3 dx, out vec3 dz)
{
    dx = vec3(1,0,0); dz = vec3(0,0,1); displacement = vec3(0);
    if(water.tWaves.x == 1.0)
    {
        // Sum(q*k*A) <= steepness < 1 prevents Gerstner foldover.
        pl_water_gerstner_frame(p, time, water, displacement, dx, dz);
    }
    else
    {
        vec3 surface = pl_water_legacy_surface(p, time, water);
        displacement.y = surface.z; dx.y = surface.x; dz.y = surface.y;
    }
}

vec3
pl_water_displacement(vec2 p, float time, plGpuWater water)
{
    if(water.tWaves.x == 2.0)
        return pl_water_fft_displacement(p, water, 0.0);
    vec3 displacement, dx, dz;
    pl_water_analytic_frame(p, time, water, displacement, dx, dz);
    return displacement;
}

// XY direction, wavelength, amplitude. Keep the longest waves first so
// the vertex shader can stop as soon as the grid can no longer resolve them.
const vec4 atWaterDetailWaves[8] = vec4[8](
    vec4(-0.94, 0.34, 37.1, 0.18),
    vec4(-0.79, -0.61, 23.7, 0.12),
    vec4(-0.31, 0.95, 13.3, 0.09),
    vec4(-0.98, -0.20, 8.3, 0.06),
    vec4(0.43, 0.90, 5.1, 0.035),
    vec4(-0.66, 0.75, 3.2, 0.022),
    vec4(0.86, -0.51, 2.1, 0.014),
    vec4(-0.48, -0.88, 1.37, 0.009)
);

// XY is the filtered slope, Z is the matching geometric height and W is
// the fraction of the wave amplitude still resolved by the pixel.
vec4
pl_water_wave(vec2 position, float scale, vec4 wave, float time, mat2 pixelSteps)
{
    vec2 direction = normalize(wave.xy);
    float wavelength = wave.z;
    float k = 6.28318530718 / wavelength;
    vec2 across = vec2(-direction.y, direction.x);
    float bendK = k / 2.9;
    float seed = wavelength * 1.731;
    float bendPhase = pl_water_phase_offset(position, across, bendK, scale) - sqrt(9.81 * bendK) * time * 0.19 + seed;
    // Differentiate the bent phase for both normals and pixel filtering.
    vec2 gradient = k * direction + 1.2 * bendK * cos(bendPhase) * across;
    // Fade waves smaller than a pixel to avoid distant specular shimmer.
    float footprint = max(abs(dot(gradient, pixelSteps[0])), abs(dot(gradient, pixelSteps[1])));
    float visibility = 1.0 - smoothstep(0.5, 3.0, footprint);
    if(visibility <= 0.0)
        return vec4(0.0);
    float phase = pl_water_phase_offset(position, direction, k, scale) - sqrt(9.81 * k) * time + seed + 1.2 * sin(bendPhase);
    return vec4(vec3(gradient * cos(phase), sin(phase)) * (wave.w * visibility), visibility);
}

float
pl_water_clipmap_detail(vec2 p, float time, plGpuWater water, float pitch)
{
    float scale = water.tDetail.x;
    float height = 0.0;
    // The six longest detail waves get geometry up close. Fade each out
    // between sixteen and four cells per wavelength. A shared edge
    // must use the same pitch on both sides, independent of the ring index.
    for(int i = 0; i < 6; i++)
    {
        vec4 wave = atWaterDetailWaves[i];
        float weight = 1.0 - smoothstep(0.0625, 0.25, pitch / (wave.z * scale));
        if(weight <= 0.0)
            break;
        height += weight * pl_water_wave(p / scale, scale, wave, time * water.tDetail.y, mat2(0.0)).z;
    }
    // Scale the height with the wavelength to preserve slope. Limit it
    // by the FFT crest reference so calm water stays calm.
    float crest = 0.0;
    for(int i = 0; i < int(water.tWaves.w); i++)
        crest = max(crest, water.atOcean[i].fCrestReference);
    return height * min(scale, crest);
}

// The mesh stores signed cell coordinates in XZ and the level multiplier
// in Y. Work in world lattice coordinates so crossing a snap point only
// changes which cells we draw. The waves stay anchored to the same samples.
vec3
pl_water_clipmap_position(vec3 vertex, float baseStep, float height, float time, plGpuWater water, out vec2 p)
{
    float stepSize = baseStep * vertex.y;
    // Snap near zero. A tiny negative residual at a grid line must put
    // both rings in the preceding cell, even far from the world origin.
    vec2 high = tViewInfo.tData.tOrigin.tHigh.xz;
    vec2 low = tViewInfo.tData.tOrigin.tLow.xz;
    vec2 nearest = round(high / stepSize);
    vec2 offset = high - nearest * stepSize;
    vec2 cell = floor((offset + low) / stepSize) + vertex.xz;

    // Restore the global even/odd pattern without adding a large cell
    // index. At the outer edge each pair collapses onto a parent vertex.
    vec2 odd = mod(cell + mod(nearest, 2.0), 2.0);
    vec2 fine = cell * stepSize - offset;
    vec2 coarse = (cell - odd) * stepSize - offset;
    const float radius = float(PL_WATER_CLIPMAP_RADIUS);
    vec2 delta = abs(fine - low) / stepSize;
    float morph = smoothstep(0.65 * radius, radius - 2.0, max(delta.x, delta.y));
    p = mix(fine, coarse, morph) - low;

    // Once cells span several wave samples, leave fine detail to shading.
    // Distance at the shared position gives both sides of a seam the same
    // displacement, even though they belong to different levels.
    float pitch = length(p) / radius;
    vec3 origin = vec3(p.x, height, p.y);
    if(water.tWaves.x == 2.0)
    {
        vec3 displacement = pl_water_fft_displacement(p, water, pitch);
        displacement.y += pl_water_clipmap_detail(p, time, water, max(baseStep, pitch));
        displacement.y = clamp(displacement.y, -water.tWaves.z, water.tWaves.z);
        return origin + displacement;
    }
    water.tSwell0.x *= 1.0 - smoothstep(0.125, 0.5, pitch / water.tSwell0.y);
    water.tSwell1.x *= 1.0 - smoothstep(0.125, 0.5, pitch / water.tSwell1.y);
    return origin + pl_water_displacement(p, time, water);
}

#ifdef PL_WATER_FRAGMENT

// Screen footprint and filtered slopes for the visible surface.
// Pixel differentials on the analytic swell tangent plane. Raster derivatives
// of the coarse displaced triangles have discontinuous slopes at shared edges;
// using them for filtering makes those edges visible in normals and foam.
mat2
pl_water_pixel_differentials(vec3 normal)
{
    uint camera = tObjectInfo.tData.uGlobalIndex;
    mat4 invProjection = tViewInfo.tData.tCameraProjectionInv[camera];
    vec2 pixel = gl_FragCoord.xy;
    vec2 viewport = tViewInfo.tData.tViewportSize.xy;
    vec4 center = invProjection * vec4(pixel / viewport * 2.0 - 1.0, gl_FragCoord.z, 1.0);
    // Reuse the homogeneous center for adjacent pixels. The inverse
    // projection is linear before division; this is the same finite step
    // without four extra matrix multiplies or near/far reconstructions.
    vec3 centerView = center.xyz / center.w;
    vec2 ndcStep = 2.0 / viewport;
    mat3 viewInv = mat3(tViewInfo.tData.tCameraViewInv[camera]);
    vec3 ray = normalize(viewInv * (centerView * invProjection[2].w - invProjection[2].xyz));
    vec3 dx = viewInv * ((invProjection[0].xyz - centerView * invProjection[0].w) *
        (ndcStep.x / (center.w + ndcStep.x * invProjection[0].w)));
    vec3 dy = viewInv * ((invProjection[1].xyz - centerView * invProjection[1].w) *
        (ndcStep.y / (center.w + ndcStep.y * invProjection[1].w)));
    float denominator = dot(normal, ray);
    denominator = (denominator < 0.0 ? -1.0 : 1.0) * max(abs(denominator), 0.001);
    dx -= ray * (dot(normal, dx) / denominator);
    dy -= ray * (dot(normal, dy) / denominator);
    return mat2(dx.xz, dy.xz);
}

// Broad, world-anchored variation takes over once the repeating FFT patch
// becomes obvious. Filter the noise as well, including at the horizon.
vec2
pl_water_far_slope(vec2 p, float time, plGpuOceanCascade cascade, vec2 velocity, float footprint)
{
    float scale = cascade.fPatchSize * 0.125;
    float visibility = 1.0 - smoothstep(0.25, 1.0, footprint / scale);
    if(visibility <= 0.0)
        return vec2(0.0);
    vec2 origin = tViewInfo.tData.tOrigin.tHigh.xz / scale;
    vec2 uv = origin + (p + tViewInfo.tData.tOrigin.tLow.xz - time * velocity) / scale;
    vec2 rotated = mat2(0.8, 0.6, -0.6, 0.8) * uv;
    vec2 noise = vec2(pl_water_noise(uv), pl_water_noise(rotated + 31.7)) - 0.5;
    // The crest reference is zero for a calm FFT.
    return noise * min(0.18, cascade.fCrestReference / scale) * visibility;
}

// Mips and anisotropic sampling average both moments with the same weights.
// Half precision can make E[|s|^2] - |E[s]|^2 slightly negative.
float
pl_water_slope_variance(vec3 moments)
{
    return max(0.0, moments.z - dot(moments.xy, moments.xy));
}

vec3
pl_water_fft_normal(vec2 p, float time, float distanceToEye, plGpuWater water,
                    mat2 pixelSteps, out float capSupport, out float detailWeight, out float slopeVariance)
{
    int count = int(water.tWaves.w);
    float resolution = water.tWaves.y;
    float footprint = max(length(pixelSteps[0]), length(pixelSteps[1]));
    vec2 slope = vec2(0.0);
    slopeVariance = 0.0;
    capSupport = 0.0;
    detailWeight = 0.0;
    for(int i = 0; i < count; i++)
    {
        plGpuOceanCascade cascade = water.atOcean[i];
        float patchLength = cascade.fPatchSize;
        float texelSpan = footprint * resolution / patchLength;
        float lod = max(distanceToEye / (2.5 * patchLength), texelSpan / 5.0);
        float weight = inversesqrt(1.0 + lod * lod) * (1.0 - smoothstep(8.0, 16.0, lod));
        float localVariance = 0.0;
        if(weight > 0.0)
        {
            vec2 uv = pl_water_fft_uv(p, patchLength, resolution);
            vec4 moments = textureGrad(sampler2D(at2DTextures[nonuniformEXT(cascade.iGradient)], tSamplerLinearRepeat),
                                       uv, pixelSteps[0] / patchLength, pixelSteps[1] / patchLength);
            // Combine slopes before normalizing. Overlapping crests share coverage.
            slope += weight * moments.xy;
            capSupport += (1.0 - capSupport) * weight * moments.w;
            localVariance = pl_water_slope_variance(moments.xyz) * smoothstep(0.25, 1.0, texelSpan);
        }
        // Independent frequency bands add variance, including the portion
        // transferred from resolved slopes to roughness by the distance fade.
        vec3 patchMoments = textureLod(sampler2D(at2DTextures[nonuniformEXT(cascade.iGradient)], tSamplerLinearRepeat),
                                       vec2(0.5), log2(resolution)).xyz;
        slopeVariance += mix(pl_water_slope_variance(patchMoments), localVariance, weight * weight);

        // Apply the analytic ripples once, and only replace the longest
        // waves with procedural variation as the last band fades out.
        if(i == 0)
            detailWeight = weight;
        if(i == count - 1 && weight < 1.0)
            slope += (1.0 - weight) * pl_water_far_slope(p, time, cascade, water.tDistortion.zw, footprint);
    }
    // Reject the faint haze from overlapping trails after combining the bands.
    // Keep history linear in the FFT texture so decay remains frame-rate independent.
    capSupport *= smoothstep(0.2, 0.85, capSupport);
    return normalize(vec3(-slope.x, 1.0, -slope.y));
}

vec3
pl_water_normal(vec2 position, float time, float strength, plGpuWater water, vec3 surfaceNormal,
                mat2 pixelSteps, float detailWeight, inout float slopeVariance)
{
    if(strength == 0.0)
        return surfaceNormal;
    // Preserve the original legacy slope/detail weighting.
    if(water.tWaves.x == 0.0)
        surfaceNormal /= max(surfaceNormal.y, 0.0001);
    position /= water.tDetail.x;
    pixelSteps /= water.tDetail.x;
    time *= water.tDetail.y;
    vec2 slope = vec2(0.0);
    for(int i = 0; i < atWaterDetailWaves.length(); i++)
    {
        vec4 wave = atWaterDetailWaves[i];
        vec4 sampleWave = detailWeight > 0.0 ? pl_water_wave(position, water.tDetail.x, wave, time, pixelSteps) : vec4(0.0);
        slope += sampleWave.xy;
        if(water.tWaves.x == 2.0)
        {
            // The mean squared slope of A*sin(k*x) is (A*k)^2/2.
            // Amplitude fades linearly, while the surviving power is squared.
            float peakSlope = 6.28318530718 * wave.w / wave.z * strength;
            float resolved = sampleWave.w * detailWeight;
            slopeVariance += 0.5 * peakSlope * peakSlope * (1.0 - resolved * resolved);
        }
    }
    return normalize(surfaceNormal + vec3(-slope.x, 0.0, -slope.y) * (strength * detailWeight));
}

vec3
pl_water_foam_pattern(vec3 position, float time, plGpuWater water, mat2 pixelSteps)
{
    float footprint = max(length(pixelSteps[0]), length(pixelSteps[1])) / water.tDetail.w;
    // All three pattern channels have converged to their filtered means.
    if(footprint >= 36.0)
        return vec3(0.5, 0.5, 0.67);
    float heading = radians(water.tSwell0.w);
    vec2 direction = vec2(cos(heading), sin(heading));
    if(dot(water.tDistortion.zw, water.tDistortion.zw) > 0.0)
        direction = normalize(water.tDistortion.zw);
    vec2 origin = tViewInfo.tData.tOrigin.tHigh.xz / water.tDetail.w;
    vec2 p = origin + (position.xz + tViewInfo.tData.tOrigin.tLow.xz) / water.tDetail.w - direction * (time * water.tDetail.z * 2.0);
    // Stretch patches across the drift along the predominant wave crests.
    // Warped noise contours connect neighboring patches with thin streaks.
    vec2 flow = vec2(dot(p, direction), dot(p, vec2(-direction.y, direction.x)));
    vec2 warp = vec2(pl_water_noise(flow / 24.0), pl_water_noise(flow / 24.0 + 19.3));
    flow += (warp - 0.5) * 7.0;
    float coarse = pl_water_noise(flow / vec2(12.0, 32.0));
    float fine = 0.5;
    if(footprint < 4.0)
    {
        float contour = abs(pl_water_noise(flow / vec2(4.0, 13.0) + vec2(17.2, -9.6)) - 0.5);
        float streak = 1.0 - smoothstep(0.03, 0.24, contour);
        fine = mix(streak, 0.5, smoothstep(0.5, 4.0, footprint));
    }
    coarse = mix(coarse, 0.5, smoothstep(9.0, 36.0, footprint));

    // The two nearest bubble centers are equidistant on a shared film.
    // Fade the cell detail into its average before individual films alias.
    float films = 0.67;
    float resolved = 1.0 - smoothstep(0.12, 0.65, footprint);
    if(resolved > 0.0)
    {
        // Vary the film thickness over small clusters so holes merge into
        // larger gaps in thin foam and disappear in denser patches.
        vec2 bubbles = flow / vec2(0.8, 1.1);
        float density = pl_water_noise(bubbles / 3.5);
        ivec2 cell = ivec2(floor(bubbles));
        vec2 local = fract(bubbles);
        vec2 nearest = vec2(8.0);
        for(int y = -1; y <= 1; y++)
        {
            for(int x = -1; x <= 1; x++)
            {
                ivec2 neighbor = cell + ivec2(x,y);
                vec2 jitter = vec2(pl_water_foam_hash(neighbor), pl_water_foam_hash(neighbor + ivec2(137,71)));
                vec2 delta = vec2(x,y) + 0.5 + 0.85 * (jitter - 0.5) - local;
                float d = dot(delta, delta);
                nearest.y = min(nearest.y, max(nearest.x, d));
                nearest.x = min(nearest.x, d);
            }
        }
        float gap = sqrt(nearest.y) - sqrt(nearest.x);
        float film = 1.0 - smoothstep(0.0, 0.85, gap + (0.5 - density) * 1.25);
        films = mix(films, film, 0.8 * resolved);
    }
    return vec3(coarse, fine, films);
}

// Geometry shared by the foam support test and the final patterned coverage.
// x = vertical depth, y = contact weight; zero contact rejects the pixel.
vec2
pl_water_shore_support(vec3 position, plGpuWater water)
{
    int depthIndex = tViewInfo.tData.iTransmissionDepthIndex;
    float depth = texelFetch(sampler2D(at2DTextures[nonuniformEXT(depthIndex)], tSamplerNearestClamp), ivec2(gl_FragCoord.xy), 0).r;
    bool validDepth = depth > 0.0 && depth < gl_FragCoord.z;
    if(!validDepth || position.y >= 0.0)
        return vec2(0.0);
    // Subtract in view space before rotating: avoid subtracting large translated
    // world positions, and use raster depth consistently on both sides.
    vec3 surfaceView = pl_water_view_position(gl_FragCoord.xy, gl_FragCoord.z);
    vec3 bedView = pl_water_view_position(gl_FragCoord.xy, depth);
    vec3 separation = mat3(tViewInfo.tData.tCameraViewInv[0]) * (bedView - surfaceView);
    float waterDepth = -separation.y;
    // No foam on sky, foreground geometry, or the underside of water.
    if(waterDepth < 0.0 || waterDepth >= water.tShore.y * 1.2)
        return vec2(0.0);
    float contact = 1.0 - smoothstep(water.tShore.z, max(water.tShore.w, water.tShore.z + 0.0001), length(separation));
    return vec2(waterDepth, contact);
}

float
pl_water_shore_foam(vec2 support, plGpuWater water, vec3 pattern)
{
    // Vertical separation makes the band stable when the camera tilts. Also
    // limit ray separation so distant silhouettes do not create horizon foam.
    float foamDepth = water.tShore.y * mix(0.45, 1.2, pattern.x);
    float shore = 1.0 - smoothstep(foamDepth * 0.04, foamDepth, support.x);
    float contact = support.y;
    // Advected noise supplies the motion. A sine of bed depth produces parallel
    // contour stripes and makes every change in the underlying triangles visible.
    float breakup = smoothstep(0.22, 0.72, pattern.x * 0.65 + pattern.y * 0.35 + shore * 0.15);
    float films = mix(pattern.z, 1.0, smoothstep(0.65, 1.0, shore) * 0.45);
    return water.tShore.x * clamp(shore * contact * breakup * films, 0.0, 1.0);
}

// Shore foam and whitecaps share one pattern and can cover a pixel only once.
float
pl_water_foam_coverage(plGpuWater water, vec3 position, float time, mat2 pixelSteps,
                       float capSupport, bool aboveWater, bool probe)
{
    float shoreFoam = 0.0;
    vec2 shoreSupport = vec2(0.0);
    if(water.tShore.x > 0.0 && !probe)
        shoreSupport = pl_water_shore_support(position, water);
    // Pattern values lie in [0,1]. An all-one pattern gives a conservative
    // coverage bound, so zero means no noise can produce a whitecap here.
    float capStrength = aboveWater ? water.tCaps.x : 0.0;
    vec3 foamPattern = vec3(0.5, 0.5, 0.67);
    if(aboveWater && (shoreSupport.y > 0.0 || capSupport * capStrength > 0.0))
        foamPattern = pl_water_foam_pattern(position, time, water, pixelSteps);
    if(shoreSupport.y > 0.0)
        shoreFoam = pl_water_shore_foam(shoreSupport, water, foamPattern);
    // Keep a continuous core along active breakers. Weaker trails break into streaks.
    float breakup = smoothstep(0.32, 0.76, foamPattern.x * 0.65 + foamPattern.y * 0.35);
    float whitecaps = capStrength * capSupport * mix(breakup, 1.0, 0.5 * capSupport * capSupport) * foamPattern.z;
    return 1.0 - (1.0 - shoreFoam) * (1.0 - whitecaps);
}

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
    float altitude = max(tViewInfo.tData.tOrigin.tHigh.y * tGpuScene.tData.fAtmosphereConversion, 0.0);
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
    float height = max(0.0, pl_atmosphere_position(tShaderIn.tRelativePosition, scale).y + 0.5 * extra * view.y);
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
    vec3 relativeOrigin = perspective ? vec3(0.0) : (invView * vec4(nearView, 1.0)).xyz;
    float scale = max(tGpuScene.tData.fAtmosphereConversion, 1e-7);
    origin = pl_atmosphere_position(relativeOrigin, scale) + vec3(0, tGpuScene.tData.planetRadius, 0);
    distance = 1e30;
    if(depth > 0.0)
    {
        vec4 point = invProjection * vec4(ndc, depth, 1.0);
        vec3 relativePoint = (invView * vec4(point.xyz / point.w, 1.0)).xyz;
        distance = max(dot(relativePoint - relativeOrigin, ray) * scale, 0.0);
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
    float foam = pl_water_foam_coverage(water, tShaderIn.tRelativePosition, time, pixelSteps, capSupport, v.y > 0.0, probe);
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

#endif // PL_OCEAN_GRADIENT

#endif // PL_WATER_GLSL
