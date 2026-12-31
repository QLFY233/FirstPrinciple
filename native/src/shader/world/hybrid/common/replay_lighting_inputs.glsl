layout(set = 0, binding = 0) uniform accelerationStructureEXT uTopLevelAS;
layout(std140, set = 0, binding = 10) uniform LightingUniforms {
    mat4 invViewProj;         // inverse(cameraProjMat * cameraViewMat) -> camera-relative space
    vec4 sunDirAndIrradiance; // xyz = unit vector toward sun, w = sunIrradiance
    vec4 params0;             // x = shadowBias, y = ambientScale, z = exposure, w = DDGI enabled
    vec4 fogColorAndRain;     // rgb = fog/horizon color, a = rainGradient [0..1]
    uvec4 flags;              // x = width, y = height, z = traceSunRays (1 = enabled, 0 = off), w = debugView
    ivec4 cameraCellOrigin;   // xyz = splitCameraHalfCell origin, w = sceneVersion
    vec4 cameraCellFrac;      // xyz = splitCameraHalfCell frac, w = softShadowSunHalfAngleRad (0.0 = hard ref)
} ubo;

layout(std430, set = 0, binding = 11) readonly buffer HybridLightList {
    HybridLocalLight uLocalLights[];
};

layout(std430, set = 0, binding = 12) readonly buffer HybridClusterGrid {
    HybridCluster uClusters[];
};

layout(std140, set = 0, binding = 13) uniform HybridClusterUBOBlock {
    mat4 invUnjitteredProj;
    mat4 rasterView;
    uint gridX;
    uint gridY;
    uint gridZ;
    uint activeLightCount;
    float zNear;
    float zFar;
    float logDepthScale;
    float logDepthBias;
    uint screenWidth;
    uint screenHeight;
    uint maxLocalRaysPerPx;
    uint sceneVersion;
    uint flags;
    uint frameIndex;
    uint visCacheMask;
    uint visCacheMaxAge;
} uCluster;
