#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

#define RADIANTE_NO_FLOAT64 1
#include "common/shared.hpp"
#include "common/fft_water.glsl"
#include "util/alpha_mode.glsl"
#include "util/color_space.glsl"
#include "world/hybrid/common/hybrid_material.glsl"

layout(set = 0, binding = 0) uniform sampler2D uTextures[4096];

layout(std140, set = 0, binding = 1) uniform HybridFrameUBO {
    mat4 rasterViewProj;
    mat4 rasterView;
    mat4 prevRasterViewProj;
    mat4 handRasterViewProj;
    mat4 prevHandRasterViewProj;
    mat4 handCamFixedRot;
    mat4 textureMat;
    vec4 cameraDelta;
    vec4 jitterAndScreen;
    uint width;
    uint height;
    uint flags;
    uint overlayTextureID;
    uint skyType;
    float waterEffectStrength;
    uint pad1;
    uint pad2;
    vec4 wrappedCameraPos;
    vec4 currWind;
    vec4 prevWind;
} frameUBO;

layout(std140, set = 0, binding = 2) uniform WorldUniformBuffer {
    WorldUBO worldUBO;
};
layout(std140, set = 0, binding = 3) uniform SkyUniformBuffer {
    SkyUBO skyUBO;
};
layout(set = 0, binding = 4) uniform sampler2D uOpaqueLinearDepth;

layout(location = 0) in vec3 inCamRelPos;
layout(location = 1) in vec3 inWrappedPos;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec2 inUv;
layout(location = 4) in vec4 inColor;
layout(location = 5) flat in uint inTextureId;
layout(location = 6) flat in uint inPackedFlags;
layout(location = 7) in float inEmission;

// Order-independent forward transparent accumulation targets:
// 0: transAccum    (RGBA16F, ADD ONE/ONE): additive reflection, water in-scatter, diffuse veil; a >= 2 marks water exit.
// 1: transModulate (RGBA16F, RGB ZERO/SRC_COLOR, A MIN ONE/ONE): multiplicative transmittance RGB + nearest linear depth A.
// 2: transRefract  (RG16F, ADD ONE/ONE): screen-space UV refraction offset.
layout(location = 0) out vec4 outAccum;
layout(location = 1) out vec4 outModulate;
layout(location = 2) out vec2 outRefract;

float ggxSunHighlight(vec3 N, vec3 V, vec3 L, float roughness) {
    float ndotl = max(dot(N, L), 0.0);
    float ndotv = max(dot(N, V), 1e-4);
    if (ndotl <= 0.0) {
        return 0.0;
    }
    vec3 H = normalize(V + L);
    float ndoth = max(dot(N, H), 0.0);
    float a = max(roughness * roughness, 1e-3);
    float a2 = a * a;
    float denom = ndoth * ndoth * (a2 - 1.0) + 1.0;
    float D = a2 / max(PI * denom * denom, 1e-6);
    float k = (roughness + 1.0) * (roughness + 1.0) * 0.125;
    float G = (ndotv / (ndotv * (1.0 - k) + k)) * (ndotl / (ndotl * (1.0 - k) + k));
    return min((D * G) / max(4.0 * ndotv, 1e-4), 24.0);
}

vec3 evalSunSpecRadiance(vec3 N, vec3 V, vec3 sunDir, float roughness) {
    if (skyUBO.skyType != 1u || sunDir.y <= -0.05) {
        return vec3(0.0);
    }
    float rain = clamp(skyUBO.rainGradient, 0.0, 1.0);
    float dayFactor = smoothstep(-0.08, 0.16, sunDir.y);
    float twilight = smoothstep(-0.12, 0.04, sunDir.y) * (1.0 - smoothstep(0.04, 0.28, sunDir.y));
    vec3 sunColor = mix(vec3(1.0, 0.96, 0.88), vec3(1.0, 0.52, 0.24), twilight);
    float sunScale = (worldUBO.sunBrightness > 0.0) ? worldUBO.sunBrightness : 1.0;
    float spec = ggxSunHighlight(N, V, sunDir, roughness);
    return sunColor * (spec * 3.5 * sunScale * dayFactor * (1.0 - 0.75 * rain));
}

void main() {
    bool isWater = (inPackedFlags & HYBRID_SURF_WATER) != 0u;
    bool isGlass = (inPackedFlags & HYBRID_SURF_GLASS) != 0u;
    bool isBlend = (inPackedFlags & HYBRID_SURF_BLEND) != 0u;
    uint alphaMode = (inPackedFlags >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;

    bool useTexture = (inPackedFlags & HYBRID_SURF_USE_TEXTURE) != 0u && inTextureId < 4096u;
    bool useColor = (inPackedFlags & HYBRID_SURF_USE_COLOR) != 0u;

    vec3 dp1 = dFdx(inCamRelPos);
    vec3 dp2 = dFdy(inCamRelPos);

    // Outward geometric normal (chunks compute outward normals via computeQuadNormals).
    float nLen = length(inNormal);
    vec3 geoN;
    if (nLen > 1e-4) {
        geoN = inNormal / nLen;
    } else {
        vec3 gn = cross(dp1, dp2);
        float gLen = length(gn);
        geoN = (gLen > 1e-8) ? (gn / gLen) : vec3(0.0, 1.0, 0.0);
    }

    vec3 viewDir = normalize(-inCamRelPos + vec3(0.0, 1e-6, 0.0));
    float sLen = length(skyUBO.sunDirection);
    vec3 sunDir = (sLen > 1e-6) ? (skyUBO.sunDirection / sLen) : vec3(0.0, 1.0, 0.0);

    ivec2 px = ivec2(gl_FragCoord.xy);
    float surfaceLinearDepth = max(-(frameUBO.rasterView * vec4(inCamRelPos, 1.0)).z, 0.01);
    float opaqueLinearDepth = texelFetch(uOpaqueLinearDepth, px, 0).r;

    // ------------------------------------------------------------------
    // 1. Water surface (Beer-Lambert depth absorption, waves, refraction, underwater Snell window)
    // ------------------------------------------------------------------
    if (isWater) {
        bool cameraInWater = (skyUBO.cameraSubmersionType == 1u);
        bool entering = dot(geoN, viewDir) > 0.0;
        if (!cameraInWater && !entering) {
            discard;
        }
        // Underwater Snell's window & TIR belong strictly to the upward-facing water ceiling (geoN.y > 0.5).
        // Water bottom faces (above submerged glass/ice/farmland/slabs) and vertical side walls seen from
        // underwater must never paint an opaque TIR sheet / Snell's window onto submerged blocks.
        if (cameraInWater && (entering || geoN.y <= 0.5)) {
            discard;
        }

        bool isHorizontal = abs(geoN.y) > 0.75;
        float waterFx = clamp(frameUBO.waterEffectStrength, 0.0, 2.0);
        vec3 waveN = geoN;
        vec2 waveSlope = vec2(0.0);
        if (isHorizontal && waterFx > 1e-3) {
            FftWaterSample ws = sampleFftWater(inWrappedPos.xz, worldUBO.gameTime);
            waveSlope = ws.slope * (0.35 * waterFx);
            waveN = normalize(vec3(-waveSlope.x, (geoN.y >= 0.0) ? 1.0 : -1.0, -waveSlope.y));
        }

        // Sample vanilla animated water texture for crisp water surface pattern & flow streaks.
        vec4 waterTex = useTexture ? texture(uTextures[nonuniformEXT(inTextureId)], inUv) : vec4(1.0);
        float texLuma = dot(waterTex.rgb, vec3(0.299, 0.587, 0.114));
        float texDetail = clamp((texLuma - 0.55) * 1.4, -0.30, 0.45);

        // Biome-shifted water extinction & scattering albedo (matching water_medium.glsl).
        vec3 vertexTint = useColor ? clamp(inColor.rgb, vec3(0.05), vec3(1.0)) : vec3(0.25, 0.46, 0.89);
        vec3 sigmaT;
        vec3 waterAlb;
        if (skyUBO.waterExtinction.w > 0.5) {
            vec3 camBiomeTint = clamp(skyUBO.waterRippleControl.yzw, vec3(0.05), vec3(1.0));
            sigmaT = max(skyUBO.waterExtinction.rgb + 0.22 * (camBiomeTint - vertexTint), vec3(0.02));
            waterAlb = clamp(skyUBO.waterAlbedo.rgb, vec3(0.01), vec3(0.85));
        } else {
            sigmaT = max(vec3(0.02) + (vec3(1.0) - vertexTint) * 0.22, vec3(0.02));
            waterAlb = clamp(vertexTint * vertexTint * 0.22, vec3(0.01), vec3(0.65));
        }

        if (!cameraInWater) {
            // Convert Z-depth thickness to true ray distance through the water volume.
            float viewCos = max(abs((frameUBO.rasterView * vec4(viewDir, 0.0)).z), 0.15);
            float dRay = max(opaqueLinearDepth - surfaceLinearDepth, 0.0) / viewCos;
            if (!isHorizontal) {
                // Falling waterfall sheets stay thin and translucent even against open sky.
                dRay = min(dRay, 1.0);
            } else if (opaqueLinearDepth >= 60000.0) {
                dRay = min(dRay, 32.0);
            }

            vec3 T = exp(-sigmaT * dRay);
            vec3 skyOverhead = hybridSkyRadiance(vec3(0.0, 1.0, 0.0), skyUBO.baseColor, skyUBO.horizonColor, sunDir,
                                                 skyUBO.skyType, skyUBO.rainGradient);
            float sunDay = (skyUBO.skyType == 1u) ? smoothstep(-0.08, 0.16, sunDir.y) * (1.0 - 0.65 * clamp(skyUBO.rainGradient, 0.0, 1.0)) : 0.0;
            vec3 waterLight = skyOverhead * 0.75 + vec3(0.85, 0.90, 0.95) * (0.9 * sunDay);
            vec3 inScatter = (vec3(1.0) - T) * waterAlb * waterLight * (0.55 + 0.35 * texDetail);

            // Subtle vanilla water texture film layered onto the surface so pixel ripples & flow remain visible.
            vec3 waterTexLinear = srgbToLinear(clamp(waterTex.rgb * vertexTint, vec3(0.0), vec3(1.0)));
            float texFilmAlpha = isHorizontal ? 0.16 : 0.28;
            vec3 texFilm = waterTexLinear * waterLight * texFilmAlpha * (0.85 + 0.5 * texDetail);

            float ndotv = clamp(dot(waveN, viewDir), 0.0, 1.0);
            float F = 0.02 + 0.98 * pow(1.0 - ndotv, 5.0);
            vec3 reflDir = reflect(-viewDir, waveN);
            if (reflDir.y < 0.02) {
                reflDir = normalize(vec3(reflDir.x, 0.02, reflDir.z));
            }
            vec3 skyRefl = hybridSkyRadiance(reflDir, skyUBO.baseColor, skyUBO.horizonColor, sunDir, skyUBO.skyType,
                                             skyUBO.rainGradient);
            vec3 sunSpec = evalSunSpecRadiance(waveN, viewDir, sunDir, 0.035);
            vec3 reflRad = skyRefl + sunSpec;

            // Subtle depth-scaled, border-faded screen-space wave refraction.
            vec2 uv = gl_FragCoord.xy / max(frameUBO.jitterAndScreen.zw, vec2(1.0));
            vec2 edgeFade = smoothstep(vec2(0.0), vec2(0.06), uv) * smoothstep(vec2(0.0), vec2(0.06), vec2(1.0) - uv);
            vec2 refrOffset = (isHorizontal && waterFx > 1e-3)
                                  ? (waveSlope * (0.012 * clamp(dRay * 0.35, 0.0, 1.0) * edgeFade.x * edgeFade.y))
                                  : vec2(0.0);

            outModulate = vec4(T * (1.0 - F) * (1.0 - texFilmAlpha * 0.5), surfaceLinearDepth);
            outAccum = vec4(hybridSanitizeRadiance((inScatter + texFilm) * (1.0 - F) + reflRad * F), 1.0);
            outRefract = refrOffset;
        } else {
            // Looking up from underwater through water exit face: Snell's window + TIR.
            vec3 downN = -waveN;
            float cosI = clamp(dot(downN, viewDir), 0.0, 1.0);
            float eta = 1.333;
            float sin2T = eta * eta * max(1.0 - cosI * cosI, 0.0);
            vec3 skyOverhead = hybridSkyRadiance(vec3(0.0, 1.0, 0.0), skyUBO.baseColor, skyUBO.horizonColor, sunDir,
                                                 skyUBO.skyType, skyUBO.rainGradient);
            vec3 tirColor = waterAlb * skyOverhead * 0.45;
            if (sin2T >= 1.0) {
                outModulate = vec4(vec3(0.0), surfaceLinearDepth);
                outAccum = vec4(hybridSanitizeRadiance(tirColor), 2.0);
                outRefract = vec2(0.0);
            } else {
                float cosT = sqrt(max(1.0 - sin2T, 0.0));
                float F = 0.02 + 0.98 * pow(1.0 - min(cosI, cosT), 5.0);
                vec2 uv = gl_FragCoord.xy / max(frameUBO.jitterAndScreen.zw, vec2(1.0));
                vec2 edgeFade = smoothstep(vec2(0.0), vec2(0.06), uv) * smoothstep(vec2(0.0), vec2(0.06), vec2(1.0) - uv);
                vec2 refrOffset = (isHorizontal && waterFx > 1e-3) ? (waveSlope * (0.015 * edgeFade.x * edgeFade.y)) : vec2(0.0);
                outModulate = vec4(vec3(1.0 - F), surfaceLinearDepth);
                outAccum = vec4(hybridSanitizeRadiance(tirColor * F), 2.0);
                outRefract = refrOffset;
            }
        }
        return;
    }

    // ------------------------------------------------------------------
    // 2. Glass (clear, stained, tinted) & Blended translucent blocks (ice, slime, honey)
    // ------------------------------------------------------------------
    vec4 texel = useTexture ? textureLod(uTextures[nonuniformEXT(inTextureId)], inUv, 0.0) : vec4(1.0);
    float alpha = clamp(texel.a * (useColor ? inColor.a : 1.0), 0.0, 1.0);
    vec3 srgbRgb = texel.rgb * (useColor ? inColor.rgb : vec3(1.0));

    if (isGlass || isBlend) {
        // Clear glass borders (ALPHA_MODE_CUTOUT, alpha >= 0.9) were already rendered in the opaque G-buffer.
        if (alphaMode == ALPHA_MODE_CUTOUT && alpha >= 0.9) {
            discard;
        }
        bool frontFacing = dot(geoN, viewDir) > 0.0;
        // Clear glass interior (alpha < 0.05) only reflects on the outer front face; skip back face.
        if (!frontFacing && alpha < 0.05) {
            discard;
        }

        vec3 N = frontFacing ? geoN : -geoN;
        float ndotv = clamp(dot(N, viewDir), 0.0, 1.0);
        float F0 = isBlend ? 0.03 : 0.04;
        // Only apply exterior Fresnel reflection on front faces (interior exit faces transmit cleanly).
        float F = frontFacing ? (F0 + (1.0 - F0) * pow(1.0 - ndotv, 5.0)) : 0.0;

        vec3 reflRad = vec3(0.0);
        if (frontFacing) {
            vec3 reflDir = reflect(-viewDir, N);
            vec3 skyRefl = hybridSkyRadiance(reflDir, skyUBO.baseColor, skyUBO.horizonColor, sunDir, skyUBO.skyType,
                                             skyUBO.rainGradient);
            vec3 sunSpec = evalSunSpecRadiance(N, viewDir, sunDir, isBlend ? 0.10 : 0.03);
            reflRad = skyRefl + sunSpec;
        }

        if (alpha >= 0.95) {
            if (!frontFacing) {
                discard;
            }
            // Opaque border pixel on a translucent-layer stained glass or ice block.
            vec3 linCol = srgbToLinear(srgbRgb);
            float emitScale = (worldUBO.emissionBrightness > 0.0) ? (worldUBO.emissionBrightness / 0.12) : 1.0;
            vec3 litBorder = hybridShadeSurface(linCol, N, inEmission, sunDir, vec3(1.0), skyUBO.baseColor,
                                                skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient,
                                                worldUBO.sunBrightness, worldUBO.moonBrightness, emitScale, 1.0);
            outModulate = vec4(vec3(0.0), surfaceLinearDepth);
            outAccum = vec4(hybridSanitizeRadiance(litBorder), 1.0);
            outRefract = vec2(0.0);
            return;
        }

        vec3 tintPerFace = vec3(1.0);
        vec3 veilRad = vec3(0.0);
        if (alpha >= 0.05) {
            vec3 linCol = srgbToLinear(clamp(srgbRgb, vec3(0.0), vec3(1.0)));
            float emitScale = (worldUBO.emissionBrightness > 0.0) ? (worldUBO.emissionBrightness / 0.12) : 1.0;
            if (isBlend) {
                // Ice, slime, honey: translucent tint + diffuse veil for upper-half alpha on front face.
                vec3 fullTint = hybridStainedGlassTransmittance(srgbRgb, alpha);
                float veilOp = frontFacing ? clamp(alpha * 2.0 - 1.0, 0.0, 0.65) : 0.0;
                tintPerFace = sqrt(fullTint) * (1.0 - veilOp);
                if (veilOp > 0.0) {
                    vec3 litVeil = hybridShadeSurface(linCol, N, inEmission, sunDir, vec3(1.0), skyUBO.baseColor,
                                                      skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient,
                                                      worldUBO.sunBrightness, worldUBO.moonBrightness, emitScale, 1.0);
                    veilRad = litVeil * veilOp;
                }
            } else {
                // Stained & tinted glass: sqrt(fullTint) per face so front + back == exact 1x tint AND adjacent
                // glass blocks with culled shared faces (single, side-by-side, or stacked) stay seamlessly consistent!
                vec3 fullTint = hybridStainedGlassTransmittance(srgbRgb, alpha);
                float dark = glassDarkness(srgbRgb);
                if (dark > 0.5) {
                    fullTint *= mix(1.0, 0.25, smoothstep(0.5, 0.9, dark));
                }
                tintPerFace = sqrt(fullTint);

                // Render crisp vanilla stained-glass pixel border, diagonal glint, and frosted white/gray body on front face.
                if (frontFacing) {
                    vec3 clamped = clamp(srgbRgb, vec3(0.0), vec3(1.0));
                    float maxC = max(clamped.r, max(clamped.g, clamped.b));
                    float minC = min(clamped.r, min(clamped.g, clamped.b));
                    float sat = (maxC > 1e-3) ? ((maxC - minC) / maxC) : 0.0;
                    float borderMask = smoothstep(0.42, 0.72, alpha);
                    float neutralWeight = 1.0 - smoothstep(0.12, 0.40, sat);
                    // Frosted white/gray glass shows a visible surface body; colored glass emphasizes pixel border & streaks.
                    float bodyVeil = mix(0.10, 0.36, neutralWeight) * smoothstep(0.10, 0.55, alpha);
                    float borderVeil = borderMask * mix(0.58, 0.74, neutralWeight);
                    float veilOp = clamp(max(bodyVeil, borderVeil), 0.0, 0.78);
                    vec3 litTex = hybridShadeSurface(linCol, N, inEmission, sunDir, vec3(1.0), skyUBO.baseColor,
                                                     skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient,
                                                     worldUBO.sunBrightness, worldUBO.moonBrightness, emitScale, 1.0);
                    veilRad = litTex * veilOp;
                    tintPerFace *= (1.0 - veilOp * 0.45);
                }
            }
        }

        outModulate = vec4(tintPerFace * (1.0 - F), surfaceLinearDepth);
        outAccum = vec4(hybridSanitizeRadiance(reflRad * F + veilRad), 1.0);
        outRefract = vec2(0.0);
        return;
    }

    // ------------------------------------------------------------------
    // 3. Other ALPHA_MODE_TRANSPARENT surfaces (nether portal, etc.)
    // ------------------------------------------------------------------
    if (alpha < 0.05 || dot(geoN, viewDir) <= 0.0) {
        discard;
    }
    vec3 linCol = srgbToLinear(srgbRgb);
    float emitScale = (worldUBO.emissionBrightness > 0.0) ? (worldUBO.emissionBrightness / 0.12) : 1.0;
    vec3 lit = hybridShadeSurface(linCol, geoN, max(inEmission, 0.35), sunDir, 1.0, skyUBO.baseColor,
                                  skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient, worldUBO.sunBrightness,
                                  worldUBO.moonBrightness, emitScale);
    outModulate = vec4(vec3(1.0 - alpha), surfaceLinearDepth);
    outAccum = vec4(hybridSanitizeRadiance(lit * alpha), 1.0);
    outRefract = vec2(0.0);
}
