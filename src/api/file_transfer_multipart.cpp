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

ft_status invoke(const ft_s3_target* target, int source, const char* destination, Operation operation,
                 const ft_transfer_options* options, ft_transfer_progress* out,
                 ft_progress_callback callback = nullptr, void* context = nullptr) noexcept {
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
        require(target && options && options->abi_version == FT_ABI_VERSION &&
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
        std::string path;
        const auto status = ft::validateS3Target(*target, path);
        if (status != FT_OK) return status;
        ft::schedule::Permit permit;
        if (operation == Operation::Upload || operation == Operation::Download) {
            const auto admission = permit.acquire(current, *target, destination);
            if (admission != FT_OK) return admission;
        }
        auto remote = ft::mp::connect(*target, path);
        require(remote != nullptr, FT_S3_FAILED);
        // 目标字符串不包含任何授权材料。凭据续签不改变同一任务的可恢复性。
        const auto storage = std::string(target->endpoint) + "\n" + target->region + "\n" + path;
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
