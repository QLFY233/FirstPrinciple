package com.g2806.radiante.client.pipeline;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import com.g2806.radiante.client.RadianteClient;
import com.g2806.radiante.client.option.SettingsCode;
import com.g2806.radiante.client.pipeline.config.AttributeConfig;
import com.g2806.radiante.client.pipeline.config.ImageConfig;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Base64;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.stream.Stream;
import java.util.zip.Deflater;
import java.util.zip.DeflaterOutputStream;
import org.junit.jupiter.api.AfterAll;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.BeforeAll;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

/**
 * Each preset is put together by hand in {@link PresetAssembly}: which modules, and which image of one goes into
 * which image of the next, by name. A name that no longer exists in a module's YAML, two sources for one input or an
 * input left without one only showed when the game built that pipeline. This assembles every preset from the modules'
 * shipped YAML, with a renderer that has every module, and checks the result holds together.
 */
class PresetAssemblyTest {

    @TempDir
    static Path folder;

    private static Path folderBefore;
    private static boolean superResolution = true;
    private static boolean onAPhone;
    private static boolean rayReconstruction = true;
    private static boolean nrd = true;
    private static boolean hybrid = true;
    /** What a shader pack answers for its attributes, as the renderer's JSON; null for none. */
    private static String packAttributes;

    @BeforeAll
    static void aRendererWithEveryModule() throws IOException {
        Path modules = Files.createDirectories(folder.resolve("modules"));
        try (Stream<Path> shipped = Files.list(Path.of("src/main/resources/modules"))) {
            for (Path file : shipped.toList()) {
                Files.copy(file, modules.resolve(file.getFileName().toString()));
            }
        }
        folderBefore = RadianteClient.radianceDir;
        RadianteClient.radianceDir = folder;
        Pipeline.host = new Pipeline.Host() {
            @Override
            public boolean hasModule(String name) {
                if (name.equals(Pipeline.NRD_MODULE_NAME)) {
                    return nrd;
                }
                if (name.equals(Pipeline.HYBRID_MODULE_NAME)) {
                    return hybrid;
                }
                return true;
            }

            @Override
            public String attributes(String name, String[] attributes, String language) {
                // Without any beyond the YAML's: what the modules without a shader pack answer.
                return name.equals(Pipeline.RAY_TRACING_MODULE_NAME) ? packAttributes : null;
            }

            @Override
            public boolean rayReconstruction() {
                return rayReconstruction;
            }

            @Override
            public boolean dlssSuperResolution() {
                return superResolution;
            }

            @Override
            public boolean phone() {
                return onAPhone;
            }

            @Override
            public boolean flux() {
                return true;
            }

            @Override
            public boolean hybrid() {
                return hybrid;
            }

            @Override
            public boolean packHasFlux(String pack) {
                return !OTHER_PACK.equals(pack);
            }

            @Override
            public String language() {
                return "en_us";
            }
        };
        Pipeline.reloadAllModuleEntries();
    }

    /** A shader pack with a pipeline of its own and nothing for Flux. */
    private static final String OTHER_PACK = "shaderpacks/other.zip";

    @AfterEach
    void radiantePtAgain() {
        onAPhone = false;
        superResolution = true;
        rayReconstruction = true;
        nrd = true;
        hybrid = true;
        packAttributes = null;
        Pipeline.switchTracer(false, null);
    }

    @AfterAll
    static void theRealRendererAgain() {
        Pipeline.host = Pipeline.RENDERER;
        RadianteClient.radianceDir = folderBefore;
        Pipeline.clear();
    }

    @Test
    void everyPresetIsOfferedWhenTheRendererHasItsModules() {
        for (boolean phone : new boolean[] {false, true}) {
            onAPhone = phone;
            for (Presets preset : Presets.values()) {
                assertEquals(phone == (preset == Presets.RT_GSR), Pipeline.isPresetAvailable(preset.key),
                    preset.name + (phone ? " on a phone" : " on a PC"));
            }
        }
        onAPhone = false;
    }

    @Test
    void theDriversDlssIsRayReconstructionAlone() {
        superResolution = false;
        try {
            assertTrue(Pipeline.isPresetAvailable(Presets.RT_DLSSRR.key));
            assertFalse(Pipeline.isPresetAvailable(Presets.RT_NRD_DLSS.key));
            assertEquals(Presets.RT_DLSSRR.key, Pipeline.getBestAvailablePresetName());
        } finally {
            superResolution = true;
        }
    }

    @Test
    void aNewPackKeepsWhatThePlayerChangedAndItsOwnLook() {
        java.util.function.BiFunction<String, String, AttributeConfig> attribute = (name, value) -> {
            AttributeConfig config = new AttributeConfig();
            config.name = name;
            config.value = value;
            return config;
        };
        List<AttributeConfig> attributes = List.of(attribute.apply("bounces", "4"), attribute.apply("carved", "true"),
            attribute.apply("fog", "9"), attribute.apply("neon", "1"));
        ModuleAttributes.carryToNewPack(attributes,
            Map.of("bounces", "2", "carved", "true", "fog", "3", "gone", "5"),
            Map.of("bounces", "4", "carved", "true", "fog", "1", "gone", "1"),
            Map.of("bounces", "4", "carved", "true", "fog", "9", "neon", "1"));
        assertEquals(List.of("2", "true", "9", "1"), attributes.stream().map(a -> a.value).toList());
    }

    @Test
    void everyPresetHoldsTogether() {
        for (boolean flux : new boolean[] {false, true}) {
            for (Presets preset : Presets.values()) {
                if (flux && preset == Presets.RT_GSR) {
                    continue;
                }
                Pipeline.switchTracer(flux, preset.key);
                holdsTogether(preset, flux);
            }
        }
    }

    private static void holdsTogether(Presets preset, boolean flux) {
        {
            PresetAssembly.assemblePresetByKeyInternal(preset.key);
            Pipeline pipeline = Pipeline.INSTANCE;
            String where = preset.name + (flux ? " with Flux: " : ": ");
            assertEquals(preset.key, pipeline.activePresetName, where + "the preset it says it is");
            assertFalse(pipeline.modules.isEmpty(), where + "no modules");

            Set<ImageConfig> outputs = new HashSet<>();
            Set<ImageConfig> inputs = new HashSet<>();
            int finalOutputs = 0;
            for (Module module : pipeline.modules) {
                outputs.addAll(module.outputImageConfigs);
                inputs.addAll(module.inputImageConfigs);
                for (ImageConfig output : module.outputImageConfigs) {
                    finalOutputs += output.finalOutput ? 1 : 0;
                }
            }
            assertEquals(1, finalOutputs, where + "one image is the picture the pipeline ends with");

            Map<ImageConfig, ImageConfig> sourceOf = new HashMap<>();
            for (Map.Entry<ImageConfig, List<ImageConfig>> connection : pipeline.moduleConnections.entrySet()) {
                ImageConfig source = connection.getKey();
                assertNotNull(source, where + "a connection from an image its module does not have");
                assertTrue(outputs.contains(source), where + source.name + " is not an output of a module in it");
                for (ImageConfig target : connection.getValue()) {
                    assertNotNull(target, where + source.name + " goes to an image its module does not have");
                    assertTrue(inputs.contains(target), where + target.name + " is not an input of a module in it");
                    assertEquals(source.format, target.format,
                        where + source.name + " -> " + target.name + " join images of different formats");
                    assertTrue(sourceOf.put(target, source) == null, where + target.name + " has two sources");
                }
            }
            for (Module module : pipeline.modules) {
                if (module.inputImageConfigs.isEmpty()) {
                    continue;
                }
                boolean fed = module.inputImageConfigs.stream().anyMatch(sourceOf::containsKey);
                assertTrue(fed, where + module.name + " takes no image from another module");
            }
            numbersItsImages(where);
        }
    }

    /** What the renderer is handed: every image with a number of its own, none left out, and a format for each. */
    private static void numbersItsImages(String where) {
        PipelineBuild.connectFogTransmission();
        PipelineBuild.Layout layout = PipelineBuild.layOut();
        Set<Integer> used = new HashSet<>();
        for (Module module : layout.modules()) {
            for (ImageConfig input : module.inputImageConfigs) {
                Integer id = layout.imageIds().get(input);
                assertNotNull(id, where + module.name + " reads " + input.name + ", which has no number");
                used.add(id);
            }
            for (ImageConfig output : module.outputImageConfigs) {
                used.add(layout.imageIds().get(output));
            }
        }
        for (int id = 0; id < layout.formats().size(); id++) {
            assertTrue(used.contains(id), where + "no module has image " + id);
        }
        assertEquals(layout.formats().size(), used.size(), where + "images without a format");
    }

    private static boolean has(String module) {
        return module(module) != null;
    }

    private static Module module(String name) {
        return Pipeline.INSTANCE.modules.stream().filter(module -> module.name.equals(name)).findFirst().orElse(null);
    }

    private static boolean connected(Module module, String input) {
        ImageConfig image = module.getInputImageConfig(input);
        return Pipeline.INSTANCE.moduleConnections.values().stream().anyMatch(targets -> targets.contains(image));
    }

    /** The value the renderer is given, which is not always the one stored. */
    private static String built(String attribute) {
        return PipelineBuild.attributesForBuild(Pipeline.getRayTracingModule()).stream()
            .filter(config -> config.name.equals(attribute)).findFirst().orElseThrow().value;
    }

    @Test
    void fluxHasEveryUpscalerWithoutNrd() {
        nrd = false;
        assertFalse(Pipeline.isPresetAvailable(Presets.RT_NRD_FSR.key, false), "Radiante PT needs NRD there");
        for (Presets preset : List.of(Presets.RT_DLSSRR, Presets.RT_NRD_DLSS, Presets.RT_NRD_FSR, Presets.RT_NRD_XESS,
            Presets.RT_NRD)) {
            assertTrue(Pipeline.isPresetAvailable(preset.key, true), preset.name);
            Pipeline.switchTracer(true, preset.key);
            assertTrue(Pipeline.usesFlux());
            assertTrue(Pipeline.fluxChosen(), "the choice is in the module the pipeline is saved from");
            assertEquals(preset.key, Pipeline.INSTANCE.activePresetName);
            assertFalse(has(Pipeline.NRD_MODULE_NAME) || has(Pipeline.TEMPORAL_ACCUMULATION_MODULE_NAME), preset.name);
            String upscaler = PresetAssembly.upscalerOf(preset);
            assertTrue(upscaler == null || has(upscaler), preset.name);
            assertEquals(upscaler == null ? 3 : 4, Pipeline.INSTANCE.modules.size(), preset.name);
        }
    }

    @Test
    void onlyRayReconstructionGetsItsGuidesFromFlux() {
        for (boolean on : new boolean[] {false, true}) {
            Pipeline.switchTracer(true, on ? Presets.RT_DLSSRR.key : Presets.RT_NRD_DLSS.key);
            Module dlss = module(Pipeline.DLSS_MODULE_NAME);
            for (String guide : PresetAssembly.RAY_RECONSTRUCTION_GUIDES) {
                assertEquals(on, connected(dlss, guide), guide);
            }
            assertEquals(on ? "render_pipeline.true" : "render_pipeline.false",
                PipelineSettings.getModuleValue(Pipeline.DLSS_MODULE_NAME, PipelineSettings.RAY_RECONSTRUCTION_ATTRIBUTE));
        }
    }

    @Test
    void rayReconstructionGetsFluxsLightAsTracedAndThePlayersChoiceStays() {
        packAttributes = """
            {"attributes": [
              {"name": "%s", "type": "bool", "default_value": "render_pipeline.false"},
              {"name": "%s", "type": "bool", "default_value": "render_pipeline.false"}]}
            """.formatted(RtAttributes.FLUX_FULL_LIGHT_ATTRIBUTE, RtAttributes.FLUX_RAW_LIGHT_ATTRIBUTE);
        Pipeline.switchTracer(true, Presets.RT_DLSSRR.key);
        assertEquals("render_pipeline.true", built(RtAttributes.FLUX_RAW_LIGHT_ATTRIBUTE));
        assertEquals("render_pipeline.true", built(RtAttributes.FLUX_FULL_LIGHT_ATTRIBUTE));
        assertFalse(PipelineSettings.isShaderPackToggleOn(RtAttributes.FLUX_FULL_LIGHT_ATTRIBUTE));
        Pipeline.switchTracer(true, Presets.RT_NRD_FSR.key);
        assertEquals("render_pipeline.false", built(RtAttributes.FLUX_RAW_LIGHT_ATTRIBUTE));
        assertEquals("render_pipeline.false", built(RtAttributes.FLUX_FULL_LIGHT_ATTRIBUTE));
    }

    @Test
    void rayReconstructionStartsOffWithFluxWhereDlssCanDoWithoutIt() {
        assertEquals(Presets.RT_DLSSRR, Pipeline.byDefault(Presets.RT_DLSSRR, false));
        assertEquals(Presets.RT_NRD_DLSS, Pipeline.byDefault(Presets.RT_DLSSRR, true));
        superResolution = false;
        assertFalse(Pipeline.isPresetAvailable(Presets.RT_NRD_DLSS.key, true));
        assertEquals(Presets.RT_DLSSRR, Pipeline.byDefault(Presets.RT_NRD_DLSS, true));
    }

    /** A settings code or a development script only sets the attribute; the build puts the rest right. */
    @Test
    void aBuildFollowsTheTracerSetByName() {
        Pipeline.switchTracer(false, Presets.RT_NRD_FSR.key);
        assertTrue(has(Pipeline.NRD_MODULE_NAME));
        PipelineSettings.setModuleValue(PipelineSettings.FSR_MODULE_NAME, PipelineSettings.FSR_MODE_ATTRIBUTE,
            PipelineSettings.FSR_MODES.get(3));
        PipelineSettings.setModuleValue(Pipeline.RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE, "flux");
        Pipeline.followTracer();
        assertTrue(Pipeline.usesFlux());
        assertFalse(has(Pipeline.NRD_MODULE_NAME));
        assertEquals(PipelineSettings.FSR_MODES.get(3), PipelineSettings.getModuleValue(PipelineSettings.FSR_MODULE_NAME,
            PipelineSettings.FSR_MODE_ATTRIBUTE), "a value not saved yet");
    }

    @Test
    void aPackWithNothingForFluxIsDrawnByRadiantePt() {
        Pipeline.switchTracer(true, Presets.RT_NRD_FSR.key);
        PipelineShaderPack.selectShaderPack(OTHER_PACK);
        Pipeline.followTracer();
        assertFalse(Pipeline.usesFlux());
        assertTrue(Pipeline.fluxChosen(), "Flux is back with the next pack that has it");
        assertEquals("pt", built(RtAttributes.TRACER_ATTRIBUTE), "and the renderer is told who draws now");
        assertTrue(has(Pipeline.NRD_MODULE_NAME));
        PipelineShaderPack.selectShaderPack(PipelineShaderPack.builtInShaderPackPath());
        Pipeline.followTracer();
        assertTrue(Pipeline.usesFlux());
        assertFalse(has(Pipeline.NRD_MODULE_NAME));
    }

    @Test
    void rayReconstructionOutlivesAPackFluxCannotDraw() {
        Pipeline.switchTracer(true, Presets.RT_DLSSRR.key);
        PipelineShaderPack.selectShaderPack(OTHER_PACK);
        Pipeline.followTracer();
        PipelineShaderPack.selectShaderPack(PipelineShaderPack.builtInShaderPackPath());
        Pipeline.followTracer();
        assertTrue(Pipeline.usesFlux());
        assertTrue(Pipeline.usesRayReconstruction());
    }

    /** A code from before there were two tracers is a look of Radiante PT; what a build sets by itself is not carried. */
    @Test
    void aSettingsCodeSaysWhichTracerItIsFor() throws IOException {
        assertEquals("pt", tracerOf("{\"rt\":{\"use_sharc\":\"render_pipeline.true\"}}"));
        assertEquals("flux", tracerOf("{\"rt\":{\"tracer\":\"flux\"}}"));
        assertEquals("pt", tracerOf("{\"rt\":{\"tracer\":\"another\",\"use_sharc\":\"render_pipeline.true\"}}"));
        packAttributes = """
            {"attributes": [{"name": "%s", "type": "bool", "default_value": "render_pipeline.false"}]}
            """.formatted(RtAttributes.FLUX_RAW_LIGHT_ATTRIBUTE);
        Pipeline.switchTracer(false, null);
        assertEquals(null, SettingsCode.parse(code("{\"rt\":{\"flux_raw_light\":\"render_pipeline.true\"}}")));
    }

    /** What the tracer becomes with the code, the other one being in use. */
    private static String tracerOf(String json) throws IOException {
        for (String now : new String[] {"pt", "flux"}) {
            Pipeline.switchTracer(now.equals("flux"), null);
            SettingsCode.Parsed parsed = SettingsCode.parse(code(json));
            assertNotNull(parsed);
            if (SettingsCode.differences(parsed, new SettingsCode.Now()).contains(RtAttributes.TRACER_ATTRIBUTE)) {
                return now.equals("flux") ? "pt" : "flux";
            }
        }
        return "none";
    }

    private static String code(String json) throws IOException {
        ByteArrayOutputStream packed = new ByteArrayOutputStream();
        try (DeflaterOutputStream out = new DeflaterOutputStream(packed, new Deflater(Deflater.DEFAULT_COMPRESSION, true))) {
            out.write(json.getBytes(StandardCharsets.UTF_8));
        }
        return "RADIANTE1:" + Base64.getUrlEncoder().withoutPadding().encodeToString(packed.toByteArray());
    }

    @Test
    void aPhoneIsOfferedWhatFluxHasOnAComputer() {
        List<String> clouds = PipelineSettings.offeredCloudModes(true);
        onAPhone = true;
        assertTrue(Pipeline.usesFlux());
        assertEquals(clouds, PipelineSettings.offeredCloudModes(Pipeline.usesFlux()));
        assertEquals("render_pipeline.false", FluxSettings.phoneDefault(RtAttributes.PARALLAX_ATTRIBUTE));
        onAPhone = false;
        assertEquals(null, FluxSettings.phoneDefault(RtAttributes.PARALLAX_ATTRIBUTE));
    }

    /** The value built for an attribute of the active Hybrid module. */
    private static String builtHybrid(String attribute) {
        return PipelineBuild.attributesForBuild(Pipeline.getHybridModule()).stream()
            .filter(config -> config.name.equals(attribute)).findFirst().orElseThrow().value;
    }

    @Test
    void hybridAssemblesSupportedPresetsAndRejectsUnsupported() {
        nrd = false;
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        assertTrue(Pipeline.usesHybrid());
        assertTrue(Pipeline.hybridChosen());
        assertFalse(Pipeline.usesFlux());
        assertEquals(Pipeline.HYBRID, Pipeline.requestedRenderer());
        assertEquals(Pipeline.HYBRID, Pipeline.activeRenderer());
        assertEquals("", Pipeline.fallbackReason());

        assertTrue(Pipeline.isPresetAvailable(Presets.RT_DLSSRR.key));
        assertFalse(Pipeline.isPresetAvailable(Presets.RT_GSR.key), "Hybrid rejects phone GSR");

        for (Presets preset : List.of(Presets.RT_NRD, Presets.RT_NRD_FSR, Presets.RT_NRD_XESS, Presets.RT_NRD_DLSS)) {
            assertTrue(Pipeline.isPresetAvailable(preset.key), preset.name + " available in Hybrid");
            Pipeline.switchRenderer(Pipeline.HYBRID, preset.key);
            holdsTogether(preset, false);
            assertTrue(has(Pipeline.HYBRID_MODULE_NAME), preset.name + " has Hybrid module");
            assertFalse(has(Pipeline.RAY_TRACING_MODULE_NAME), preset.name + " has no Ray Tracing module");
            assertFalse(has(Pipeline.NRD_MODULE_NAME) || has(Pipeline.TEMPORAL_ACCUMULATION_MODULE_NAME),
                preset.name + " has no NRD or Temporal Accumulation");
            String upscaler = PresetAssembly.upscalerOf(preset);
            assertEquals(upscaler == null ? 3 : 4, Pipeline.INSTANCE.modules.size(), preset.name);
            if (preset == Presets.RT_NRD_DLSS) {
                Module dlss = module(Pipeline.DLSS_MODULE_NAME);
                assertNotNull(dlss);
                assertEquals("render_pipeline.false", PipelineSettings.getModuleValue(
                    Pipeline.DLSS_MODULE_NAME, PipelineSettings.RAY_RECONSTRUCTION_ATTRIBUTE));
                for (String guide : PresetAssembly.RAY_RECONSTRUCTION_GUIDES) {
                    assertFalse(connected(dlss, guide), "DLSS SR in Hybrid leaves RR guide open: " + guide);
                }
                for (String required : List.of("radiance", "linear_depth", "first_hit_depth", "motion_vector",
                    "normal_roughness")) {
                    assertTrue(connected(dlss, required), "DLSS SR in Hybrid connects " + required);
                }
            }
        }
    }

    @Test
    void hybridDisablesJitterForNativeAndKeepsJitterForUpscalers() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD.key);
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_USE_JITTER_ATTR),
            "Hybrid Native forces use_jitter=false for build");
        assertEquals("render_pipeline.true", PipelineSettings.getModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_USE_JITTER_ATTR),
            "stored Hybrid use_jitter default stays true");

        for (Presets upscaled : List.of(Presets.RT_NRD_FSR, Presets.RT_NRD_XESS, Presets.RT_NRD_DLSS)) {
            Pipeline.switchRenderer(Pipeline.HYBRID, upscaled.key);
            assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_USE_JITTER_ATTR),
                "Hybrid with " + upscaled.name + " keeps use_jitter=true");
        }
    }

    @Test
    void switchingPtFluxHybridAndBackPreservesPtAndFluxAssembly() {
        Pipeline.switchRenderer(Pipeline.PATH_TRACER, Presets.RT_NRD_FSR.key);
        assertEquals(Pipeline.PATH_TRACER, Pipeline.activeRenderer());
        assertTrue(has(Pipeline.RAY_TRACING_MODULE_NAME) && has(Pipeline.NRD_MODULE_NAME));
        holdsTogether(Presets.RT_NRD_FSR, false);

        Pipeline.switchRenderer(Pipeline.FLUX, Presets.RT_NRD_FSR.key);
        assertEquals(Pipeline.FLUX, Pipeline.activeRenderer());
        assertTrue(Pipeline.usesFlux() && !Pipeline.usesHybrid());
        assertTrue(has(Pipeline.RAY_TRACING_MODULE_NAME) && !has(Pipeline.NRD_MODULE_NAME));
        holdsTogether(Presets.RT_NRD_FSR, true);

        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        assertEquals(Pipeline.HYBRID, Pipeline.activeRenderer());
        assertTrue(Pipeline.usesHybrid() && !Pipeline.usesFlux());
        assertTrue(has(Pipeline.HYBRID_MODULE_NAME) && !has(Pipeline.RAY_TRACING_MODULE_NAME));
        holdsTogether(Presets.RT_NRD_FSR, false);

        Pipeline.switchRenderer(Pipeline.PATH_TRACER, Presets.RT_NRD_FSR.key);
        assertEquals(Pipeline.PATH_TRACER, Pipeline.activeRenderer());
        assertFalse(Pipeline.usesHybrid() || Pipeline.usesFlux());
        assertFalse(Pipeline.fluxChosen());
        assertTrue(has(Pipeline.RAY_TRACING_MODULE_NAME) && has(Pipeline.NRD_MODULE_NAME));
        assertEquals(Pipeline.PATH_TRACER, PipelineSettings.getModuleValue(
            Pipeline.RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE));
        holdsTogether(Presets.RT_NRD_FSR, false);

        Pipeline.switchRenderer(Pipeline.FLUX, Presets.RT_NRD_FSR.key);
        assertEquals(Pipeline.FLUX, Pipeline.activeRenderer());
        assertTrue(Pipeline.usesFlux() && Pipeline.fluxChosen() && !Pipeline.usesHybrid());
        assertTrue(has(Pipeline.RAY_TRACING_MODULE_NAME) && !has(Pipeline.NRD_MODULE_NAME));
        assertEquals(Pipeline.FLUX, PipelineSettings.getModuleValue(
            Pipeline.RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE));
        holdsTogether(Presets.RT_NRD_FSR, true);
    }

    @Test
    void hybridRayReconstructionTracksTheGraphAcrossRebuilds() {
        nrd = false;
        Pipeline.switchRenderer(Pipeline.HYBRID, null);
        assertEquals(Presets.RT_NRD_DLSS.key, Pipeline.INSTANCE.activePresetName);
        assertEquals(List.of("radiance", "linear_depth", "first_hit_depth", "motion_vector", "normal_roughness",
            "diffuse_albedo_metallic", "specular_albedo", "specular_hit_depth"),
            Pipeline.getHybridModule().outputImageConfigs.stream().map(image -> image.name).toList());
        for (boolean rr : new boolean[] {true, false, true}) {
            Presets preset = rr ? Presets.RT_DLSSRR : Presets.RT_NRD_DLSS;
            Pipeline.switchToPresetMode(preset.key);
            assertEquals(rr, Pipeline.usesRayReconstruction());
            assertEquals(rr ? "render_pipeline.true" : "render_pipeline.false", PipelineSettings.getModuleValue(
                Pipeline.DLSS_MODULE_NAME, PipelineSettings.RAY_RECONSTRUCTION_ATTRIBUTE));
            assertFalse(has(Pipeline.NRD_MODULE_NAME) || has(Pipeline.TEMPORAL_ACCUMULATION_MODULE_NAME));
            assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_USE_JITTER_ATTR));
            assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_SOFT_SHADOWS_ATTR));
            PipelineBuild.connectFogTransmission();
            PipelineBuild.Layout layout = PipelineBuild.layOut();
            Module dlss = module(Pipeline.DLSS_MODULE_NAME);
            for (ImageConfig input : dlss.inputImageConfigs) {
                ImageConfig output = Pipeline.getHybridModule().getOutputImageConfig(input.name);
                assertNotNull(output);
                assertEquals(input.format, output.format);
                assertEquals(rr || !PresetAssembly.RAY_RECONSTRUCTION_GUIDES.contains(input.name),
                    layout.imageIds().get(input).equals(layout.imageIds().get(output)), input.name);
            }
        }
        superResolution = false;
        assertTrue(Pipeline.isHybridPresetAvailable(Presets.RT_DLSSRR.key));
        assertFalse(Pipeline.isHybridPresetAvailable(Presets.RT_NRD_DLSS.key));
        assertEquals(Presets.RT_NRD_FSR.key, Pipeline.processPresetName(null));
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_DLSSRR.key);
        holdsTogether(Presets.RT_DLSSRR, false);

        for (String renderer : List.of(Pipeline.FLUX, Pipeline.PATH_TRACER, Pipeline.HYBRID)) {
            Pipeline.switchRenderer(renderer, Presets.RT_DLSSRR.key);
            assertEquals(renderer, Pipeline.activeRenderer());
            assertTrue(Pipeline.usesRayReconstruction());
            assertEquals(renderer.equals(Pipeline.HYBRID), has(Pipeline.HYBRID_MODULE_NAME));
            assertEquals(!renderer.equals(Pipeline.HYBRID), has(Pipeline.RAY_TRACING_MODULE_NAME));
            numbersItsImages(renderer);
        }
    }

    @Test
    void hybridFallbackWhenModuleUnavailableOrPresetUnsupported() {
        rayReconstruction = false;
        assertFalse(Pipeline.isHybridPresetAvailable(Presets.RT_DLSSRR.key));
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_DLSSRR.key);
        assertTrue(Pipeline.usesHybrid());
        assertEquals(Presets.RT_NRD_DLSS.key, Pipeline.INSTANCE.activePresetName,
            "RT_DLSSRR falls back to DLSS SR in Hybrid");

        superResolution = false;
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_DLSSRR.key);
        assertTrue(Pipeline.usesHybrid());
        assertEquals(Presets.RT_NRD_FSR.key, Pipeline.INSTANCE.activePresetName,
            "without DLSS SR, Hybrid falls back to FSR");

        superResolution = true;
        hybrid = false;
        assertFalse(Pipeline.hybridAvailable());
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        assertFalse(Pipeline.usesHybrid());
        assertEquals(Pipeline.HYBRID, Pipeline.requestedRenderer());
        assertEquals(Pipeline.PATH_TRACER, Pipeline.activeRenderer());
        assertEquals("hybrid_module_unavailable", Pipeline.fallbackReason());
        assertTrue(has(Pipeline.RAY_TRACING_MODULE_NAME) && has(Pipeline.NRD_MODULE_NAME));
    }

    private static final String HYBRID_DEBUG_VIEWS_BEFORE_DDGI =
        "enum:off-albedo-normal-depth-sun_vis-motion-material_id-local_light-cluster_density";
    private static final String HYBRID_DEBUG_VIEWS_BEFORE_SKY_ASSIST =
        HYBRID_DEBUG_VIEWS_BEFORE_DDGI + "-indirect-probes";

    @Test
    void hybridDdgiIsOptInAndDebugViewsUpdateLiveAndSurvivePresetChanges() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        Module module = Pipeline.getHybridModule();
        AttributeConfig ddgi = Pipeline.findAttribute(module, Pipeline.HYBRID_DDGI_ATTR);
        AttributeConfig debug = Pipeline.findAttribute(module, Pipeline.HYBRID_DEBUG_VIEW_ATTR);
        assertNotNull(ddgi);
        assertEquals("bool", ddgi.type);
        assertEquals("render_pipeline.false", ddgi.value);
        assertTrue(ddgi.runtime);
        assertNotNull(debug);
        assertEquals(HYBRID_DEBUG_VIEWS_BEFORE_SKY_ASSIST + "-sky_assist", debug.type);
        assertEquals("off", debug.value);
        assertTrue(debug.runtime);

        Pipeline.INSTANCE.pendingRuntimeChanges.clear();
        Pipeline.INSTANCE.structuralChange = false;
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        assertFalse(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        for (String view : List.of("indirect", "probes", "sky_assist")) {
            assertTrue(PipelineSettings.setModuleValue(
                Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_DEBUG_VIEW_ATTR, view));
            assertEquals(Map.of(Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true",
                Pipeline.HYBRID_DEBUG_VIEW_ATTR, view), Pipeline.INSTANCE.pendingRuntimeChanges);
            assertFalse(Pipeline.INSTANCE.structuralChange);
        }

        Pipeline.switchToPresetMode(Presets.RT_NRD.key);
        assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
        assertEquals("sky_assist", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));
        for (String renderer : List.of(Pipeline.PATH_TRACER, Pipeline.FLUX)) {
            Pipeline.switchRenderer(renderer, Presets.RT_NRD_FSR.key);
            assertNull(Pipeline.getHybridModule());
            assertNull(Pipeline.findAttribute(Pipeline.getRayTracingModule(), Pipeline.HYBRID_DDGI_ATTR));
            assertNull(Pipeline.findAttribute(Pipeline.getRayTracingModule(), Pipeline.HYBRID_DDGI_FEEDBACK_ATTR));
            assertNull(Pipeline.findAttribute(Pipeline.getRayTracingModule(), Pipeline.HYBRID_DDGI_SKY_ASSIST_ATTR));
            assertNull(Pipeline.findAttribute(Pipeline.getRayTracingModule(), Pipeline.HYBRID_DEBUG_VIEW_ATTR));
        }
    }

    @Test
    void hybridDdgiFeedbackIsOptInAndRemembersItsChoiceWhileDdgiIsOff() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        String module = Pipeline.HYBRID_MODULE_NAME;
        String feedback = Pipeline.HYBRID_DDGI_FEEDBACK_ATTR;
        AttributeConfig attribute = Pipeline.findAttribute(Pipeline.getHybridModule(), feedback);
        assertNotNull(attribute);
        assertEquals("bool", attribute.type);
        assertEquals("render_pipeline.false", attribute.value);
        assertTrue(attribute.runtime);

        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DEBUG_VIEW_ATTR, "indirect"));
        List<Pipeline.PresetStoredModule> singleBounce = PipelineStore.capturePresetModules();
        Pipeline.PresetStoredModule savedHybrid = singleBounce.stream()
            .filter(stored -> module.equals(stored.entryName)).findFirst().orElseThrow();
        assertTrue(savedHybrid.attributes.removeIf(saved -> feedback.equals(saved.name)));
        Pipeline.assemblePreset(Presets.RT_NRD.key);
        PipelineStore.applyPresetModuleOverrides(singleBounce);
        assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
        assertEquals("render_pipeline.false", builtHybrid(feedback));
        assertEquals("indirect", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));

        Pipeline.INSTANCE.pendingRuntimeChanges.clear();
        Pipeline.INSTANCE.structuralChange = false;
        assertTrue(PipelineSettings.setModuleValue(module, feedback, "render_pipeline.true"));
        assertFalse(PipelineSettings.setModuleValue(module, feedback, "render_pipeline.true"));
        assertEquals(Map.of(feedback, "render_pipeline.true"), Pipeline.INSTANCE.pendingRuntimeChanges);
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.false"));
        assertFalse(Pipeline.INSTANCE.structuralChange);
        Pipeline.switchToPresetMode(Presets.RT_NRD_FSR.key);
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
        assertEquals("render_pipeline.true", builtHybrid(feedback));
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        assertEquals("render_pipeline.true", builtHybrid(feedback));
        assertEquals("indirect", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));
    }

    @Test
    void hybridSkyAssistIsIndependentOfFeedbackAndOlderProbeViewsSurvive() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD.key);
        String module = Pipeline.HYBRID_MODULE_NAME;
        String assist = Pipeline.HYBRID_DDGI_SKY_ASSIST_ATTR;
        AttributeConfig attribute = Pipeline.findAttribute(Pipeline.getHybridModule(), assist);
        assertNotNull(attribute);
        assertEquals("bool", attribute.type);
        assertEquals("render_pipeline.false", attribute.value);
        assertTrue(attribute.runtime);

        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_FEEDBACK_ATTR, "render_pipeline.true"));
        List<Pipeline.PresetStoredModule> previous = PipelineStore.capturePresetModules();
        Pipeline.PresetStoredModule savedHybrid = previous.stream()
            .filter(stored -> module.equals(stored.entryName)).findFirst().orElseThrow();
        assertTrue(savedHybrid.attributes.removeIf(saved -> assist.equals(saved.name)));
        Pipeline.StoredAttribute debug = savedHybrid.attributes.stream()
            .filter(saved -> Pipeline.HYBRID_DEBUG_VIEW_ATTR.equals(saved.name)).findFirst().orElseThrow();
        debug.type = HYBRID_DEBUG_VIEWS_BEFORE_SKY_ASSIST;
        for (String view : List.of("indirect", "probes")) {
            debug.value = view;
            Pipeline.assemblePreset(Presets.RT_NRD.key);
            PipelineStore.applyPresetModuleOverrides(previous);
            assertEquals(view, builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));
            assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
            assertEquals("render_pipeline.true", builtHybrid(Pipeline.HYBRID_DDGI_FEEDBACK_ATTR));
            assertEquals("render_pipeline.false", builtHybrid(assist));
        }
        debug.value = "sky_assist";
        PipelineStore.applyPresetModuleOverrides(previous);
        assertEquals("probes", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));

        Pipeline.INSTANCE.pendingRuntimeChanges.clear();
        Pipeline.INSTANCE.structuralChange = false;
        assertTrue(PipelineSettings.setModuleValue(module, assist, "render_pipeline.true"));
        assertFalse(PipelineSettings.setModuleValue(module, assist, "render_pipeline.true"));
        assertEquals(Map.of(assist, "render_pipeline.true"), Pipeline.INSTANCE.pendingRuntimeChanges);
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_FEEDBACK_ATTR, "render_pipeline.false"));
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.false"));
        assertFalse(Pipeline.INSTANCE.structuralChange);
        Pipeline.switchToPresetMode(Presets.RT_NRD_FSR.key);
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_FEEDBACK_ATTR));
        assertEquals("render_pipeline.true", builtHybrid(assist));
        assertTrue(PipelineSettings.setModuleValue(module, Pipeline.HYBRID_DDGI_ATTR, "render_pipeline.true"));
        assertEquals("render_pipeline.true", builtHybrid(assist));
        assertEquals("probes", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));
    }

    @Test
    void olderHybridPresetsKeepValidDebugSelectionsAndLeaveDdgiOff() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD.key);
        Pipeline.StoredAttribute debug = new Pipeline.StoredAttribute();
        debug.name = Pipeline.HYBRID_DEBUG_VIEW_ATTR;
        debug.type = HYBRID_DEBUG_VIEWS_BEFORE_DDGI;
        debug.value = "local_light";
        Pipeline.PresetStoredModule saved = new Pipeline.PresetStoredModule();
        saved.entryName = Pipeline.HYBRID_MODULE_NAME;
        saved.attributes = List.of(debug);
        PipelineStore.applyPresetModuleOverrides(List.of(saved));
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_ATTR));
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_FEEDBACK_ATTR));
        assertEquals("render_pipeline.false", builtHybrid(Pipeline.HYBRID_DDGI_SKY_ASSIST_ATTR));
        assertEquals("local_light", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));

        debug.value = "probes"; // Not a choice in the saved enum.
        PipelineStore.applyPresetModuleOverrides(List.of(saved));
        assertEquals("local_light", builtHybrid(Pipeline.HYBRID_DEBUG_VIEW_ATTR));
    }

    @Test
    void hybridQualityAndStyleAttributesAreRuntimeWithHighestQualityDefaults() {
        Pipeline.switchRenderer(Pipeline.HYBRID, Presets.RT_NRD_FSR.key);
        Module hybridModule = Pipeline.getHybridModule();
        assertNotNull(hybridModule);

        Map<String, AttributeConfig> byName = new HashMap<>();
        for (AttributeConfig config : hybridModule.attributeConfigs) {
            byName.put(config.name, config);
        }

        AttributeConfig sunShadow = byName.get(Pipeline.HYBRID_SUN_SHADOW_MODE_ATTR);
        assertNotNull(sunShadow);
        assertEquals("enum:ray_query-simple-off", sunShadow.type);
        assertEquals("ray_query", sunShadow.value);
        assertTrue(sunShadow.runtime);

        AttributeConfig transparentShadows = byName.get(Pipeline.HYBRID_TRANSPARENT_SUN_SHADOWS_ATTR);
        assertNotNull(transparentShadows);
        assertEquals("bool", transparentShadows.type);
        assertEquals("render_pipeline.true", transparentShadows.value);
        assertTrue(transparentShadows.runtime);

        AttributeConfig softShadows = byName.get(Pipeline.HYBRID_SOFT_SHADOWS_ATTR);
        assertNotNull(softShadows);
        assertEquals("bool", softShadows.type);
        assertEquals("render_pipeline.true", softShadows.value);
        assertTrue(softShadows.runtime);

        AttributeConfig caveAmbient = byName.get(Pipeline.HYBRID_CAVE_AMBIENT_BRIGHTNESS_ATTR);
        assertNotNull(caveAmbient);
        assertEquals("float_range:0.0-10.0", caveAmbient.type);
        assertEquals("1.0", caveAmbient.value);
        assertTrue(caveAmbient.runtime);

        AttributeConfig waterEffects = byName.get(Pipeline.HYBRID_WATER_EFFECT_STRENGTH_ATTR);
        assertNotNull(waterEffects);
        assertEquals("float_range:0.0-2.0", waterEffects.type);
        assertEquals("1.0", waterEffects.value);
        assertTrue(waterEffects.runtime);

        // Changing runtime attributes queues live updates without triggering structural rebuilds.
        Pipeline.INSTANCE.pendingRuntimeChanges.clear();
        Pipeline.INSTANCE.structuralChange = false;
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_SUN_SHADOW_MODE_ATTR, Pipeline.HYBRID_SUN_SHADOW_SIMPLE));
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_TRANSPARENT_SUN_SHADOWS_ATTR, "render_pipeline.false"));
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_SOFT_SHADOWS_ATTR, "render_pipeline.false"));
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_CAVE_AMBIENT_BRIGHTNESS_ATTR, "3.0"));
        assertTrue(PipelineSettings.setModuleValue(
            Pipeline.HYBRID_MODULE_NAME, Pipeline.HYBRID_WATER_EFFECT_STRENGTH_ATTR, "0.0"));
        assertFalse(Pipeline.INSTANCE.structuralChange);
        assertEquals(5, Pipeline.INSTANCE.pendingRuntimeChanges.size());

        // Switching back to PT and Flux leaves their modules intact with no Hybrid attributes leaking.
        Pipeline.switchRenderer(Pipeline.PATH_TRACER, Presets.RT_NRD_FSR.key);
        assertNull(Pipeline.getHybridModule());
        assertNotNull(Pipeline.getRayTracingModule());
        assertEquals(Pipeline.PATH_TRACER, PipelineSettings.getModuleValue(
            Pipeline.RAY_TRACING_MODULE_NAME, RtAttributes.TRACER_ATTRIBUTE));
    }
}
