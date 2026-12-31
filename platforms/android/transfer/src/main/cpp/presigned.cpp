#include "transfer_channel.h"
#include "system_ca.h"

namespace {
// URL 中可能包含签名和临时令牌，JNI 调用结束时覆盖本地字节副本。
struct SignedUrl {
    std::string text;
    ~SignedUrl() {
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

    SignedUrl raw;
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
