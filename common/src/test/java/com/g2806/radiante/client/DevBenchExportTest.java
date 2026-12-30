package com.g2806.radiante.client;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

class DevBenchExportTest {

    @Test
    void validatesLabelsStrictly() {
        assertTrue(DevBenchExport.isValidLabel("m3d_nether-run01"));
        assertTrue(DevBenchExport.isValidLabel("A"));
        assertFalse(DevBenchExport.isValidLabel(null));
        assertFalse(DevBenchExport.isValidLabel(""));
        assertFalse(DevBenchExport.isValidLabel("../escape"));
        assertFalse(DevBenchExport.isValidLabel("a/b"));
        assertFalse(DevBenchExport.isValidLabel("a\\b"));
        assertFalse(DevBenchExport.isValidLabel("run.1"));
        assertFalse(DevBenchExport.isValidLabel("run 1"));
        assertFalse(DevBenchExport.isValidLabel("run:1"));
        assertFalse(DevBenchExport.isValidLabel("测试"));
    }

    @Test
    void skipsWhenBenchDirUnsetOrBlank(@TempDir Path dir) {
        var nullResult = DevBenchExport.exportCsv(null, "ok", new long[] {10L}, new long[] {5L}, 1, 0L, 10);
        assertEquals(DevBenchExport.CsvStatus.SKIPPED_DISABLED, nullResult.status());

        var blankResult = DevBenchExport.exportCsv("   ", "ok", new long[] {10L}, new long[] {5L}, 1, 0L, 10);
        assertEquals(DevBenchExport.CsvStatus.SKIPPED_DISABLED, blankResult.status());
        assertFalse(Files.exists(dir.resolve("ok.csv")));
    }

    @Test
    void writesZeroBasedRawNanosecondsAndReportsTruncation(@TempDir Path dir) throws IOException {
        Path outDir = dir.resolve("nested/bench");
        long[] frameNs = {10_000_000L, 16_666_667L, 8_123_456L, 999L};
        long[] levelNs = {2_500_000L, 4_000_000L, 1_234_567L, 888L};

        var result = DevBenchExport.exportCsv(outDir.toString(), "run_A-1", frameNs, levelNs, 3, 42L, 3);
        assertEquals(DevBenchExport.CsvStatus.WROTE, result.status());
        assertTrue(result.truncated());
        assertEquals(3, result.rows());
        assertEquals(42L, result.dropped());
        assertTrue(result.message().contains("truncated=true"));
        assertTrue(result.message().contains("dropped=42"));

        String expected = "frame,frame_ns,level_ns\n"
            + "0,10000000,2500000\n"
            + "1,16666667,4000000\n"
            + "2,8123456,1234567\n";
        assertEquals(expected, Files.readString(outDir.resolve("run_A-1.csv")));
    }

    @Test
    void refusesToOverwriteExistingFile(@TempDir Path dir) throws IOException {
        Path existing = dir.resolve("dup.csv");
        Files.writeString(existing, "original\n");

        var result = DevBenchExport.exportCsv(dir.toString(), "dup", new long[] {100L}, new long[] {50L}, 1, 0L, 10);
        assertEquals(DevBenchExport.CsvStatus.FAILED_EXISTS, result.status());
        assertEquals("original\n", Files.readString(existing));
    }

    @Test
    void rejectsInvalidLabelsAndFileAsBenchDir(@TempDir Path dir) throws IOException {
        var badLabel = DevBenchExport.exportCsv(dir.toString(), "../bad", new long[] {100L}, new long[] {50L}, 1, 0L, 10);
        assertEquals(DevBenchExport.CsvStatus.SKIPPED_INVALID_LABEL, badLabel.status());
        assertFalse(Files.exists(dir.getParent().resolve("bad.csv")));

        Path fileAsDir = dir.resolve("not_a_dir");
        Files.writeString(fileAsDir, "x");
        var badDir = DevBenchExport.exportCsv(fileAsDir.toString(), "ok", new long[] {100L}, new long[] {50L}, 1, 0L, 10);
        assertEquals(DevBenchExport.CsvStatus.FAILED_PATH, badDir.status());
    }

    @Test
    void skipsEmptyRecordingWithoutCreatingFile(@TempDir Path dir) {
        var empty = DevBenchExport.exportCsv(dir.toString(), "empty", new long[4], new long[4], 0, 0L, 4);
        assertEquals(DevBenchExport.CsvStatus.SKIPPED_EMPTY, empty.status());
        assertFalse(Files.exists(dir.resolve("empty.csv")));
    }

    @Test
    void formatsStartAndStopBenchLines() {
        var snapshot = new DevBenchExport.BenchSnapshot(
            "minecraft:the_nether",
            true, 12.5, 64.0, -8.25,
            true, -90.0f, 12.5f,
            true, true, false, 18000L,
            "hybrid", "hybrid", "",
            true, 2, "DLSS",
            12, 12, 70, 74.5f,
            true, "render_pipeline.preset.rt_nrd_fsr", "off",
            "FIRST_PERSON", "SURVIVAL",
            1920, 1080, 1920, 1080,
            false, "FSR3 \"Upscaler\" (Radiante Hybrid)",
            1200, 3L
        );

        String start = DevBenchExport.formatBenchLine("m3d_nether", "start", snapshot);
        assertTrue(start.startsWith("[dev] bench m3d_nether start "));
        assertTrue(start.contains("dim=minecraft:the_nether"));
        assertTrue(start.contains("xyz=12.500,64.000,-8.250"));
        assertTrue(start.contains("yaw=-90.00 pitch=12.50"));
        assertTrue(start.contains("raining=true thundering=false daytime=18000"));
        assertTrue(start.contains("renderer=hybrid requested_renderer=hybrid fallback=none"));
        assertTrue(start.contains("fg=2x fg_active=true fg_backend=DLSS"));
        assertTrue(start.contains("rd=12 effective_rd=12 fov=70 effective_fov=74.50"));
        assertTrue(start.contains("rt=true preset=render_pipeline.preset.rt_nrd_fsr view=off"));
        assertTrue(start.contains("camera=FIRST_PERSON mode=SURVIVAL win=1920x1080 out=1920x1080 hdr=false"));
        assertTrue(start.contains("upscaler=\"FSR3 'Upscaler' (Radiante Hybrid)\""));
        assertFalse(start.contains("truncated="));

        String stop = DevBenchExport.formatBenchLine("m3d_nether", "stop", snapshot);
        assertTrue(stop.startsWith("[dev] bench m3d_nether stop "));
        assertTrue(stop.endsWith("frames=1200 dropped=3 truncated=true"));
    }
}
