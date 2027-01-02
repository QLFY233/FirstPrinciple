// Scene & G-buffer inputs
layout(set = 0, binding = 0) uniform accelerationStructureEXT uTopLevelAS;
layout(set = 0, binding = 1) uniform sampler2D uDepthTex;
layout(set = 0, binding = 2) uniform sampler2D uAlbedoEmissionTex;
layout(set = 0, binding = 3) uniform sampler2D uNormalRoughnessTex;
layout(set = 0, binding = 4) uniform usampler2D uMaterialIdTex;

// Upstream per-frame uniforms + HybridModule lighting parameters
layout(std140, set = 0, binding = 10) uniform WorldUniformBuffer {
    WorldUBO worldUBO;
};
layout(std140, set = 0, binding = 11) uniform LastWorldUniformBuffer {
    WorldUBO lastWorldUBO;
};
layout(std140, set = 0, binding = 12) uniform SkyUniformBuffer {
    SkyUBO skyUBO;
};
layout(std140, set = 0, binding = 13) uniform HybridLightingUBO {
    mat4 rasterViewProjInv;     // inverse of jittered reverse-Z world rasterViewProj
    mat4 handRasterViewProjInv; // inverse of jittered reverse-Z first-person hand rasterViewProj
    mat4 prevRasterViewProj;    // unjittered previous-frame P_revZ_prev * V_mc_prev
    mat4 rasterView;            // undoRadianteViewFlip(worldUBO.cameraEffectedViewMat)
    vec4 cameraDelta;           // xyz = vec3(currCameraPos - lastCameraPos), w = 0
    vec4 jitterAndBias;         // xy = applied jitter in pixels, z = shadowBias, w = maxRayDist
    uint width;
    uint height;
    uint sunShadowMode;     // 0 = off, 1 = ray_query, 2 = simple (opaque fast path)
    uint debugView;         // 0..11 (HybridDebugView)
    uint hasTlas;           // 1 when uTopLevelAS is bound
    uint hasPrevCamera;     // 1 when prevRasterViewProj is valid
    uint hasGeometryTables; // 1 when WorldPrepare geometry address tables are bound
    uint lightingFlags;     // bit0 = transparent_sun_shadows, bit1 = soft_shadows, bit2 = RR, bit3 = DDGI
    vec4 styleParams;       // x = cave_ambient_brightness, y = water_effect_strength, z/w = reserved
    ivec4 cameraCellOrigin; // xyz = splitCameraHalfCell origin, w = frameCounter
    vec4 cameraCellFrac;    // xyz = splitCameraHalfCell frac, w = sunHalfAngleRad (0 when soft shadows off)
} hybridUBO;
layout(set = 0, binding = 14) uniform sampler2D uDynamicMotionTex;

// WorldPrepare per-instance/per-geometry address tables + bindless textures for RT cutout & RGB transmission.
layout(std430, set = 0, binding = 15) readonly buffer BlasOffsetsBuffer {
    uint offsets[];
} uBlasOffsets;
layout(std430, set = 0, binding = 16) readonly buffer IndexAddrBuffer {
    uint64_t addrs[];
} uIndexAddrs;
layout(std430, set = 0, binding = 17) readonly buffer MaterialAddrBuffer {
    uint64_t addrs[];
} uMaterialAddrs;
layout(std430, set = 0, binding = 18) readonly buffer PositionAddrBuffer {
    uint64_t addrs[];
} uPositionAddrs;
layout(set = 0, binding = 19) uniform sampler2D uTextures[4096];
// Clustered local-lighting buffers (M4a-1, appended at bindings 21..24 without disturbing 0..20).
layout(std430, set = 0, binding = 21) readonly buffer HybridLocalLightsBuffer {
    HybridLocalLight lights[];
} uLocalLights;
layout(std430, set = 0, binding = 22) readonly buffer HybridClusterGridBuffer {
    HybridCluster clusters[];
} uClusters;
layout(std140, set = 0, binding = 23) uniform HybridClusterUBOBlock {
#include "world/hybrid/common/cluster_ubo_fields.glsl"
} uClusterUBO;
layout(std430, buffer_reference, buffer_reference_align = 4) readonly buffer UintBuffer {
    uint w[];
};
layout(std430, buffer_reference, buffer_reference_align = 8) readonly buffer PosWideBuffer {
    vec4 v[];
};

const uint64_t kCompactAddressTag = 1ul;

void loadCandidateIndices(uint geomBufIdx, uint primId, out uint i0, out uint i1, out uint i2) {
    uint64_t addr = uIndexAddrs.addrs[geomBufIdx];
    uint base = primId * 3u;
    if ((addr & kCompactAddressTag) != 0ul) {
        UintBuffer words = UintBuffer(addr & ~kCompactAddressTag);
        uint k0 = base;
        uint k1 = base + 1u;
        uint k2 = base + 2u;
        i0 = (words.w[k0 >> 1u] >> ((k0 & 1u) * 16u)) & 0xFFFFu;
        i1 = (words.w[k1 >> 1u] >> ((k1 & 1u) * 16u)) & 0xFFFFu;
        i2 = (words.w[k2 >> 1u] >> ((k2 & 1u) * 16u)) & 0xFFFFu;
    } else {
        UintBuffer words = UintBuffer(addr);
        i0 = words.w[base];
        i1 = words.w[base + 1u];
        i2 = words.w[base + 2u];
    }
}

bool loadCandidatePositions(uint geomBufIdx, uint i0, uint i1, uint i2, out vec3 p0, out vec3 p1, out vec3 p2) {
    uint64_t addr = uPositionAddrs.addrs[geomBufIdx];
    if ((addr & ~kCompactAddressTag) == 0ul) {
        p0 = vec3(0.0);
        p1 = vec3(0.0);
        p2 = vec3(0.0);
        return false;
    }
    if ((addr & kCompactAddressTag) != 0ul) {
        UintBuffer words = UintBuffer(addr & ~kCompactAddressTag);
        p0 = vec3(unpackHalf2x16(words.w[i0 * 2u]), unpackHalf2x16(words.w[i0 * 2u + 1u]).x);
        p1 = vec3(unpackHalf2x16(words.w[i1 * 2u]), unpackHalf2x16(words.w[i1 * 2u + 1u]).x);
        p2 = vec3(unpackHalf2x16(words.w[i2 * 2u]), unpackHalf2x16(words.w[i2 * 2u + 1u]).x);
    } else {
        PosWideBuffer verts = PosWideBuffer(addr);
        p0 = verts.v[i0].xyz;
        p1 = verts.v[i1].xyz;
        p2 = verts.v[i2].xyz;
    }
    return true;
}

void loadCandidateMaterial(uint geomBufIdx,
                           uint i0,
                           uint i1,
                           uint i2,
                           vec3 bary,
                           out uint packedData,
                           out uint textureId,
                           out vec2 uv,
                           out vec4 vertexColor,
                           out vec2 duv1,
                           out vec2 duv2) {
    uint64_t addr = uMaterialAddrs.addrs[geomBufIdx];
    if ((addr & kCompactAddressTag) != 0ul) {
        UintBuffer words = UintBuffer(addr & ~kCompactAddressTag);
        textureId = words.w[0] & 0xFFFFu;
        packedData = words.w[4];
        uint b0 = 5u + i0 * 5u;
        uint b1 = 5u + i1 * 5u;
        uint b2 = 5u + i2 * 5u;
        vec2 uv0 = vec2(uintBitsToFloat(words.w[b0 + 2u]), uintBitsToFloat(words.w[b0 + 3u]));
        vec2 uv1 = vec2(uintBitsToFloat(words.w[b1 + 2u]), uintBitsToFloat(words.w[b1 + 3u]));
        vec2 uv2 = vec2(uintBitsToFloat(words.w[b2 + 2u]), uintBitsToFloat(words.w[b2 + 3u]));
        uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
        duv1 = uv1 - uv0;
        duv2 = uv2 - uv0;
        vec4 c0 = unpackUnorm4x8(words.w[b0 + 1u]);
        vec4 c1 = unpackUnorm4x8(words.w[b1 + 1u]);
        vec4 c2 = unpackUnorm4x8(words.w[b2 + 1u]);
        vertexColor = c0 * bary.x + c1 * bary.y + c2 * bary.z;
    } else {
        UintBuffer words = UintBuffer(addr);
        uint b0 = i0 * 10u;
        uint b1 = i1 * 10u;
        uint b2 = i2 * 10u;
        textureId = words.w[b0 + 1u] & 0xFFFFu;
        packedData = words.w[b0 + 9u];
        vec2 uv0 = vec2(uintBitsToFloat(words.w[b0 + 3u]), uintBitsToFloat(words.w[b0 + 4u]));
        vec2 uv1 = vec2(uintBitsToFloat(words.w[b1 + 3u]), uintBitsToFloat(words.w[b1 + 4u]));
        vec2 uv2 = vec2(uintBitsToFloat(words.w[b2 + 3u]), uintBitsToFloat(words.w[b2 + 4u]));
        uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
        duv1 = uv1 - uv0;
        duv2 = uv2 - uv0;
        vec4 c0 = unpackUnorm4x8(words.w[b0 + 2u]);
        vec4 c1 = unpackUnorm4x8(words.w[b1 + 2u]);
        vec4 c2 = unpackUnorm4x8(words.w[b2 + 2u]);
        vertexColor = c0 * bary.x + c1 * bary.y + c2 * bary.z;
    }
}

void loadCandidateMaterialHeader(uint geomBufIdx, uint primId, out uint packedData, out uint textureId) {
    uint64_t addr = uMaterialAddrs.addrs[geomBufIdx];
    if ((addr & kCompactAddressTag) != 0ul) {
        UintBuffer words = UintBuffer(addr & ~kCompactAddressTag);
        textureId = words.w[0] & 0xFFFFu;
        packedData = words.w[4];
    } else {
        uint i0, i1, i2;
        loadCandidateIndices(geomBufIdx, primId, i0, i1, i2);
        UintBuffer words = UintBuffer(addr);
        uint b0 = i0 * 10u;
        textureId = words.w[b0 + 1u] & 0xFFFFu;
        packedData = words.w[b0 + 9u];
    }
}

void loadCandidateAlphaInputs(uint geomBufIdx,
                              uint primId,
                              vec3 bary,
                              bool needUv,
                              bool needColor,
                              out vec2 uv,
                              out float vertexAlpha) {
    uv = vec2(0.0);
    vertexAlpha = 1.0;
    if (!needUv && !needColor) {
        return;
    }
    uint i0, i1, i2;
    loadCandidateIndices(geomBufIdx, primId, i0, i1, i2);
    uint64_t addr = uMaterialAddrs.addrs[geomBufIdx];
    if ((addr & kCompactAddressTag) != 0ul) {
        UintBuffer words = UintBuffer(addr & ~kCompactAddressTag);
        uint b0 = 5u + i0 * 5u;
        uint b1 = 5u + i1 * 5u;
        uint b2 = 5u + i2 * 5u;
        if (needUv) {
            vec2 uv0 = vec2(uintBitsToFloat(words.w[b0 + 2u]), uintBitsToFloat(words.w[b0 + 3u]));
            vec2 uv1 = vec2(uintBitsToFloat(words.w[b1 + 2u]), uintBitsToFloat(words.w[b1 + 3u]));
            vec2 uv2 = vec2(uintBitsToFloat(words.w[b2 + 2u]), uintBitsToFloat(words.w[b2 + 3u]));
            uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
        }
        if (needColor) {
            float a0 = unpackUnorm4x8(words.w[b0 + 1u]).a;
            float a1 = unpackUnorm4x8(words.w[b1 + 1u]).a;
            float a2 = unpackUnorm4x8(words.w[b2 + 1u]).a;
            vertexAlpha = a0 * bary.x + a1 * bary.y + a2 * bary.z;
        }
    } else {
        UintBuffer words = UintBuffer(addr);
        uint b0 = i0 * 10u;
        uint b1 = i1 * 10u;
        uint b2 = i2 * 10u;
        if (needUv) {
            vec2 uv0 = vec2(uintBitsToFloat(words.w[b0 + 3u]), uintBitsToFloat(words.w[b0 + 4u]));
            vec2 uv1 = vec2(uintBitsToFloat(words.w[b1 + 3u]), uintBitsToFloat(words.w[b1 + 4u]));
            vec2 uv2 = vec2(uintBitsToFloat(words.w[b2 + 3u]), uintBitsToFloat(words.w[b2 + 4u]));
            uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
        }
        if (needColor) {
            float a0 = unpackUnorm4x8(words.w[b0 + 2u]).a;
            float a1 = unpackUnorm4x8(words.w[b1 + 2u]).a;
            float a2 = unpackUnorm4x8(words.w[b2 + 2u]).a;
            vertexAlpha = a0 * bary.x + a1 * bary.y + a2 * bary.z;
        }
    }
}

// Primary shadow candidates and committed DDGI intersections must agree on cutouts and glass.
bool hybridShadowSurface(uint geomBufIdx, uint i0, uint i1, uint i2, uint packedData, uint textureId,
                         vec2 uv, vec4 vertexColor, vec3 sunDir, float candT, vec3 objRayDir,
                         bool coloredTransparentShadows, inout vec3 shadowTrans, inout vec3 waterTint,
                         inout float nearestWaterT, inout uint transSteps) {
    uint alphaMode = (packedData >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;
    if (alphaMode == ALPHA_MODE_ADDITIVE || alphaMode == ALPHA_MODE_GLASS_FROST) {
        return false;
    }

    // 1. Water: apply Beer-Lambert absorption for the nearest horizontal water surface only (skip vertical sides).
    if ((packedData & HYBRID_SURF_WATER) != 0u) {
        if (!coloredTransparentShadows) {
            return false;
        }
        vec3 p0, p1, p2;
        if (loadCandidatePositions(geomBufIdx, i0, i1, i2, p0, p1, p2)) {
            vec3 windingN = cross(p1 - p0, p2 - p0);
            float nLen = length(windingN);
            if (nLen > 1e-6 && abs(windingN.y) > 0.75 * nLen) {
                if (candT < nearestWaterT) {
                    nearestWaterT = candT;
                    float depth = candT * max(abs(sunDir.y), 0.15);
                    float absorbDepth = min(depth, 3.0) + max(depth - 3.0, 0.0) * 0.5;
                    vec3 sigmaT = (skyUBO.waterExtinction.w > 0.5)
                                      ? max(skyUBO.waterExtinction.rgb, vec3(0.02))
                                      : max(vec3(0.02) + (vec3(1.0) - clamp(vertexColor.rgb, 0.0, 1.0)) * 0.22,
                                            vec3(0.02));
                    waterTint = exp(-sigmaT * absorbDepth);
                }
            }
        }
        return false;
    }

    // Fast path when colored transparent shadows are disabled: skip bindless texture reads for non-tinted
    // glass, blended blocks, and generic transparent surfaces while keeping tinted_glass blocking and cutout foliage.
    if (!coloredTransparentShadows) {
        if ((packedData & (HYBRID_SURF_GLASS | HYBRID_SURF_BLEND)) != 0u) {
            return ((packedData & HYBRID_SURF_GLASS) != 0u) && ((packedData & HYBRID_SURF_UNLIT) != 0u);
        }
        if (alphaMode == ALPHA_MODE_TRANSPARENT) {
            return false;
        }
    }

    if (alphaMode == ALPHA_MODE_OPAQUE && (packedData & (HYBRID_SURF_GLASS | HYBRID_SURF_BLEND)) == 0u) {
        return true;
    }

    bool useTexture = (packedData & HYBRID_SURF_USE_TEXTURE) != 0u && textureId < 4096u;
    bool useColor = (packedData & HYBRID_SURF_USE_COLOR) != 0u;
    vec4 texel = useTexture ? textureLod(uTextures[nonuniformEXT(textureId)], uv, 0.0) : vec4(1.0);
    float alpha = clamp(texel.a * (useColor ? vertexColor.a : 1.0), 0.0, 1.0);
    vec3 srgbCol = texel.rgb * (useColor ? vertexColor.rgb : vec3(1.0));

    // 2. Glass (clear, stained, tinted) & Blended translucent blocks (ice, slime, honey).
    if ((packedData & (HYBRID_SURF_GLASS | HYBRID_SURF_BLEND)) != 0u) {
        // Opaque borders (checked on BOTH faces to prevent back-border leaks) & tinted_glass (marked UNLIT on glass
        // in Hybrid chunk compilation) block sunlight fully, while gray/black stained glass transmit softly.
        bool isTintedBlocker = ((packedData & HYBRID_SURF_GLASS) != 0u) && ((packedData & HYBRID_SURF_UNLIT) != 0u);
        if (alpha >= 0.9 || isTintedBlocker) {
            return true;
        }
        if (alpha >= 0.05) {
            // Multiply sqrt(fullTint) on each crossed glass face: a standalone block (entry + exit) applies exact
            // 1x transmittance, and adjacent glass blocks with culled shared faces (side-by-side or stacked) stay
            // seamlessly balanced with zero double-darkening.
            vec3 fullTint = hybridStainedGlassTransmittance(srgbCol, alpha);
            shadowTrans *= sqrt(fullTint);
            if (++transSteps >= 16u || max(shadowTrans.r, max(shadowTrans.g, shadowTrans.b)) < 0.005) {
                return true;
            }
        }
        return false;
    }

    if (alphaMode == ALPHA_MODE_TRANSPARENT) {
        if (alpha >= 0.9) {
            return true;
        }
        if (alpha >= 0.05) {
            vec3 p0, p1, p2;
            bool isEntry = true;
            if (loadCandidatePositions(geomBufIdx, i0, i1, i2, p0, p1, p2)) {
                vec3 windingN = cross(p1 - p0, p2 - p0);
                isEntry = (dot(windingN, objRayDir) < 0.0);
            }
            if (isEntry) {
                shadowTrans *= mix(vec3(1.0), srgbToLinear(clamp(srgbCol, vec3(0.0), vec3(1.0))), alpha);
                if (++transSteps >= 16u || max(shadowTrans.r, max(shadowTrans.g, shadowTrans.b)) < 0.005) {
                    return true;
                }
            }
        }
        return false;
    }
    if (alphaMode == ALPHA_MODE_DECAL) {
        return decalAlpha(alpha, texel.rgb) >= 0.05;
    }
    // Cutout leaves, grass, vines, fences, iron bars, etc. match raster LOD 0 threshold 1:1.
    return alpha >= CUTOUT_ALPHA_THRESHOLD;
}

vec3 hybridRasterPosition(vec2 ndcXY, float depth, bool isHand) {
    // Reconstruct camera-relative world position from partitioned reverse-Z depth:
    // chunks & world entities use viewport [0.0, 0.5] -> ndcZ = depth * 2;
    // first-person hands use viewport [0.5, 1.0] -> ndcZ = (depth - 0.5) * 2.
    float ndcZ = isHand ? clamp((depth - 0.5) * 2.0, 0.0, 1.0) : clamp(depth * 2.0, 0.0, 1.0);
    mat4 invVP = isHand ? hybridUBO.handRasterViewProjInv : hybridUBO.rasterViewProjInv;
    vec4 camRelH = invVP * vec4(ndcXY, ndcZ, 1.0);
    return (abs(camRelH.w) > 1e-6) ? (camRelH.xyz / camRelH.w) : vec3(0.0);
}

void hybridClampHand(vec3 eye, inout vec3 shadowPos, inout vec3 shadowToSurf, inout float shadowDist) {
    if (shadowDist > 0.002) {
        // Pull first-person hand shadow origin in front of any wall the held item clips into.
        vec3 eyeToHand = shadowToSurf / shadowDist;
        rayQueryEXT clearRq;
        rayQueryInitializeEXT(
            clearRq,
            uTopLevelAS,
            gl_RayFlagsOpaqueEXT | gl_RayFlagsSkipClosestHitShaderEXT,
            uint(WORLD_MASK),
            eye,
            0.001,
            eyeToHand,
            shadowDist
        );
        while (rayQueryProceedEXT(clearRq)) {
        }
        if (rayQueryGetIntersectionTypeEXT(clearRq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
            float hitT = rayQueryGetIntersectionTEXT(clearRq, true);
            shadowPos = eye + eyeToHand * max(hitT - 0.02, 0.005);
            shadowToSurf = shadowPos - eye;
            shadowDist = length(shadowToSurf);
        }
    }
}
