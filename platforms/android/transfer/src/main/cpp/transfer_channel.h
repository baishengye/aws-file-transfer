#pragma once
#include "transfer_input.h"
#include <cstring>

namespace {
// C 层已校验 ETag。保留原始 UTF-8 字节，避免 NewStringUTF 对四字节字符的不同解释。
template<size_t N>
jbyteArray etagBytes(JNIEnv* env, const char (&etag)[N]) noexcept {
    const auto length = strnlen(etag, N);
    if (length == N) {
        check(env, FT_INTERNAL);
        return nullptr;
    }
    const auto size = static_cast<jsize>(length);
    auto bytes = env->NewByteArray(size);
    if (bytes && size) env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte*>(etag));
    return env->ExceptionCheck() ? nullptr : bytes;
}

// C 回调只在同步调用的线程执行。以下 JNI 引用和 JNIEnv 均随本次 JNI 调用退出而失效。
struct Channel {
    JNIEnv* env;
    jobject listener;
    jclass type = nullptr;
    jmethodID ctor = nullptr;
    jmethodID notify = nullptr;

    bool prepare() noexcept {
        type = env->FindClass("io/awsft/transfer/S3Transfer$Progress");
        if (!type) return false;
        ctor = env->GetMethodID(type, "<init>", "(JJJIIIZ[B)V");
        if (!ctor || !listener) return ctor != nullptr;
        jclass observer = env->GetObjectClass(listener);
        if (!observer) return false;
        notify = env->GetMethodID(observer, "onProgress", "(Lio/awsft/transfer/S3Transfer$Progress;)V");
        return notify != nullptr;
    }

    jobject snapshot(const ft_transfer_progress& value) const noexcept {
        auto tag = etagBytes(env, value.etag);
        if (!tag) return nullptr;
        auto result = env->NewObject(type, ctor, static_cast<jlong>(value.total_bytes),
            static_cast<jlong>(value.confirmed_bytes), static_cast<jlong>(value.transferred_bytes),
            static_cast<jint>(value.transferred_parts), static_cast<jint>(value.reused_parts),
            static_cast<jint>(value.peak_in_flight),
            value.completed ? JNI_TRUE : JNI_FALSE, tag);
        env->DeleteLocalRef(tag);
        return result;
    }

    static void report(const ft_transfer_progress* progress, void* context) noexcept {
        auto& channel = *static_cast<Channel*>(context);
        auto env = channel.env;
        if (env->ExceptionCheck()) return;
        auto event = channel.snapshot(*progress);
        if (!event) return;
        env->CallVoidMethod(channel.listener, channel.notify, event);
        // 仅隔离监听器抛出的异常，不打印宿主异常文本。每次释放局部引用以支持上万次回调。
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(event);
    }
};

} // namespace
