#include "api/s3_target.h"
#include "runtime/multipart.h"
#include "runtime/scheduler.h"
#include <cstddef>
#include <cstring>
#include <new>
#include <stdexcept>

namespace {
using ft::mp::require;
using ft::mp::Operation;

bool bounded(const char* s, size_t max) {
    return s && *s && strnlen(s, max + 1) <= max;
}

// 授权串是不可解析重组的凭据。仅分离 origin 用于连接，原始 path + query 逐字发送。
void splitUrl(const ft_presigned_target& grant, std::string& origin, std::string& path) {
    require(bounded(grant.url, 32768), FT_INVALID);
    const std::string_view url(grant.url);
    const auto scheme = url.find("://");
    require(scheme == 4 || scheme == 5, FT_INVALID);
    const auto slash = url.find('/', scheme + 3);
    require(slash != url.npos && slash <= 270, FT_INVALID);
    origin.assign(url.substr(0, slash));
    require(ft::validStorageOrigin(origin.c_str(), grant.system_ca_directory), FT_INVALID);
    auto hex = [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    for (size_t i = slash; i < url.size(); ++i) {
        const unsigned char c = url[i];
        require(c > 32 && c < 127 && c != '#' && c != '\\', FT_INVALID);
        if (c == '%') require(i + 2 < url.size() && hex(url[i + 1]) && hex(url[i + 2]), FT_INVALID);
    }
    path.assign(url.substr(slash));
}

ft_status invoke(const ft_s3_target* target, int source, const char* destination, Operation operation,
                 const ft_transfer_options* options, ft_transfer_progress* out,
                 ft_progress_callback callback = nullptr, void* context = nullptr,
                 const ft_presigned_target* grant = nullptr) noexcept {
    // 旧版 C 调用方只留出了 etag 之前及其自身的空间，按原布局写回且只报告确认事件。
    constexpr auto legacySize = offsetof(ft_transfer_progress, transferred_bytes);
    if (!out || out->abi_version != FT_ABI_VERSION ||
        (out->struct_size != legacySize && out->struct_size < sizeof(*out))) return FT_INVALID;
    ft_transfer_progress progress{};
    const size_t size = out->struct_size == legacySize ? legacySize : sizeof(progress);
    progress.struct_size = static_cast<uint32_t>(size);
    progress.abi_version = FT_ABI_VERSION;
    std::memcpy(out, &progress, size);
    try {
        // 0.1.x 调用者的结构体以 max_parts 结尾，只读取其实际提供的字节。
        constexpr auto legacyOptions = offsetof(ft_transfer_options, scheduler_ticket);
        require((target || grant) && options && options->abi_version == FT_ABI_VERSION &&
                (options->struct_size == legacyOptions || options->struct_size >= sizeof(*options)), FT_INVALID);
        ft_transfer_options current{};
        std::memcpy(&current, options, options->struct_size == legacyOptions ? legacyOptions : sizeof(current));
        current.struct_size = sizeof(current);
        options = &current;
        // 上传与上传核实沿用 S3 分片下限。Range 下载允许更小的独立区间，
        // 清理则还会核对数据库中原任务的方向、大小及存储目标。
        const bool uploadPlan = operation == Operation::Upload || operation == Operation::VerifyUpload;
        const uint64_t minimum = uploadPlan ? 5u * 1024 * 1024 : 256u * 1024;
        require(bounded(options->directory, 4095) && options->directory[0] == '/' &&
                bounded(options->scope, 100) && bounded(options->task_id, 255) &&
                options->part_bytes >= minimum && options->part_bytes <= 8u * 1024 * 1024 &&
                options->concurrency >= 1 && options->concurrency <= FT_MAX_CONCURRENT_PARTS && options->max_parts <= 10000, FT_INVALID);
        if (operation == Operation::Download) require(ft::schedule::validDestination(destination), FT_INVALID);
        if (uploadPlan) require(source >= 0, FT_FILE_ERROR);
        std::string origin, path, storage;
        if (grant) {
            require(grant->struct_size >= sizeof(*grant) && grant->abi_version == FT_ABI_VERSION &&
                    bounded(grant->resource_id, 1024), FT_INVALID);
            const std::string_view id(grant->resource_id);
            require(id.find("://") == id.npos && id.find_first_of("\r\n") == id.npos, FT_INVALID);
            // 独立命名空间，不参与端点签名。持久化前由运行时摘要，续签允许路径和主机变化。
            storage = "presigned-get\n" + std::string(id);
            if (operation == Operation::Download) splitUrl(*grant, origin, path);
        } else {
            const auto status = ft::validateS3Target(*target, path);
            if (status != FT_OK) return status;
            storage = std::string(target->endpoint) + "\n" + target->region + "\n" + path;
        }
        ft::schedule::Permit permit;
        if (operation == Operation::Upload || operation == Operation::Download) {
            // 下载的互斥键只取本地目录和目标文件名，避免把临时 URL 交给调度器。
            const ft_s3_target empty{};
            const auto admission = permit.acquire(current, grant ? empty : *target, destination);
            if (admission != FT_OK) return admission;
        }
        auto remote = grant ? ft::mp::connectUrl(origin, path, origin.empty() ? nullptr : grant->system_ca_directory)
                            : ft::mp::connect(*target, path);
        require(remote != nullptr, FT_S3_FAILED);
        ft::mp::run(*remote, storage, source, destination, *options, progress, operation, callback, context);
        std::memcpy(out, &progress, size);
        return FT_OK;
    } catch (const ft::mp::Failure& error) {
        return error.status;
    } catch (const std::bad_alloc&) {
        return FT_OUT_OF_MEMORY;
    } catch (const std::invalid_argument&) {
        return FT_INVALID;
    } catch (const std::runtime_error&) {
        return FT_S3_FAILED;
    } catch (...) {
        return FT_INTERNAL;
    }
}
} // namespace

extern "C" ft_status ft_s3_upload_fd(const ft_s3_target* target, int fd, const ft_transfer_options* options,
                                     ft_transfer_progress* out) {
    return invoke(target, fd, nullptr, Operation::Upload, options, out);
}

extern "C" ft_status ft_s3_download_file(const ft_s3_target* target, const char* destination,
                                         const ft_transfer_options* options, ft_transfer_progress* out) {
    return invoke(target, -1, destination, Operation::Download, options, out);
}

extern "C" ft_status ft_s3_verify_upload_fd(const ft_s3_target* target, int fd, const ft_transfer_options* options,
                                            ft_transfer_progress* out) {
    return invoke(target, fd, nullptr, Operation::VerifyUpload, options, out);
}

extern "C" ft_status ft_s3_cleanup_cancelled(const ft_s3_target* target, const ft_transfer_options* options) {
    ft_transfer_progress unused{};
    unused.struct_size = sizeof(unused);
    unused.abi_version = FT_ABI_VERSION;
    return invoke(target, -1, nullptr, Operation::Cleanup, options, &unused);
}

extern "C" ft_status ft_s3_upload_fd_observed(const ft_s3_target* target, int fd, const ft_transfer_options* options,
                                              ft_progress_callback callback, void* user_data, ft_transfer_progress* out) {
    return invoke(target, fd, nullptr, Operation::Upload, options, out, callback, user_data);
}

extern "C" ft_status ft_s3_download_file_observed(const ft_s3_target* target, const char* destination,
                                                  const ft_transfer_options* options, ft_progress_callback callback,
                                                  void* user_data, ft_transfer_progress* out) {
    return invoke(target, -1, destination, Operation::Download, options, out, callback, user_data);
}

extern "C" ft_status ft_s3_download_url_observed(const ft_presigned_target* target, const char* destination,
    const ft_transfer_options* options, ft_progress_callback callback, void* user_data, ft_transfer_progress* out) {
    return invoke(nullptr, -1, destination, Operation::Download, options, out, callback, user_data, target);
}

extern "C" ft_status ft_s3_cleanup_url(const ft_presigned_target* target, const ft_transfer_options* options) {
    ft_transfer_progress result{};
    result.struct_size = sizeof(result);
    result.abi_version = FT_ABI_VERSION;
    return invoke(nullptr, -1, nullptr, Operation::Cleanup, options, &result, nullptr, nullptr, target);
}
