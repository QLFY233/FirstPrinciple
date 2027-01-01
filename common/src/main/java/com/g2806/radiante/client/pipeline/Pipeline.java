package com.g2806.radiante.client.pipeline;

import com.g2806.radiante.client.RadianteClient;
import com.g2806.radiante.client.option.Options;
import com.g2806.radiante.client.pipeline.config.AttributeConfig;
import com.g2806.radiante.client.pipeline.config.ImageConfig;

import java.nio.file.Path;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;

import static com.g2806.radiante.client.pipeline.PipelineSettings.*;
import static com.g2806.radiante.client.pipeline.PipelineBuild.*;
import static com.g2806.radiante.client.pipeline.PipelineShaderPack.*;

/**
 * The render pipeline: the modules in use, how their images connect and the values of their attributes, with the
 * settings' way to read and change those values and the build that hands it all to the renderer. Its parts live
 * beside it: which modules a preset is made of in {@link PresetAssembly}, the files it is stored in in
 * {@link PipelineStore}, a module's attributes as the shader pack declares them in {@link ModuleAttributes}, the
 * layout the renderer reads in {@link NativePipelineParams}, and the attribute names in {@link RtAttributes}. The
 * native methods and the classes {@code pipeline.yaml} is made of stay here, where the renderer and the file look
 * for them by name.
 */
public class Pipeline {

    public static Pipeline INSTANCE = new Pipeline();

    /**
     * What assembling a pipeline asks of the game and of the native renderer: which modules this build of the
     * renderer has, what a module says about its attributes, whether DLSS can do Ray Reconstruction, and the
     * language the attributes' names come in. In the game that is the renderer itself; a test puts its own answers
     * here, so the presets and the stored pipeline can be checked without a game or a GPU.
     */
    interface Host {

        boolean hasModule(String name);

        String attributes(String name, String[] attributes, String language);

        boolean rayReconstruction();

        boolean dlssSuperResolution();

        /** Whether this is a phone, or a PC that plays one: the renderer then has Radiante Flux and no other tracer. */
        boolean phone();

        /** Whether the GPU can run Radiante Flux. */
        boolean flux();

        /** Whether the native renderer provides the Radiante Hybrid module. */
        default boolean hybrid() {
            return hasModule(HYBRID_MODULE_NAME);
        }

        /** Whether a shader pack, by its stored path, has a frame for Radiante Flux. */
        boolean packHasFlux(String pack);

        String language();
    }

    static final Host RENDERER = new Host() {
        @Override
        public boolean hasModule(String name) {
            return isNativeModuleAvailable(name)
                && !com.g2806.radiante.client.download.UpscalerDownloads.isModuleRemoved(name);
        }

        @Override
        public String attributes(String name, String[] attributes, String language) {
            return getAttributes(name, attributes, language);
        }

        @Override
        public boolean rayReconstruction() {
            return isRayReconstructionAvailable();
        }

        @Override
        public boolean dlssSuperResolution() {
            return isDlssSuperResolutionAvailable();
        }

        @Override
        public boolean phone() {
            return com.g2806.radiante.client.render.RadianteRenderer.isPhone();
        }

        @Override
        public boolean flux() {
            return isFluxAvailable();
        }

        @Override
        public boolean hybrid() {
            return isNativeModuleAvailable(HYBRID_MODULE_NAME);
        }

        @Override
        public boolean packHasFlux(String pack) {
            return ShaderPackLibrary.hasFluxFrame(pack);
        }

        @Override
        public String language() {
            return ModuleAttributes.getCurrentLanguageCode();
        }
    };

    static Host host = RENDERER;
    public static final String RAY_TRACING_MODULE_NAME = "render_pipeline.module.ray_tracing.name";
    public static final String HYBRID_MODULE_NAME = "render_pipeline.module.hybrid.name";
    public static final String HYBRID_USE_JITTER_ATTR = "render_pipeline.module.hybrid.attribute.use_jitter";
    public static final String HYBRID_SUN_SHADOW_MODE_ATTR =
        "render_pipeline.module.hybrid.attribute.sun_shadow_mode";
    public static final String HYBRID_TRANSPARENT_SUN_SHADOWS_ATTR =
        "render_pipeline.module.hybrid.attribute.transparent_sun_shadows";
    public static final String HYBRID_SOFT_SHADOWS_ATTR =
        "render_pipeline.module.hybrid.attribute.soft_shadows";
    public static final String HYBRID_DDGI_ATTR =
        "render_pipeline.module.hybrid.attribute.ddgi";
    public static final String HYBRID_DDGI_FEEDBACK_ATTR =
        "render_pipeline.module.hybrid.attribute.ddgi_feedback";
    public static final String HYBRID_DDGI_SKY_ASSIST_ATTR =
        "render_pipeline.module.hybrid.attribute.ddgi_sky_assist";
    public static final String HYBRID_DEBUG_VIEW_ATTR =
        "render_pipeline.module.hybrid.attribute.debug_view";
    public static final String HYBRID_CAVE_AMBIENT_BRIGHTNESS_ATTR =
        "render_pipeline.module.hybrid.attribute.cave_ambient_brightness";
    public static final String HYBRID_WATER_EFFECT_STRENGTH_ATTR =
        "render_pipeline.module.hybrid.attribute.water_effect_strength";
    public static final String HYBRID_SUN_SHADOW_RAY_QUERY = "ray_query";
    public static final String HYBRID_SUN_SHADOW_SIMPLE = "simple";
    public static final String HYBRID_SUN_SHADOW_OFF = "off";
    public static final List<String> HYBRID_SUN_SHADOW_MODES = List.of(
        HYBRID_SUN_SHADOW_RAY_QUERY, HYBRID_SUN_SHADOW_SIMPLE, HYBRID_SUN_SHADOW_OFF);
    static final String RAY_TRACING_SHADER_PACK_PATH_ATTRIBUTE = "render_pipeline.module.ray_tracing.attribute.shader_pack_path";
    static final String BUILT_IN_SHADER_PACK_PATH = "shaders/world/ray_tracing/radiante-pt.zip";
    static final String SHADER_PACK_CONFIG_FILE = "configs.json";
    public static final String DLSS_MODULE_NAME = "render_pipeline.module.dlss.name";
    static final String NRD_MODULE_NAME = "render_pipeline.module.nrd.name";
    static final String TEMPORAL_ACCUMULATION_MODULE_NAME = "render_pipeline.module.temporal_accumulation.name";
    public static final String TONE_MAPPING_MODULE_NAME = "render_pipeline.module.tone_mapping.name";
    public static final String POST_RENDER_MODULE_NAME = "render_pipeline.module.post_render.name";
    static Path PIPELINE_CONFIG_PATH = null;
    final List<Module> modules = new ArrayList<>();
    final Map<ImageConfig, List<ImageConfig>> moduleConnections = new HashMap<>();
    private Map<String, ModuleEntry> moduleEntries;

    PipelineMode mode = PipelineMode.PRESET;
    String activePresetName = null;
    /**
     * Whether the modules are put together for Radiante Flux. The choice itself is an attribute of the ray tracing
     * module (TRACER_ATTRIBUTE), but what a preset is made of hangs on it, and it is put together before its modules
     * have their stored values. {@link #followTracer()} keeps the two in step.
     */
    private volatile boolean flux;
    /** Whether the modules are put together for Radiante Hybrid (raster primary visibility + ray-query lighting). */
    private volatile boolean hybrid;
    /** Explicit renderer mode requested by config, UI or automation ("pt", "flux", "hybrid"). */
    private volatile String requestedRenderer = PATH_TRACER;
    /** Renderer mode actually active after capability and pack checks ("pt", "flux", "hybrid"). */
    private volatile String activeRenderer = PATH_TRACER;
    /** Non-empty machine-readable reason when activeRenderer fell back from requestedRenderer. */
    private volatile String fallbackReason = "";
    /**
     * Runtime attributes changed since the last build, by name, for pushRuntimeChanges to hand to the renderer.
     * Names rather than the attributes themselves: every build replaces the attribute lists.
     */
    final Map<String, String> pendingRuntimeChanges = new LinkedHashMap<>();
    /** Something changed since the last build that only a build applies (see takeStructuralChange). */
    boolean structuralChange;

    private Pipeline() {
    }

    public static void initFolderPath(Path folderPath) {
        PIPELINE_CONFIG_PATH = folderPath.resolve("pipeline.yaml");
        PipelineStore.migrateRenamedPack(folderPath);
        PipelineStore.migrateBuiltInPixelLight();
        ShaderPackLibrary.recoverFromCrashedTrial(folderPath, PIPELINE_CONFIG_PATH);
    }

    public static void reloadAllModuleEntries() {
        try {
            INSTANCE.moduleEntries = ModuleEntry.loadAllModuleEntries();
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
    }

    public static void clear() {
        INSTANCE.modules.clear();
        INSTANCE.moduleConnections.clear();
    }

    public static Module addModule(String name) {
        if (!isModuleAvailable(name)) {
            throw new RuntimeException("Module with name " + name + " is not available.");
        }

        ModuleEntry moduleEntry = INSTANCE.moduleEntries.get(name);
        if (moduleEntry == null) {
            throw new RuntimeException("Module with name " + name + " not found.");
        }

        Module module = moduleEntry.loadModule();
        if (module == null) {
            throw new RuntimeException("Module with name " + name + " not found.");
        }
        ModuleAttributes.getModuleAttributes(module);
        INSTANCE.modules.add(module);

        return module;
    }

    public static boolean isModuleAvailable(String moduleName) {
        if (moduleName == null || moduleName.isEmpty()) {
            return false;
        }
        if (INSTANCE.moduleEntries == null || !INSTANCE.moduleEntries.containsKey(moduleName)) {
            return false;
        }
        return host.hasModule(moduleName);
    }

    static boolean areModulesAvailable(String... moduleNames) {
        if (moduleNames == null || moduleNames.length == 0) {
            return false;
        }
        for (String moduleName : moduleNames) {
            if (!isModuleAvailable(moduleName)) {
                return false;
            }
        }
        return true;
    }

    public static final String FLUX = "flux";
    public static final String PATH_TRACER = "pt";
    public static final String HYBRID = "hybrid";

    /** Whether the renderer can draw with Radiante Flux here. On a phone it draws with nothing else. */
    public static boolean fluxAvailable() {
        if (host.phone()) {
            return true;
        }
        try {
            return host.flux();
        } catch (UnsatisfiedLinkError olderRenderer) {
            return false;
        }
    }

    /** Whether the renderer can draw with Radiante Hybrid here (desktop with the native Hybrid module available). */
    public static boolean hybridAvailable() {
        if (host.phone()) {
            return false;
        }
        if (INSTANCE.moduleEntries == null || !INSTANCE.moduleEntries.containsKey(HYBRID_MODULE_NAME)) {
            return false;
        }
        try {
            return host.hybrid() && host.hasModule(HYBRID_MODULE_NAME);
        } catch (UnsatisfiedLinkError olderRenderer) {
            return false;
        }
    }

    /** Whether Radiante Flux draws the pipeline as it is put together now. */
    public static boolean usesFlux() {
        return (INSTANCE.flux && !INSTANCE.hybrid) || host.phone();
    }

    /** Whether Radiante Hybrid draws the pipeline as it is put together now. */
    public static boolean usesHybrid() {
        return INSTANCE.hybrid && !host.phone();
    }

    /** Whether Hybrid is the renderer requested, even if it had to fall back. */
    public static boolean hybridChosen() {
        return HYBRID.equals(INSTANCE.requestedRenderer);
    }

    /** The renderer mode requested ("pt", "flux", or "hybrid"). */
    public static String requestedRenderer() {
        return INSTANCE.requestedRenderer;
    }

    /** The renderer mode active after capability and shader-pack checks ("pt", "flux", or "hybrid"). */
    public static String activeRenderer() {
        return INSTANCE.activeRenderer;
    }

    /** Empty when activeRenderer matches requestedRenderer; otherwise the reason for falling back. */
    public static String fallbackReason() {
        return INSTANCE.fallbackReason;
    }

    /** Whether Flux is the tracer chosen, although it may not draw: see {@link #fluxDraws}. */
    public static boolean fluxChosen() {
        if (HYBRID.equals(INSTANCE.requestedRenderer)) {
            return false;
        }
        AttributeConfig tracer = findAttribute(getRayTracingModule(), RtAttributes.TRACER_ATTRIBUTE);
        return tracer != null && FLUX.equals(tracer.value);
    }

    /**
     * Whether Flux draws with this choice and this shader pack: chosen, on a GPU that can, with a pack that has a frame
     * for it. The renderer decides the same way, and draws with the path tracer otherwise.
     */
    public static boolean fluxDraws(boolean chosen, String pack) {
        return host.phone() || chosen && fluxAvailable() && host.packHasFlux(pack);
    }

    /** Normalises a renderer name into one of {@link #PATH_TRACER}, {@link #FLUX}, or {@link #HYBRID}. */
    static String normaliseRenderer(String renderer) {
        if (HYBRID.equalsIgnoreCase(renderer)) {
            return HYBRID;
        }
        if (FLUX.equalsIgnoreCase(renderer)) {
            return FLUX;
        }
        return PATH_TRACER;
    }

    /**
     * Resolves {@code requested} against GPU/module availability and the active shader pack, updating
     * {@code requestedRenderer}, {@code activeRenderer}, {@code fallbackReason}, {@code hybrid}, and {@code flux},
     * and logging whenever the renderer state changes or falls back.
     */
    static void applyRendererSelection(String requested, String pack) {
        String norm = normaliseRenderer(requested);
        String active;
        String reason;
        if (host.phone()) {
            active = FLUX;
            reason = FLUX.equals(norm) ? "" : "phone_flux_only";
        } else if (HYBRID.equals(norm)) {
            if (hybridAvailable()) {
                active = HYBRID;
                reason = "";
            } else {
                active = PATH_TRACER;
                reason = "hybrid_module_unavailable";
            }
        } else if (FLUX.equals(norm)) {
            if (fluxDraws(true, pack)) {
                active = FLUX;
                reason = "";
            } else if (!fluxAvailable()) {
                active = PATH_TRACER;
                reason = "flux_unavailable";
            } else {
                active = PATH_TRACER;
                reason = "pack_without_flux";
            }
        } else {
            active = PATH_TRACER;
            reason = "";
        }

        String prevRequested = INSTANCE.requestedRenderer;
        String prevActive = INSTANCE.activeRenderer;
        String prevFallback = INSTANCE.fallbackReason;
        INSTANCE.requestedRenderer = norm;
        INSTANCE.activeRenderer = active;
        INSTANCE.fallbackReason = reason;
        INSTANCE.hybrid = HYBRID.equals(active);
        INSTANCE.flux = FLUX.equals(active);

        if (!Objects.equals(prevRequested, norm) || !Objects.equals(prevActive, active)
                || !Objects.equals(prevFallback, reason)) {
            if (!reason.isEmpty()) {
                RadianteClient.LOGGER.warn("Renderer mode changed: requested={} active={} fallback={}",
                    norm, active, reason);
            } else {
                RadianteClient.LOGGER.info("Renderer mode changed: requested={} active={} fallback=none",
                    norm, active);
            }
        }
    }

    /**
     * Switches the active renderer mode ("pt", "flux", or "hybrid") and assembles the preset for it, keeping shared
     * module settings as {@link #switchToPresetMode} does. The caller builds it.
     */
    public static void switchRenderer(String renderer, String presetName) {
        String norm = normaliseRenderer(renderer);
        String pack = shaderPackPath();
        applyRendererSelection(norm, pack);
        if (!INSTANCE.hybrid) {
            setModuleValue(RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE,
                FLUX.equals(INSTANCE.requestedRenderer) ? FLUX : PATH_TRACER);
        }
        switchToPresetMode(presetName);
        if (!INSTANCE.hybrid) {
            // Ensure the ray tracing module carries the requested PT/Flux tracer even when returning from Hybrid
            // (where carry-over had no ray tracing module and stored overrides could hold an older tracer value).
            AttributeConfig tracer = findAttribute(getRayTracingModule(), RtAttributes.TRACER_ATTRIBUTE);
            if (tracer != null) {
                tracer.value = FLUX.equals(INSTANCE.requestedRenderer) ? FLUX : PATH_TRACER;
            }
        }
    }

    /**
     * Chooses the tracer and puts the preset together for it, keeping the settings as {@link #switchToPresetMode} does:
     * Flux cleans its own light, so its pipelines have no NRD. The caller builds it.
     */
    public static void switchTracer(boolean toFlux, String presetName) {
        switchRenderer(toFlux ? FLUX : PATH_TRACER, presetName);
    }

    /**
     * Puts the preset together anew when it is not the one for the renderer that is going to draw: the tracer came
     * with a settings code, another shader pack was chosen that has no frame for Flux, or Hybrid availability changed.
     * Every module keeps the values it has, the ones not saved yet too. A pipeline of the player's own is left as it
     * is.
     */
    static void followTracer() {
        boolean wasHybrid = usesHybrid();
        boolean wasFlux = usesFlux();
        if (HYBRID.equals(INSTANCE.requestedRenderer)) {
            applyRendererSelection(HYBRID, shaderPackPath());
            if (usesHybrid() == wasHybrid && usesFlux() == wasFlux) {
                return;
            }
        } else {
            boolean chosen = fluxChosen();
            applyRendererSelection(chosen ? FLUX : PATH_TRACER, shaderPackPath());
            if (usesHybrid() == wasHybrid && usesFlux() == wasFlux) {
                return;
            }
        }
        Presets active = Presets.byKey(INSTANCE.activePresetName);
        if (INSTANCE.mode != PipelineMode.PRESET || active == null) {
            return;
        }
        List<Module> before = new ArrayList<>(INSTANCE.modules);
        // Ray Reconstruction stays as it was: trying a pack Flux cannot draw, and going back, turned it off.
        String nextPreset = isPresetAvailable(active.key) ? active.key
            : usesHybrid() ? getBestAvailablePresetName() : byDefault(active, usesFlux()).key;
        assemblePreset(nextPreset);
        for (Module module : INSTANCE.modules) {
            for (Module old : before) {
                if (Objects.equals(module.name, old.name)) {
                    module.takeSettingsOf(old);
                }
            }
        }
        normaliseRayReconstruction();
        String rendererLabel = usesHybrid() ? "Radiante Hybrid" : usesFlux() ? "Radiante Flux" : "Radiante PT";
        RadianteClient.LOGGER.info("The world is drawn by {} now: {}", rendererLabel, INSTANCE.activePresetName);
    }

    /**
     * The preset that stands for an upscaler before anyone chose about Ray Reconstruction: with it for the path tracer,
     * whose light it cleans best, and without it for Flux, which cleans its own, unless the GPU's DLSS can do nothing
     * else (the graphics driver's own).
     */
    public static Presets byDefault(Presets preset, boolean withFlux) {
        if (!preset.usesDlss()) {
            return preset;
        }
        boolean superResolution = isPresetAvailable(Presets.RT_NRD_DLSS.key, withFlux);
        return superResolution && (withFlux || !isPresetAvailable(Presets.RT_DLSSRR.key, false))
            ? Presets.RT_NRD_DLSS : Presets.RT_DLSSRR;
    }

    public static boolean isPresetAvailable(String presetName) {
        if (usesHybrid()) {
            return isHybridPresetAvailable(presetName);
        }
        return isPresetAvailable(presetName, usesFlux());
    }

    /**
     * Whether a preset can run here with Radiante Hybrid. DLSS checks the two NGX features independently.
     */
    public static boolean isHybridPresetAvailable(String presetName) {
        if (host.phone() || !hybridAvailable()) {
            return false;
        }
        Presets preset = Presets.byKey(presetName);
        if (preset == null || preset == Presets.RT_GSR) {
            return false;
        }
        String upscaler = PresetAssembly.upscalerOf(preset);
        if (!areModulesAvailable(HYBRID_MODULE_NAME, TONE_MAPPING_MODULE_NAME, POST_RENDER_MODULE_NAME)
                || (upscaler != null && !isModuleAvailable(upscaler))) {
            return false;
        }
        try {
            // Older PT renderers assumed RR when the capability query was missing. Hybrid needs a positive answer.
            return (preset != Presets.RT_DLSSRR || host.rayReconstruction())
                && (preset != Presets.RT_NRD_DLSS || host.dlssSuperResolution());
        } catch (UnsatisfiedLinkError olderRenderer) {
            return false;
        }
    }

    /** Whether a preset can run here with that tracer. Those of Flux are the same without NRD: it cleans its own light. */
    public static boolean isPresetAvailable(String presetName, boolean withFlux) {
        // Where there is nothing but ray queries the renderer has no DLSS, XeSS or NRD either.
        if (host.phone() != Objects.equals(presetName, Presets.RT_GSR.key)) {
            return false;
        }
        if (withFlux && !host.phone()) {
            Presets preset = Presets.byKey(presetName);
            String upscaler = preset == null ? null : PresetAssembly.upscalerOf(preset);
            return preset != null
                    && areModulesAvailable(RAY_TRACING_MODULE_NAME, TONE_MAPPING_MODULE_NAME, POST_RENDER_MODULE_NAME)
                    && (upscaler == null || isModuleAvailable(upscaler))
                    && (preset != Presets.RT_DLSSRR || rayReconstructionAvailable())
                    && (preset != Presets.RT_NRD_DLSS || host.dlssSuperResolution());
        }
        if (Objects.equals(presetName, Presets.RT_GSR.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    FSR_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME);
        }

        if (Objects.equals(presetName, Presets.RT_DLSSRR.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    DLSS_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME)
                    && rayReconstructionAvailable();
        }

        if (Objects.equals(presetName, Presets.RT_NRD.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    NRD_MODULE_NAME,
                    TEMPORAL_ACCUMULATION_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME);
        }

        if (Objects.equals(presetName, Presets.RT_NRD_FSR.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    NRD_MODULE_NAME,
                    FSR_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME);
        }

        if (Objects.equals(presetName, Presets.RT_NRD_XESS.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    NRD_MODULE_NAME,
                    XESS_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME);
        }

        if (Objects.equals(presetName, Presets.RT_NRD_DLSS.key)) {
            return areModulesAvailable(
                    RAY_TRACING_MODULE_NAME,
                    NRD_MODULE_NAME,
                    DLSS_MODULE_NAME,
                    TONE_MAPPING_MODULE_NAME,
                    POST_RENDER_MODULE_NAME)
                    && host.dlssSuperResolution();
        }

        return false;
    }

    /**
     * Whether DLSS can run Ray Reconstruction on this GPU. NGX may offer super resolution alone (an old driver, a GPU it
     * does not support Ray Reconstruction on), and the Ray Reconstruction pipeline then drew nothing at all.
     */
    static boolean rayReconstructionAvailable() {
        try {
            return host.rayReconstruction();
        } catch (UnsatisfiedLinkError olderRenderer) {
            // A renderer from before the question: DLSS meant Ray Reconstruction then.
            return true;
        }
    }

    /** Whether the GPU can run Radiante Flux: ray queries, and as many descriptor sets at once as its passes bind. */
    public static native boolean isFluxAvailable();

    /** Whether DLSS Ray Reconstruction denoises the picture now, in place of NRD or a shader pack's own denoiser. */
    public static boolean usesRayReconstruction() {
        return Objects.equals(INSTANCE.getActivePresetName(), Presets.RT_DLSSRR.key);
    }

    public static native boolean isRayReconstructionAvailable();

    /** Whether DLSS can upscale without Ray Reconstruction: a graphics driver may bring Ray Reconstruction alone. */
    public static native boolean isDlssSuperResolutionAvailable();

    /** Which DLSS the renderer starts: the graphics driver's own, where it has one, or the downloaded one. */
    public static native void useDriverDlss(boolean use);

    /** The version of the DLSS that came with the graphics driver, or an empty text without one. */
    public static native String driverDlssVersion();

    /**
     * The pipeline for a GPU without Ray Reconstruction (RT_DLSSRR is the default where it runs): NRD with the best
     * upscaler there is. DLSS super resolution where NGX offers it without Ray Reconstruction; XeSS before FSR on an
     * Intel GPU, which runs it on its matrix units; FSR before XeSS everywhere else; NRD alone without any of them.
     */
    static String getBestAvailablePresetName() {
        if (isPresetAvailable(Presets.RT_GSR.key)) {
            return Presets.RT_GSR.key;
        }
        if (isPresetAvailable(Presets.RT_NRD_DLSS.key)) {
            return Presets.RT_NRD_DLSS.key;
        }
        if (!usesHybrid() && isPresetAvailable(Presets.RT_DLSSRR.key)) {
            // The driver's DLSS: Ray Reconstruction is all it has.
            return Presets.RT_DLSSRR.key;
        }
        if (com.g2806.radiante.client.render.RadianteRenderer.isIntelGpu()
                && isPresetAvailable(Presets.RT_NRD_XESS.key)) {
            return Presets.RT_NRD_XESS.key;
        }
        if (isPresetAvailable(Presets.RT_NRD_FSR.key)) {
            return Presets.RT_NRD_FSR.key;
        }
        if (isPresetAvailable(Presets.RT_NRD_XESS.key)) {
            return Presets.RT_NRD_XESS.key;
        }
        if (isPresetAvailable(Presets.RT_NRD.key)) {
            return Presets.RT_NRD.key;
        }
        return null;
    }

    static void assembleBestAvailablePreset(String reason) {
        String fallbackPresetName = getBestAvailablePresetName();
        if (fallbackPresetName == null) {
            throw new RuntimeException("No compatible preset is available.");
        }

        if (reason != null && !reason.isEmpty()) {
            RadianteClient.LOGGER.warn(reason + " Fallback preset: " + fallbackPresetName);
        }
        PresetAssembly.assemblePresetByKeyInternal(fallbackPresetName);
    }

    public static void connect(ImageConfig src, ImageConfig dst) {
        if (!Objects.equals(src.format, dst.format)) {
            throw new RuntimeException(
                    "Connected format does not match: " + src.format + " != " + dst.format);
        }
        if (!INSTANCE.moduleConnections.containsKey(src)) {
            INSTANCE.moduleConnections.put(src, new ArrayList<>());
        }
        INSTANCE.moduleConnections.get(src).add(dst);
    }

    public static void connectOutput(ImageConfig src) {
        if (!Objects.equals(src.format, "R8G8B8A8_UNORM")
                && !Objects.equals(src.format, "R16G16B16A16_SFLOAT")) {
            throw new RuntimeException("Invalid output format.");
        }
        src.finalOutput = true;
    }

    static AttributeConfig findAttribute(Module module, String name) {
        if (module == null || module.attributeConfigs == null) {
            return null;
        }
        for (AttributeConfig attributeConfig : module.attributeConfigs) {
            if (attributeConfig != null && Objects.equals(attributeConfig.name, name)) {
                return attributeConfig;
            }
        }
        return null;
    }

    public static Module getRayTracingModule() {
        for (Module module : INSTANCE.modules) {
            if (module != null && Objects.equals(module.name, RAY_TRACING_MODULE_NAME)) {
                return module;
            }
        }
        return null;
    }

    public static Module getHybridModule() {
        for (Module module : INSTANCE.modules) {
            if (module != null && Objects.equals(module.name, HYBRID_MODULE_NAME)) {
                return module;
            }
        }
        return null;
    }

    public static void assembleDefault() {
        String defaultPresetName = processPresetName(null);
        if (defaultPresetName == null) {
            assembleBestAvailablePreset("Default preset is unavailable.");
            return;
        }
        PresetAssembly.assemblePresetByKeyInternal(defaultPresetName);
    }

    public static void assembleNRDFSR() {
        if (!isPresetAvailable(Presets.RT_NRD_FSR.key)) {
            assembleBestAvailablePreset("NRD+FSR preset is unavailable.");
            return;
        }
        PresetAssembly.assemblePresetByKeyInternal(Presets.RT_NRD_FSR.key);
    }

    public static native void buildNative(long params);

    public static native void collectNativeModules();

    public static native boolean isNativeModuleAvailable(String name);

    /** Makes the module of an upscaler that was just downloaded available; false when only a restart can. */
    public static native boolean enableUpscalerNative(String name);

    public static native String getAttributes(String name, String[] attributes, String language);

    /**
     * Loads and compiles a shader pack as a build would, without touching the running pipeline: its configs.json,
     * the pack staged over its base, and every shader of both stages with these ray tracing attributes (name, value,
     * name, value...). It works in folders of its own, so it may run on any thread while frames are drawn. JSON:
     * {@code {"ok": bool, "error": text, "errors": [text], "shaders": n, "compiled": n}}.
     */
    public static native String validateShaderPackNative(String packPath, String[] attributes, String language);

    /**
     * The ray tracing module's attributes as {@link #validateShaderPackNative} takes them, with {@code packPath} as the
     * pack: the values in use when that is the active pack, else the module's own settings (the pack's attributes then
     * get their defaults). Reads the pipeline, so call it on the client thread.
     */
    public static String[] shaderPackValidationAttributes(String packPath) {
        Module module = getRayTracingModule();
        boolean active = ShaderPackLibrary.samePack(packPath, shaderPackPath());
        List<AttributeConfig> source = module == null ? List.of()
            : active || module.staticAttributeConfigs == null ? module.attributeConfigs : module.staticAttributeConfigs;
        List<String> values = new ArrayList<>();
        if (source != null) {
            for (AttributeConfig attribute : source) {
                if (attribute == null || attribute.name == null
                    || attribute.name.equals(RAY_TRACING_SHADER_PACK_PATH_ATTRIBUTE)) {
                    continue;
                }
                String value = active ? PipelineBuild.valueForBuild(attribute) : attribute.value;
                values.add(attribute.name);
                values.add(value != null ? value : "");
            }
        }
        values.add(RAY_TRACING_SHADER_PACK_PATH_ATTRIBUTE);
        values.add(packPath);
        if (active && debugViewShown()) {
            values.add(DEBUG_VIEW_ATTRIBUTE);
            values.add(debugView);
        }
        return values.toArray(String[]::new);
    }

    /** The language code the renderer reads pack names in, for {@link #validateShaderPackNative}. */
    public static String languageCode() {
        return ModuleAttributes.getCurrentLanguageCode();
    }

    /**
     * Asks for the pipeline to be built again although no value changed: the active folder pack's files did
     * ({@code ShaderPackHotReload}). {@link #build()} reads the pack afresh.
     */
    public static void requestRebuild() {
        INSTANCE.structuralChange = true;
    }

    /**
     * Shows a debug view as the picture instead of the lit world: one the shader pack lists in its configs.json
     * ({@code debug_views}), such as Radiante PT's guide images ("albedo", "normal"...), which packs that extend it
     * inherit. Not saved: a session's debugging never outlives it. The renderer reads it as an attribute of the ray
     * tracing module that no file lists.
     */
    public static final String DEBUG_VIEW_ATTRIBUTE = "render_pipeline.module.ray_tracing.attribute.debug_view";
    public static final String DEBUG_VIEW_OFF = "off";
    static String debugView = DEBUG_VIEW_OFF;
    /** The active pack's debug views, as the renderer read them from it at the last build. */
    static volatile List<String> shaderPackDebugViews = List.of();

    public static String debugView() {
        return debugView;
    }

    /** Sets the debug view; true when it changed, which takes a build. */
    public static boolean setDebugView(String view) {
        String value = view == null || view.isBlank() ? DEBUG_VIEW_OFF : view;
        if (value.equals(debugView)) {
            return false;
        }
        logSettingChange(DEBUG_VIEW_ATTRIBUTE, debugView, value);
        debugView = value;
        INSTANCE.structuralChange = true;
        return true;
    }

    /** Whether a view is chosen that the tracer in use has. One it has not would leave the picture black. */
    static boolean debugViewShown() {
        return !DEBUG_VIEW_OFF.equals(debugView) && !(usesFlux() && FluxSettings.hasNoView(debugView));
    }

    /** Every view {@link #setDebugView} takes for the active pack and the tracer in use, in the pack's order. */
    public static List<String> availableDebugViews() {
        return usesFlux() ? shaderPackDebugViews.stream().filter(view -> !FluxSettings.hasNoView(view)).toList()
            : shaderPackDebugViews;
    }

    /**
     * Sets a runtime attribute in the running renderer, from the next frame. False when it was not applied (no
     * pipeline yet, or the attribute is compiled into the shader pack): the value then needs a full build.
     */
    public static native boolean setRuntimeAttribute(String name, String value);

    /**
     * Starts compiling, in the background, the shaders and ray tracing pipelines the described pipeline will need
     * (the same block {@link #buildNative(long)} takes), while frames keep using the current pipeline. False when
     * there is nothing it can warm (no ray tracing pipeline running, another shader pack, SHaRC switched).
     */
    public static native boolean prewarmNative(long params);

    /**
     * Writes the newest prewarm's state into {@code out} (length 5): {@link #PREWARM_IDLE} and the other states, then
     * shaders compiled, shaders to compile, pipelines built and pipelines to build.
     */
    public static native void prewarmStatus(int[] out);

    /** GPU time of the world pipeline over the last 60 frames, with its main stages; empty before the first. */
    public static native String gpuStats();

    /** TLAS instances, entity BLAS built last frame, the renderer's device memory used and its budget in MB. */
    public static native long[] sceneStats();

    public static final int PREWARM_IDLE = 0;
    public static final int PREWARM_RUNNING = 1;
    public static final int PREWARM_DONE = 2;
    public static final int PREWARM_FAILED = 3;
    public static final int PREWARM_CANCELLED = 4;

    public static void getModuleAttributes() {
        for (Module module : INSTANCE.modules) {
            ModuleAttributes.getModuleAttributes(module);
        }
    }

    public String getActivePresetName() {
        return activePresetName;
    }

    /** Assembles a preset, keeping the module settings it shares with the current one; the caller builds it. */
    public static void switchToPresetMode(String presetName) {
        List<PresetStoredModule> carryOverModules = PipelineStore.capturePresetModules();

        INSTANCE.mode = PipelineMode.PRESET;
        assemblePreset(processPresetName(presetName));

        PipelineConfigStorage storage = PipelineStore.loadConfigStorage();
        if (storage != null && Objects.equals(storage.mode, PipelineMode.PRESET.name())
                && Objects.equals(storage.presetName, INSTANCE.activePresetName)) {
            PipelineStore.applyPresetModuleOverrides(storage.presetModules);
            normaliseRayReconstruction();
        }

        PipelineStore.applyPresetModuleOverrides(carryOverModules);
        normaliseRayReconstruction();
    }

    public static void assemblePreset(String presetName) {
        String processedPresetName = processPresetName(presetName);
        if (processedPresetName == null) {
            assembleBestAvailablePreset("Requested preset is unavailable.");
            return;
        }

        PresetAssembly.assemblePresetByKeyInternal(processedPresetName);
    }

    public static String processPresetName(String presetName) {
        String requestedPresetName = presetName;
        if (requestedPresetName == null || requestedPresetName.isEmpty()) {
            requestedPresetName = usesHybrid() ? getBestAvailablePresetName()
                : byDefault(Presets.RT_DLSSRR, usesFlux()).key;
        }

        // Checked against the enum rather than a hand written list: a preset missing from that list was silently
        // rewritten to DLSS_RR, which is how a newly added one looks like it was never selected at all.
        boolean known = false;
        for (Presets preset : Presets.values()) {
            if (Objects.equals(requestedPresetName, preset.key)) {
                known = true;
                break;
            }
        }
        if (!known) {
            requestedPresetName = usesHybrid() ? getBestAvailablePresetName()
                : byDefault(Presets.RT_DLSSRR, usesFlux()).key;
        }

        if (requestedPresetName != null && isPresetAvailable(requestedPresetName)) {
            return requestedPresetName;
        }

        String fallback = getBestAvailablePresetName();
        if (usesHybrid() && (Presets.RT_DLSSRR.key.equals(requestedPresetName)
                || Presets.RT_NRD_DLSS.key.equals(requestedPresetName))) {
            RadianteClient.LOGGER.warn("Hybrid preset {} unavailable, using {}", requestedPresetName, fallback);
        }
        return fallback;
    }

    /**
     * Which NGX feature the DLSS module creates is decided by the preset, not by the player and not by whatever a
     * previous pipeline happened to save. Stored attribute overrides are applied after a preset is assembled, so
     * without this a pipeline saved under ray reconstruction would drag it into the preset that must not have it -
     * DLSS would then denoise a picture NRD had already cleaned.
     */
    static void normaliseRayReconstruction() {
        boolean wanted = Objects.equals(Presets.RT_DLSSRR.key, INSTANCE.activePresetName);
        for (Module module : INSTANCE.modules) {
            if (module != null && Objects.equals(module.name, DLSS_MODULE_NAME)) {
                setRayReconstructionOn(module, wanted);
            }
        }
    }

    public static void savePipeline() {
        PipelineStore.savePipeline();
    }

    /**
     * Raised whenever a release changes the defaults of stored pipeline or shader pack settings (the tuning towards
     * Bedrock RTX, for one). Settings saved under an older one are forgotten once, so an update brings the new
     * defaults instead of the values a previous version wrote down; see Options.settingsDefaultsVersion.
     */
    public static final int SETTINGS_DEFAULTS_VERSION = 3;

    /** The entry of STORED_DEFAULT_CHANGES that is a whole Light Style (PipelineStore.moveStoredLightStyle). */
    private static final String LIGHT_STYLE_CHANGE = "light_style";

    /**
     * Single shader pack settings whose default a release changed, each with the old default and the new one, in the
     * order they changed. A shader pack's settings file holds every value, the defaults too, so a new default reached
     * no one who had played before: a value stored at the old default is moved to the new one, once
     * (Options.storedDefaultChanges); one the player chose stays.
     */
    private static final String[][] STORED_DEFAULT_CHANGES = {
        // The rain's marks gone within half a minute of the rain, not three.
        {"render_pipeline.module.ray_tracing.attribute.rain_drying_time", "180.0", "30.0"},
        // The veil the light shafts lay over the first blocks by day, a third thinner.
        {"render_pipeline.module.ray_tracing.attribute.light_shafts", "0.015", "0.01"},
        // Balanced is the default Light Style, not Cinematic: five values that only mean it together.
        {LIGHT_STYLE_CHANGE},
        // The same veil thinner again, by two fifths: it still showed on a clear day.
        {"render_pipeline.module.ray_tracing.attribute.light_shafts", "0.01", "0.006"},
    };

    /** Forgets settings stored under older defaults, once; called before the pipeline is first loaded. */
    public static void migrateStoredDefaults() {
        boolean changed = false;
        if (Options.settingsDefaultsVersion < SETTINGS_DEFAULTS_VERSION) {
            PipelineStore.forgetStoredSettings();
            Options.settingsDefaultsVersion = SETTINGS_DEFAULTS_VERSION;
            changed = true;
        }
        for (int i = Math.max(Options.storedDefaultChanges, 0); i < STORED_DEFAULT_CHANGES.length; i++) {
            String[] change = STORED_DEFAULT_CHANGES[i];
            if (change[0].equals(LIGHT_STYLE_CHANGE)) {
                PipelineStore.moveStoredLightStyle();
            } else {
                PipelineStore.replaceStoredDefault(change[0], change[1], change[2]);
            }
            changed = true;
        }
        if (Options.storedDefaultChanges != STORED_DEFAULT_CHANGES.length) {
            Options.storedDefaultChanges = STORED_DEFAULT_CHANGES.length;
            changed = true;
        }
        if (changed) {
            Options.overwriteConfig();
        }
    }

    /** Every pipeline and shader pack setting back to a fresh install's, and the pipeline rebuilt with them. */
    public static void resetToDefaults() {
        PipelineStore.forgetStoredSettings();
        loadPipeline();
    }

    public static void loadPipeline() {
        if (com.g2806.radiante.client.render.GpuCrashGuard.safeMode()) {
            // The GPU was lost in the sessions before: a fresh install's pipeline, on the built-in pack at its
            // defaults (PipelineShaderPack.settingsFileOf names no settings file now), without frame generation. Not
            // a plainer preset: its shaders are not in the bundle compiled with Radiante, and building them held the
            // first safe start for minutes with nothing on screen, much like the hang it stands in for.
            INSTANCE.mode = PipelineMode.PRESET;
            applyRendererSelection(PATH_TRACER, null);
            assembleDefault();
            build();
            return;
        }
        PipelineConfigStorage storage = PipelineStore.loadConfigStorage();
        // Before anything is put together: it says what a preset is made of, and which ones there are.
        String storedRenderer = storage == null ? null : storage.renderer;
        boolean storedFluxAttr = FLUX.equals(
            PipelineStore.storedValue(storage, RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE));
        String requested = HYBRID.equalsIgnoreCase(storedRenderer) ? HYBRID
            : (FLUX.equalsIgnoreCase(storedRenderer) || (storedRenderer == null && storedFluxAttr)) ? FLUX
            : PATH_TRACER;
        applyRendererSelection(requested,
            PipelineStore.storedValue(storage, RAY_TRACING_MODULE_NAME, RAY_TRACING_SHADER_PACK_PATH_ATTRIBUTE));

        if (storage == null) {
            INSTANCE.mode = PipelineMode.PRESET;
            assembleDefault();
            savePipeline();
            return;
        }

        PipelineMode loadedMode = PipelineMode.fromString(storage.mode);
        INSTANCE.mode = loadedMode;
        if (storage.presetName != null && !storage.presetName.isEmpty()) {
            INSTANCE.activePresetName = processPresetName(storage.presetName);
        }

        if (loadedMode == PipelineMode.PRESET) {
            assemblePreset(INSTANCE.activePresetName);
            PipelineStore.applyPresetModuleOverrides(storage.presetModules);
            normaliseRayReconstruction();
            build();
            return;
        }

        if (storage.pipeline != null) {
            PipelineStore.applyPipelineStorage(storage.pipeline);
            build();
            return;
        }

        // fallback
        assembleDefault();
        build();
    }
    public enum PipelineMode {
        PIPELINE,
        PRESET;

        static PipelineMode fromString(String s) {
            if (s == null) {
                return PRESET;
            }
            try {
                return PipelineMode.valueOf(s.toUpperCase(Locale.ROOT));
            } catch (Exception ignored) {
                return PRESET;
            }
        }
    }

    public static class PipelineConfigStorage {
        // new format
        public String mode;
        public String presetName;
        public String renderer;
        public PipelineStorage pipeline;
        public List<PresetStoredModule> presetModules;

        public List<StoredModule> modules;
        public List<StoredConnection> moduleConnections;
        public String finalOutputModuleId;
        public String finalOutputImageName;

        void migrateLegacyFields() {
            if (pipeline != null) {
                return;
            }
            if (modules == null || modules.isEmpty()) {
                return;
            }

            PipelineStorage ps = new PipelineStorage();
            ps.modules = modules;
            ps.moduleConnections = moduleConnections != null ? moduleConnections : new ArrayList<>();
            ps.finalOutputModuleId = finalOutputModuleId;
            ps.finalOutputImageName = finalOutputImageName;

            pipeline = ps;

            // default mode for legacy, pipeline
            if (mode == null) {
                mode = "PIPELINE";
            }
        }
    }

    public static class PresetStoredModule {
        public String entryName;
        public List<StoredAttribute> attributes;
    }

    public static class PipelineStorage {
        public List<StoredModule> modules;
        public List<StoredConnection> moduleConnections;
        public String finalOutputModuleId;
        public String finalOutputImageName;
    }

    public static class StoredModule {
        public String id;
        public String entryName;
        public double x;
        public double y;
        public List<StoredAttribute> attributes;
    }

    public static class StoredAttribute {
        public String type;
        public String name;
        public String value;
    }

    public static class StoredConnection {
        public String srcModuleId;
        public String srcImageName;
        public String dstModuleId;
        public String dstImageName;
    }
}
