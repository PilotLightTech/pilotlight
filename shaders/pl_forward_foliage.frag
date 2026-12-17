#version 450
#extension GL_ARB_separate_shader_objects : enable
#extension GL_EXT_nonuniform_qualifier : enable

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

// Conversion FO/IOR
vec3 IorToFresnel0(vec3 transmittedIor, float incidentIor) {
    return sq((transmittedIor - vec3(incidentIor)) / (transmittedIor + vec3(incidentIor)));
}

// ior is a value between 1.0 and 3.0. 1.0 is air interface
float IorToFresnel0(float transmittedIor, float incidentIor) {
    return sq((transmittedIor - incidentIor) / (transmittedIor + incidentIor));
}

//-----------------------------------------------------------------------------
// [SECTION] entry
//-----------------------------------------------------------------------------

void main() 
{
    pl_shadow_surface(tShaderIn.tRelativePosition);
    int iClusterBase = pl_cluster_base(tShaderIn.tRelativePosition, tObjectInfo.tData.uGlobalIndex);
    int iPointCount = pl_cluster_count(iClusterBase, 0, tObjectInfo.tData.iPointLightCount);
    int iSpotCount = pl_cluster_count(iClusterBase, 1, tObjectInfo.tData.iSpotLightCount);


    plGpuMaterial material = tMaterialInfo.atMaterials[tObjectInfo.tData.iMaterialIndex];
    vec4 tBaseColor = getBaseColor(material.tBaseColorFactor, material.aiTextureUVSet[PL_TEXTURE_BASE_COLOR], tObjectInfo.tData.iMaterialIndex);
    tBaseColor.rgb = pl_apply_decals(tBaseColor.rgb, tShaderIn.tRelativePosition, tShaderIn.tWorldNormal);


    if(tBaseColor.a <  material.fAlphaCutoff)
    {
        discard;
    }
    tBaseColor.a = 1.0;

    vec3 color = vec3(0);

    NormalInfo tNormalInfo = pl_get_normal_info(tObjectInfo.tData.iMaterialIndex);

    vec3 n = tNormalInfo.n;
    vec3 t = tNormalInfo.t;
    // vec3 b = tNormalInfo.b;

    vec3 vraw = -tShaderIn.tRelativePosition.xyz;
    vec3 v = normalize(vraw);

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

    materialInfo = getMetallicRoughnessInfo(materialInfo, material.fMetallicFactor, material.fRoughnessFactor, tObjectInfo.tData.iMaterialIndex);

    materialInfo.perceptualRoughness = clamp(materialInfo.perceptualRoughness, 0.0, 1.0);
    materialInfo.metallic = clamp(materialInfo.metallic, 0.0, 1.0);

    // Roughness is authored as perceptual roughness; as is convention,
    // convert to material roughness by squaring the perceptual roughness.
    materialInfo.alphaRoughness = materialInfo.perceptualRoughness * materialInfo.perceptualRoughness;

    // Anything less than 2% is physically impossible and is instead considered to be shadowing. Compare to "Real-Time-Rendering" 4th editon on page 325.
    materialInfo.f90 = vec3(1.0);
    materialInfo.f90_dielectric = materialInfo.f90;

    // Multiple-scattering energy compensation for punctual lights.
    vec3 tEnergyMetal = pl_specular_energy(tBaseColor.rgb, NdotV, materialInfo.perceptualRoughness);
    vec3 tEnergyDielectric = pl_specular_energy(materialInfo.f0_dielectric * materialInfo.specularWeight, NdotV, materialInfo.perceptualRoughness);

    // LIGHTING
    vec3 f_specular_dielectric = vec3(0.0);
    vec3 f_specular_metal = vec3(0.0);
    vec3 f_diffuse = vec3(0.0);
    vec3 f_dielectric_brdf_ibl = vec3(0.0);
    vec3 f_metal_brdf_ibl = vec3(0.0);

    // Calculate lighting contribution from image based lighting source (IBL)
    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_USE_IBL) && tShaderIn.tSelectedProbes.w > 0u && !bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE))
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

        // Weights sum to one (sky fills the remainder): blend the SH, then shade once.
        vec3 atSH[9];
        pl_probe_blended_sh(tShaderIn.tRelativePosition.xyz, n, K, aiActiveProbes, atSH);
        {
            f_diffuse = pl_sh_irradiance(atSH, n) * tBaseColor.rgb;

            // Calculate fresnel mix for IBL  

            vec3 f_metal_fresnel_ibl = getIBLGGXFresnel(n, v, materialInfo.perceptualRoughness, tBaseColor.rgb, 1.0, 0);
            f_metal_brdf_ibl = f_metal_fresnel_ibl * f_specular_metal;
        
            vec3 f_dielectric_fresnel_ibl = getIBLGGXFresnel(n, v, materialInfo.perceptualRoughness, materialInfo.f0_dielectric, materialInfo.specularWeight, 0);
            f_dielectric_brdf_ibl = mix(f_diffuse, f_specular_dielectric,  f_dielectric_fresnel_ibl);

            vec3 icolor = mix(f_dielectric_brdf_ibl, f_metal_brdf_ibl, materialInfo.metallic);
            color += icolor;
        }
    }

    // Screen AO affects ambient light only, before punctual/emissive contributions.
    if(material.eAlphaMode != PL_SHADER_ALPHA_MODE_BLEND &&
       !bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_TRANSMISSION | PL_MATERIAL_SHADER_FLAG_VOLUME | PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION)) &&
       !bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE))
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
    const bool bShadows = bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_SHADOWS) && bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_SHADOWS);
    // Only surfaces represented in the opaque depth snapshot receive contact shadows.
    const bool bContactShadows = bShadows && tGpuScene.tData.tContactShadow.x > 0.0 &&
        material.eAlphaMode != PL_SHADER_ALPHA_MODE_BLEND &&
        !bool(material.iMaterialFlags & (PL_MATERIAL_SHADER_FLAG_TRANSMISSION | PL_MATERIAL_SHADER_FLAG_VOLUME | PL_MATERIAL_SHADER_FLAG_DIFFUSE_TRANSMISSION)) &&
        !bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE);
    vec3 contactViewPosition = vec3(0.0);
    if(bContactShadows)
    {
        contactViewPosition = (tViewInfo.tData.tCameraView[tObjectInfo.tData.uGlobalIndex] * vec4(tShaderIn.tRelativePosition, 1.0)).xyz;
    }

    const bool bPunctual = bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_PUNCTUAL);
    if(bPunctual)
    {

        // main sun light
        {

            float shadow = 1.0;

            vec3 pointToLight = -tGpuScene.tData.tDirection;

            int iCascadeCount = tGpuScene.tData.iCascadeCount;
            if(bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE))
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
                if(!bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE))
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
                
                    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_PCF_SHADOWS))
                    {
                        shadow = filterPCF(
                            shadowCoord,
                            vec2(tGpuScene.tData.fXOffset, tGpuScene.tData.fYOffset) + vec2(cascadeIndex * tGpuScene.tData.fFactor, 0),
                            tGpuScene.tData.iShadowMapTexIdx, cascadeIndex, shadowReceiver);
                            // cascadeIndex);
                    }
                    else
                    {
                        shadow = textureProj(shadowCoord, vec2(tGpuScene.tData.fXOffset, tGpuScene.tData.fYOffset) + vec2(cascadeIndex * tGpuScene.tData.fFactor, 0), tGpuScene.tData.iShadowMapTexIdx, shadowReceiver);
                    }

                    
                    // if(abs(rawshadowCoord.x - pl_saturate(rawshadowCoord.x)) < 0.00001 && abs(rawshadowCoord.y - pl_saturate(rawshadowCoord.y)) < 0.00001 && abs(rawshadowCoord.z - pl_saturate(rawshadowCoord.z)) < 0.00001)
                    if(!bool(tObjectInfo.tData.iObjectShaderFlags & PL_OBJECT_SHADER_FLAG_PROBE) && cascadeIndex < (iCascadeCount - 1))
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
            if(bContactShadows && bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_SUN_CONTACT_SHADOWS) && tGpuScene.tData.iCastShadow > 0 && shadow > 0.0)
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


            if (NdotL > 0.0)
            {
                
                vec3 intensity = tGpuScene.tData.fIntensity * tGpuScene.tData.tColor;
                if(bShadows && tGpuScene.tData.iCastShadow > 0)
                {
                    intensity *= cloudSunTransmission(tShaderIn.tRelativePosition);
                }


                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);

                if(NdotV > 0.0)
                {
                    l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                    l_specular_dielectric = l_specular_metal;
                }

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                color += l_color;
            }
        }

        // point lights
        for(int i = 0; i < iPointCount; i++)
        {

            plGpuPointLight tLightData = tPointLightInfo.atData[pl_cluster_light(iClusterBase, 0, i)];

            float shadow = 1.0;

            vec3 pointToLight = pl_relative_position(tLightData.tPosition, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz) - tShaderIn.tRelativePosition.xyz;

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
                    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_PCF_SHADOWS))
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
                shadow *= pl_contact_shadow(contactViewPosition, n, pointToLight, length(pointToLight));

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
                vec3 l_sheen = vec3(0.0);


                l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                l_specular_dielectric = l_specular_metal;

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                color += l_color;
            }
        }

        // spot lights
        for(int i = 0; i < iSpotCount; i++)
        {

            plGpuSpotLight tLightData = tSpotLightInfo.atData[pl_cluster_light(iClusterBase, 1, i)];

            float shadow = 1.0;

            vec3 pointToLight = pl_relative_position(tLightData.tPosition, tViewInfo.tData.tOrigin.tHigh.xyz, tViewInfo.tData.tOrigin.tLow.xyz) - tShaderIn.tRelativePosition.xyz;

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

                    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_PCF_SHADOWS))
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
                
                vec3 intensity = getLightIntensity(tLightData, pointToLight);


                vec3 l_diffuse = shadow * intensity * NdotL * pl_brdf_diffuse(tBaseColor.rgb);
                vec3 l_specular_dielectric = vec3(0.0);
                vec3 l_specular_metal = vec3(0.0);
                vec3 l_dielectric_brdf = vec3(0.0);
                vec3 l_metal_brdf = vec3(0.0);
                vec3 l_sheen = vec3(0.0);


                l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                l_specular_dielectric = l_specular_metal;

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                color += l_color;
            }
        }

        // direction lights
        for(int i = 0; i < tObjectInfo.tData.iDirectionLightCount; i++)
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
            
                if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_PCF_SHADOWS))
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
                vec3 l_sheen = vec3(0.0);


                l_specular_metal = shadow * intensity * NdotL * pl_brdf_specular(materialInfo.alphaRoughness, NdotL, NdotV, NdotH);
                l_specular_dielectric = l_specular_metal;

                l_metal_brdf = metal_fresnel * l_specular_metal * tEnergyMetal;
                l_dielectric_brdf = mix(l_diffuse, l_specular_dielectric * tEnergyDielectric, dielectric_fresnel); // Do we need to handle vec3 fresnel here?

                vec3 l_color = mix(l_dielectric_brdf, l_metal_brdf, materialInfo.metallic);
                color += l_color;
            }
        }

    }

    outColor.rgb = color.rgb;
    outColor.a = tBaseColor.a;

    if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_HEIGHT_FOG))
    {
        outColor = fog(outColor, vraw, tViewInfo.tData.tOrigin.tHigh.y);
    }
    else if(bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_LINEAR_FOG))
    {
        outColor = fogLinear(outColor, vraw);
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
}
