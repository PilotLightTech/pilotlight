#ifndef LIGHTING_GLSL
#define LIGHTING_GLSL

#ifndef PL_SCENE_SHADER_FLAGS
#define PL_SCENE_SHADER_FLAGS tGpuScene.tData.iSceneFlags
#endif

#include "pl_probe.glsl"

// Adds fWeight times the (unevaluated) SH coefficients of one diffuse source at
// tPosition. For volumes, the eight surrounding samples are interpolated with the
// volume's visibility weights for normal n; corners without support are skipped.
void
pl_probe_accumulate_sh(int iProbeIndex, vec3 tPosition, vec3 n, float fWeight, inout vec3 atSH[9])
{
    plGpuProbe tProbe = pl_relative_probe(iProbeIndex);
    if(tProbe.iGridX == 0)
    {
        for(int i = 0; i < 9; i++)
            atSH[i] += texelFetch(sampler2D(at2DTextures[nonuniformEXT(tProbe.uDiffuseSHSampler)], tSamplerNearestClamp), ivec2(i, 0), 0).rgb * fWeight;
        return;
    }
    int aiRows[8];
    float afWeights[8];
    pl_probe_volume_weights(tProbe, tPosition, n, aiRows, afWeights);
    for(int j = 0; j < 8; j++)
    {
        float w = afWeights[j] * fWeight;
        if(w <= 0.0)
            continue;
        for(int i = 0; i < 9; i++)
            atSH[i] += texelFetch(sampler2D(at2DTextures[nonuniformEXT(tProbe.uDiffuseSHSampler)], tSamplerNearestClamp), ivec2(i, aiRows[j]), 0).rgb * w;
    }
}

// Evaluates interpolated signed coefficients, then clamps the reconstructed light.
vec3
pl_sh_irradiance(vec3 atSH[9], vec3 n)
{
    vec3 tLight = vec3(0.0);
    for(int i = 0; i < 9; i++)
        tLight += atSH[i] * pl_sh_basis(i, n);
    return max(tLight, vec3(0.0));
}

vec3
getDiffuseLight(vec3 n, vec3 tPosition, int iProbeIndex)
{
    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_NO_DIFFUSE_PROBES))
        return vec3(0.0);
    vec3 atSH[9] = vec3[9](vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0));
    pl_probe_accumulate_sh(iProbeIndex, tPosition, n, 1.0, atSH);
    return pl_sh_irradiance(atSH, n);
}

vec4
getSpecularSample(vec3 reflection, float lod, int iProbeIndex)
{
    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_NO_REFLECTION_PROBES))
        return vec4(0.0);
    // reflection.z = -reflection.z; // uncomment if not reverse z
    // reflection.x = -reflection.x; // uncomment if not reverse z
    // lod = max(lod, 4);
    return textureLod(samplerCube(atCubeTextures[nonuniformEXT(tProbeData.atData[iProbeIndex].uGGXEnvSampler)], tSamplerLinearClamp), reflection, lod);
}

vec4
getSheenSample(vec3 reflection, float lod, int iProbeIndex)
{
    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_NO_REFLECTION_PROBES))
        return vec4(0.0);
    // vec4 textureSample =  textureLod(u_CharlieEnvSampler, u_EnvRotation * reflection, lod);
    // textureSample.rgb *= u_EnvIntensity;
    // return textureSample;
    // lod = max(lod, 4);
    return textureLod(samplerCube(atCubeTextures[nonuniformEXT(tProbeData.atData[iProbeIndex].uCharlieEnvSampler)], tSamplerLinearClamp), reflection, lod);
}

vec3
getIBLGGXFresnel(vec3 n, vec3 v, float roughness, vec3 F0, float specularWeight, int iProbeIndex)
{
    // see https://bruop.github.io/ibl/#single_scattering_results at Single Scattering Results
    // Roughness dependent fresnel, from Fdez-Aguera
    float NdotV = clampedDot(n, v);
    vec2 brdfSamplePoint = clamp(vec2(NdotV, roughness), vec2(0.0, 0.0), vec2(1.0, 1.0));
    vec2 f_ab = texture(sampler2D(at2DTextures[nonuniformEXT(tGpuScene.tData.iBrdfLutIndex)], tSamplerLinearClamp), brdfSamplePoint).rg;
    vec3 Fr = max(vec3(1.0 - roughness), F0) - F0;
    vec3 k_S = F0 + Fr * pow(1.0 - NdotV, 5.0);
    vec3 FssEss = specularWeight * (k_S * f_ab.x + f_ab.y);

    // Multiple scattering, from Fdez-Aguera
    float Ems = (1.0 - (f_ab.x + f_ab.y));
    vec3 F_avg = specularWeight * (F0 + (1.0 - F0) / 21.0);
    vec3 FmsEms = Ems * FssEss * F_avg / (1.0 - F_avg * Ems);

    return FssEss + FmsEms;
}

// Multiple-scattering energy compensation for punctual GGX lobes (Kulla-Conty,
// in the form Filament uses). The split-sum LUT gives single-scatter albedo
// E(F0) = F0*A + B, so E(1) = A + B; scaling the lobe by 1 + F0 (1/E(1) - 1)
// restores the energy lost to multiple bounces, matching the IBL compensation.
vec3
pl_specular_energy(vec3 f0, float NdotV, float perceptualRoughness)
{
    vec2 ab = textureLod(sampler2D(at2DTextures[nonuniformEXT(tGpuScene.tData.iBrdfLutIndex)], tSamplerLinearClamp),
        clamp(vec2(NdotV, perceptualRoughness), vec2(0.0), vec2(1.0)), 0.0).rg;
    return vec3(1.0) + f0 * (1.0 / max(ab.x + ab.y, 0.0001) - 1.0);
}

vec3
getIBLRadianceGGX(vec3 n, vec3 v, float roughness, int u_MipCount, vec3 tRelativePos, int iProbeIndex)
{
    float NdotV = clampedDot(n, v);
    float lod = roughness * float(u_MipCount - 1);
    vec3 reflection = normalize(reflect(-v, n));

    plGpuProbe probe = pl_relative_probe(iProbeIndex);
    if(bool(probe.iParallaxCorrection))
    {

        // Find the ray intersection with box plane
        vec3 FirstPlaneIntersect = (probe.tMax.xyz - tRelativePos) / reflection;
        vec3 SecondPlaneIntersect = (probe.tMin.xyz - tRelativePos) / reflection;
        
        // Get the furthest of these intersections along the ray
        // (Ok because x/0 give +inf and -x/0 give –inf )
        vec3 FurthestPlane = max(FirstPlaneIntersect, SecondPlaneIntersect);

        // Find the closest far intersection
        float Distance = min(min(FurthestPlane.x, FurthestPlane.y), FurthestPlane.z);

        // Get the intersection position
        vec3 intersection = tRelativePos + reflection * Distance;
        
        // Get corrected reflection
        reflection = intersection - probe.tPosition;
    }

    vec4 specularSample = getSpecularSample(reflection, lod, iProbeIndex);

    vec3 specularLight = specularSample.rgb;

    return specularLight;
}

vec3
getIBLRadianceAnisotropy(vec3 n, vec3 v, float roughness, float anisotropy, vec3 anisotropyDirection, int u_MipCount, vec3 tRelativePos, int iProbeIndex)
{
    float NdotV = clampedDot(n, v);

    float tangentRoughness = mix(roughness, 1.0, anisotropy * anisotropy);
    vec3  anisotropicTangent  = cross(anisotropyDirection, v);
    vec3  anisotropicNormal   = cross(anisotropicTangent, anisotropyDirection);
    float bendFactor          = 1.0 - anisotropy * (1.0 - roughness);
    float bendFactorPow4      = bendFactor * bendFactor * bendFactor * bendFactor;
    vec3  bentNormal          = normalize(mix(anisotropicNormal, n, bendFactorPow4));

    float lod = roughness * float(u_MipCount - 1);
    vec3 reflection = normalize(reflect(-v, bentNormal));

    plGpuProbe probe = pl_relative_probe(iProbeIndex);
    if(bool(probe.iParallaxCorrection))
    {

        // Find the ray intersection with box plane
        vec3 FirstPlaneIntersect = (probe.tMax.xyz - tRelativePos) / reflection;
        vec3 SecondPlaneIntersect = (probe.tMin.xyz - tRelativePos) / reflection;
        
        // Get the furthest of these intersections along the ray
        // (Ok because x/0 give +inf and -x/0 give –inf )
        vec3 FurthestPlane = max(FirstPlaneIntersect, SecondPlaneIntersect);

        // Find the closest far intersection
        float Distance = min(min(FurthestPlane.x, FurthestPlane.y), FurthestPlane.z);

        // Get the intersection position
        vec3 intersection = tRelativePos + reflection * Distance;
        
        // Get corrected reflection
        reflection = intersection - probe.tPosition;
    }

    vec4 specularSample = getSpecularSample(reflection, lod, iProbeIndex);

    vec3 specularLight = specularSample.rgb;

    return specularLight;
}

// GGX Distribution Anisotropic (Same as Babylon.js)
// https://blog.selfshadow.com/publications/s2012-shading-course/burley/s2012_pbs_disney_brdf_notes_v3.pdf Addenda
float D_GGX_anisotropic(float NdotH, float TdotH, float BdotH, float anisotropy, float at, float ab)
{
    float a2 = at * ab;
    vec3 f = vec3(ab * TdotH, at * BdotH, a2 * NdotH);
    float w2 = a2 / dot(f, f);
    return a2 * w2 * w2 / M_PI;
}

// GGX Mask/Shadowing Anisotropic (Same as Babylon.js - smithVisibility_GGXCorrelated_Anisotropic)
// Heitz http://jcgt.org/published/0003/02/03/paper.pdf
float V_GGX_anisotropic(float NdotL, float NdotV, float BdotV, float TdotV, float TdotL, float BdotL, float at, float ab)
{
    float GGXV = NdotL * length(vec3(at * TdotV, ab * BdotV, NdotV));
    float GGXL = NdotV * length(vec3(at * TdotL, ab * BdotL, NdotL));
    float v = 0.5 / (GGXV + GGXL);
    return clamp(v, 0.0, 1.0);
}

vec3 BRDF_specularGGXAnisotropy(float alphaRoughness, float anisotropy, vec3 n, vec3 v, vec3 l, vec3 h, vec3 t, vec3 b)
{
    // Roughness along the anisotropy bitangent is the material roughness, while the tangent roughness increases with anisotropy.
    float at = mix(alphaRoughness, 1.0, anisotropy * anisotropy);
    float ab = clamp(alphaRoughness, 0.001, 1.0);

    float NdotL = clamp(dot(n, l), 0.0, 1.0);
    float NdotH = clamp(dot(n, h), 0.001, 1.0);
    float NdotV = dot(n, v);

    float V = V_GGX_anisotropic(NdotL, NdotV, dot(b, v), dot(t, v), dot(t, l), dot(b, l), at, ab);
    float D = D_GGX_anisotropic(NdotH, dot(t, h), dot(b, h), anisotropy, at, ab);

    return vec3(V * D);
}

vec3
getIBLRadianceCharlie(vec3 n, vec3 v, float sheenRoughness, vec3 sheenColor, int u_MipCount, int iProbeIndex)
{
    float NdotV = clampedDot(n, v);
    float lod = sheenRoughness * float(u_MipCount - 1);
    vec3 reflection = normalize(reflect(-v, n));

    vec2 brdfSamplePoint = clamp(vec2(NdotV, sheenRoughness), vec2(0.0, 0.0), vec2(1.0, 1.0));
    float brdf = texture(sampler2D(at2DTextures[nonuniformEXT(tGpuScene.tData.iBrdfLutIndex)], tSamplerLinearClamp), brdfSamplePoint).b;
    vec4 sheenSample = getSheenSample(reflection, lod, iProbeIndex);

    vec3 sheenLight = sheenSample.rgb;
    return sheenLight * sheenColor * brdf;
}

float applyIorToRoughness(float roughness, float ior)
{
    // Scale roughness with IOR so that an IOR of 1.0 results in no microfacet refraction and
    // an IOR of 1.5 results in the default amount of microfacet refraction.
    return roughness * clamp(ior * 2.0 - 2.0, 0.0, 1.0);
}

// Compute attenuated light as it travels through a volume.
vec3 applyVolumeAttenuation(vec3 radiance, float transmissionDistance, vec3 attenuationColor, float attenuationDistance)
{
    if (attenuationDistance == 0.0)
    {
        // Attenuation distance is +∞ (which we indicate by zero), i.e. the transmitted color is not attenuated at all.
        return radiance;
    }
    else
    {
        // Compute light attenuation using Beer's law.
        vec3 transmittance = pow(attenuationColor, vec3(transmissionDistance / attenuationDistance));
        return transmittance * radiance;
    }
}

vec3
getVolumeTransmissionRay(vec3 n, vec3 v, float thickness, float ior, mat4 modelMatrix)
{
    // Direction of refracted light.
    vec3 refractionVector = refract(-v, normalize(n), 1.0 / ior);

    // Compute rotation-independent scaling of the model matrix.
    vec3 modelScale;
    modelScale.x = length(vec3(modelMatrix[0].xyz));
    modelScale.y = length(vec3(modelMatrix[1].xyz));
    modelScale.z = length(vec3(modelMatrix[2].xyz));

    // The thickness is specified in local space.
    return normalize(refractionVector) * thickness * modelScale;
}

vec3
getTransmissionSample(vec4 clip, float roughness, float ior)
{
    int index = tViewInfo.tData.iTransmissionFrameBufferIndex;
    ivec2 size = textureSize(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), 0);
    ivec2 viewport = ivec2(tViewInfo.tData.tViewportSize.xy);
    vec2 pixel = clip.w > 0.0 ? (clip.xy / clip.w * 0.5 + 0.5) * vec2(viewport) : gl_FragCoord.xy;

    // Ease refraction toward the screen edge so off-screen rays do not all
    // repeat the last row or column. Full offsets survive with room to spare.
    vec2 offset = pixel - gl_FragCoord.xy;
    vec2 room = mix(gl_FragCoord.xy, vec2(viewport) - gl_FragCoord.xy, greaterThan(offset, vec2(0.0)));
    vec2 weight = min(0.5 * room / max(abs(offset), vec2(0.001)), vec2(1.0));
    pixel = gl_FragCoord.xy + offset * weight * (2.0 - weight);

    // Only the top-left viewport was copied. Clamp at the coarser mip used by
    // trilinear filtering, since the sampler clamps to the whole allocation.
    // An odd-sized linear blit can read through source texel 2*i + 2, so
    // each level retains at least (valid + 1) / 2 - 1 fully copied texels.
    int maxLod = max(findMSB(min(viewport.x, viewport.y) + 1) - 1, 0);
    float lod = min(log2(float(size.x)) * applyIorToRoughness(roughness, ior), float(maxLod));
    int level = int(ceil(lod));
    ivec2 valid = ((viewport + 1) >> level) - 1;
    vec2 uvMax = (vec2(valid) - 0.5) / vec2(size >> level);
    vec2 uv = clamp(pixel / vec2(size), 0.5 / vec2(size), uvMax);
    return textureLod(sampler2D(at2DTextures[nonuniformEXT(index)], tSamplerLinearClamp), uv, lod).rgb;
}

vec3
getIBLVolumeRefraction(bool bDispersion, vec3 n, vec3 v, float perceptualRoughness, vec3 baseColor, vec3 position, mat4 modelMatrix,
    mat4 viewMatrix, mat4 projMatrix, float ior, float thickness, vec3 attenuationColor, float attenuationDistance, float dispersion, vec4 foregroundCloud)
{
    vec3 transmittedLight;
    float transmissionRayLength;
    if(bDispersion)
    {
        // Dispersion will spread out the ior values for each r,g,b channel
        float halfSpread = (ior - 1.0) * 0.025 * dispersion;
        vec3 iors = vec3(ior - halfSpread, ior, ior + halfSpread);


        for (int i = 0; i < 3; i++)
        {
            vec3 transmissionRay = getVolumeTransmissionRay(n, v, thickness, iors[i], modelMatrix);
            // transmissionRay.z *= -1;
            // TODO: taking length of blue ray, ideally we would take the length of the green ray. For now overwriting seems ok
            transmissionRayLength = length(transmissionRay);
            vec3 refractedRayExit = position + transmissionRay;

            vec4 clip = projMatrix * viewMatrix * vec4(refractedRayExit, 1.0);
            transmittedLight[i] = getTransmissionSample(clip, perceptualRoughness, iors[i])[i];
        }
    }
    else
    {
        vec3 transmissionRay = getVolumeTransmissionRay(n, v, thickness, ior, modelMatrix);
        // transmissionRay.z *= -1;
        transmissionRayLength = length(transmissionRay);
        vec3 refractedRayExit = position + transmissionRay;

        vec4 clip = projMatrix * viewMatrix * vec4(refractedRayExit, 1.0);
        transmittedLight = getTransmissionSample(clip, perceptualRoughness, ior);
    }
    // The snapshot already contains camera-side clouds. Recover the light
    // behind them before tinting it; the forward pass applies foreground once.
    // This uses the surface ray for the refracted footprint (screen-space
    // approximation). Bound the inverse when dense clouds hide the background.
    if(foregroundCloud.a < 1.0)
        transmittedLight = max(transmittedLight - foregroundCloud.rgb, vec3(0.0)) / max(foregroundCloud.a, 0.005);
    vec3 attenuatedColor = applyVolumeAttenuation(transmittedLight, transmissionRayLength, attenuationColor, attenuationDistance);

    return attenuatedColor * baseColor;
}

vec3 getPunctualRadianceTransmission(vec3 normal, vec3 view, vec3 pointToLight, float alphaRoughness,
    vec3 baseColor, float ior)
{
    float transmissionRougness = applyIorToRoughness(alphaRoughness, ior);

    vec3 n = normalize(normal);           // Outward direction of surface point
    vec3 v = normalize(view);             // Direction from surface point to view
    vec3 l = normalize(pointToLight);
    vec3 l_mirror = normalize(l + 2.0*n*dot(-l, n));     // Mirror light reflection vector on surface
    vec3 h = normalize(l_mirror + v);            // Halfway vector between transmission light vector and v

    float D = pl_distribution_ggx(clamp(dot(n, h), 0.0, 1.0), transmissionRougness);
    float Vis = pl_masking_shadowing_ggx(clamp(dot(n, l_mirror), 0.0, 1.0), clamp(dot(n, v), 0.0, 1.0), transmissionRougness);

    // Transmission BTDF
    return baseColor * D * Vis;
}

// Derivatives are captured before discard, cascade selection or divergent light loops.
// Projecting them analytically avoids undefined derivatives across cascade/atlas edges.
vec3 plShadowWorldDx;
vec3 plShadowWorldDy;
void pl_shadow_surface(vec3 relativePosition)
{
    plShadowWorldDx = dFdx(relativePosition);
    plShadowWorldDy = dFdy(relativePosition);
}

struct plShadowReceiver
{
    vec2 depthGradient; // depth per atlas UV unit
    float tileScale;
};

plShadowReceiver pl_shadow_receiver(mat4 lightMatrix, vec4 clip, float uvScale, float tileScale)
{
    vec4 dx = lightMatrix * vec4(plShadowWorldDx, 0.0);
    vec4 dy = lightMatrix * vec4(plShadowWorldDy, 0.0);
    // Quotient rule; the common 1/w^2 cancels when solving for dz/duv.
    vec3 a = dx.xyz * clip.w - clip.xyz * dx.w;
    vec3 b = dy.xyz * clip.w - clip.xyz * dy.w;
    a.xy *= uvScale;
    b.xy *= uvScale;
    float det = a.x*b.y - a.y*b.x;
    float area = length(a.xy)*length(b.xy);
    vec2 gradient = vec2(0.0);
    if(area > 1e-20 && abs(det) > area*1e-4)
        gradient = vec2(a.z*b.y - a.y*b.z, a.x*b.z - a.z*b.x) / det;
    if(any(isnan(gradient)) || any(isinf(gradient)))
        gradient = vec2(0.0);

    // A receiver nearly edge-on to the light has an unbounded slope, and derivatives
    // across a silhouette are arbitrary. Extrapolating either by a texel can step past
    // the occluder, so limit the slope to 16 world units of depth per unit across the light.
    // Scales use the same w^2 factor as a and b, so this holds for perspective lights too.
    vec3 rowX = vec3(lightMatrix[0].x, lightMatrix[1].x, lightMatrix[2].x);
    vec3 rowZ = vec3(lightMatrix[0].z, lightMatrix[1].z, lightMatrix[2].z);
    vec3 rowW = vec3(lightMatrix[0].w, lightMatrix[1].w, lightMatrix[2].w);
    float uvPerUnit    = length(rowX * clip.w - clip.x * rowW) * uvScale;
    float depthPerUnit = length(rowZ * clip.w - clip.z * rowW);
    float maxGradient  = 16.0 * depthPerUnit / max(uvPerUnit, 1e-20);
    gradient *= min(1.0, maxGradient / max(length(gradient), 1e-20));
    return plShadowReceiver(gradient, tileScale);
}

float pl_shadow_sample(vec3 proj, float clipW, vec2 tileOffset, int textureIndex,
                       plShadowReceiver receiver, int radius)
{
    if(clipW <= 0.0 || any(isnan(proj)) || any(isinf(proj)) ||
       proj.z < 0.0 || proj.z > 1.0 ||
       any(lessThan(proj.xy, vec2(0.0))) || any(greaterThan(proj.xy, vec2(receiver.tileScale))))
        return 1.0;
    ivec2 size = textureSize(sampler2D(at2DTextures[nonuniformEXT(textureIndex)], tSamplerNearestClamp), 0);
    vec2 uv = proj.xy + tileOffset;
    ivec2 first = ivec2(round(tileOffset * vec2(size)));
    ivec2 last = first + ivec2(round(vec2(receiver.tileScale) * vec2(size))) - 1;
    first = clamp(first, ivec2(0), size-1);
    last = clamp(last, first, size-1);
    ivec2 center = ivec2(floor(uv * vec2(size)));
    float sum = 0.0;
    float weights = 0.0;
    // D16_UNORM atlas: half a storage quantum plus floating-point roundoff.
    // This is independent of surface slope and filter radius.
    const float precisionBias = 0.5 / 65535.0 + 2e-7;
    for(int y=-radius; y<=radius; ++y)
    for(int x=-radius; x<=radius; ++x)
    {
        ivec2 texel = clamp(center + ivec2(x,y), first, last);
        vec2 tapUV = (vec2(texel)+0.5) / vec2(size);
        float receiverDepth = proj.z + dot(receiver.depthGradient, tapUV-uv);
        float storedDepth = texelFetch(sampler2D(at2DTextures[nonuniformEXT(textureIndex)], tSamplerNearestClamp), texel, 0).r;
        // Center the tent on the receiver, not on a shifted/randomized kernel.
        // Zero weight at the support boundary avoids popping as center changes texel.
        vec2 distanceInTexels = abs(vec2(center + ivec2(x,y)) + 0.5 - uv*vec2(size));
        vec2 tent = max(vec2(0.0), vec2(float(radius)+0.5) - distanceInTexels);
        float weight = radius == 0 ? 1.0 : tent.x*tent.y;
        // Reverse Z: closer occluders have larger depth. Cleared texels are lit.
        sum += weight * ((storedDepth == 0.0 || storedDepth <= receiverDepth + precisionBias) ? 1.0 : 0.0);
        weights += weight;
    }
    return sum / weights;
}

// Local light callers have already divided xyz by w; orthographic callers have w=1.
float textureProj(vec4 sc, vec2 offset, int textureIndex, plShadowReceiver receiver)
{
    return pl_shadow_sample(sc.xyz, sc.w, offset, textureIndex, receiver, 0);
}
float textureProj2(vec4 sc, vec2 offset, int textureIndex, plShadowReceiver receiver)
{
    return pl_shadow_sample(sc.xyz / sc.w, sc.w, offset, textureIndex, receiver, 0);
}
float filterPCFSimple(vec4 sc, vec2 offset, int textureIndex, plShadowReceiver receiver)
{
    int radius = bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS) ? 1 : 0;
    return pl_shadow_sample(sc.xyz, sc.w, offset, textureIndex, receiver, radius);
}
float filterPCF(vec4 sc, vec2 offset, int textureIndex, uint cascadeIndex, plShadowReceiver receiver)
{
    // Also honored for the neighboring cascade in the blend region.
    int radius = bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS) ? (cascadeIndex == 0 ? 3 : 1) : 0;
    return pl_shadow_sample(sc.xyz / sc.w, sc.w, offset, textureIndex, receiver, radius);
}





// Smooth 0..1 falloff between inner..outer, 1 inside inner, 0 beyond outer
float smoothFalloff(float d, float inner, float outer)
{
    float t = clamp((d - inner) / max(outer - inner, 1e-4), 0.0, 1.0);
    // smoothstep(0,1,t) but inverted (1 near, 0 far)
    return 1.0 - (t * t * (3.0 - 2.0 * t));
}

// Optional: gentle specular alignment so the "forward" probe wins a bit.
// Set alignPow=0 to disable (or pass 0 from the call site).
float specularAlign(vec3 P, vec3 R, vec3 probeCenter, float alignPow)
{
    if (alignPow <= 0.0) return 1.0;
    vec3 toProbe = normalize(probeCenter - P);
    return pow(max(dot(R, toProbe), 0.0), alignPow); // small power like 2
}

// Compute unnormalized weight for a probe at point P (and reflection R if using alignment)
float probeWeightAt(in plGpuProbe p, vec3 P, vec3 R, float alignPow)
{
    float d   = p.iGridX > 0 ? distance(P, clamp(P, p.tMin.xyz, p.tMax.xyz)) : distance(P, p.tPosition);
    float w   = smoothFalloff(d * d, 0, p.fRangeSqr);
    // float w   = smoothFalloff(d, p.inner, p.outer);
    // w        *= p.intensity * p.occlusion;       // authorable scalars
    // w        *= max(p.priority, 0.0);            // optional bias
    // w        *= specularAlign(P, R, p.tPosition, alignPow); // optional directional bias
    return max(w, 0.0);
}

// Fill 'weights' with normalized contributions. Returns sum before normalization.
float computeProbeWeights(vec3 P, vec3 R, float alignPow, int count, in int aiActiveProbes[3], out float weights[3])
{
    float W = 0.0;
    int K = count;
    for (int i = 0; i < K; ++i)
    {
        weights[i] = probeWeightAt(pl_relative_probe(aiActiveProbes[i]), P, R, alignPow);
        W += weights[i];
    }

    // Overlapping sources are normalized. Below a total of one the weights are kept
    // as-is: callers give the remainder to the sky probe (index 0), so a volume fades
    // out over its range instead of being stretched to full weight.
    if (W > 1.0)
    {
        float invW = 1.0 / W;
        for (int i = 0; i < K; ++i)
        {
            weights[i] *= invW;
        }
    }
    return W;
}

// Blended SH coefficients of the selected diffuse sources at P. The weights always
// sum to one: whatever the selected sources leave is filled by the sky probe.
// Evaluate the result with pl_sh_irradiance (it may be reused for several normals).
void
pl_probe_blended_sh(vec3 P, vec3 n, int K, in int aiActiveProbes[3], out vec3 atSH[9])
{
    for(int i = 0; i < 9; i++)
        atSH[i] = vec3(0.0);
    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_NO_DIFFUSE_PROBES))
        return;
    float weights[3] = float[3](0.0, 0.0, 0.0);
    float W = computeProbeWeights(P, n, 0.0, K, aiActiveProbes, weights);
    for(int i = 0; i < K; i++)
    {
        if(weights[i] > 0.0)
            pl_probe_accumulate_sh(aiActiveProbes[i], P, n, weights[i], atSH);
    }
    float fSky = 1.0 - min(W, 1.0);
    if(fSky > 0.0001)
        pl_probe_accumulate_sh(0, P, n, fSky, atSH);
}

#endif // LIGHTING_GLSL
