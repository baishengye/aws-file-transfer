#include "transfer_channel.h"
#include "system_ca.h"

namespace {
// URL 和请求头中可能包含签名和临时令牌，JNI 调用结束时覆盖本地字节副本。
struct SensitiveField {
    std::string text;
    ~SensitiveField() {
        volatile char* bytes = text.data();
        for (size_t i = 0; i < text.size(); ++i) bytes[i] = 0;
    }
};
} // namespace

extern "C" JNIEXPORT jobject JNICALL
Java_io_awsft_transfer_S3Transfer_nativeByUrl(JNIEnv* env, jclass, jbyteArray url, jbyteArray resourceId,
                                            jbyteArray destination, jobjectArray config, jlong partBytes,
                                            jint concurrency, jint maxParts, jlong ticket, jobject listener) noexcept {
    constexpr size_t limits[] = {4095, 100, 255};
    std::string params[3], resource;
    if (!fields(env, config, limits, params) || !read(env, resourceId, 1024, resource)) return nullptr;
    const ft_transfer_options options{
        sizeof(ft_transfer_options), FT_ABI_VERSION, params[0].c_str(), params[1].c_str(), params[2].c_str(),
        static_cast<uint64_t>(partBytes), static_cast<uint32_t>(concurrency), static_cast<uint32_t>(maxParts),
        static_cast<uint64_t>(ticket)
    };
    // 清理请求不携带 URL 或调度票据，不能在下载调用中误触发。
    if (!url) {
        if (destination || ticket || listener) {
            check(env, FT_INVALID);
            return nullptr;
        }
        const ft_presigned_target target{sizeof(ft_presigned_target), FT_ABI_VERSION, nullptr,
                                        resource.c_str(), nullptr};
        check(env, ft_s3_cleanup_url(&target, &options));
        return nullptr;
    }

    SensitiveField raw;
    std::string name;
    Channel channel{env, listener};
    if (!read(env, url, 32768, raw.text) || !read(env, destination, 255, name) || !channel.prepare()) return nullptr;
    const ft_presigned_target target{sizeof(ft_presigned_target), FT_ABI_VERSION, raw.text.c_str(),
                                    resource.c_str(), systemCA()};
    ft_transfer_progress value{};
    value.struct_size = sizeof(value);
    value.abi_version = FT_ABI_VERSION;
    const auto status = ft_s3_download_url_observed(&target, name.c_str(), &options,
                                                    listener ? Channel::report : nullptr, &channel, &value);
    return check(env, status) ? channel.snapshot(value) : nullptr;
}

extern "C" JNIEXPORT jlong JNICALL
Java_io_awsft_transfer_S3Transfer_nativeClaimUrlUpload(JNIEnv* env, jclass, jobjectArray config,
                                                      jbyteArray url) noexcept {
    constexpr size_t limits[] = {4095, 100, 255};
    std::string params[3];
    SensitiveField address;
    if (!fields(env, config, limits, params) || !read(env, url, 32768, address.text)) return 0;
    const ft_transfer_options options{
        sizeof(ft_transfer_options), FT_ABI_VERSION, params[0].c_str(), params[1].c_str(), params[2].c_str(),
        0, 1, 0, 0
    };
    uint64_t ticket = 0;
    const auto status = ft_scheduler_claim_url_upload(&options, address.text.c_str(), &ticket);
    return check(env, status) ? static_cast<jlong>(ticket) : 0;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_awsft_transfer_S3Transfer_nativeCancelUrlUpload(JNIEnv* env, jclass, jlong ticket) noexcept {
    const auto status = ft_scheduler_cancel_url_upload(ticket);
    return status != FT_NOT_FOUND && status != FT_CONFLICT && check(env, status);
}

extern "C" JNIEXPORT jobject JNICALL
Java_io_awsft_transfer_S3Transfer_nativeUploadByUrl(JNIEnv* env, jclass, jbyteArray url, jint fd,
                                                   jobjectArray headers, jobjectArray config, jlong ticket,
                                                   jobject listener) noexcept {
    constexpr size_t limits[] = {4095, 100, 255};
    std::string params[3];
    SensitiveField address, values[64];
    const char* array[64];
    const auto count = headers ? env->GetArrayLength(headers) : 0;
    if (count > 64 || count % 2) {
        check(env, FT_INVALID);
        return nullptr;
    }
    if (!fields(env, config, limits, params) || !read(env, url, 32768, address.text)) return nullptr;
    // 名称、值交替存储，保留签名时的字节顺序，不在 JNI 层做字符串拼接。
    for (jsize i = 0; i < count; ++i) {
        auto bytes = static_cast<jbyteArray>(env->GetObjectArrayElement(headers, i));
        if (env->ExceptionCheck()) return nullptr;
        const bool valid = read(env, bytes, i % 2 ? 8192 : 128, values[i].text);
        env->DeleteLocalRef(bytes);
        if (!valid) return nullptr;
        array[i] = values[i].text.c_str();
    }
    Descriptor source;
    Channel channel{env, listener};
    if (!source.copy(env, fd) || !channel.prepare()) return nullptr;
    const ft_transfer_options options{
        sizeof(ft_transfer_options), FT_ABI_VERSION, params[0].c_str(), params[1].c_str(), params[2].c_str(),
        0, 1, 0, static_cast<uint64_t>(ticket)
    };
    const ft_presigned_target target{sizeof(ft_presigned_target), FT_ABI_VERSION, address.text.c_str(),
                                    nullptr, systemCA()};
    ft_transfer_progress result{};
    result.struct_size = sizeof(result);
    result.abi_version = FT_ABI_VERSION;
    const auto status = ft_s3_upload_url_fd_observed(&target, source.fd, count ? array : nullptr, count, &options,
                                                    listener ? Channel::report : nullptr, &channel, &result);
    return check(env, status) ? channel.snapshot(result) : nullptr;
}
