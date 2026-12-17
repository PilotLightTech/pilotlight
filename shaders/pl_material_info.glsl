#ifndef MATERIAL_INFO_GLSL
#define MATERIAL_INFO_GLSL

struct MaterialInfo
{
    float ior;
    float perceptualRoughness;
    vec3 f0_dielectric;
    float alphaRoughness;
    vec3 c_diff;
    vec3 f90;
    vec3 f90_dielectric;
    float metallic;
    vec3 baseColor;

    // sheen
    float sheenRoughnessFactor;
    vec3 sheenColorFactor;

    // KHR_materials_specular 
    float specularWeight; // product of specularFactor and specularTexture.a

    // clearcoat
    vec3 clearcoatF0;
    vec3 clearcoatF90;
    float clearcoatFactor;
    vec3 clearcoatNormal;
    float clearcoatRoughness;

    // KHR_materials_iridescence
    float iridescenceFactor;
    float iridescenceIor;
    float iridescenceThickness;

    float diffuseTransmissionFactor;
    vec3 diffuseTransmissionColorFactor;

    // KHR_materials_anisotropy
    vec3 anisotropicT;
    vec3 anisotropicB;
    float anisotropyStrength;

    float transmissionFactor;

    float thickness;
    vec3 attenuationColor;
    float attenuationDistance;

    // KHR_materials_dispersion
    float dispersion;
};

#ifdef PL_INCLUDE_MATERIAL_FUNCTIONS

vec2
pl_get_uv(int iSlot, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    vec2 UV = (mat3(material.atTextureTransforms[iSlot]) * vec3(tShaderIn.tUV[material.aiTextureUVSet[iSlot]], 1.0)).xy;
    return UV;
}

struct NormalInfo {
    vec3 ng;   // Geometry normal
    vec3 t;    // Geometry tangent
    vec3 b;    // Geometry bitangent
    vec3 n;    // Shading normal
    vec3 ntex; // Normal from texture, scaling is accounted for.
};

NormalInfo
pl_get_normal_info(int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    vec2 UV = pl_get_uv(PL_TEXTURE_NORMAL, iMaterialIndex);

    bool bUseFoliageNormals = bool(material.iMaterialFlags & PL_MATERIAL_SHADER_FLAG_FOLIAGE_NORMALS);

    vec2 uv_dx = dFdx(UV);
    vec2 uv_dy = dFdy(UV);

    // if (length(uv_dx) <= 0.0001) {
    //   uv_dx = vec2(1.0, 0.0);
    // }

    // if (length(uv_dy) <= 0.0001) {
    //   uv_dy = vec2(0.0, 1.0);
    // }

    // vec3 t_ = (uv_dy.t * dFdx(tShaderIn.tRelativePosition) - uv_dx.t * dFdy(tShaderIn.tRelativePosition)) / (uv_dx.s * uv_dy.t - uv_dy.s * uv_dx.t);

    // Compute geometrical TBN:
            // Trivial TBN computation, present as vertex attribute.
            // Normalize eigenvectors as matrix is linearly interpolated.
    vec3 t = normalize(tShaderIn.tTBN[0]);
    vec3 b = normalize(tShaderIn.tTBN[1]);
    vec3 ng = normalize(tShaderIn.tTBN[2]);

    vec3 dpdx = dFdx(tShaderIn.tRelativePosition);
    vec3 dpdy = dFdy(tShaderIn.tRelativePosition);

    float det = uv_dx.x * uv_dy.y - uv_dx.y * uv_dy.x;

    if (abs(det) > 1e-10)
    {
        vec3 tangent   = (dpdx * uv_dy.y - dpdy * uv_dx.y) / det;
        vec3 bitangent = (dpdy * uv_dx.x - dpdx * uv_dy.x) / det;

        // Project onto the interpolated normal's tangent plane.
        tangent -= ng * dot(ng, tangent);

        if (dot(tangent, tangent) > 1e-12)
        {
            t = normalize(tangent);

            float handedness = dot(cross(ng, t), bitangent) < 0.0 ? -1.0 : 1.0;
            b = handedness * normalize(cross(ng, t));
        }
    }


    // For a back-facing surface, the tangential basis vectors are negated.
    if (gl_FrontFacing == false && !bUseFoliageNormals)
    {
        t *= -1.0;
        b *= -1.0;
        ng *= -1.0;
    }

    // Compute normals:
    NormalInfo info;
    info.ntex = vec3(0.0, 0.0, 1.0);
    info.ng = ng;
    if(bool(material.iTextureMappingFlags & PL_HAS_NORMAL_MAP) && bool(tGpuScene.tData.iSceneFlags & PL_SCENE_FLAG_USE_NORMAL_MAPS)) 
    {
        info.ntex = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_NORMAL])], tSamplerLinearRepeat), UV).rgb * 2.0 - vec3(1.0);
        info.ntex *= vec3(material.fNormalMapStrength, material.fNormalMapStrength, 1.0);
        info.ntex = normalize(info.ntex);
        info.n = normalize(mat3(t, b, ng) * info.ntex);
    }
    else
    {
        info.n = ng;
    }
    info.t = t;
    info.b = b;
    return info;
}

vec4
getBaseColor(vec4 u_ColorFactor, int iUVSet, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    vec4 baseColor = vec4(1);
    vec2 UV = pl_get_uv(PL_TEXTURE_BASE_COLOR, iMaterialIndex);

    // if(bool(MATERIAL_SPECULARGLOSSINESS))
    // {
    //     baseColor = u_DiffuseFactor;
    // }
    // else if(bool(MATERIAL_METALLICROUGHNESS))
    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS))
    {
        // baseColor = u_BaseColorFactor;
        baseColor = u_ColorFactor;
    }

    // if(bool(MATERIAL_SPECULARGLOSSINESS) && bool(HAS_DIFFUSE_MAP))
    // {
    //     // baseColor *= texture(u_DiffuseSampler, getDiffuseUV());
    //     baseColor *= texture(u_DiffuseSampler, tShaderIn.tUV);
    // }
    // else if(bool(MATERIAL_METALLICROUGHNESS) && bool(HAS_BASE_COLOR_MAP))
    // if(bool(iMaterialFlags & PL_MATERIAL_SHADER_FLAG_METALLIC_ROUGHNESS) && bool(iTextureMappingFlags & PL_HAS_BASE_COLOR_MAP))
    if(bool(material.iTextureMappingFlags & PL_HAS_BASE_COLOR_MAP))
    {
        baseColor *= pl_srgb_to_linear(texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_BASE_COLOR])], tSamplerLinearRepeat), UV));
    }
    return baseColor * tShaderIn.tColor;
}

MaterialInfo
getMetallicRoughnessInfo(MaterialInfo info, float u_MetallicFactor, float u_RoughnessFactor, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    vec2 UV = pl_get_uv(PL_TEXTURE_METAL_ROUGHNESS, iMaterialIndex);

    info.metallic = u_MetallicFactor;
    info.perceptualRoughness = u_RoughnessFactor;

    if(bool(material.iTextureMappingFlags & PL_HAS_METALLIC_ROUGHNESS_MAP))
    {
        // Roughness is stored in the 'g' channel, metallic is stored in the 'b' channel.
        // This layout intentionally reserves the 'r' channel for (optional) occlusion map data
        vec4 mrSample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_METAL_ROUGHNESS])], tSamplerLinearRepeat), UV);
        info.perceptualRoughness *= mrSample.g;
        info.metallic *= mrSample.b;
    }

    // Achromatic f0 based on IOR.
    info.c_diff = mix(info.baseColor.rgb,  vec3(0), info.metallic);
    info.f0_dielectric = mix(info.f0_dielectric, info.baseColor.rgb, info.metallic);
    return info;
}

MaterialInfo
getSheenInfo(MaterialInfo info, vec3 u_SheenColorFactor, float u_SheenRoughnessFactor, int iMaterialIndex)
{

    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];

    info.sheenColorFactor = u_SheenColorFactor;
    info.sheenRoughnessFactor = u_SheenRoughnessFactor;
    

    if(bool(material.iTextureMappingFlags & PL_HAS_SHEEN_COLOR_MAP))
    {
        vec4 sheenColorSample = pl_srgb_to_linear(texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_SHEEN_COLOR])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_SHEEN_COLOR, iMaterialIndex)));
        info.sheenColorFactor *= sheenColorSample.rgb;
    }

    if(bool(material.iTextureMappingFlags & PL_HAS_SHEEN_ROUGHNESS_MAP))
    {
        vec4 sheenRoughnessSample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_SHEEN_ROUGHNESS])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_SHEEN_ROUGHNESS, iMaterialIndex));
        info.sheenRoughnessFactor *= sheenRoughnessSample.a;
    }
    return info;
}

vec3
getClearcoatNormal(NormalInfo normalInfo, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    if(bool(material.iTextureMappingFlags & PL_HAS_CLEARCOAT_NORMAL_MAP))
    {
        vec3 n = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_CLEARCOAT_NORMAL])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_CLEARCOAT_NORMAL, iMaterialIndex)).rgb * 2.0 - vec3(1.0);
        // n *= vec3(u_ClearcoatNormalScale, u_ClearcoatNormalScale, 1.0);
        n = mat3(normalInfo.t, normalInfo.b, normalInfo.ng) * normalize(n);
        return n;
    }
    else
    {
        return normalInfo.ng;
    }
}

MaterialInfo
getClearCoatInfo(MaterialInfo info, NormalInfo tNormalInfo, float u_ClearcoatFactor, float u_ClearcoatRoughnessFactor, int iMaterialIndex)
{
    info.clearcoatFactor = u_ClearcoatFactor;
    info.clearcoatRoughness = u_ClearcoatRoughnessFactor;
    info.clearcoatF0 = vec3(pow((info.ior - 1.0) / (info.ior + 1.0), 2.0));
    info.clearcoatF90 = vec3(1.0);

    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];

    if(bool(material.iTextureMappingFlags & PL_HAS_CLEARCOAT_MAP))
    {
        vec4 clearcoatSample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_CLEARCOAT])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_CLEARCOAT, iMaterialIndex));
        info.clearcoatFactor *= clearcoatSample.r;
    }

    if(bool(material.iTextureMappingFlags & PL_HAS_CLEARCOAT_ROUGHNESS_MAP))
    {
        vec4 clearcoatSampleRoughness = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_CLEARCOAT_ROUGHNESS])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_CLEARCOAT_ROUGHNESS, iMaterialIndex));
        info.clearcoatRoughness *= clearcoatSampleRoughness.g;
    }

    info.clearcoatNormal = getClearcoatNormal(tNormalInfo, iMaterialIndex);
    info.clearcoatRoughness = clamp(info.clearcoatRoughness, 0.0, 1.0);
    return info;
}

MaterialInfo
getIridescenceInfo(MaterialInfo info, float u_IridescenceFactor, float u_IridescenceIor, float u_IridescenceThicknessMaximum, float u_IridescenceThicknessMinimum, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    info.iridescenceFactor = u_IridescenceFactor;
    info.iridescenceIor = u_IridescenceIor;
    info.iridescenceThickness = u_IridescenceThicknessMaximum;

    if(bool(material.iTextureMappingFlags & PL_HAS_CLEARCOAT_ROUGHNESS_MAP))
    {
        info.iridescenceFactor *= texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_IRIDESCENCE])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_IRIDESCENCE, iMaterialIndex)).r;
    }

    if(bool(material.iTextureMappingFlags & PL_HAS_CLEARCOAT_ROUGHNESS_MAP))
    {
        float thicknessSampled = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_IRIDESCENCE_THICKNESS])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_IRIDESCENCE_THICKNESS, iMaterialIndex)).g;
        float thickness = mix(u_IridescenceThicknessMinimum, u_IridescenceThicknessMaximum, thicknessSampled);
        info.iridescenceThickness = thickness;
    }

    return info;
}

MaterialInfo
getAnisotropyInfo(MaterialInfo info, NormalInfo normalInfo, vec3 u_Anisotropy, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    vec2 direction = vec2(1.0, 0.0);
    float strengthFactor = 1.0;
    if(bool(material.iTextureMappingFlags & PL_HAS_ANISOTROPY_MAP))
    {
        vec3 anisotropySample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_ANISOTROPY])], tSamplerLinearRepeat), pl_get_uv(PL_TEXTURE_ANISOTROPY, iMaterialIndex)).xyz;
        direction = anisotropySample.xy * 2.0 - vec2(1.0);
        strengthFactor = anisotropySample.z;
    }
    vec2 directionRotation = u_Anisotropy.xy; // cos(theta), sin(theta)
    mat2 rotationMatrix = mat2(directionRotation.x, directionRotation.y, -directionRotation.y, directionRotation.x);
    direction = rotationMatrix * direction.xy;

    info.anisotropicT = mat3(normalInfo.t, normalInfo.b, normalInfo.n) * normalize(vec3(direction, 0.0));
    info.anisotropicB = cross(normalInfo.ng, info.anisotropicT);
    info.anisotropyStrength = clamp(u_Anisotropy.z * strengthFactor, 0.0, 1.0);
    return info;
}

MaterialInfo
getIorInfo(MaterialInfo info, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    info.f0_dielectric = vec3(pow(( material.fIor - 1.0) /  (material.fIor + 1.0), 2.0));
    info.ior = material.fIor;
    return info;
}

MaterialInfo
getTransmissionInfo(MaterialInfo info, float u_TransmissionFactor, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    info.transmissionFactor = u_TransmissionFactor;

    if(bool(material.iTextureMappingFlags & PL_HAS_TRANSMISSION_MAP))
    {
        vec4 transmissionSample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_TRANSMISSION])], tSamplerLinearClamp), pl_get_uv(PL_TEXTURE_TRANSMISSION, iMaterialIndex));
        info.transmissionFactor *= transmissionSample.r;
    }

    info.dispersion = material.fDispersion;
    return info;
}

MaterialInfo
getVolumeInfo(MaterialInfo info, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    if(bool(material.iTextureMappingFlags & PL_HAS_THICKNESS_MAP))
    {
        vec4 thicknessSample = texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_THICKNESS])], tSamplerLinearClamp), pl_get_uv(PL_TEXTURE_THICKNESS, iMaterialIndex));
        info.thickness *= thicknessSample.g;
    }
    return info;
}

MaterialInfo
getDiffuseTransmissionInfo(MaterialInfo info, int iMaterialIndex)
{
    plGpuMaterial material = tMaterialInfo.atMaterials[iMaterialIndex];
    info.diffuseTransmissionFactor = material.fDiffuseTransmission;
    info.diffuseTransmissionColorFactor = material.tDiffuseTransmissionColor;

    if(bool(material.iTextureMappingFlags & PL_HAS_DIFFUSE_TRANSMISSION_MAP))
    {
        info.diffuseTransmissionFactor *= texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_DIFFUSE_TRANSMISSION])], tSamplerLinearClamp), pl_get_uv(PL_TEXTURE_DIFFUSE_TRANSMISSION, iMaterialIndex)).a;
    }

    if(bool(material.iTextureMappingFlags & PL_HAS_DIFFUSE_TRANSMISSION_COLOR_MAP))
    {
        info.diffuseTransmissionColorFactor *= texture(sampler2D(at2DTextures[nonuniformEXT(material.aiTextureIndices[PL_TEXTURE_DIFFUSE_TRANSMISSION_COLOR])], tSamplerLinearClamp), pl_get_uv(PL_TEXTURE_DIFFUSE_TRANSMISSION_COLOR, iMaterialIndex)).rgb;
    }

    return info;
}

#endif // PL_INCLUDE_MATERIAL_FUNCTIONS

#endif // MATERIAL_INFO_GLSL