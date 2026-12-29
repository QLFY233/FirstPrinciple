package com.g2806.radiante.client.proxy.vulkan;

import com.g2806.radiante.client.DevAutomation;
import com.g2806.radiante.client.RadianteClient;

/**
 * Dev-gated JNI bridge to the native {@code .rlscene} v1 ({@code renderlab.scene/1}) Hybrid capture exporter.
 */
public final class HybridCaptureProxy {

    public static final int STATUS_IDLE = 0;
    public static final int STATUS_RECORDING = 1;
    public static final int STATUS_DONE = 2;
    public static final int STATUS_FAILED = -1;

    public record Status(int code, String detail) {
    }

    private HybridCaptureProxy() {
    }

    /** True only in development runs (scripted automation, RADIANTE_DEV_CAPTURE env, or -Dradiante.hybridCapture=true). */
    public static boolean isEnabled() {
        return DevAutomation.isScripted()
            || System.getenv("RADIANTE_DEV_CAPTURE") != null
            || Boolean.getBoolean("radiante.hybridCapture");
    }

    /** Arms a new .rlscene v1 capture session under radiante/captures/. Returns false if disabled, unloaded, or busy. */
    public static boolean startCapture(String name, int radiusBlocks, int frameCount) {
        if (!isEnabled() || !RadianteClient.isNativeLoaded()) {
            return false;
        }
        String safeName = name == null ? "scene" : name;
        return startCaptureNative(safeName, radiusBlocks, frameCount);
    }

    /** Cancels any active capture session and removes its staging directory. */
    public static void cancelCapture() {
        if (!RadianteClient.isNativeLoaded()) {
            return;
        }
        cancelCaptureNative();
    }

    /** Polls native capture status; terminal states (DONE / FAILED) reset to IDLE once read. */
    public static int pollStatus(String[] outDetail) {
        if (!RadianteClient.isNativeLoaded()) {
            if (outDetail != null && outDetail.length > 0) {
                outDetail[0] = "";
            }
            return STATUS_IDLE;
        }
        return pollStatusNative(outDetail);
    }

    /** Convenience wrapper returning both the status code and its ASCII detail string. */
    public static Status pollStatus() {
        String[] detail = new String[1];
        int code = pollStatus(detail);
        return new Status(code, detail[0] != null ? detail[0] : "");
    }

    private static native boolean startCaptureNative(String name, int radiusBlocks, int frameCount);

    private static native void cancelCaptureNative();

    private static native int pollStatusNative(String[] outDetail);
}
