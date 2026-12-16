#ifndef PL_WATER_FOAM_GLSL
#define PL_WATER_FOAM_GLSL

// Shared by the FFT gradient pass and the analytic fragment path.
float
pl_water_crest_support(vec2 slope, float height, float amplitude, vec4 thresholds)
{
    float crest = smoothstep(thresholds.x, max(thresholds.y, thresholds.x + 0.0001), height / max(amplitude, 0.0001));
    float steepness = smoothstep(thresholds.z, max(thresholds.w, thresholds.z + 0.0001), length(slope));
    return crest * steepness;
}

#ifdef PL_WATER_FRAGMENT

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
    vec2 p = position.xz / water.tDetail.w - direction * (time * water.tDetail.z * 2.0);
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
    if(!validDepth || tViewInfo.tData.tCameraPos.y <= position.y)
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

#endif // PL_WATER_FRAGMENT

#endif // PL_WATER_FOAM_GLSL
