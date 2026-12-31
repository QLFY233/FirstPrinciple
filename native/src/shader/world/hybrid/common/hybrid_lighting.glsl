#ifndef HYBRID_LIGHTING_GLSL
#define HYBRID_LIGHTING_GLSL

// Shared pure GLSL lighting, sky, and debug-view functions for Radiante Hybrid (in-game HybridModule and RenderLab).
// Carries no descriptor bindings so any Hybrid shader stage can include it cleanly.

const uint HYBRID_SUN_SHADOW_OFF = 0u;
const uint HYBRID_SUN_SHADOW_RAY_QUERY = 1u;
const uint HYBRID_SUN_SHADOW_SIMPLE = 2u;

const uint HYBRID_LIGHTING_FLAG_TRANSPARENT_SUN_SHADOWS = 1u << 0u;
const uint HYBRID_LIGHTING_FLAG_SOFT_SHADOWS = 1u << 1u;
const uint HYBRID_LIGHTING_FLAG_RAY_RECONSTRUCTION = 1u << 2u;
const uint HYBRID_LIGHTING_FLAG_DDGI = 1u << 3u;

const uint HYBRID_DEBUG_OFF = 0u;
const uint HYBRID_DEBUG_ALBEDO = 1u;
const uint HYBRID_DEBUG_NORMAL = 2u;
const uint HYBRID_DEBUG_DEPTH = 3u;
const uint HYBRID_DEBUG_SUN_VIS = 4u;
const uint HYBRID_DEBUG_MOTION = 5u;
const uint HYBRID_DEBUG_MATERIAL_ID = 6u;
const uint HYBRID_DEBUG_LOCAL_LIGHT = 7u;
const uint HYBRID_DEBUG_CLUSTER_DENSITY = 8u;
const uint HYBRID_DEBUG_INDIRECT = 9u;
const uint HYBRID_DEBUG_PROBES = 10u;

const float HYBRID_MAX_ENCODED_EMISSION = 16.0;
const float HYBRID_INV_PI = 0.31830988618;

vec3 hybridSanitizeRadiance(vec3 c) {
    bvec3 bad = bvec3(isnan(c.r) || isinf(c.r), isnan(c.g) || isinf(c.g), isnan(c.b) || isinf(c.b));
    vec3 safe = mix(c, vec3(0.0), bad);
    return clamp(safe, vec3(0.0), vec3(65000.0));
}

// Evaluates linear HDR sky radiance for a camera-relative world ray direction.
vec3 hybridSkyRadiance(vec3 viewDir,
                       vec3 skyBaseColor,
                       vec4 horizonColor,
                       vec3 sunDir,
                       uint skyType,
                       float rainGradient,
                       bool includeSun) {
    float rain = clamp(rainGradient, 0.0, 1.0);
    if (skyType == 0u) {
        // Nether: warm ambient haze.
        return max(skyBaseColor * 0.5, vec3(0.06, 0.02, 0.015));
    }
    if (skyType == 2u) {
        // End: deep violet void.
        return max(skyBaseColor * 0.4, vec3(0.015, 0.01, 0.028));
    }

    // Overworld sky gradient driven by sun elevation and rain.
    float sunHeight = sunDir.y;
    float dayFactor = smoothstep(-0.18, 0.20, sunHeight);
    float twilight = smoothstep(-0.22, 0.02, sunHeight) * (1.0 - smoothstep(0.02, 0.28, sunHeight));

    float upT = clamp(viewDir.y, 0.0, 1.0);
    vec3 dayHorizon = mix(vec3(0.45, 0.64, 0.92), vec3(0.24, 0.27, 0.31), rain);
    vec3 dayZenith = mix(vec3(0.11, 0.28, 0.68), vec3(0.14, 0.17, 0.21), rain);
    vec3 nightHorizon = vec3(0.018, 0.024, 0.048);
    vec3 nightZenith = vec3(0.006, 0.010, 0.026);
    vec3 sunsetTint = vec3(0.95, 0.38, 0.16) * (1.0 - 0.7 * rain);

    vec3 horizon = mix(nightHorizon, dayHorizon, dayFactor) + sunsetTint * twilight * 0.65;
    vec3 zenith = mix(nightZenith, dayZenith, dayFactor);
    if (dot(skyBaseColor, skyBaseColor) > 1e-4) {
        zenith = mix(zenith, skyBaseColor * mix(0.25, 0.75, dayFactor), 0.35);
    }
    if (dot(horizonColor.rgb, horizonColor.rgb) > 1e-4) {
        horizon = mix(horizon, horizonColor.rgb * mix(0.35, 0.95, dayFactor), 0.35);
    }

    vec3 sky = mix(horizon, zenith, pow(upT, 0.55));

    if (!includeSun) return hybridSanitizeRadiance(sky);

    // Subtle solar disc / aureole in clear overworld daylight.
    float sunCos = max(dot(normalize(viewDir), sunDir), 0.0);
    float sunGlow = (pow(sunCos, 64.0) * 0.45 + smoothstep(0.9992, 0.99985, sunCos) * 6.0) * dayFactor * (1.0 - rain);
    sky += vec3(1.0, 0.92, 0.78) * sunGlow;
    return hybridSanitizeRadiance(sky);
}

vec3 hybridSkyRadiance(vec3 viewDir,
                       vec3 skyBaseColor,
                       vec4 horizonColor,
                       vec3 sunDir,
                       uint skyType,
                       float rainGradient) {
    return hybridSkyRadiance(viewDir, skyBaseColor, horizonColor, sunDir, skyType, rainGradient, true);
}

// Evaluates linear HDR surface radiance (direct sun/moon Lambertian with RGB transmission + direct local lights +
// sky-modulated hemisphere ambient + emissive). Single ownership of L_surface energy composition.
vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 moonVisibility,
                        vec3 directLocal,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness,
                        float skyLight,
                        float caveAmbientScale,
                        bool ddgiEnabled,
                        vec4 indirectLight) {
    float rain = clamp(rainGradient, 0.0, 1.0);
    float rainAtten = 1.0 - 0.65 * rain;
    float sunScale = (sunBrightness > 0.0) ? sunBrightness : 1.0;
    float moonScale = (moonBrightness > 0.0) ? moonBrightness : 1.0;
    float emitScale = (emissionBrightness > 0.0) ? emissionBrightness : 1.0;
    float skyFactor = pow(clamp(skyLight, 0.0, 1.0), 1.6);

    vec3 direct = vec3(0.0);
    vec3 ambient = vec3(0.0);

    if (skyType == 1u) {
        float sunHeight = sunDir.y;
        float dayFactor = smoothstep(-0.08, 0.16, sunHeight);
        float twilight = smoothstep(-0.12, 0.04, sunHeight) * (1.0 - smoothstep(0.04, 0.28, sunHeight));

        float ndotl = max(dot(N, sunDir), 0.0);
        vec3 sunColor = mix(vec3(1.0, 0.96, 0.88), vec3(1.0, 0.52, 0.24), twilight);
        float sunIrradiance = 4.6 * sunScale * dayFactor * rainAtten;
        direct += (albedo * HYBRID_INV_PI) * (sunColor * sunIrradiance * ndotl * sunVisibility);

        // Moonlight direct illumination with RT shadow visibility when sun is below the horizon.
        float nightFactor = 1.0 - dayFactor;
        vec3 moonDir = normalize(-sunDir);
        float moonNdotl = max(dot(N, moonDir), 0.0);
        direct += (albedo * HYBRID_INV_PI) *
                  (vec3(0.35, 0.48, 0.78) * 0.28 * moonScale * nightFactor * rainAtten * moonNdotl * moonVisibility);

        // Sky-exposure-modulated hemisphere ambient fill: open sky stays bright while sealed caves/darkrooms go dark.
        vec3 skyFill = mix(vec3(0.025, 0.035, 0.065), mix(vec3(0.28, 0.38, 0.55), vec3(0.22, 0.24, 0.27), rain),
                           dayFactor);
        vec3 groundFill = mix(vec3(0.015, 0.018, 0.026), vec3(0.11, 0.10, 0.09), dayFactor);
        if (dot(skyBaseColor, skyBaseColor) > 1e-4) {
            skyFill = mix(skyFill, skyBaseColor * mix(0.08, 0.42, dayFactor), 0.25);
        }
        vec3 openSkyAmbient = mix(groundFill, skyFill, N.y * 0.5 + 0.5);
        vec3 sealedCaveFloor = vec3(0.0025, 0.0028, 0.0038) * (ddgiEnabled ? 0.0 : clamp(caveAmbientScale, 0.0, 10.0));
        ambient = albedo * mix(sealedCaveFloor, openSkyAmbient, skyFactor);
    } else if (skyType == 0u) {
        // Nether hemisphere ambient.
        vec3 topFill = max(skyBaseColor * 0.45, vec3(0.24, 0.12, 0.09));
        vec3 botFill = vec3(0.16, 0.08, 0.05);
        ambient = albedo * mix(botFill, topFill, N.y * 0.5 + 0.5);
    } else {
        // End hemisphere ambient.
        vec3 topFill = vec3(0.16, 0.14, 0.24);
        vec3 botFill = vec3(0.08, 0.07, 0.13);
        ambient = albedo * mix(botFill, topFill, N.y * 0.5 + 0.5);
    }

    // Signed confidence selects one grid level. A valid black sample is still authoritative.
    // Missing probes retain sky-light occlusion, without adding the stylized cave floor.
    if (ddgiEnabled) {
        if (indirectLight.w != 0.0) ambient = indirectLight.rgb;
        else if (skyType != 1u) ambient *= skyFactor;
    }

    float emitVal = max(emission, 0.0);
    // Glowing texels self-dominate instead of catching full sunlight/local light on top of their emission (pt_material).
    float litShare = mix(1.0, 0.25, clamp(emitVal, 0.0, 1.0));
    vec3 emissive = albedo * emitVal * 2.5 * emitScale;
    vec3 localTerm = max(directLocal, vec3(0.0));
    return hybridSanitizeRadiance((direct + localTerm + ambient) * litShare + emissive);
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 moonVisibility,
                        vec3 directLocal,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness,
                        float skyLight,
                        float caveAmbientScale) {
    return hybridShadeSurface(albedo, N, emission, sunDir, sunVisibility, moonVisibility, directLocal, skyBaseColor,
                              horizonColor, skyType, rainGradient, sunBrightness, moonBrightness, emissionBrightness,
                              skyLight, caveAmbientScale, false, vec4(0.0));
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 directLocal,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness,
                        float skyLight,
                        float caveAmbientScale) {
    float skyFactor = pow(clamp(skyLight, 0.0, 1.0), 1.6);
    return hybridShadeSurface(albedo, N, emission, sunDir, sunVisibility, vec3(skyFactor), directLocal, skyBaseColor,
                              horizonColor, skyType, rainGradient, sunBrightness, moonBrightness, emissionBrightness,
                              skyLight, caveAmbientScale);
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness,
                        float skyLight,
                        float caveAmbientScale) {
    return hybridShadeSurface(albedo, N, emission, sunDir, sunVisibility, vec3(0.0), skyBaseColor, horizonColor,
                              skyType, rainGradient, sunBrightness, moonBrightness, emissionBrightness, skyLight,
                              caveAmbientScale);
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness,
                        float skyLight) {
    return hybridShadeSurface(albedo, N, emission, sunDir, sunVisibility, skyBaseColor, horizonColor, skyType,
                              rainGradient, sunBrightness, moonBrightness, emissionBrightness, skyLight, 1.0);
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        vec3 sunVisibility,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness) {
    return hybridShadeSurface(albedo, N, emission, sunDir, sunVisibility, skyBaseColor, horizonColor, skyType,
                              rainGradient, sunBrightness, moonBrightness, emissionBrightness, 1.0, 1.0);
}

vec3 hybridShadeSurface(vec3 albedo,
                        vec3 N,
                        float emission,
                        vec3 sunDir,
                        float sunVisibility,
                        vec3 skyBaseColor,
                        vec4 horizonColor,
                        uint skyType,
                        float rainGradient,
                        float sunBrightness,
                        float moonBrightness,
                        float emissionBrightness) {
    return hybridShadeSurface(albedo, N, emission, sunDir, vec3(sunVisibility), skyBaseColor, horizonColor, skyType,
                              rainGradient, sunBrightness, moonBrightness, emissionBrightness);
}

vec3 hybridMaterialDebugColor(uint materialId) {
    if (materialId == 0u) return vec3(0.0);
    if (materialId == 1u) return vec3(0.55, 0.62, 0.70); // solid terrain
    if (materialId == 2u) return vec3(0.22, 0.72, 0.30); // foliage / cutout
    if (materialId == 3u) return vec3(0.15, 0.50, 0.90); // water
    if (materialId == 4u) return vec3(0.55, 0.85, 0.92); // glass / ice / blend
    if (materialId == 5u) return vec3(1.00, 0.78, 0.20); // emissive
    uint h = materialId * 747796405u + 2891336453u;
    return vec3(float((h >> 0u) & 255u), float((h >> 8u) & 255u), float((h >> 16u) & 255u)) / 255.0;
}

// Produces linear HDR visualization color when debugView != HYBRID_DEBUG_OFF.
vec3 hybridDebugVisualize(uint debugView,
                          bool isSky,
                          vec3 albedo,
                          vec3 N,
                          float linearDepth,
                          vec3 sunVis,
                          vec2 motionPx,
                          uint materialId,
                          vec3 directLocal,
                          vec3 clusterDensityColor) {
    if (debugView == HYBRID_DEBUG_ALBEDO) {
        return isSky ? vec3(0.02, 0.03, 0.05) : clamp(albedo, vec3(0.0), vec3(1.0));
    }
    if (debugView == HYBRID_DEBUG_NORMAL) {
        return isSky ? vec3(0.0) : clamp(N * 0.5 + 0.5, vec3(0.0), vec3(1.0));
    }
    if (debugView == HYBRID_DEBUG_DEPTH) {
        return isSky ? vec3(1.0) : vec3(clamp(linearDepth / 96.0, 0.0, 1.0));
    }
    if (debugView == HYBRID_DEBUG_SUN_VIS) {
        return isSky ? vec3(0.12, 0.18, 0.28) : clamp(sunVis, vec3(0.0), vec3(1.0));
    }
    if (debugView == HYBRID_DEBUG_MOTION) {
        vec2 mag = clamp(abs(motionPx) / 16.0, vec2(0.0), vec2(1.0));
        return vec3(mag.x, mag.y, 0.0);
    }
    if (debugView == HYBRID_DEBUG_MATERIAL_ID) {
        return hybridMaterialDebugColor(isSky ? 0u : materialId);
    }
    if (debugView == HYBRID_DEBUG_LOCAL_LIGHT) {
        return isSky ? vec3(0.0) : hybridSanitizeRadiance(directLocal);
    }
    if (debugView == HYBRID_DEBUG_CLUSTER_DENSITY) {
        return isSky ? vec3(0.0) : clamp(clusterDensityColor, vec3(0.0), vec3(1.0));
    }
    return vec3(0.0);
}

vec3 hybridDebugVisualize(uint debugView,
                          bool isSky,
                          vec3 albedo,
                          vec3 N,
                          float linearDepth,
                          vec3 sunVis,
                          vec2 motionPx,
                          uint materialId) {
    return hybridDebugVisualize(debugView, isSky, albedo, N, linearDepth, sunVis, motionPx, materialId, vec3(0.0),
                                vec3(0.0));
}

vec3 hybridDebugVisualize(uint debugView,
                          bool isSky,
                          vec3 albedo,
                          vec3 N,
                          float linearDepth,
                          float sunVis,
                          vec2 motionPx,
                          uint materialId) {
    return hybridDebugVisualize(debugView, isSky, albedo, N, linearDepth, vec3(sunVis), motionPx, materialId);
}

#endif
