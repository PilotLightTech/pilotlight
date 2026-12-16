#ifndef PL_WATER_WAVES_GLSL
#define PL_WATER_WAVES_GLSL

// Horizontal water in world units. Keep the long swells shared by both stages.
vec3
pl_water_swell(vec2 position, vec2 direction, float wavelength, float amplitude, float time)
{
    float k = 6.28318530718 / wavelength;
    vec2 across = vec2(-direction.y, direction.x);
    float bendK = k / 3.7;
    float bendPhase = bendK * dot(position, across) - time * 0.017 + wavelength * 0.013;
    float phase = k * dot(position, direction) - sqrt(9.81 * k) * time + 0.8 * sin(bendPhase);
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
    float phase = k * dot(d, p) - sqrt(9.81 * k) * time * wave.z;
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
        vec2 uv = p / cascade.fPatchSize + vec2(0.5 / resolution);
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
pl_water_wave(vec2 position, vec4 wave, float time, mat2 pixelSteps)
{
    vec2 direction = normalize(wave.xy);
    float wavelength = wave.z;
    float k = 6.28318530718 / wavelength;
    vec2 across = vec2(-direction.y, direction.x);
    float bendK = k / 2.9;
    float seed = wavelength * 1.731;
    float bendPhase = bendK * dot(position, across) - sqrt(9.81 * bendK) * time * 0.19 + seed;
    // Differentiate the bent phase for both normals and pixel filtering.
    vec2 gradient = k * direction + 1.2 * bendK * cos(bendPhase) * across;
    // Fade waves smaller than a pixel to avoid distant specular shimmer.
    float footprint = max(abs(dot(gradient, pixelSteps[0])), abs(dot(gradient, pixelSteps[1])));
    float visibility = 1.0 - smoothstep(0.5, 3.0, footprint);
    if(visibility <= 0.0)
        return vec4(0.0);
    float phase = k * dot(position, direction) - sqrt(9.81 * k) * time + seed + 1.2 * sin(bendPhase);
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
        height += weight * pl_water_wave(p / scale, wave, time * water.tDetail.y, mat2(0.0)).z;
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
pl_water_clipmap_position(vec3 vertex, float baseStep, float height, vec2 camera, float time, plGpuWater water, out vec2 p)
{
    float stepSize = baseStep * vertex.y;
    vec2 cell = floor(camera / stepSize) + vertex.xz;
    vec2 fine = cell * stepSize;
    vec2 coarse = floor(cell * 0.5) * (2.0 * stepSize);

    // At the outside edge, pairs of vertices collapse onto one parent
    // vertex. The parent hole has half the radius and twice the spacing.
    // Use floor on both levels so the identity holds for negative XZ too.
    const float radius = float(PL_WATER_CLIPMAP_RADIUS);
    vec2 delta = abs(fine - camera) / stepSize;
    float morph = smoothstep(0.65 * radius, radius - 2.0, max(delta.x, delta.y));
    p = fine + (coarse - fine) * morph;

    // Once cells span several wave samples, leave fine detail to shading.
    // Distance at the shared position gives both sides of a seam the same
    // displacement, even though they belong to different levels.
    float pitch = length(p - camera) / radius;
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
    vec2 uv = (p - time * velocity) / scale;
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
            vec2 uv = p / patchLength + vec2(0.5 / resolution);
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
        vec4 sampleWave = detailWeight > 0.0 ? pl_water_wave(position, wave, time, pixelSteps) : vec4(0.0);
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

#endif // PL_WATER_FRAGMENT

#endif // PL_WATER_WAVES_GLSL
