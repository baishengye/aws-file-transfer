#include "file_transfer_multipart.h"
#include "system_ca.h"
#include <jni.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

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

struct Target {
    std::string text[7];
    ft_s3_target value{};

    bool load(JNIEnv* env, jobjectArray input, jlong expiration) noexcept {
        constexpr size_t limits[] = {270, 63, 63, 1024, 1024, 4096, 65536};
        if (!fields(env, input, limits, text)) return false;
        value = {sizeof(value), FT_ABI_VERSION, text[0].c_str(), text[1].c_str(), text[2].c_str(),
                 text[3].c_str(), text[4].c_str(), text[5].c_str(), text[6].c_str(), expiration, systemCA()};
        return true;
    }

    ~Target() {
        // 包括输入校验提前退出的情况，均覆盖桥接层持有的三个凭证副本。
        for (size_t i = 4; i < 7; ++i) {
            volatile char* p = text[i].data();
            for (size_t j = 0; j < text[i].size(); ++j) p[j] = 0;
        }
    }
};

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

// C 回调只在同步调用的线程执行。以下 JNI 引用和 JNIEnv 均随一次 nativeParts 调用退出而失效。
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

extern "C" JNIEXPORT jobject JNICALL
Java_io_awsft_transfer_S3Transfer_nativeObject(JNIEnv* env, jclass, jobjectArray input, jlong expiration,
                                             jint fd, jboolean download, jbyteArray expected) noexcept {
    Target target;
    Descriptor file;
    std::string etag;
    if (!target.load(env, input, expiration) || (download && !read(env, expected, 255, etag)) ||
        !file.copy(env, fd)) return nullptr;
    auto type = env->FindClass("io/awsft/transfer/S3Transfer$Result");
    if (!type) return nullptr;
    auto ctor = env->GetMethodID(type, "<init>", "(JI[B)V");
    if (!ctor) return nullptr;
    ft_s3_result value{};
    value.struct_size = sizeof(value);
    value.abi_version = FT_ABI_VERSION;
    const auto status = download ? ft_s3_get_fd(&target.value, file.fd, etag.c_str(), &value)
                                 : ft_s3_put_fd(&target.value, file.fd, &value);
    if (!check(env, status)) return nullptr;
    auto tag = etagBytes(env, value.etag);
    return tag ? env->NewObject(type, ctor, static_cast<jlong>(value.bytes), static_cast<jint>(value.http_status), tag)
               : nullptr;
}

extern "C" JNIEXPORT jobject JNICALL
Java_io_awsft_transfer_S3Transfer_nativeParts(JNIEnv* env, jclass, jint operation, jobjectArray input,
                                            jlong expiration, jint fd, jbyteArray destination, jobjectArray config,
                                            jlong partBytes, jint concurrency, jint maxParts, jobject listener) noexcept {
    constexpr jint upload = 1, download = 2, verify = 3, cleanup = 4;
    constexpr size_t limits[] = {4095, 100, 255};
    Target target;
    std::string params[3];
    if (!target.load(env, input, expiration) || !fields(env, config, limits, params)) return nullptr;
    const ft_transfer_options options{
        sizeof(ft_transfer_options), FT_ABI_VERSION, params[0].c_str(), params[1].c_str(), params[2].c_str(),
        static_cast<uint64_t>(partBytes), static_cast<uint32_t>(concurrency), static_cast<uint32_t>(maxParts)
    };
    if (operation == cleanup) {
        check(env, ft_s3_cleanup_cancelled(&target.value, &options));
        return nullptr;
    }

    Descriptor source;
    std::string name;
    if (operation == upload || operation == verify) {
        if (!source.copy(env, fd)) return nullptr;
    } else if (operation == download) {
        if (!read(env, destination, 255, name)) return nullptr;
    } else {
        check(env, FT_INVALID);
        return nullptr;
    }
    Channel channel{env, listener};
    if (!channel.prepare()) return nullptr;
    const auto callback = listener ? Channel::report : nullptr;
    ft_transfer_progress value{};
    value.struct_size = sizeof(value);
    value.abi_version = FT_ABI_VERSION;
    ft_status status;
    if (operation == upload) {
        status = ft_s3_upload_fd_observed(&target.value, source.fd, &options, callback, &channel, &value);
    } else if (operation == download) {
        status = ft_s3_download_file_observed(&target.value, name.c_str(), &options, callback, &channel, &value);
    } else {
        status = ft_s3_verify_upload_fd(&target.value, source.fd, &options, &value);
    }
    return check(env, status) ? channel.snapshot(value) : nullptr;
}
