#include "prism/all_extern.hpp"
#include "prism/middleware/jni_support.hpp"
#include "com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy.h"
#include "prism/render/hybrid_capture.hpp"

#include <string>

namespace jni = prism::jni;

extern "C" {

JNIEXPORT jboolean JNICALL Java_com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy_startCaptureNative(
    JNIEnv *env, jclass, jstring name, jint radiusBlocks, jint frameCount) {
    return jni::boolean(jni::guard("[Radiante] HybridCaptureProxy.startCaptureNative", false, [&] {
        const std::string sceneName = jni::utf8(env, name).value_or(std::string("scene"));
        return HybridCapture::instance().startCapture(sceneName, static_cast<int>(radiusBlocks),
                                                      static_cast<int>(frameCount));
    }));
}

JNIEXPORT void JNICALL Java_com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy_cancelCaptureNative(JNIEnv *,
                                                                                                         jclass) {
    jni::guard("[Radiante] HybridCaptureProxy.cancelCaptureNative", [] { HybridCapture::instance().cancel(); });
}

JNIEXPORT jint JNICALL Java_com_g2806_radiante_client_proxy_vulkan_HybridCaptureProxy_pollStatusNative(
    JNIEnv *env, jclass, jobjectArray outDetail) {
    std::string detail;
    const int status = jni::guard("[Radiante] HybridCaptureProxy.pollStatusNative", HybridCapture::kStatusIdle,
                                  [&] { return HybridCapture::instance().pollStatus(detail); });
    if (outDetail != nullptr && env->GetArrayLength(outDetail) > 0) {
        jstring text = env->NewStringUTF(detail.c_str());
        env->SetObjectArrayElement(outDetail, 0, text);
        env->DeleteLocalRef(text);
    }
    return static_cast<jint>(status);
}

} // extern "C"
