#pragma once
#include "file_transfer_multipart.h"
#include <jni.h>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <string>

namespace {
// 固定错误码与 ArkTS、C 入口一致。禁止把请求、服务端错误文本或授权材料传给异常处理程序。
bool check(JNIEnv* env, ft_status status) noexcept {
    if (env->ExceptionCheck()) return false;
    if (status == FT_OK) return true;
    const char* message;
    switch (status) {
        case FT_INVALID: message = "FT_INVALID"; break;
        case FT_NOT_FOUND: message = "FT_NOT_FOUND"; break;
        case FT_CONFLICT: message = "FT_CONFLICT"; break;
        case FT_STORAGE_ERROR: message = "FT_STORAGE_ERROR"; break;
        case FT_OUT_OF_MEMORY: message = "FT_OUT_OF_MEMORY"; break;
        case FT_TOO_LARGE: message = "FT_TOO_LARGE"; break;
        case FT_S3_FAILED: message = "FT_S3_FAILED"; break;
        case FT_FILE_ERROR: message = "FT_FILE_ERROR"; break;
        case FT_EXPIRED: message = "FT_EXPIRED"; break;
        case FT_CHANGED: message = "FT_CHANGED"; break;
        case FT_UNCERTAIN: message = "FT_UNCERTAIN"; break;
        case FT_CANCELED: message = "FT_CANCELED"; break;
        case FT_BUSY: message = "FT_BUSY"; break;
        default: message = "FT_INTERNAL"; break;
    }
    jclass type = env->FindClass("java/lang/IllegalStateException");
    if (type) env->ThrowNew(type, message);
    return false;
}

// 输入由 Java 严格编码成标准 UTF-8。传输前拷贝到本次调用独占的缓冲区，无需长时间固定 JVM 数组。
bool read(JNIEnv* env, jbyteArray bytes, size_t limit, std::string& out) noexcept {
    if (!bytes) return check(env, FT_INVALID);
    const jsize size = env->GetArrayLength(bytes);
    if (size < 1 || static_cast<size_t>(size) > limit) return check(env, FT_INVALID);
    try {
        out.resize(size);
    } catch (...) {
        return check(env, FT_OUT_OF_MEMORY);
    }
    env->GetByteArrayRegion(bytes, 0, size, reinterpret_cast<jbyte*>(out.data()));
    if (env->ExceptionCheck()) return false;
    return out.find('\0') == std::string::npos || check(env, FT_INVALID);
}

template<size_t N>
bool fields(JNIEnv* env, jobjectArray input, const size_t (&limits)[N], std::string (&out)[N]) noexcept {
    if (!input || env->GetArrayLength(input) != static_cast<jsize>(N)) return check(env, FT_INVALID);
    for (size_t i = 0; i < N; ++i) {
        auto bytes = static_cast<jbyteArray>(env->GetObjectArrayElement(input, static_cast<jsize>(i)));
        if (env->ExceptionCheck()) return false;
        const bool valid = read(env, bytes, limits[i], out[i]);
        env->DeleteLocalRef(bytes);
        if (!valid) return false;
    }
    return true;
}

// 持有独立描述符，避免宿主从进度回调意外关闭并复用相同编号。
struct Descriptor {
    int fd = -1;
    bool copy(JNIEnv* env, jint source) noexcept {
        do {
            fd = fcntl(source, F_DUPFD_CLOEXEC, 0);
        } while (fd < 0 && errno == EINTR);
        return fd >= 0 || check(env, FT_FILE_ERROR);
    }
    ~Descriptor() { if (fd >= 0) close(fd); }
};
} // namespace
