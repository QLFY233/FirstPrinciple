package com.g2806.radiante.client;

import java.io.BufferedWriter;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.InvalidPathException;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Locale;
import java.util.regex.Pattern;

/**
 * Pure-Java helpers for {@code DevAutomation}'s {@code frames=start:<label>} / {@code frames=stop} benchmark logging
 * and optional raw CSV export controlled by {@link #ENV_BENCH_DIR}.
 */
final class DevBenchExport {

    static final String ENV_BENCH_DIR = "RADIANTE_BENCH_DIR";
    static final String CSV_HEADER = "frame,frame_ns,level_ns";
    private static final Pattern VALID_LABEL = Pattern.compile("^[A-Za-z0-9_-]+$");

    enum CsvStatus {
        SKIPPED_DISABLED,
        SKIPPED_INVALID_LABEL,
        SKIPPED_EMPTY,
        WROTE,
        FAILED_EXISTS,
        FAILED_PATH,
        FAILED_IO
    }

    record CsvResult(CsvStatus status, Path path, int rows, long dropped, boolean truncated, String message) {
    }

    record BenchSnapshot(
        String dimension,
        boolean hasPos,
        double x,
        double y,
        double z,
        boolean hasRot,
        float yaw,
        float pitch,
        boolean hasWorld,
        boolean raining,
        boolean thundering,
        long daytime,
        String renderer,
        String requestedRenderer,
        String fallback,
        boolean fgActive,
        int fgMultiplier,
        String fgBackend,
        int rd,
        int effectiveRd,
        int fov,
        float effectiveFov,
        boolean rt,
        String preset,
        String debugView,
        String cameraType,
        String gameMode,
        int winWidth,
        int winHeight,
        int outWidth,
        int outHeight,
        boolean hdr,
        String upscaler,
        int recordedFrames,
        long droppedFrames
    ) {
    }

    private DevBenchExport() {
    }

    static boolean isBenchDirEnabled(String benchDir) {
        return benchDir != null && !benchDir.isBlank();
    }

    static boolean isValidLabel(String label) {
        return label != null && VALID_LABEL.matcher(label).matches();
    }

    static String displayLabel(String label) {
        return label == null || label.isBlank() ? "-" : safeToken(label);
    }

    /**
     * Writes raw frame timings to {@code <benchDir>/<label>.csv} after recording has stopped. Never overwrites an
     * existing file and rejects labels outside {@code [A-Za-z0-9_-]+}.
     */
    static CsvResult exportCsv(String benchDir, String label, long[] frameNs, long[] levelNs, int count, long dropped,
        int capacity) {
        boolean truncated = dropped > 0L;
        if (!isBenchDirEnabled(benchDir)) {
            return new CsvResult(CsvStatus.SKIPPED_DISABLED, null, 0, dropped, truncated,
                ENV_BENCH_DIR + " not set");
        }
        if (!isValidLabel(label)) {
            return new CsvResult(CsvStatus.SKIPPED_INVALID_LABEL, null, 0, dropped, truncated,
                "invalid label '" + displayLabel(label) + "' (must match ^[A-Za-z0-9_-]+$)");
        }
        if (count < 0 || frameNs == null || levelNs == null || count > frameNs.length || count > levelNs.length) {
            return new CsvResult(CsvStatus.FAILED_IO, null, 0, dropped, truncated,
                "invalid frame buffer bounds: count=" + count);
        }
        if (count == 0) {
            return new CsvResult(CsvStatus.SKIPPED_EMPTY, null, 0, dropped, truncated,
                "no frames recorded (dropped=" + dropped + ")");
        }

        Path dir;
        try {
            dir = Path.of(benchDir).toAbsolutePath().normalize();
            if (Files.exists(dir) && !Files.isDirectory(dir)) {
                return new CsvResult(CsvStatus.FAILED_PATH, dir, 0, dropped, truncated,
                    ENV_BENCH_DIR + " is not a directory: " + dir);
            }
            Files.createDirectories(dir);
            dir = dir.toRealPath();
        } catch (InvalidPathException | IOException | SecurityException e) {
            return new CsvResult(CsvStatus.FAILED_PATH, null, 0, dropped, truncated,
                "cannot prepare " + ENV_BENCH_DIR + " '" + benchDir + "': " + e.getMessage());
        }

        Path target = dir.resolve(label + ".csv").normalize();
        if (!dir.equals(target.getParent()) || !target.startsWith(dir)) {
            return new CsvResult(CsvStatus.FAILED_PATH, target, 0, dropped, truncated,
                "refusing path outside " + ENV_BENCH_DIR + ": " + target);
        }

        boolean created = false;
        try (BufferedWriter writer = Files.newBufferedWriter(
            target, StandardCharsets.UTF_8, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
            created = true;
            writer.write(CSV_HEADER);
            writer.write('\n');
            StringBuilder line = new StringBuilder(64);
            for (int i = 0; i < count; i++) {
                line.setLength(0);
                line.append(i).append(',').append(frameNs[i]).append(',').append(levelNs[i]).append('\n');
                writer.write(line.toString());
            }
        } catch (FileAlreadyExistsException e) {
            return new CsvResult(CsvStatus.FAILED_EXISTS, target, 0, dropped, truncated,
                "refusing to overwrite existing file: " + target);
        } catch (IOException | SecurityException e) {
            String cleanup = "";
            if (created) {
                try {
                    Files.deleteIfExists(target);
                    cleanup = " (removed partial file)";
                } catch (IOException deleteError) {
                    cleanup = " (failed to remove partial file: " + deleteError.getMessage() + ")";
                }
            }
            return new CsvResult(CsvStatus.FAILED_IO, target, 0, dropped, truncated,
                "failed writing " + target + ": " + e.getMessage() + cleanup);
        }

        String msg = truncated
            ? String.format(Locale.ROOT, "wrote %s rows=%d truncated=true dropped=%d capacity=%d",
                target, count, dropped, capacity)
            : String.format(Locale.ROOT, "wrote %s rows=%d truncated=false dropped=0", target, count);
        return new CsvResult(CsvStatus.WROTE, target, count, dropped, truncated, msg);
    }

    /** Formats a single-line {@code [dev] bench <label> <start|stop> ...} marker for automated log parsing. */
    static String formatBenchLine(String label, String phase, BenchSnapshot s) {
        StringBuilder out = new StringBuilder(320);
        out.append("[dev] bench ")
            .append(displayLabel(label))
            .append(' ')
            .append(safeToken(phase))
            .append(" dim=").append(safeToken(s.dimension()));

        if (s.hasPos()) {
            out.append(String.format(Locale.ROOT, " xyz=%.3f,%.3f,%.3f", s.x(), s.y(), s.z()));
        } else {
            out.append(" xyz=none");
        }
        if (s.hasRot()) {
            out.append(String.format(Locale.ROOT, " yaw=%.2f pitch=%.2f", s.yaw(), s.pitch()));
        } else {
            out.append(" yaw=none pitch=none");
        }
        if (s.hasWorld()) {
            out.append(" raining=").append(s.raining())
                .append(" thundering=").append(s.thundering())
                .append(" daytime=").append(s.daytime());
        } else {
            out.append(" raining=unknown thundering=unknown daytime=-1");
        }

        int fgMult = Math.max(1, s.fgMultiplier());
        out.append(" renderer=").append(safeToken(s.renderer()))
            .append(" requested_renderer=").append(safeToken(s.requestedRenderer()))
            .append(" fallback=").append(safeToken(s.fallback()))
            .append(" fg=").append(fgMult).append('x')
            .append(" fg_active=").append(s.fgActive())
            .append(" fg_backend=").append(safeToken(s.fgBackend()))
            .append(" rd=").append(s.rd())
            .append(" effective_rd=").append(s.effectiveRd())
            .append(" fov=").append(s.fov());
        if (Float.isFinite(s.effectiveFov()) && s.effectiveFov() > 0.0f) {
            out.append(String.format(Locale.ROOT, " effective_fov=%.2f", s.effectiveFov()));
        } else {
            out.append(" effective_fov=none");
        }
        out.append(" rt=").append(s.rt())
            .append(" preset=").append(safeToken(s.preset()))
            .append(" view=").append(safeToken(s.debugView()))
            .append(" camera=").append(safeToken(s.cameraType()))
            .append(" mode=").append(safeToken(s.gameMode()))
            .append(" win=").append(formatSize(s.winWidth(), s.winHeight()))
            .append(" out=").append(formatSize(s.outWidth(), s.outHeight()))
            .append(" hdr=").append(s.hdr())
            .append(" upscaler=\"").append(safeQuoted(s.upscaler())).append('"');

        if ("stop".equals(phase)) {
            out.append(" frames=").append(s.recordedFrames())
                .append(" dropped=").append(s.droppedFrames())
                .append(" truncated=").append(s.droppedFrames() > 0L);
        }
        return out.toString();
    }

    private static String formatSize(int width, int height) {
        return width > 0 && height > 0 ? width + "x" + height : "none";
    }

    private static String safeToken(String value) {
        if (value == null || value.isBlank()) {
            return "none";
        }
        StringBuilder out = new StringBuilder(value.length());
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c <= ' ' || c == '"' || c == 127) {
                out.append('_');
            } else {
                out.append(c);
            }
        }
        return out.toString();
    }

    private static String safeQuoted(String value) {
        if (value == null || value.isBlank()) {
            return "none";
        }
        StringBuilder out = new StringBuilder(value.length());
        for (int i = 0; i < value.length(); i++) {
            char c = value.charAt(i);
            if (c == '\r' || c == '\n' || c == '\t') {
                out.append(' ');
            } else if (c == '"') {
                out.append('\'');
            } else {
                out.append(c);
            }
        }
        return out.toString().trim();
    }
}
