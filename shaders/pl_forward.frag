#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

// Shared lighting helpers can use the same scene-feature specialization.
layout(constant_id = 5) const int PL_FORWARD_SCENE_FLAGS = -1;
#define PL_SCENE_SHADER_FLAGS (PL_FORWARD_SCENE_FLAGS < 0 ? tGpuScene.tData.iSceneFlags : PL_FORWARD_SCENE_FLAGS)

#include "pl_bg_scene.inc"
#include "pl_bg_view.inc"
#include "pl_screen_ao.glsl"
#include "pl_cluster_lighting.glsl"
#include "pl_brdf.glsl"
#include "pl_math.glsl"

//-----------------------------------------------------------------------------
// [SECTION] dynamic bind group
//-----------------------------------------------------------------------------

layout(set = 3, binding = 0) uniform PL_DYNAMIC_DATA
{
    plGpuDynForwardData tData;
} tObjectInfo;

//-----------------------------------------------------------------------------
// [SECTION] input & output
//-----------------------------------------------------------------------------


layout(location = 0) out vec4 outColor;

// output
layout(location = 0) in plShaderOut {
    vec3 tRelativePosition;
    vec3 tViewPosition;
    vec2 tUV[2];
    vec4 tColor;
    vec3 tWorldNormal;
    mat3 tTBN;
    mat4 tModel; 
    flat uvec4 tSelectedProbes;
    flat uint uProbeSelection;
    vec2 tWaterPosition; // undisplaced camera-relative XZ for wave normals
} tShaderIn;

#include "pl_math.glsl"
#include "pl_lighting.glsl"
#include "pl_fog.glsl"
#include "pl_cloud_transport.glsl"
#include "pl_contact_shadows.glsl"

#include "pl_decals.glsl"
#define PL_INCLUDE_MATERIAL_FUNCTIONS
#include "pl_material_info.glsl"
#define PL_WATER_FRAGMENT
#include "pl_water.glsl"

vec3
getPunctualRadianceClearCoat(vec3 clearcoatNormal, vec3 v, vec3 l, vec3 h, float VdotH, vec3 f0, vec3 f90, float clearcoatRoughness)
{
    float NdotL = clampedDot(clearcoatNormal, l);
    float NdotV = clampedDot(clearcoatNormal, v);
    float NdotH = clampedDot(clearcoatNormal, h);
    return NdotL * pl_brdf_specular(clearcoatRoughness * clearcoatRoughness, NdotL, NdotV, NdotH);
}

vec3
getPunctualRadianceSheen(vec3 sheenColor, float sheenRoughness, float NdotL, float NdotV, float NdotH)
{
    return NdotL * BRDF_specularSheen(sheenColor, sheenRoughness, NdotL, NdotV, NdotH);
}

float
albedoSheenScalingLUT(float NdotV, float sheenRoughnessFactor)
{
  float c = 1.0 - NdotV;
  float c3 = c * c * c;
  return 0.65584461 * c3 + 1.0 / (4.16526551 + exp(-7.97291361 * sqrt(sheenRoughnessFactor) + 6.33516894));
}

// XYZ to sRGB color space
const mat3 XYZ_TO_REC709 = mat3(
     3.2404542, -0.9692660,  0.0556434,
    -1.5371385,  1.8760108, -0.2040259,
    -0.4985314,  0.0415560,  1.0572252
);

// Assume air interface for top
// Note: We don't handle the case fresnel0 == 1
vec3 Fresnel0ToIor(vec3 fresnel0) {
    vec3 sqrtF0 = sqrt(fresnel0);
    return (vec3(1.0) + sqrtF0) / (vec3(1.0) - sqrtF0);
}

// Conversion FO/IOR
vec3 IorToFresnel0(vec3 transmittedIor, float incidentIor) {
    return sq((transmittedIor - vec3(incidentIor)) / (transmittedIor + vec3(incidentIor)));
}

// ior is a value between 1.0 and 3.0. 1.0 is air interface
float IorToFresnel0(float transmittedIor, float incidentIor) {
    return sq((transmittedIor - incidentIor) / (transmittedIor + incidentIor));
}

// Fresnel equations for dielectric/dielectric interfaces.
// Ref: https://belcour.github.io/blog/research/2017/05/01/brdf-thin-film.html
// Evaluation XYZ sensitivity curves in Fourier space
vec3 evalSensitivity(float OPD, vec3 shift) {
    float phase = 2.0 * M_PI * OPD * 1.0e-9;
    vec3 val = vec3(5.4856e-13, 4.4201e-13, 5.2481e-13);
    vec3 pos = vec3(1.6810e+06, 1.7953e+06, 2.2084e+06);
    vec3 var = vec3(4.3278e+09, 9.3046e+09, 6.6121e+09);

    vec3 xyz = val * sqrt(2.0 * M_PI * var) * cos(pos * phase + shift) * exp(-sq(phase) * var);
    xyz.x += 9.7470e-14 * sqrt(2.0 * M_PI * 4.5282e+09) * cos(2.2399e+06 * phase + shift[0]) * exp(-4.5282e+09 * sq(phase));
    xyz /= 1.0685e-7;

    vec3 srgb = XYZ_TO_REC709 * xyz;
    return srgb;
}

vec3 evalIridescence(float outsideIOR, float eta2, float cosTheta1, float thinFilmThickness, vec3 baseF0) {
    vec3 I;

    // Force iridescenceIor -> outsideIOR when thinFilmThickness -> 0.0
    float iridescenceIor = mix(outsideIOR, eta2, smoothstep(0.0, 0.03, thinFilmThickness));
    // Evaluate the cosTheta on the base layer (Snell law)
    float sinTheta2Sq = sq(outsideIOR / iridescenceIor) * (1.0 - sq(cosTheta1));

    // Handle TIR:
    float cosTheta2Sq = 1.0 - sinTheta2Sq;
    if (cosTheta2Sq < 0.0) {
        return vec3(1.0);
    }

    float cosTheta2 = sqrt(cosTheta2Sq);

    // First interface
    float R0 = IorToFresnel0(iridescenceIor, outsideIOR);
    float R12 = pl_fresnel_schlick(R0, cosTheta1);
    float R21 = R12;
    float T121 = 1.0 - R12;
    float phi12 = 0.0;
    if (iridescenceIor < outsideIOR) phi12 = M_PI;
    float phi21 = M_PI - phi12;

    // Second interface
    vec3 baseIOR = Fresnel0ToIor(clamp(baseF0, 0.0, 0.9999)); // guard against 1.0
    vec3 R1 = IorToFresnel0(baseIOR, iridescenceIor);
    vec3 R23 = pl_fresnel_schlick(R1, cosTheta2);
    vec3 phi23 = vec3(0.0);
    if (baseIOR[0] < iridescenceIor) phi23[0] = M_PI;
    if (baseIOR[1] < iridescenceIor) phi23[1] = M_PI;
    if (baseIOR[2] < iridescenceIor) phi23[2] = M_PI;

    // Phase shift
    float OPD = 2.0 * iridescenceIor * thinFilmThickness * cosTheta2;
    vec3 phi = vec3(phi21) + phi23;

    // Compound terms
    vec3 R123 = clamp(R12 * R23, 1e-5, 0.9999);
    vec3 r123 = sqrt(R123);
    vec3 Rs = sq(T121) * R23 / (vec3(1.0) - R123);

    // Reflectance term for m = 0 (DC term amplitude)
    vec3 C0 = R12 + Rs;
    I = C0;

    // Reflectance term for m > 0 (pairs of diracs)
    vec3 Cm = Rs - T121;
    for (int m = 1; m <= 2; ++m)
    {
        Cm *= r123;
        vec3 Sm = 2.0 * evalSensitivity(float(m) * OPD, float(m) * phi);
        I += Cm * Sm;
    }

    // Since out of gamut colors might be produced, negative color values are clamped to 0.
    return max(I, vec3(0.0));
}

//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

// Negative defaults keep the generic forward path. Water variants specialize
// only discrete features; all continuous material values remain live uniforms.
layout(constant_id = 0) const int PL_FORWARD_MATERIAL_FLAGS = -1;
layout(constant_id = 1) const int PL_FORWARD_WAVE_MODE = -1;
layout(constant_id = 2) const int PL_FORWARD_LIGHT_TYPES = 7;
layout(constant_id = 3) const int PL_FORWARD_CLOUDS = -1;
layout(constant_id = 4) const int PL_FORWARD_ALPHA_MODE = -1;

vec4
pl_forward_fog(vec4 color, vec3 view)
{
    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_HEIGHT_FOG))
        return fog(color, view, tViewInfo.tData.tOrigin.tHigh.y);
    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_LINEAR_FOG))
        return fogLinear(color, view);
    return color;
}

float pl_forward_cloud_sun(vec3 position)
{
    return PL_FORWARD_CLOUDS == 0 ? 1.0 : cloudSunTransmission(position);
}

void main() 
{
    pl_shadow_surface(tShaderIn.tRelativePosition);
    int iClusterBase = pl_cluster_base(tShaderIn.tRelativePosition, tObjectInfo.tData.uGlobalIndex);
    int iPointCount = (PL_FORWARD_LIGHT_TYPES & 1) != 0 ? pl_cluster_count(iClusterBase, 0, tObjectInfo.tData.iPointLightCount) : 0;
    int iSpotCount = (PL_FORWARD_LIGHT_TYPES & 2) != 0 ? pl_cluster_count(iClusterBase, 1, tObjectInfo.tData.iSpotLightCount) : 0;


    plGpuMaterial material = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex];
    if(PL_FORWARD_MATERIAL_FLAGS >= 0)
        material.iMaterialFlags = PL_FORWARD_MATERIAL_FLAGS;
    if(PL_FORWARD_WAVE_MODE >= 0)
        material.tWater.tWaves.x = float(PL_FORWARD_WAVE_MODE);
    if(PL_FORWARD_ALPHA_MODE >= 0)
        material.eAlphaMode = PL_FORWARD_ALPHA_MODE;
    vec4 tBaseColor = getBaseColor(material.tBaseColorFactor, material.aiTextureUVSet[PL_TEXTURE_BASE_COLOR], tObjectInfo.tData.iMaterialIndex);
    tBaseColor.rgb = pl_apply_decals(tBaseColor.rgb, tShaderIn.tRelativePosition, tShaderIn.tWorldNormal);

    if(material.eAlphaMode == PL_SHADER_ALPHA_MODE_OPAQUE)
    {
        tBaseColor.a = 1.0;
    }
    vec3 color = vec3(0);

    bool bWater = bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_WATER);
    bool bProbe = bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE);
    NormalInfo tNormalInfo;
    // Texture modulation cannot make a zero clearcoat factor contribute.
    if(material.fClearcoatFactor == 0.0)
        material.iMaterialFlags &= ~PL_MATERIAL_SHADER_FLAG_CLEARCOAT;

    // Water replaces the base normal analytically. Only optional clearcoat and
    // anisotropy still consume the mesh tangent frame / normal map below.
    if(!bWater || bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_CLEARCOAT | PL_MATERIAL_SHADER_FLAG_ANISOTROPY)))
        tNormalInfo = pl_get_normal_info(tObjectInfo.tData.iMaterialIndex);
    else
        tNormalInfo = NormalInfo(vec3(0,1,0), vec3(1,0,0), vec3(0,0,1), vec3(0,1,0), vec3(0,0,1));

    vec3 n = tNormalInfo.n;
    vec3 t = tNormalInfo.t;
    // vec3 b = tNormalInfo.b;

    vec3 vraw = -tShaderIn.tRelativePosition.xyz;
    vec3 v = normalize(vraw);

    plWaterSurface waterSurface;
    plWaterLight waterLight = plWaterLight(vec3(0.0), vec3(0.0), vec3(0.0), 0.0);
    if(bWater)
    {
        waterSurface = pl_water_surface(material.tWater, material.fNormalMapStrength, v, length(vraw), bProbe);
        n = waterSurface.normal;
        // The shared PBR path shades foam. Coverage is applied at composition.
        tBaseColor.rgb = material.tWater.tFoamColorDebug.rgb;
        if(material.tWater.tFoamColorDebug.w == 1.0)
        {
            outColor = vec4(vec3(waterSurface.foam), 1.0);
            return;
        }
        if(!bProbe && material.tWater.tFoamColorDebug.w == 2.0)
        {
            outColor = vec4(vec3(pl_water_debug_depth(material.tWater.tShore.y)), 1.0);
            return;
        }
    }

    float NdotV = clampedDot(n, v);
    // float TdotV = clampedDot(t, v);
    // float BdotV = clampedDot(b, v);

    MaterialInfo materialInfo;
    materialInfo.baseColor = tBaseColor.rgb;
    materialInfo.thickness = material.fThickness;
    materialInfo.attenuationDistance = material.fAttenuationDistance;
    materialInfo.dispersion = 0.0;
    materialInfo.attenuationColor = material.tAttenuationColor;

    // The default index of refraction of 1.5 yields a dielectric normal incidence reflectance of 0.04.
    materialInfo.ior = 1.5;
    materialInfo.f0_dielectric = vec3(0.04);
    materialInfo.specularWeight = 1.0;

    materialInfo = getIorInfo(materialInfo, tObjectInfo.tData.iMaterialIndex);

    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS))
    {
        materialInfo = getMetallicRoughnessInfo(materialInfo, material.fMetallicFactor, material.fRoughnessFactor, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
    {
        materialInfo = getSheenInfo(materialInfo, material.tSheenColorFactor, material.fSheenRoughnessFactor, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
    {
        materialInfo = getClearCoatInfo(materialInfo, tNormalInfo, material.fClearcoatFactor, material.fClearcoatRoughnessFactor, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
    {
        materialInfo = getTransmissionInfo(materialInfo, material.fTransmissionFactor, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
    {
        materialInfo = getVolumeInfo(materialInfo, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
    {
        materialInfo = getIridescenceInfo(materialInfo, material.fIridescenceFactor, material.fIridescenceIor, material.fIridescenceThicknessMax, material.fIridescenceThicknessMin, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
    {
        materialInfo = getDiffuseTransmissionInfo(materialInfo, tObjectInfo.tData.iMaterialIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
    {
        materialInfo = getAnisotropyInfo(materialInfo, tNormalInfo, material.tAnisotropy, tObjectInfo.tData.iMaterialIndex);
    }

    materialInfo.perceptualRoughness = clamp(materialInfo.perceptualRoughness, 0.0, 1.0);
    float fresnelRoughness = materialInfo.perceptualRoughness;
    if(bWater)
        pl_water_roughness(material.tWater, waterSurface, materialInfo.perceptualRoughness, fresnelRoughness);
    materialInfo.metallic = clamp(materialInfo.metallic, 0.0, 1.0);

    // Roughness is authored as perceptual roughness; as is convention,
    // convert to material roughness by squaring the perceptual roughness.
    materialInfo.alphaRoughness = materialInfo.perceptualRoughness * materialInfo.perceptualRoughness;

    // Anything less than 2% is physically impossible and is instead considered to be shadowing. Compare to "Real-Time-Rendering" 4th editon on page 325.
    materialInfo.f90 = vec3(1.0);
    materialInfo.f90_dielectric = materialInfo.f90;

    if(bWater)
        pl_water_interface(v, NdotV, materialInfo.ior, materialInfo.f0_dielectric.r, waterSurface);

    // Multiple-scattering energy compensation for punctual lights.
    vec3 tEnergyMetal = pl_specular_energy(tBaseColor.rgb, NdotV, materialInfo.perceptualRoughness);
    vec3 tEnergyDielectric = pl_specular_energy(materialInfo.f0_dielectric * materialInfo.specularWeight, NdotV, materialInfo.perceptualRoughness);

    // LIGHTING
    vec3 f_specular_dielectric = vec3(0.0);
    vec3 f_specular_metal = vec3(0.0);
    vec3 f_diffuse = vec3(0.0);
    vec3 f_dielectric_brdf_ibl = vec3(0.0);
    vec3 f_metal_brdf_ibl = vec3(0.0);
    vec3 f_emissive = vec3(0.0);
    vec3 clearcoat_brdf = vec3(0.0);
    vec3 f_sheen = vec3(0.0);
    vec3 f_specular_transmission = vec3(0.0);
    vec3 f_diffuse_transmission = vec3(0.0);

    float clearcoatFactor = 0.0;
    vec3 clearcoatFresnel = vec3(0);

    float albedoSheenScaling = 1.0;
    float diffuseTransmissionThickness = 1.0;

    vec3 iridescenceFresnel_dielectric = vec3(0);
    vec3 iridescenceFresnel_metallic = vec3(0);

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
    {
        iridescenceFresnel_dielectric = evalIridescence(1.0, materialInfo.iridescenceIor, NdotV, materialInfo.iridescenceThickness, materialInfo.f0_dielectric);
        iridescenceFresnel_metallic = evalIridescence(1.0, materialInfo.iridescenceIor, NdotV, materialInfo.iridescenceThickness, tBaseColor.rgb);

        if (materialInfo.iridescenceThickness == 0.0)
        {
            materialInfo.iridescenceFactor = 0.0;
        }
    }

    mat4 u_ViewMatrix = tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex];
    mat4 u_ProjectionMatrix = tViewInfo.tData.tCameraProjection[tObjectInfo.tData.uGlobalIndex];
    mat4 u_ModelMatrix = tShaderIn.tModel;

    // Only passes drawn after the background cloud composite need transport.
    // Probe captures composite clouds after all geometry instead.
    bool bSurfaceClouds = PL_FORWARD_CLOUDS != 0 && !bProbe && (bWater || material.eAlphaMode == PL_SHADER_ALPHA_MODE_BLEND || bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_TRANSMISSION | PL_MATERIAL_SHADER_FLAG_VOLUME | PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION)));
    vec4 surfaceCloud = vec4(0.0, 0.0, 0.0, 1.0);
    if(bSurfaceClouds)
    {
        bool reused = bWater && pl_water_cached_cloud(surfaceCloud);
        if(!reused)
            surfaceCloud = cloudSurfaceTransport(tShaderIn.tRelativePosition, tObjectInfo.tData.uGlobalIndex);
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
    {
        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
        {
            diffuseTransmissionThickness = materialInfo.thickness *
                (length(vec3(u_ModelMatrix[0].xyz)) + length(vec3(u_ModelMatrix[1].xyz)) + length(vec3(u_ModelMatrix[2].xyz))) / 3.0;
        }
    }

    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
    {
        clearcoatFactor = materialInfo.clearcoatFactor;
        clearcoatFresnel = pl_fresnel_schlick(materialInfo.clearcoatF0, materialInfo.clearcoatF90, clampedDot(materialInfo.clearcoatNormal, v));
    }



    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
    {
        bool bDispersion = bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DISPERSION);
        f_specular_transmission = getIBLVolumeRefraction(bDispersion, n, v, materialInfo.perceptualRoughness,
            tBaseColor.rgb, tShaderIn.tRelativePosition, u_ModelMatrix, u_ViewMatrix, u_ProjectionMatrix,
            materialInfo.ior, materialInfo.thickness, materialInfo.attenuationColor, materialInfo.attenuationDistance, materialInfo.dispersion, surfaceCloud);
    }


    bool waterSky = bWater && v.y > 0.0 && tViewInfo.tData.iSkyViewLutIndex >= 0 &&
        !bProbe;

    // Calculate lighting contribution from image based lighting source (IBL)
    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_USE_IBL) && tShaderIn.tSelectedProbes.w > 0u && !bProbe)
    {

        // The CPU supplies up to three diffuse probes and an independent reflection probe.
        int aiActiveProbes[3] = int[3](int(tShaderIn.tSelectedProbes.x), int(tShaderIn.tSelectedProbes.y), int(tShaderIn.tSelectedProbes.z));
        int K = int(tShaderIn.tSelectedProbes.w);
        int iClosestProbeIndex = tProbeSelections.atData[tShaderIn.uProbeSelection & ~PL_PROBE_SELECTION_FALLBACK_FLAG].iReflectionProbe;

        int iMips2 = tProbeData.atData[iClosestProbeIndex].iMips;
        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
        {
            f_specular_metal = getIBLRadianceAnisotropy(n, v, materialInfo.perceptualRoughness, materialInfo.anisotropyStrength, materialInfo.anisotropicB, iMips2, tShaderIn.tRelativePosition.xyz, iClosestProbeIndex);
            f_specular_dielectric = f_specular_metal;
        }
        else
        {
            f_specular_metal = getIBLRadianceGGX(n, v, materialInfo.perceptualRoughness, iMips2, tShaderIn.tRelativePosition.xyz, iClosestProbeIndex);
            f_specular_dielectric = f_specular_metal;
        }

        // Local probes retain nearby scenery. Blend the global capture with
        // the live atmosphere, retaining more prefiltered clouds on rough water.
        if(waterSky && iClosestProbeIndex == 0 && !bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_NO_REFLECTION_PROBES))
        {
            float liveWeight = 0.65 * (1.0 - materialInfo.perceptualRoughness);
            f_specular_dielectric = mix(f_specular_dielectric, pl_water_sky(reflect(-v, n)), liveWeight);
        }

        // The diffuse sources' weights sum to one (the sky fills any remainder) and the
        // shading below is linear in the diffuse terms, so blend the SH coefficients once
        // and evaluate them for every normal needed, then shade a single time.
        vec3 atSH[9];
        pl_probe_blended_sh(tShaderIn.tRelativePosition.xyz, n, K, aiActiveProbes, atSH);
        {
            f_diffuse = pl_sh_irradiance(atSH, n) * tBaseColor.rgb;

            int iMips = tProbeData.atData[iClosestProbeIndex].iMips;


            if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
            {
                vec3 diffuseTransmissionIBL = pl_sh_irradiance(atSH, -n) * materialInfo.diffuseTransmissionColorFactor;
                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                {
                    diffuseTransmissionIBL = applyVolumeAttenuation(diffuseTransmissionIBL, diffuseTransmissionThickness, materialInfo.attenuationColor, materialInfo.attenuationDistance);
                }
                f_diffuse = mix(f_diffuse, diffuseTransmissionIBL, materialInfo.diffuseTransmissionFactor);
            }

            if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
            {
                f_diffuse = mix(f_diffuse, f_specular_transmission, materialInfo.transmissionFactor);
            }



            // Calculate fresnel mix for IBL  

            vec3 f_metal_fresnel_ibl = getIBLGGXFresnel(n, v, materialInfo.perceptualRoughness, tBaseColor.rgb, 1.0, 0);
            f_metal_brdf_ibl = f_metal_fresnel_ibl * f_specular_metal;
        
            vec3 f_dielectric_fresnel_ibl = getIBLGGXFresnel(n, v, fresnelRoughness, materialInfo.f0_dielectric, materialInfo.specularWeight, 0);
            f_dielectric_brdf_ibl = mix(f_diffuse, f_specular_dielectric,  f_dielectric_fresnel_ibl);

            if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
            {
                f_metal_brdf_ibl = mix(f_metal_brdf_ibl, f_specular_metal * iridescenceFresnel_metallic, materialInfo.iridescenceFactor);
                f_dielectric_brdf_ibl = mix(f_dielectric_brdf_ibl, pl_rgb_mix(f_diffuse, f_specular_dielectric, iridescenceFresnel_dielectric), materialInfo.iridescenceFactor);
            }

            if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
            {
                clearcoat_brdf = getIBLRadianceGGX(materialInfo.clearcoatNormal, v, materialInfo.clearcoatRoughness, iMips, tShaderIn.tRelativePosition.xyz, iClosestProbeIndex);
            }

            if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
            {
                f_sheen = getIBLRadianceCharlie(n, v, materialInfo.sheenRoughnessFactor, materialInfo.sheenColorFactor, iMips, iClosestProbeIndex);
                albedoSheenScaling = 1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotV, materialInfo.sheenRoughnessFactor);
            }

            vec3 icolor = mix(f_dielectric_brdf_ibl, f_metal_brdf_ibl, materialInfo.metallic);
            icolor = f_sheen + icolor * albedoSheenScaling;
            icolor = mix(icolor, clearcoat_brdf, clearcoatFactor * clearcoatFresnel);
            color += icolor;
            if(bWater)
            {
                // Match the reflected share to the one removed from transmission.
                // The environment lookup has already accounted for roughness.
                waterLight.reflection += waterSurface.fresnel * f_specular_dielectric;
                // Diffuse convolution represents ambient radiance for a uniform
                // environment. Use an uncolored upper-hemisphere sample.
                waterLight.ambient = pl_sh_irradiance(atSH, vec3(0.0, 1.0, 0.0));
            }
        }
    }
    else if(waterSky && bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_USE_IBL))
    {
        // A scene can have a live sky before its first probe is available.
        if(!bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_NO_REFLECTION_PROBES))
            waterLight.reflection = waterSurface.fresnel * pl_water_sky(reflect(-v, n));
        if(!bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_NO_DIFFUSE_PROBES))
            waterLight.ambient = pl_water_sky(vec3(0.0, 1.0, 0.0));
    }

    // ambient occlusion
    
    float ao = 1.0;
    if(bool(material.iTextureMappingFlags & PL_HAS_OCCLUSION_MAP))
    {
        ao = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_OCCLUSION])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_OCCLUSION, tObjectInfo.tData.iMaterialIndex)).r;
        waterLight.reflection *= (1.0 + material.fOcclusionStrength * (ao - 1.0));
        color = color * (1.0 + material.fOcclusionStrength * (ao - 1.0)); 
    }

    // Screen AO affects ambient light only, before punctual/emissive contributions.
    if(material.eAlphaMode != PL_SHADER_ALPHA_MODE_BLEND &&
        !bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_TRANSMISSION | PL_MATERIAL_SHADER_FLAG_VOLUME | PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION)) &&
        !bProbe)
    {
        color *= pl_screen_ao();
    }

    // punctual stuff
    f_diffuse = vec3(0.0);
    f_specular_dielectric = vec3(0.0);
    f_specular_metal = vec3(0.0);
    vec3 f_dielectric_brdf = vec3(0.0);
    vec3 f_metal_brdf = vec3(0.0);

    uint cascadeIndex = tGpuScene.tData.iCascadeCount - 1;
    const bool bShadows = bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_SHADOWS) && bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_SHADOWS) && !(bWater && material.tWater.tFoamColorDebug.w == 3.0);
    // Only surfaces represented in the opaque depth snapshot receive contact shadows.
    const bool bContactShadows = bShadows && !bWater && tGpuScene.tData.tContactShadow.x > 0.0 &&
        material.eAlphaMode != PL_SHADER_ALPHA_MODE_BLEND &&
        !bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_TRANSMISSION | PL_MATERIAL_SHADER_FLAG_VOLUME | PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION)) &&
        !bProbe;
    vec3 contactViewPosition = vec3(0.0);
    if(bContactShadows)
    {
        contactViewPosition = (tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * vec4(tShaderIn.tRelativePosition, 1.0)).xyz;
    }

    const bool bPunctual = bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PUNCTUAL);

    if(bPunctual)
    {

        // A disabled sun contributes neither surface lighting nor shadows.
        if(tGpuScene.tData.fIntensity != 0.0 && any(notEqual(tGpuScene.tData.tColor, vec3(0.0))))
        {

            float shadow = 1.0;

            vec3 pointToLight = -tGpuScene.tData.tDirection;

            int iCascadeCount = tGpuScene.tData.iCascadeCount;
            if(bProbe)
            {
                iCascadeCount = 1;
            }

            if(bShadows && tGpuScene.tData.iCastShadow > 0)
            {
                // Depth compare for shadowing
                mat4 abiasMat = biasMat;
                abiasMat[0][0] *= tGpuScene.tData.fFactor;
                abiasMat[1][1] *= tGpuScene.tData.fFactor;
                abiasMat[3][0] *= tGpuScene.tData.fFactor;
                abiasMat[3][1] *= tGpuScene.tData.fFactor;
                shadow = 0;

                vec4 inViewPos = tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * vec4(tShaderIn.tRelativePosition.xyz, 1.0);

                // Get cascade index for the current fragment's view position
                float viewDepth = (inViewPos.z - tViewInfo.tData.fCameraNearZ) / tViewInfo.tData.fCameraRange;

                vec4 tShadowPosition = vec4(tShaderIn.tRelativePosition.xyz, 1.0);
                if(!bProbe)
                {
                    for(int j = 0; j < iCascadeCount - 1; j++)
                    {
                        if(viewDepth <= tViewInfo.tData.afCascadeSplits[j])
                        {
                            cascadeIndex = j;
                            break;
                        }
                    }
                }
                else
                {
                    cascadeIndex = 0;
                }

                // if(cascadeIndex < 4)
                {
                    vec4 shadowCoord = (abiasMat * tViewInfo.tData.viewProjMat[cascadeIndex]) * tShadowPosition;
                    plShadowReceiver shadowReceiver = pl_shadow_receiver((abiasMat * tViewInfo.tData.viewProjMat[cascadeIndex]), shadowCoord, 1.0, tGpuScene.tData.fFactor);
                    // cascadeIndex = j;
                
                    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS))
                    {
                        shadow = filterPCF(
                            shadowCoord,
                            vec2(tGpuScene.tData.fXOffset, tGpuScene.tData.fYOffset) + vec2(cascadeIndex * tGpuScene.tData.fFactor, 0),
                            tGpuScene.tData.iShadowMapTexIdx,
                            cascadeIndex, shadowReceiver);
                    }
                    else
                    {
                        shadow = textureProj(shadowCoord, vec2(tGpuScene.tData.fXOffset, tGpuScene.tData.fYOffset) + vec2(cascadeIndex * tGpuScene.tData.fFactor, 0), tGpuScene.tData.iShadowMapTexIdx, shadowReceiver);
                    }

                    
                    // if(abs(rawshadowCoord.x - pl_saturate(rawshadowCoord.x)) < 0.00001 && abs(rawshadowCoord.y - pl_saturate(rawshadowCoord.y)) < 0.00001 && abs(rawshadowCoord.z - pl_saturate(rawshadowCoord.z)) < 0.00001)
                    if(!bProbe && cascadeIndex < (iCascadeCount - 1))
                    {
                        float splitStart = (cascadeIndex == 0) ? 0.0 : tViewInfo.tData.afCascadeSplits[cascadeIndex - 1];
                        float splitEnd   = tViewInfo.tData.afCascadeSplits[cascadeIndex];

                        // width of fade region (10% of cascade)
                        float fadeRange = (splitEnd - splitStart) * 0.1;

                        // distance to end of cascade
                        float distToEnd = splitEnd - viewDepth;

                        // normalize fade
                        float cascade_fade = clamp(1.0 - distToEnd / fadeRange, 0.0, 1.0);

                        if(cascade_fade > 0)
                        {

                            shadowCoord = (abiasMat * tViewInfo.tData.viewProjMat[cascadeIndex + 1]) * tShadowPosition;
                            shadowReceiver = pl_shadow_receiver((abiasMat * tViewInfo.tData.viewProjMat[cascadeIndex + 1]), shadowCoord, 1.0, tGpuScene.tData.fFactor);
                            float shadowfallback = filterPCF(
                                shadowCoord,
                                vec2(tGpuScene.tData.fXOffset, tGpuScene.tData.fYOffset) + vec2((cascadeIndex + 1.0) * tGpuScene.tData.fFactor, 0),
                                tGpuScene.tData.iShadowMapTexIdx, cascadeIndex + 1, shadowReceiver);

                            shadow = mix(shadow, shadowfallback, cascade_fade);
                            // shadow = 100.0;
                        }
                    }
                }
                
            }
            if(bContactShadows && bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_SUN_CONTACT_SHADOWS) && tGpuScene.tData.iCastShadow > 0 && shadow > 0.0)
            {
                shadow *= pl_contact_shadow(contactViewPosition, n, pointToLight, tGpuScene.tData.tContactShadow.x);
            }

            // BSTF
            vec3 l = normalize(pointToLight);   // Direction from surface point to light
            vec3 h = normalize(l + v);          // Direction of the vector between l and v, called halfway vector
            float NdotL = clampedDot(n, l);
            float NdotH = clampedDot(n, h);
            float LdotH = clampedDot(l, h);
            float VdotH = clampedDot(v, h);

            vec3 dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(VdotH));
            vec3 metal_fresnel = pl_fresnel_schlick(tBaseColor.rgb, vec3(1.0), abs(VdotH));

            vec3 intensity = tGpuScene.tData.fIntensity * tGpuScene.tData.tColor;
            float entryCosine = v.y >= 0.0 ? NdotL : clampedDot(-n, l);
            bool lightWater = bWater && l.y > 0.0 && entryCosine > 0.0;
            if((NdotL > 0.0 || lightWater) && bShadows && tGpuScene.tData.iCastShadow > 0)
                intensity *= pl_forward_cloud_sun(tShaderIn.tRelativePosition);

            if(lightWater)
                pl_water_sun(waterSurface, v, l, entryCosine, materialInfo.f0_dielectric.r,
                             material.tWater.tOptics.y, shadow * intensity, waterLight);

            if (NdotL > 0.0)
            {
                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_clearcoat_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);
                float l_albedoSheenScaling = 1.0;

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
                {
                    l_diffuse = l_diffuse * (1.0 - materialInfo.diffuseTransmissionFactor);
                    if (dot(n, l) < 0.0)
                    {
                        float diffuseNdotL = clampedDot(-n, l);
                        vec3 diffuse_btdf = shadow * intensity * diffuseNdotL * pl_brdf_diffuse(materialInfo.diffuseTransmissionColorFactor);

                        vec3 l_mirror = normalize(l + 2.0 * n * dot(-l, n)); // Mirror light reflection vector on surface
                        float diffuseVdotH = clampedDot(v, normalize(l_mirror + v));
                        dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(diffuseVdotH));
                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            diffuse_btdf = applyVolumeAttenuation(diffuse_btdf, diffuseTransmissionThickness, materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse += diffuse_btdf * materialInfo.diffuseTransmissionFactor;
                    }
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
                {
                        // If the light ray travels through the geometry, use the point it exits the geometry again.
                        // That will change the angle to the light source, if the material refracts the light ray.
                        vec3 transmissionRay = getVolumeTransmissionRay(n, v, materialInfo.thickness, materialInfo.ior, u_ModelMatrix);
                        pointToLight -= transmissionRay;
                        l = normalize(pointToLight);

                        vec3 transmittedLight = shadow * intensity * getPunctualRadianceTransmission(n, v, l, materialInfo.alphaRoughness, tBaseColor.rgb, materialInfo.ior);

                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            transmittedLight = applyVolumeAttenuation(transmittedLight, length(transmissionRay), materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse = mix(l_diffuse, transmittedLight, materialInfo.transmissionFactor);
                }

                if(NdotV > 0.0)
                {
                    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
                    {
                        l_specular_metal = shadow * intensity * NdotL * BRDF_specularGGXAnisotropy(materialInfo.alphaRoughness, materialInfo.anisotropyStrength, n, v, l, h, materialInfo.anisotropicT, materialInfo.anisotropicB);
                        l_specular_dielectric = l_specular_metal;
                    }
                    else
                    {
                        l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                        l_specular_dielectric = l_specular_metal;
                    }
                }

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
                {
                    l_metal_brdf = mix(l_metal_brdf, l_specular_metal * iridescenceFresnel_metallic, materialInfo.iridescenceFactor);
                    l_dielectric_brdf = mix(l_dielectric_brdf, pl_rgb_mix(l_diffuse, l_specular_dielectric, iridescenceFresnel_dielectric), materialInfo.iridescenceFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
                {
                    l_clearcoat_brdf = shadow * intensity * getPunctualRadianceClearCoat(materialInfo.clearcoatNormal, v, l, h, VdotH,
                        materialInfo.clearcoatF0, materialInfo.clearcoatF90, materialInfo.clearcoatRoughness);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
                {
                    l_sheen = shadow * intensity * getPunctualRadianceSheen(materialInfo.sheenColorFactor, materialInfo.sheenRoughnessFactor, NdotL, NdotV, NdotH);
                    l_albedoSheenScaling = min(1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotV, materialInfo.sheenRoughnessFactor),
                        1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotL, materialInfo.sheenRoughnessFactor));
                }

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                l_color = l_sheen + l_color * l_albedoSheenScaling;
                l_color = mix(l_color, l_clearcoat_brdf, clearcoatFactor * clearcoatFresnel);
                color += l_color;
                if(bWater)
                    waterLight.reflection += dielectric_fresnel * l_specular_dielectric;
            }
        }

        // point lights
        for(int i = 0; i < iPointCount; i++)
        {

            plGpuPointLight tLightData = tPointLightInfo.atData[pl_cluster_light(iClusterBase, 0, i)];

            float shadow = 1.0;

            vec3 pointToLight = pl_relative_position(tLightData.tPosition, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz) - tShaderIn.tRelativePosition.xyz;
            vec3 intensity = getLightIntensity(tLightData, pointToLight);
            if(all(equal(intensity, vec3(0.0))))
                continue;

            if(bShadows && tLightData.iCastShadow > 0)
            {
                plGpuPointLightShadow tShadowData = tPointShadowData.atData[tLightData.iShadowIndex];

                vec3 result = sampleCube(-normalize(pointToLight));
                vec4 shadowCoord = tShadowData.viewProjMat[int(result.z)] * vec4(-pointToLight, 1.0);
                plShadowReceiver shadowReceiver = pl_shadow_receiver(tShadowData.viewProjMat[int(result.z)], shadowCoord, 0.5 * tShadowData.fFactor, tShadowData.fFactor);
                if(shadowCoord.w > 0.0 && shadowCoord.z >= 0.0 && shadowCoord.z <= shadowCoord.w)
                {
                    shadow = 1.0;
                    const vec2 faceoffsets[6] = {
                        vec2(0, 0),
                        vec2(1, 0),
                        vec2(0, 1),
                        vec2(1, 1),
                        vec2(0, 2),
                        vec2(1, 2),
                    };

                    shadowCoord.xyz /= shadowCoord.w;
                    // Use the same face projection that rasterized the atlas.
                    shadowCoord.xy = (shadowCoord.xy * 0.5 + 0.5) * tShadowData.fFactor;
                    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS))
                    {
                        shadow = filterPCFSimple(shadowCoord, vec2(tShadowData.fXOffset, tShadowData.fYOffset) + faceoffsets[int(result.z)] * tShadowData.fFactor, tShadowData.iShadowMapTexIdx, shadowReceiver);
                    }
                    else
                    {
                        shadow = textureProj(shadowCoord, vec2(tShadowData.fXOffset, tShadowData.fYOffset) + faceoffsets[int(result.z)] * tShadowData.fFactor, tShadowData.iShadowMapTexIdx, shadowReceiver);
                    }
                }
            }

            if(bContactShadows && tLightData.iContactShadow != 0 && tLightData.iCastShadow > 0 && shadow > 0.0)
            {
                shadow *= pl_contact_shadow(contactViewPosition, n, pointToLight, length(pointToLight));
            }

            // BSTF
            vec3 l = normalize(pointToLight);   // Direction from surface point to light
            vec3 h = normalize(l + v);          // Direction of the vector between l and v, called halfway vector
            float NdotL = clampedDot(n, l);
            float NdotH = clampedDot(n, h);
            float LdotH = clampedDot(l, h);
            float VdotH = clampedDot(v, h);

            vec3 dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(VdotH));
            vec3 metal_fresnel = pl_fresnel_schlick(tBaseColor.rgb, vec3(1.0), abs(VdotH));


            if (NdotL > 0.0 && NdotV > 0.0)
            {
                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_clearcoat_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);
                float l_albedoSheenScaling = 1.0;

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
                {
                    l_diffuse = l_diffuse * (1.0 - materialInfo.diffuseTransmissionFactor);
                    if (dot(n, l) < 0.0)
                    {
                        float diffuseNdotL = clampedDot(-n, l);
                        vec3 diffuse_btdf = shadow * intensity * diffuseNdotL * pl_brdf_diffuse(materialInfo.diffuseTransmissionColorFactor);

                        vec3 l_mirror = normalize(l + 2.0 * n * dot(-l, n)); // Mirror light reflection vector on surface
                        float diffuseVdotH = clampedDot(v, normalize(l_mirror + v));
                        dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(diffuseVdotH));
                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            diffuse_btdf = applyVolumeAttenuation(diffuse_btdf, diffuseTransmissionThickness, materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse += diffuse_btdf * materialInfo.diffuseTransmissionFactor;
                    }
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
                {
                        // If the light ray travels through the geometry, use the point it exits the geometry again.
                        // That will change the angle to the light source, if the material refracts the light ray.
                        vec3 transmissionRay = getVolumeTransmissionRay(n, v, materialInfo.thickness, materialInfo.ior, u_ModelMatrix);
                        pointToLight -= transmissionRay;
                        l = normalize(pointToLight);

                        vec3 transmittedLight = shadow * intensity * getPunctualRadianceTransmission(n, v, l, materialInfo.alphaRoughness, tBaseColor.rgb, materialInfo.ior);

                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            transmittedLight = applyVolumeAttenuation(transmittedLight, length(transmissionRay), materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse = mix(l_diffuse, transmittedLight, materialInfo.transmissionFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
                {
                    l_specular_metal = shadow * intensity * NdotL * BRDF_specularGGXAnisotropy(materialInfo.alphaRoughness, materialInfo.anisotropyStrength, n, v, l, h, materialInfo.anisotropicT, materialInfo.anisotropicB);
                    l_specular_dielectric = l_specular_metal;
                }
                else
                {
                    l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                    l_specular_dielectric = l_specular_metal;
                }

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
                {
                    l_metal_brdf = mix(l_metal_brdf, l_specular_metal * iridescenceFresnel_metallic, materialInfo.iridescenceFactor);
                    l_dielectric_brdf = mix(l_dielectric_brdf, pl_rgb_mix(l_diffuse, l_specular_dielectric, iridescenceFresnel_dielectric), materialInfo.iridescenceFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
                {
                    l_clearcoat_brdf = shadow * intensity * getPunctualRadianceClearCoat(materialInfo.clearcoatNormal, v, l, h, VdotH,
                        materialInfo.clearcoatF0, materialInfo.clearcoatF90, materialInfo.clearcoatRoughness);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
                {
                    l_sheen = shadow * intensity * getPunctualRadianceSheen(materialInfo.sheenColorFactor, materialInfo.sheenRoughnessFactor, NdotL, NdotV, NdotH);
                    l_albedoSheenScaling = min(1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotV, materialInfo.sheenRoughnessFactor),
                        1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotL, materialInfo.sheenRoughnessFactor));
                }

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                l_color = l_sheen + l_color * l_albedoSheenScaling;
                l_color = mix(l_color, l_clearcoat_brdf, clearcoatFactor * clearcoatFresnel);
                color += l_color;
                if(bWater)
                    waterLight.reflection += dielectric_fresnel * l_specular_dielectric;
            }
        }

        // spot lights
        for(int i = 0; i < iSpotCount; i++)
        {

            plGpuSpotLight tLightData = tSpotLightInfo.atData[pl_cluster_light(iClusterBase, 1, i)];

            float shadow = 1.0;

            vec3 pointToLight = pl_relative_position(tLightData.tPosition, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz) - tShaderIn.tRelativePosition.xyz;
            vec3 intensity = getLightIntensity(tLightData, pointToLight);
            if(all(equal(intensity, vec3(0.0))))
                continue;

            if(bShadows && tLightData.iCastShadow > 0)
            {
                plGpuSpotLightShadow tShadowData = tSpotShadowData.atData[tLightData.iShadowIndex];

                vec4 shadowCoord = tShadowData.viewProjMat * vec4(-pointToLight, 1.0);
                plShadowReceiver shadowReceiver = pl_shadow_receiver(tShadowData.viewProjMat, shadowCoord, 0.5 * tShadowData.fFactor, tShadowData.fFactor);
                if(shadowCoord.w > 0.0 && shadowCoord.z >= 0.0 && shadowCoord.z <= shadowCoord.w)
                {
                    shadowCoord.xyz /= shadowCoord.w;
                    shadow = 1.0;
                    shadowCoord.x = shadowCoord.x/2 + 0.5;
                    shadowCoord.y = shadowCoord.y/2 + 0.5;
                    shadowCoord.xy *= tShadowData.fFactor;
                    // shadow = (shadowCoord, vec2(tShadowData.fXOffset, tShadowData.fYOffset), tShadowData.iShadowMapTexIdx);

                    if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS))
                    {
                        shadow = filterPCFSimple(shadowCoord, vec2(tShadowData.fXOffset, tShadowData.fYOffset), tShadowData.iShadowMapTexIdx, shadowReceiver);
                    }
                    else
                    {
                        shadow = textureProj(shadowCoord, vec2(tShadowData.fXOffset, tShadowData.fYOffset), tShadowData.iShadowMapTexIdx, shadowReceiver);
                    }
                }
            }
            if(bContactShadows && tLightData.iContactShadow != 0 && tLightData.iCastShadow > 0 && shadow > 0.0)
            {
                shadow *= pl_contact_shadow(contactViewPosition, n, pointToLight, length(pointToLight));
            }

            // BSTF
            vec3 l = normalize(pointToLight);   // Direction from surface point to light
            vec3 h = normalize(l + v);          // Direction of the vector between l and v, called halfway vector
            float NdotL = clampedDot(n, l);
            float NdotH = clampedDot(n, h);
            float LdotH = clampedDot(l, h);
            float VdotH = clampedDot(v, h);

            vec3 dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(VdotH));
            vec3 metal_fresnel = pl_fresnel_schlick(tBaseColor.rgb, vec3(1.0), abs(VdotH));


            if (NdotL > 0.0 && NdotV > 0.0)
            {
                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_clearcoat_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);
                float l_albedoSheenScaling = 1.0;

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
                {
                    l_diffuse = l_diffuse * (1.0 - materialInfo.diffuseTransmissionFactor);
                    if (dot(n, l) < 0.0)
                    {
                        float diffuseNdotL = clampedDot(-n, l);
                        vec3 diffuse_btdf = shadow * intensity * diffuseNdotL * pl_brdf_diffuse(materialInfo.diffuseTransmissionColorFactor);

                        vec3 l_mirror = normalize(l + 2.0 * n * dot(-l, n)); // Mirror light reflection vector on surface
                        float diffuseVdotH = clampedDot(v, normalize(l_mirror + v));
                        dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(diffuseVdotH));
                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            diffuse_btdf = applyVolumeAttenuation(diffuse_btdf, diffuseTransmissionThickness, materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse += diffuse_btdf * materialInfo.diffuseTransmissionFactor;
                    }
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
                {
                        // If the light ray travels through the geometry, use the point it exits the geometry again.
                        // That will change the angle to the light source, if the material refracts the light ray.
                        vec3 transmissionRay = getVolumeTransmissionRay(n, v, materialInfo.thickness, materialInfo.ior, u_ModelMatrix);
                        pointToLight -= transmissionRay;
                        l = normalize(pointToLight);

                        vec3 transmittedLight = shadow * intensity * getPunctualRadianceTransmission(n, v, l, materialInfo.alphaRoughness, tBaseColor.rgb, materialInfo.ior);

                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            transmittedLight = applyVolumeAttenuation(transmittedLight, length(transmissionRay), materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse = mix(l_diffuse, transmittedLight, materialInfo.transmissionFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
                {
                    l_specular_metal = shadow * intensity * NdotL * BRDF_specularGGXAnisotropy(materialInfo.alphaRoughness, materialInfo.anisotropyStrength, n, v, l, h, materialInfo.anisotropicT, materialInfo.anisotropicB);
                    l_specular_dielectric = l_specular_metal;
                }
                else
                {
                    l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                    l_specular_dielectric = l_specular_metal;
                }

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
                {
                    l_metal_brdf = mix(l_metal_brdf, l_specular_metal * iridescenceFresnel_metallic, materialInfo.iridescenceFactor);
                    l_dielectric_brdf = mix(l_dielectric_brdf, pl_rgb_mix(l_diffuse, l_specular_dielectric, iridescenceFresnel_dielectric), materialInfo.iridescenceFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
                {
                    l_clearcoat_brdf = shadow * intensity * getPunctualRadianceClearCoat(materialInfo.clearcoatNormal, v, l, h, VdotH,
                        materialInfo.clearcoatF0, materialInfo.clearcoatF90, materialInfo.clearcoatRoughness);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
                {
                    l_sheen = shadow * intensity * getPunctualRadianceSheen(materialInfo.sheenColorFactor, materialInfo.sheenRoughnessFactor, NdotL, NdotV, NdotH);
                    l_albedoSheenScaling = min(1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotV, materialInfo.sheenRoughnessFactor),
                        1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotL, materialInfo.sheenRoughnessFactor));
                }

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                l_color = l_sheen + l_color * l_albedoSheenScaling;
                l_color = mix(l_color, l_clearcoat_brdf, clearcoatFactor * clearcoatFresnel);
                color += l_color;
                if(bWater)
                    waterLight.reflection += dielectric_fresnel * l_specular_dielectric;
            }
        }

        // direction lights
        for(int i = 0; i < ((PL_FORWARD_LIGHT_TYPES & 4) != 0 ? tObjectInfo.tData.iDirectionLightCount : 0); i++)
        {

            plGpuDirectionLight tLightData = tDirectionLightInfo.atData[i];

            float shadow = 1.0;

            vec3 pointToLight = -tLightData.tDirection;

            if(bShadows && tLightData.iCastShadow > 0)
            {
                int iShadowIndex = tLightData.iShadowIndex;
                plGpuDirectionLightShadow tShadowData = tDirectionShadowData.atData[iShadowIndex];

                // Depth compare for shadowing
                mat4 abiasMat = biasMat;
                abiasMat[0][0] *= tShadowData.fFactor;
                abiasMat[1][1] *= tShadowData.fFactor;
                abiasMat[3][0] *= tShadowData.fFactor;
                abiasMat[3][1] *= tShadowData.fFactor;
                shadow = 0;

                vec4 inViewPos = tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * vec4(tShaderIn.tRelativePosition.xyz, 1.0);

                // Get cascade index for the current fragment's view position
                float viewDepth = (inViewPos.z - tViewInfo.tData.fCameraNearZ) / tViewInfo.tData.fCameraRange;

                vec4 tShadowPosition = vec4(tShaderIn.tRelativePosition.xyz, 1.0);

                vec4 shadowCoord = (abiasMat * tDirectionShadowData.atData[iShadowIndex].viewProjMat) * tShadowPosition;
                plShadowReceiver shadowReceiver = pl_shadow_receiver((abiasMat * tDirectionShadowData.atData[iShadowIndex].viewProjMat), shadowCoord, 1.0, tDirectionShadowData.atData[iShadowIndex].fFactor);
            
                if(bool(PL_SCENE_SHADER_FLAGS & PL_SCENE_FLAG_PCF_SHADOWS))
                {
                    // Single orthographic tile (w = 1): use the 3x3 kernel of the other
                    // single-tile lights, not the sun's cascade-dependent radius.
                    shadow = filterPCFSimple(
                        shadowCoord,
                        vec2(tDirectionShadowData.atData[iShadowIndex].fXOffset, tDirectionShadowData.atData[iShadowIndex].fYOffset),
                        tDirectionShadowData.atData[iShadowIndex].iShadowMapTexIdx,
                        shadowReceiver);
                }
                else
                {
                    shadow = textureProj(shadowCoord, vec2(tDirectionShadowData.atData[iShadowIndex].fXOffset, tDirectionShadowData.atData[iShadowIndex].fYOffset), tDirectionShadowData.atData[iShadowIndex].iShadowMapTexIdx, shadowReceiver);
                }   
            }
            if(bContactShadows && tLightData.iContactShadow != 0 && tLightData.iCastShadow > 0 && shadow > 0.0)
            {
                shadow *= pl_contact_shadow(contactViewPosition, n, pointToLight, tGpuScene.tData.tContactShadow.x);
            }

            // BSTF
            vec3 l = normalize(pointToLight);   // Direction from surface point to light
            vec3 h = normalize(l + v);          // Direction of the vector between l and v, called halfway vector
            float NdotL = clampedDot(n, l);
            float NdotH = clampedDot(n, h);
            float LdotH = clampedDot(l, h);
            float VdotH = clampedDot(v, h);

            vec3 dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(VdotH));
            vec3 metal_fresnel = pl_fresnel_schlick(tBaseColor.rgb, vec3(1.0), abs(VdotH));


            if (NdotL > 0.0 && NdotV > 0.0)
            {
                
                vec3 intensity = getLightIntensity(tLightData, pointToLight);


                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_clearcoat_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);
                float l_albedoSheenScaling = 1.0;

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION))
                {
                    l_diffuse = l_diffuse * (1.0 - materialInfo.diffuseTransmissionFactor);
                    if (dot(n, l) < 0.0)
                    {
                        float diffuseNdotL = clampedDot(-n, l);
                        vec3 diffuse_btdf = shadow * intensity * diffuseNdotL * pl_brdf_diffuse(materialInfo.diffuseTransmissionColorFactor);

                        vec3 l_mirror = normalize(l + 2.0 * n * dot(-l, n)); // Mirror light reflection vector on surface
                        float diffuseVdotH = clampedDot(v, normalize(l_mirror + v));
                        dielectric_fresnel = pl_fresnel_schlick(materialInfo.f0_dielectric * materialInfo.specularWeight, materialInfo.f90_dielectric, abs(diffuseVdotH));
                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            diffuse_btdf = applyVolumeAttenuation(diffuse_btdf, diffuseTransmissionThickness, materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse += diffuse_btdf * materialInfo.diffuseTransmissionFactor;
                    }
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_TRANSMISSION))
                {
                        // If the light ray travels through the geometry, use the point it exits the geometry again.
                        // That will change the angle to the light source, if the material refracts the light ray.
                        vec3 transmissionRay = getVolumeTransmissionRay(n, v, materialInfo.thickness, materialInfo.ior, u_ModelMatrix);
                        pointToLight -= transmissionRay;
                        l = normalize(pointToLight);

                        vec3 transmittedLight = shadow * intensity * getPunctualRadianceTransmission(n, v, l, materialInfo.alphaRoughness, tBaseColor.rgb, materialInfo.ior);

                        if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_VOLUME))
                        {
                            transmittedLight = applyVolumeAttenuation(transmittedLight, length(transmissionRay), materialInfo.attenuationColor, materialInfo.attenuationDistance);
                        }
                        l_diffuse = mix(l_diffuse, transmittedLight, materialInfo.transmissionFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_ANISOTROPY))
                {
                    l_specular_metal = shadow * intensity * NdotL * BRDF_specularGGXAnisotropy(materialInfo.alphaRoughness, materialInfo.anisotropyStrength, n, v, l, h, materialInfo.anisotropicT, materialInfo.anisotropicB);
                    l_specular_dielectric = l_specular_metal;
                }
                else
                {
                    l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                    l_specular_dielectric = l_specular_metal;
                }

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_IRIDESCENCE))
                {
                    l_metal_brdf = mix(l_metal_brdf, l_specular_metal * iridescenceFresnel_metallic, materialInfo.iridescenceFactor);
                    l_dielectric_brdf = mix(l_dielectric_brdf, pl_rgb_mix(l_diffuse, l_specular_dielectric, iridescenceFresnel_dielectric), materialInfo.iridescenceFactor);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_CLEARCOAT))
                {
                    l_clearcoat_brdf = shadow * intensity * getPunctualRadianceClearCoat(materialInfo.clearcoatNormal, v, l, h, VdotH,
                        materialInfo.clearcoatF0, materialInfo.clearcoatF90, materialInfo.clearcoatRoughness);
                }

                if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_SHEEN))
                {
                    l_sheen = shadow * intensity * getPunctualRadianceSheen(materialInfo.sheenColorFactor, materialInfo.sheenRoughnessFactor, NdotL, NdotV, NdotH);
                    l_albedoSheenScaling = min(1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotV, materialInfo.sheenRoughnessFactor),
                        1.0 - pl_max3(materialInfo.sheenColorFactor) * albedoSheenScalingLUT(NdotL, materialInfo.sheenRoughnessFactor));
                }

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                l_color = l_sheen + l_color * l_albedoSheenScaling;
                l_color = mix(l_color, l_clearcoat_brdf, clearcoatFactor * clearcoatFresnel);
                color += l_color;
                if(bWater)
                    waterLight.reflection += dielectric_fresnel * l_specular_dielectric;
            }
        }

    }

    // emissive
    if(bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_EMISSIVE))
    {
        f_emissive = material.tEmissiveFactor * material.fEmissiveStrength;
        if(bool(material.iTextureMappingFlags & PL_HAS_EMISSIVE_MAP))
        {
            f_emissive *= pl_srgb_to_linear(texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_EMISSIVE])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_EMISSIVE, tObjectInfo.tData.iMaterialIndex))).rgb;
        }
    }

    if(material.eAlphaMode == PL_SHADER_ALPHA_MODE_MASK)
    {
        if(tBaseColor.a <  material.fAlphaCutoff)
        {
            discard;
        }
        tBaseColor.a = 1.0;
    }

    color = f_emissive * (1.0 - clearcoatFactor * clearcoatFresnel) + color;
    if(bWater && bProbe)
        color = pl_water_probe_color(material.tWater, waterSurface, waterLight, color);

    outColor = pl_forward_fog(vec4(color, bWater ? 1.0 : tBaseColor.a), vraw);

    if(bWater && !bProbe)
    {
        // Recover the fog contribution and transmission from black and white
        // so the background snapshot receives fog only once.
        vec3 fogScatter = pl_forward_fog(vec4(0.0, 0.0, 0.0, 1.0), vraw).rgb;
        vec3 fogTransmission = pl_forward_fog(vec4(1.0), vraw).rgb - fogScatter;
        bool debugView;
        outColor = pl_water_resolve(material.tWater, waterSurface, waterLight, v, length(vraw),
                                    outColor.rgb, surfaceCloud, fogScatter, fogTransmission, debugView);
        if(debugView)
            return;
    }

    if(tGpuScene.tData.bCascadeDebug == 1)
    {
        switch(cascadeIndex) {
            case 0 : 
                outColor.rgb *= vec3(1.0f, 0.25f, 0.25f);
                break;
            case 1 : 
                outColor.rgb *= vec3(0.25f, 1.0f, 0.25f);
                break;
            case 2 : 
                outColor.rgb *= vec3(0.25f, 0.25f, 1.0f);
                break;
            case 3 : 
                outColor.rgb *= vec3(1.0f, 1.0f, 0.25f);
                break;
        }
    }

    // Keep alpha unchanged: blending over the cloudy background gives
    // L + T * (alpha * surface + (1 - alpha) * backgroundBehindSurface).
    if(bSurfaceClouds)
        outColor.rgb = surfaceCloud.rgb + surfaceCloud.a * outColor.rgb;
}
