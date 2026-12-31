#ifndef HYBRID_MATERIAL_GLSL
#define HYBRID_MATERIAL_GLSL

// Shared descriptor-free material decoding, emission encoding, and tangent-space normal perturbation for
// Radiante Hybrid (chunks, entities, held items, and future transparent / RenderLab passes).

#include "util/labpbr.glsl"
#include "world/hybrid/common/hybrid_lighting.glsl"

// Surface classification bits matching util/vertex.glsl and gpu::Vertex::*.
const uint HYBRID_SURF_USE_COLOR = 1u << 0u;
const uint HYBRID_SURF_USE_TEXTURE = 1u << 1u;
const uint HYBRID_SURF_USE_OVERLAY = 1u << 2u;
const uint HYBRID_SURF_USE_GLINT = 1u << 3u;
const uint HYBRID_SURF_USE_NORM = 1u << 4u;
const uint HYBRID_SURF_USE_LIGHT = 1u << 5u;
const uint HYBRID_SURF_FROST = 1u << 6u;
const uint HYBRID_SURF_ALPHA_SHIFT = 8u;
const uint HYBRID_SURF_EMISSION_OVERRIDE = 1u << 16u;
const uint HYBRID_SURF_WATER = 1u << 17u;
const uint HYBRID_SURF_HELD = 1u << 19u;
const uint HYBRID_SURF_GLASS = 1u << 20u;
const uint HYBRID_SURF_PLANT = 1u << 21u;
const uint HYBRID_SURF_BLEND = 1u << 25u;
const uint HYBRID_SURF_UNLIT = 1u << 26u;
const uint HYBRID_SURF_THIN = 1u << 27u;
const uint HYBRID_SURF_LAVA = 1u << 28u;
const uint HYBRID_SURF_LEAVES = 1u << 30u;
const uint HYBRID_SURF_GLOW_LIGHT = 1u << 31u;

// Bit layout of Hybrid G-buffer materialId (R32_UINT):
//   bits  0..15 : material class id (0=sky, 1=solid, 2=foliage/cutout, 3=water, 4=glass/ice, 5=emissive)
//   bit      16 : dynamic motion present in dynamicMotion attachment
//   bit      17 : first-person hand / held item (depth partitioned in [0.5, 1.0])
//   bits 18..25 : 8-bit perceptual metallic [0..255]
//   bits 26..31 : 6-bit Minecraft skyLight [0..63] (0 = sealed cave/darkroom, 63 = open sky)
const uint HYBRID_MAT_FLAG_DYNAMIC_MOTION = 1u << 16u;
const uint HYBRID_MAT_FLAG_HAND = 1u << 17u;
const uint HYBRID_MAT_METALLIC_SHIFT = 18u;
const uint HYBRID_MAT_SKYLIGHT_SHIFT = 26u;

// Vertex glow sentinels matching upstream radiante-pt/common/block_light_data.glsl.
const float HYBRID_OWN_COLOURS_MARK = -500.0;
const float HYBRID_MODEL_GLOW_MARK = -99.5;
const float HYBRID_ANIMATED_SENTINEL_MAX = 1e-4;

// Nether reduces displayed emissive intensity to avoid blowing out lava-heavy caverns.
const float HYBRID_NETHER_GLOW_SCALE = 0.5;

// Non-linear sqrt encoding gives ~4x precision for low-intensity emissives in RGBA8_UNORM while preserving [0..16].
float hybridEncodeEmission(float emission) {
    float norm = clamp(max(emission, 0.0) / HYBRID_MAX_ENCODED_EMISSION, 0.0, 1.0);
    return sqrt(norm);
}

float hybridDecodeEmission(float encoded) {
    float e = clamp(encoded, 0.0, 1.0);
    return e * e * HYBRID_MAX_ENCODED_EMISSION;
}

uint hybridPackMaterialWord(uint matId, float metallic, float skyLight, uint extraFlags) {
    uint mByte = uint(clamp(round(clamp(metallic, 0.0, 1.0) * 255.0), 0.0, 255.0));
    uint sBits = uint(clamp(round(clamp(skyLight, 0.0, 1.0) * 63.0), 0.0, 63.0));
    return (max(matId, 1u) & 0xFFFFu) | extraFlags | (mByte << HYBRID_MAT_METALLIC_SHIFT) |
           (sBits << HYBRID_MAT_SKYLIGHT_SHIFT);
}

uint hybridPackMaterialWord(uint matId, float metallic, uint extraFlags) {
    return hybridPackMaterialWord(matId, metallic, 1.0, extraFlags);
}

float hybridUnpackMetallic(uint matWord) {
    return float((matWord >> HYBRID_MAT_METALLIC_SHIFT) & 0xFFu) / 255.0;
}

// Filter incident lighting on diffuse surfaces. A small neutral pedestal bounds amplification
// in dark channels with dielectric highlights. Leave metallic radiance in its original units.
vec3 hybridLocalModulation(vec3 albedo, float metallic) {
    return mix(albedo + vec3(0.01), vec3(1.0), metallic);
}

float hybridUnpackSkyLight(uint matWord) {
    return float((matWord >> HYBRID_MAT_SKYLIGHT_SHIFT) & 0x3Fu) / 63.0;
}

// Decodes Minecraft vertex skyLight [0..1] from PackedMaterialVertex.light (sky channel is 0..240 in high 16 bits).
float hybridDecodeVertexSkyLight(uint packedLight, uint packedData) {
    if ((packedData & HYBRID_SURF_USE_LIGHT) == 0u) {
        return 1.0;
    }
    bool overridden = (packedData & HYBRID_SURF_EMISSION_OVERRIDE) != 0u;
    uint skyRaw = overridden ? ((packedLight >> 16u) & 255u) : (packedLight >> 16u);
    return clamp(float(skyRaw) / 240.0, 0.0, 1.0);
}

// Shared per-texel linear RGB transmittance for stained/tinted/frosted glass (used by both forward glass pass
// and RT sun shadows). Preserves border/streak alpha texture variation and gives white/gray glass realistic
// frosted attenuation so white/gray stained glass is visible and casts soft shadows instead of vanishing.
vec3 hybridStainedGlassTransmittance(vec3 srgbRgb, float alpha) {
    if (alpha < 0.05) {
        return vec3(1.0);
    }
    vec3 clamped = clamp(srgbRgb, vec3(0.0), vec3(1.0));
    float maxC = max(clamped.r, max(clamped.g, clamped.b));
    float minC = min(clamped.r, min(clamped.g, clamped.b));
    float sat = (maxC > 1e-3) ? ((maxC - minC) / maxC) : 0.0;

    // Hue-preserving filter for colored glass (matches labpbr.glsl glassTint).
    vec3 hueTint = clamp(glassTint(clamped, alpha), vec3(0.0), vec3(1.0));
    // Convert sRGB tint to linear light using fast exact curve (avoids requiring color_space.glsl include order).
    vec3 linHue = mix(pow((hueTint + 0.055) / 1.055, vec3(2.4)), hueTint / 12.92,
                      lessThanEqual(hueTint, vec3(0.04045)));

    // Preserve border & diagonal glint texture detail (vanilla stained glass body ~0.38, glint ~0.55, border ~0.71).
    float borderMask = smoothstep(0.42, 0.72, alpha);
    float borderAtten = mix(1.0, 0.48, borderMask);

    // Achromatic / low-saturation glass (white, light gray, gray, black) scatters & absorbs light instead of
    // passing 100% through like clear glass; darker gray absorbs more than white.
    float neutralWeight = 1.0 - smoothstep(0.12, 0.40, sat);
    float whiteTrans = 1.0 - clamp(alpha * 0.95, 0.0, 0.65);
    float darkTrans = clamp(0.14 + maxC * 0.48, 0.14, 0.62);
    float neutralTrans = mix(whiteTrans, darkTrans, smoothstep(0.15, 0.75, 1.0 - maxC));
    float achromaticScale = mix(1.0, neutralTrans, neutralWeight);

    return clamp(linHue * borderAtten * achromaticScale, vec3(0.02), vec3(1.0));
}

// Decodes per-vertex albedoEmission while filtering upstream sentinels (animatedTexture, modelGlow, ownColours).
float hybridDecodeVertexEmission(float rawAlbedoEmission, uint packedData) {
    if ((packedData & HYBRID_SURF_UNLIT) != 0u) {
        return 0.0;
    }
    // ALPHA_MODE_GLASS_FROST (12u) repurposes albedoEmission to store frost growth rank, not glow.
    uint alphaMode = (packedData >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;
    if (alphaMode == 12u) {
        return 0.0;
    }
    if (isnan(rawAlbedoEmission) || isinf(rawAlbedoEmission)) {
        return 0.0;
    }
    if (rawAlbedoEmission < HYBRID_OWN_COLOURS_MARK) {
        return 1.0;
    }
    if (rawAlbedoEmission < HYBRID_MODEL_GLOW_MARK) {
        float level = clamp(-100.0 - rawAlbedoEmission, 0.0, 1.0);
        return level * 1.5;
    }
    if (rawAlbedoEmission < 0.0) {
        return clamp(-rawAlbedoEmission, 0.0, HYBRID_MAX_ENCODED_EMISSION);
    }
    if (rawAlbedoEmission < HYBRID_ANIMATED_SENTINEL_MAX) {
        // Values in (0, 1e-4) mark animated non-emissive sprites in upstream PBRVertexWriter.
        return 0.0;
    }
    return clamp(rawAlbedoEmission, 0.0, HYBRID_MAX_ENCODED_EMISSION);
}

// Returns true when a LabPBR specular texel or Bedrock raw MER texel carries per-texel emission.
bool hybridTexelIsEmissive(bool hasSpecularTex, vec4 texSpecular, bool hasRawMerTex, vec4 texRawMer) {
    if (hasRawMerTex && texRawMer.a > (0.5 / 255.0) && texRawMer.g > (0.5 / 255.0)) {
        return true;
    }
    if (hasSpecularTex) {
        int emByte = int(round(texSpecular.a * 255.0));
        if (emByte > 0 && emByte < 255) {
            return true;
        }
    }
    return false;
}

// Perturbs baseNormal using pre-evaluated screen-space derivatives (caller evaluates dFdx/dFdy in uniform flow).
vec3 hybridPerturbNormal(vec3 baseNormal,
                         vec3 viewDir,
                         vec3 dp1,
                         vec3 dp2,
                         vec2 duv1,
                         vec2 duv2,
                         vec3 matNormalTS) {
    if (any(isnan(matNormalTS)) || any(isinf(matNormalTS))) {
        return baseNormal;
    }
    if (abs(matNormalTS.x) < 1e-3 && abs(matNormalTS.y) < 1e-3) {
        return baseNormal;
    }

    vec3 dp2perp = cross(dp2, baseNormal);
    vec3 dp1perp = cross(baseNormal, dp1);
    vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    float invMax = max(dot(T, T), dot(B, B));
    if (invMax <= 1e-12) {
        return baseNormal;
    }
    // Keep T (+u) and B (+v) orientation-invariant across Y-flipped (HybridModule) and standard Vulkan (RenderLab).
    float handed = (dot(cross(dp1, dp2), baseNormal) < 0.0) ? -1.0 : 1.0;
    float scale = inversesqrt(invMax) * handed;
    T *= scale;
    B *= scale;

    // LabPBR 1.3 normal maps use OpenGL +Y up (-v in texture space), matching upstream applyNormalMapToBasis.
    vec3 nTS = vec3(matNormalTS.x, -matNormalTS.y, max(matNormalTS.z, 0.01));
    vec3 perturbed = T * nTS.x + B * nTS.y + baseNormal * nTS.z;
    float len = length(perturbed);
    if (len <= 1e-6) {
        return baseNormal;
    }
    perturbed /= len;

    // Keep grazing normal maps from flipping below the geometric horizon relative to viewDir.
    float ndotv = dot(perturbed, viewDir);
    if (ndotv < 0.05) {
        float geoNdotV = max(dot(baseNormal, viewDir), 0.05);
        float blend = clamp((0.05 - ndotv) / max(geoNdotV - ndotv, 1e-4), 0.0, 1.0);
        perturbed = normalize(mix(perturbed, baseNormal, blend));
    }
    return perturbed;
}

struct HybridDecodedMaterial {
    vec3 albedo;
    vec3 normal;
    float roughness;
    float metallic;
    float emission;
    uint materialId;
};

// Decodes LabPBR 1.3, Bedrock raw MER, and vanilla EmissionTiles-derived per-texel emission with a conservative
// fallback so vanilla blocks without authored PBR maps keep class-based roughness instead of forcing 1.0.
HybridDecodedMaterial hybridDecodeMaterial(vec3 linearAlbedo,
                                           float alpha,
                                           vec4 texSpecular,
                                           vec4 texNormal,
                                           vec4 texRawMer,
                                           bool hasSpecularTex,
                                           bool hasNormalTex,
                                           bool hasRawMerTex,
                                           float vertexEmission,
                                           uint packedData,
                                           uint defaultMatId,
                                           float defaultRoughness,
                                           uint skyType,
                                           vec3 baseNormal,
                                           vec3 viewDir,
                                           vec3 dp1,
                                           vec3 dp2,
                                           vec2 duv1,
                                           vec2 duv2) {
    HybridDecodedMaterial outMat;
    outMat.albedo = clamp(linearAlbedo, vec3(0.0), vec3(1.0));
    outMat.normal = baseNormal;
    outMat.roughness = clamp(defaultRoughness, 0.02, 1.0);
    outMat.metallic = 0.0;
    outMat.emission = 0.0;
    outMat.materialId = max(defaultMatId, 1u);

    bool isUnlit = (packedData & HYBRID_SURF_UNLIT) != 0u;
    bool isLava = (packedData & HYBRID_SURF_LAVA) != 0u;
    bool isGlass = (packedData & HYBRID_SURF_GLASS) != 0u;
    bool isWater = (packedData & HYBRID_SURF_WATER) != 0u;

    bool authoredMer = hasRawMerTex && (texRawMer.a > (0.5 / 255.0));
    bool hasSpecularPbr =
        hasSpecularTex && (texSpecular.r > 0.0 || texSpecular.g > 0.0 || texSpecular.b > 0.0);

    vec3 decodedNormalTS = vec3(0.0, 0.0, 1.0);
    if (hasNormalTex) {
        vec2 nXY = texNormal.xy * 2.0 - 1.0;
        float xyLenSq = dot(nXY, nXY);
        if (xyLenSq <= NORMAL_MAP_MAX_LENGTH2) {
            decodedNormalTS = vec3(nXY, max(sqrt(max(1.0 - xyLenSq, 0.0)), 0.01));
        }
    }

    float texEmission = 0.0;

    if (authoredMer && !isGlass && !isWater) {
        outMat.metallic = clamp(texRawMer.r, 0.0, 1.0);
        outMat.roughness = clamp(texRawMer.b, 0.02, 1.0);
        // Bedrock MER green (0.25 = standard full glow in converted packs) mapped onto Hybrid visible glow scale.
        float merEm = clamp(texRawMer.g * 4.0, 0.0, 4.0);
        if (hasSpecularTex) {
            int storedByte = int(round(texSpecular.a * 255.0));
            float floorEm = (storedByte > 0 && storedByte < 255) ? (float(storedByte) / 254.0) : 0.0;
            merEm = max(merEm, floorEm);
        }
        texEmission = merEm * 1.4;
    } else if (hasSpecularPbr && !isGlass && !isWater) {
        // Pass opaque alpha (1.0) so cutout / non-glass mip edges never trigger labpbr.glsl's glassTint() washout.
        LabPBRMat lp = convertLabPBRMaterial(vec4(outMat.albedo, 1.0), texSpecular,
                                             hasNormalTex ? texNormal : vec4(0.0));
        outMat.albedo = clamp(lp.albedo, vec3(0.0), vec3(1.0));
        outMat.roughness = clamp(lp.roughness, 0.02, 1.0);
        outMat.metallic = clamp(lp.metallic, 0.0, 1.0);
        // convertLabPBRMaterial already multiplies by 0.55; restore full [0..1.4] visible range.
        texEmission = lp.emission * 2.5;
        if (hasNormalTex) {
            decodedNormalTS = lp.normal;
        }
    } else if (hasSpecularTex) {
        // Vanilla / EmissionTiles-only path: texSpecular.rgb is zero while alpha holds per-texel emission mask
        // (1..254 = glowing texel, 0 or 255 = dark frame/bars). Keep conservative class roughness/metallic.
        int emByte = int(round(texSpecular.a * 255.0));
        if (emByte > 0 && emByte < 255) {
            texEmission = (float(emByte) / 254.0) * 1.4;
        }
    }

    float finalEmission = 0.0;
    if (!isUnlit) {
        finalEmission = max(texEmission, max(vertexEmission, 0.0));
        if (isLava && finalEmission <= 0.0) {
            finalEmission = 1.2;
        }
        if (skyType == 0u) {
            finalEmission *= HYBRID_NETHER_GLOW_SCALE;
        }
    }
    outMat.emission = clamp(finalEmission, 0.0, HYBRID_MAX_ENCODED_EMISSION);

    if (outMat.emission > 0.0) {
        outMat.materialId = 5u;
    }

    // Apply tangent-space normal map on non-glass, non-water surfaces when authored.
    if (hasNormalTex && !isGlass && !isWater) {
        outMat.normal = hybridPerturbNormal(baseNormal, viewDir, dp1, dp2, duv1, duv2, decodedNormalTS);
    }

    return outMat;
}

#endif
