#include "transfer_channel.h"
#include "system_ca.h"
#include <jni.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace {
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
                                            jlong partBytes, jint concurrency, jint maxParts, jlong ticket,
                                            jobject listener) noexcept {
    constexpr jint upload = 1, download = 2, verify = 3, cleanup = 4;
    constexpr size_t limits[] = {4095, 100, 255};
    Target target;
    std::string params[3];
    if (!target.load(env, input, expiration) || !fields(env, config, limits, params)) return nullptr;
    const ft_transfer_options options{
        sizeof(ft_transfer_options), FT_ABI_VERSION, params[0].c_str(), params[1].c_str(), params[2].c_str(),
        static_cast<uint64_t>(partBytes), static_cast<uint32_t>(concurrency), static_cast<uint32_t>(maxParts),
        static_cast<uint64_t>(ticket)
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
