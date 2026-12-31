#include "file_transfer_multipart.h"
#include "file_transfer_s3.h"
#include <napi/native_api.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
constexpr size_t credentialLimit = 16 * 1024;
constexpr double maxSafeInteger = 9007199254740991.0;
enum class Operation { Put, Get, Upload, VerifyUpload, Download, Cleanup, DownloadByUrl, CleanupByUrl, UploadByUrl };

constexpr bool download(Operation op) {
    return op == Operation::Download || op == Operation::DownloadByUrl;
}

constexpr bool transfer(Operation op) {
    return op == Operation::Upload || op == Operation::UploadByUrl || download(op);
}

constexpr bool cleanup(Operation op) {
    return op == Operation::Cleanup || op == Operation::CleanupByUrl;
}

bool progressObject(napi_env env, const ft_transfer_progress& progress, napi_value& out) noexcept;

// 传输工作线程是唯一生产者，ArkTS 线程是唯一消费者。TSFN 仅负责唤醒，不携带工作项指针。
struct ProgressChannel {
    using Owner = std::shared_ptr<ProgressChannel>;
    std::atomic<napi_threadsafe_function> wake{nullptr};
    napi_ref listener = nullptr; // 仅 ArkTS 线程访问。
    std::array<ft_transfer_progress, 32> events{};
    std::atomic<size_t> written{0}, read{0};
    ft_transfer_progress latest{};
    bool overflow = false; // 工作线程退出后，完成回调才可读这两个溢出字段。

    static void report(const ft_transfer_progress* source, void* data) noexcept {
        auto& channel = *static_cast<ProgressChannel*>(data);
        auto event = *source;
        if (!event.completed) {
            event.etag[0] = '\0';
            event.peak_in_flight = 0;
        }
        const auto next = channel.written.load(std::memory_order_relaxed);
        if (next - channel.read.load(std::memory_order_acquire) == channel.events.size()) {
            // 缓存满时保留已排队的首批进度。后续新进度可取代溢出项，末次通知由完成回调兜底。
            channel.latest = event;
            channel.overflow = true;
            return;
        }
        channel.overflow = false;
        channel.events[next % channel.events.size()] = event;
        channel.written.store(next + 1, std::memory_order_release);
        const auto signal = channel.wake.load();
        // 队列满表示已有唤醒待处理，不能阻塞传输。环境关闭后不能再次使用该 TSFN。
        if (signal && napi_call_threadsafe_function(signal, nullptr, napi_tsfn_nonblocking) == napi_closing) {
            channel.wake.store(nullptr);
        }
    }

    void send(napi_env env, const ft_transfer_progress& event) const noexcept {
        napi_handle_scope scope;
        if (napi_open_handle_scope(env, &scope) != napi_ok) return;
        napi_value fn, receiver, arg, ignored;
        if (napi_get_reference_value(env, listener, &fn) == napi_ok && fn &&
            napi_get_undefined(env, &receiver) == napi_ok && progressObject(env, event, arg)) {
            napi_call_function(env, receiver, fn, 1, &arg, &ignored);
        }
        // 单次订阅回调异常不能中断后续通知、改变传输结果或泄露宿主异常。
        bool pending = false;
        if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
            napi_get_and_clear_last_exception(env, &ignored);
        }
        napi_close_handle_scope(env, scope);
    }

    void drain(napi_env env) noexcept {
        // 每次唤醒只处理进入时已提交的快照，防止生产者持续写入时长时间占用 ArkTS 线程。
        const auto end = written.load(std::memory_order_acquire);
        while (listener) {
            const auto index = read.load(std::memory_order_relaxed);
            if (index >= end) break;
            const auto snapshot = events[index % events.size()];
            read.store(index + 1, std::memory_order_release);
            send(env, snapshot);
        }
    }

    static void dispatch(napi_env env, napi_value, void* context, void*) noexcept {
        if (!env) return;
        const Owner channel = *static_cast<Owner*>(context);
        channel->drain(env);
    }

    static void finalize(napi_env, void* data, void*) noexcept {
        std::unique_ptr<Owner> owner(static_cast<Owner*>(data));
        (*owner)->wake.store(nullptr);
    }

    static bool subscribe(napi_env env, napi_value fn, napi_value name, Owner& channel) {
        // 提前完成可能抛出异常的分配。TSFN 和异步工作项分别持有通道，允许唤醒晚于工作项释放。
        channel = std::make_shared<ProgressChannel>();
        auto owner = std::make_unique<Owner>(channel);
        napi_threadsafe_function signal;
        if (napi_create_reference(env, fn, 1, &channel->listener) != napi_ok ||
            napi_create_threadsafe_function(env, nullptr, nullptr, name, 1, 1, owner.get(), finalize,
                                            owner.get(), dispatch, &signal) != napi_ok) return false;
        channel->wake.store(signal);
        owner.release(); // 交给 TSFN 的 finalize。
        return true;
    }

    // 仅在工作线程返回或未能入队时调用。先排空再移除订阅，迟到的唤醒不能在 Promise 完成后回调。
    void finish(napi_env env) noexcept {
        if (env && listener) {
            drain(env);
            if (overflow) send(env, latest);
            napi_delete_reference(env, listener);
        }
        listener = nullptr;
        if (const auto signal = wake.exchange(nullptr)) {
            napi_release_threadsafe_function(signal, napi_tsfn_release);
        }
    }
};

// 覆写桥接层临时缓冲区的有效字符。宿主仍须自行管理 ArkTS 中的原始凭证。
template<typename Char>
void erase(std::basic_string<Char>& text) noexcept {
    volatile Char* data = text.data();
    for (size_t i = 0; i < text.size(); ++i) data[i] = 0;
    text.clear();
}

// 工作项持有文件描述符和参数的独立副本，工作线程无需访问 ArkTS 对象。
struct Work {
    napi_async_work handle = nullptr;
    napi_deferred deferred = nullptr;
    int fd = -1;
    Operation operation;
    std::string endpoint, region, bucket, key, access, secret, token, ca, expected;
    int64_t expires = 0;
    std::string directory, scope, taskId, destination;
    std::string url, resourceId; // URL 仅在本轮传输期间持有。下载清理只需要稳定标识。
    std::vector<std::string> headers; // PUT 自定义请求头，按名称、值交替保存。
    ft_transfer_options options{};
    ft_transfer_progress progress{};
    ProgressChannel::Owner channel;
    ft_s3_result result{};
    ft_status status = FT_INTERNAL;

    bool usesOptions() const noexcept {
        return transfer(operation) || operation == Operation::VerifyUpload || cleanup(operation);
    }

    // 同步请求返回后尽早释放。析构时再次调用，覆盖校验失败、入队失败和取消路径。
    void releaseInputs() noexcept {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        erase(access);
        erase(secret);
        erase(token);
        erase(url);
        for (auto& field : headers) erase(field);
    }
    uint64_t ownedTicket = 0;
    void releaseTicket() noexcept {
        if (ownedTicket) ft_scheduler_release(ownedTicket);
        ownedTicket = 0;
    }
    ~Work() {
        releaseInputs();
        releaseTicket();
    }
};

// 转成 C 字符串前检查长度、内嵌 NUL 和 UTF-16 代理项，防止对象键或签名参数被截断。
bool readString(napi_env env, napi_value value, size_t limit, std::string& out, bool allowEmpty = false) {
    size_t bytes = 0, units = 0, copied = 0;
    if (napi_get_value_string_utf8(env, value, nullptr, 0, &bytes) != napi_ok || bytes > limit ||
        napi_get_value_string_utf16(env, value, nullptr, 0, &units) != napi_ok || units > bytes) return false;
    if (!bytes || !units) return allowEmpty && !bytes && !units;
    std::u16string text(units, u'\0');
    bool valid = napi_get_value_string_utf16(env, value, text.data(), units + 1, &copied) == napi_ok &&
                 copied == units;
    for (size_t i = 0; valid && i < units; ++i) {
        const char16_t c = text[i];
        if (c >= 0xd800 && c <= 0xdbff) {
            valid = ++i < units && text[i] >= 0xdc00 && text[i] <= 0xdfff;
        } else {
            valid = c != 0 && (c < 0xdc00 || c > 0xdfff);
        }
    }
    erase(text);
    if (!valid) return false;
    out.resize(bytes);
    return napi_get_value_string_utf8(env, value, out.data(), bytes + 1, &copied) == napi_ok &&
           copied == bytes && out.find('\0') == std::string::npos;
}

// 文件描述符、到期秒数和调度参数只接受可精确表示的非负整数，避免转换时静默取整或溢出。
bool integer(napi_env env, napi_value value, double max, int64_t& out) noexcept {
    double number;
    if (napi_get_value_double(env, value, &number) != napi_ok || !std::isfinite(number) ||
        number < 0 || number > max || std::trunc(number) != number) return false;
    out = static_cast<int64_t>(number);
    return true;
}

bool readOptions(napi_env env, napi_value options, Work& job) {
    napi_valuetype type;
    napi_value field;
    int64_t bytes, concurrency, maxParts;
    auto text = [&](const char* name, size_t max, std::string& out) {
        return napi_get_named_property(env, options, name, &field) == napi_ok && readString(env, field, max, out);
    };
    auto number = [&](const char* name, int64_t min, int64_t max, int64_t& out) {
        return napi_get_named_property(env, options, name, &field) == napi_ok &&
               integer(env, field, max, out) && out >= min;
    };
    const bool uploadPlan = job.operation == Operation::Upload || job.operation == Operation::VerifyUpload;
    if (napi_typeof(env, options, &type) != napi_ok || type != napi_object ||
        !text("directory", PATH_MAX - 1, job.directory) || job.directory.front() != '/' ||
        !text("scope", 100, job.scope) || !text("taskId", 255, job.taskId) ||
        !number("partBytes", uploadPlan ? (5 << 20) : (256 << 10), 8 << 20, bytes) ||
        !number("concurrency", 1, FT_MAX_CONCURRENT_PARTS, concurrency) || !number("maxParts", 0, 10000, maxParts)) return false;
    if (napi_get_named_property(env, options, "ticket", &field) != napi_ok ||
        napi_typeof(env, field, &type) != napi_ok) return false;
    if (type != napi_undefined) {
        int64_t ticket;
        if (!integer(env, field, maxSafeInteger, ticket) || !ticket) return false;
        job.options.scheduler_ticket = static_cast<uint64_t>(ticket);
    }
    job.options.struct_size = sizeof(job.options);
    job.options.abi_version = FT_ABI_VERSION;
    job.options.part_bytes = static_cast<uint64_t>(bytes);
    job.options.concurrency = static_cast<uint32_t>(concurrency);
    job.options.max_parts = static_cast<uint32_t>(maxParts);
    return true;
}

// 目标仅允许单个文件名，保留内部临时文件前缀。文件是否存在由实际发布文件的核心检查。
bool validName(const std::string& name) noexcept {
    if (name == "." || name == ".." || name.compare(0, 4, ".ft-") == 0) return false;
    for (size_t i = 0; i < name.size(); ++i) {
        const auto c = static_cast<unsigned char>(name[i]);
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7f) return false;
        if (c == 0xc2 && i + 1 < name.size() && static_cast<unsigned char>(name[i + 1]) < 0xa0) return false;
    }
    return true;
}

ft_status inputs(napi_env env, napi_callback_info info, Work& job, napi_value& observer,
                 napi_value& onAdmission) {
    napi_value args[7], value;
    size_t count = 7;
    napi_valuetype type;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok) return FT_INVALID;
    if (job.operation == Operation::CleanupByUrl) {
        // 取消后只清理本地临时文件，无需有效 URL、系统证书目录或新的网络授权。
        return count == 2 && readString(env, args[0], 1024, job.resourceId) && readOptions(env, args[1], job)
            ? FT_OK : FT_INVALID;
    }
    const bool observable = transfer(job.operation);
    const size_t required = job.operation == Operation::Put || cleanup(job.operation) ? 3u : 4u;
    if ((count != required && !(observable && (count == 5 || count == 6))) ||
        napi_typeof(env, args[0], &type) != napi_ok || type != napi_object) return FT_INVALID;
    if (count >= 5) {
        if (napi_typeof(env, args[4], &type) != napi_ok ||
            (type != napi_undefined && type != napi_function)) return FT_INVALID;
        if (type == napi_function) observer = args[4];
    }
    if (count == 6) {
        if (napi_typeof(env, args[5], &type) != napi_ok ||
            (type != napi_undefined && type != napi_function)) return FT_INVALID;
        if (type == napi_function) onAdmission = args[5];
    }

    if (download(job.operation)) {
        if (!readString(env, args[1], 255, job.destination) || !validName(job.destination)) return FT_INVALID;
    } else if (!cleanup(job.operation)) {
        int64_t fd = 0;
        if (!integer(env, args[1], INT_MAX, fd)) return FT_INVALID;
        // 目标和选项的属性访问器可能执行 ArkTS 代码。提前复制 fd，防止原描述符关闭后被复用。
        do {
            job.fd = fcntl(static_cast<int>(fd), F_DUPFD_CLOEXEC, 0);
        } while (job.fd < 0 && errno == EINTR);
        if (job.fd < 0) return FT_FILE_ERROR;
    }
    // 清理依据任务库中的原始绑定，调用方不传源描述符或目标文件名。
    if (job.usesOptions() && !readOptions(env, args[cleanup(job.operation) ? 1 : 2], job)) return FT_INVALID;

    auto field = [&](const char* name, size_t limit, std::string& dst) {
        return napi_get_named_property(env, args[0], name, &value) == napi_ok &&
               readString(env, value, limit, dst);
    };
    // 保留 URL 原始转义和签名查询参数，既不重签也不读取无关的 S3 临时凭据。
    const bool putUrl = job.operation == Operation::UploadByUrl;
    const bool signedUrl = job.operation == Operation::DownloadByUrl || putUrl;
    if (signedUrl) {
        if (!field("url", 32768, job.url)) return FT_INVALID;
        if (putUrl) {
            // ArkTS 对象不能传入工作线程。先限制字符串数和每项长度，再交给核心校验 HTTP 语法。
            if (napi_get_named_property(env, args[0], "headers", &value) != napi_ok ||
                napi_typeof(env, value, &type) != napi_ok) return FT_INVALID;
            if (type != napi_undefined) {
                bool array = false;
                uint32_t length = 0;
                if (napi_is_array(env, value, &array) != napi_ok || !array ||
                    napi_get_array_length(env, value, &length) != napi_ok || length > 64 || length % 2) return FT_INVALID;
                job.headers.resize(length);
                for (uint32_t i = 0; i < length; ++i) {
                    napi_value entry;
                    if (napi_get_element(env, value, i, &entry) != napi_ok ||
                        !readString(env, entry, i % 2 ? 8192 : 128, job.headers[i])) return FT_INVALID;
                }
            }
        } else if (!field("resourceId", 1024, job.resourceId)) return FT_INVALID;
    } else {
        if (!field("endpoint", 512, job.endpoint) || !field("region", 64, job.region) ||
            !field("bucket", 63, job.bucket) || !field("objectKey", 1024, job.key) ||
            (job.operation == Operation::Get && !readString(env, args[2], sizeof(job.result.etag) - 1, job.expected)) ||
            napi_get_named_property(env, args[0], "expirationUnixSeconds", &value) != napi_ok ||
            !integer(env, value, maxSafeInteger, job.expires) || !job.expires) return FT_INVALID;
        if (!field("accessKeyId", credentialLimit, job.access) ||
            !field("secretAccessKey", credentialLimit, job.secret) ||
            !field("sessionToken", credentialLimit, job.token)) return FT_INVALID;
    }
    const auto& address = signedUrl ? job.url : job.endpoint;
    // 仅在已复制的端点明确选择 HTTPS 时向 ArkTS 同步获取系统 CA 目录。
    // 保留对旧版直接传入目录字符串的兼容。证书目录不可用时绝不改用 HTTP。
    if (address.compare(0, 8, "https://") == 0) {
        napi_value ca = args[required - 1];
        if (napi_typeof(env, ca, &type) != napi_ok) return FT_INVALID;
        if (type == napi_function) {
            napi_value receiver;
            if (napi_get_undefined(env, &receiver) != napi_ok ||
                napi_call_function(env, receiver, ca, 0, nullptr, &value) != napi_ok) return FT_INVALID;
            ca = value;
        }
        if (!readString(env, ca, PATH_MAX - 1, job.ca) || job.ca[0] != '/') return FT_INVALID;
    } else if (address.compare(0, 7, "http://") != 0) {
        return FT_INVALID;
    }
    return FT_OK;
}

// 在工作线程同步调用 C ABI。目标字符串指针和 fd 仅在调用期间借给原生传输实现。
void execute(napi_env, void* data) noexcept {
    auto& job = *static_cast<Work*>(data);
    const ft_s3_target target{
        sizeof(ft_s3_target), FT_ABI_VERSION, job.endpoint.c_str(), job.region.c_str(), job.bucket.c_str(),
        job.key.c_str(), job.access.c_str(), job.secret.c_str(), job.token.c_str(), job.expires, job.ca.c_str()
    };
    try {
        if (job.usesOptions()) {
            job.options.directory = job.directory.c_str();
            job.options.scope = job.scope.c_str();
            job.options.task_id = job.taskId.c_str();
            if (job.operation == Operation::CleanupByUrl || job.operation == Operation::DownloadByUrl ||
                job.operation == Operation::UploadByUrl) {
                const ft_presigned_target grant{sizeof(ft_presigned_target), FT_ABI_VERSION,
                    job.url.empty() ? nullptr : job.url.c_str(), job.resourceId.c_str(), job.ca.c_str()};
                if (cleanup(job.operation)) {
                    job.status = ft_s3_cleanup_url(&grant, &job.options);
                } else {
                    job.progress.struct_size = sizeof(job.progress);
                    job.progress.abi_version = FT_ABI_VERSION;
                    auto observer = job.channel ? ProgressChannel::report : nullptr;
                    if (job.operation == Operation::UploadByUrl) {
                        std::array<const char*, 64> fields{};
                        for (size_t i = 0; i < job.headers.size(); ++i) fields[i] = job.headers[i].c_str();
                        job.status = ft_s3_upload_url_fd_observed(&grant, job.fd, fields.data(),
                            static_cast<uint32_t>(job.headers.size()), &job.options, observer, job.channel.get(),
                            &job.progress);
                    } else {
                        job.status = ft_s3_download_url_observed(&grant, job.destination.c_str(), &job.options,
                            observer, job.channel.get(), &job.progress);
                    }
                }
            } else if (job.operation == Operation::Cleanup) {
                job.status = ft_s3_cleanup_cancelled(&target, &job.options);
            } else {
                job.progress.struct_size = sizeof(job.progress);
                job.progress.abi_version = FT_ABI_VERSION;
                if (job.operation == Operation::VerifyUpload) {
                    // 核实合并结果仅调用远端只读接口，失败时也不得回退到上传或重发合并。
                    job.status = ft_s3_verify_upload_fd(&target, job.fd, &job.options, &job.progress);
                } else if (job.operation == Operation::Upload) {
                    job.status = job.channel
                        ? ft_s3_upload_fd_observed(&target, job.fd, &job.options, ProgressChannel::report,
                                                  job.channel.get(), &job.progress)
                        : ft_s3_upload_fd(&target, job.fd, &job.options, &job.progress);
                } else {
                    job.status = job.channel
                        ? ft_s3_download_file_observed(&target, job.destination.c_str(), &job.options,
                                                       ProgressChannel::report, job.channel.get(), &job.progress)
                        : ft_s3_download_file(&target, job.destination.c_str(), &job.options, &job.progress);
                }
            }
        } else {
            job.result.struct_size = sizeof(job.result);
            job.result.abi_version = FT_ABI_VERSION;
            job.status = job.operation == Operation::Get
                ? ft_s3_get_fd(&target, job.fd, job.expected.c_str(), &job.result)
                : ft_s3_put_fd(&target, job.fd, &job.result);
        }
    } catch (const std::bad_alloc&) {
        job.status = FT_OUT_OF_MEMORY;
    } catch (...) {
        job.status = FT_INTERNAL;
    }
    job.releaseInputs();
}

const char* code(ft_status status) noexcept {
    switch (status) {
        case FT_INVALID: return "FT_INVALID";
        case FT_NOT_FOUND: return "FT_NOT_FOUND";
        case FT_CONFLICT: return "FT_CONFLICT";
        case FT_STORAGE_ERROR: return "FT_STORAGE_ERROR";
        case FT_OUT_OF_MEMORY: return "FT_OUT_OF_MEMORY";
        case FT_TOO_LARGE: return "FT_TOO_LARGE";
        case FT_S3_FAILED: return "FT_S3_FAILED";
        case FT_FILE_ERROR: return "FT_FILE_ERROR";
        case FT_EXPIRED: return "FT_EXPIRED";
        case FT_CHANGED: return "FT_CHANGED";
        case FT_UNCERTAIN: return "FT_UNCERTAIN";
        case FT_BUSY: return "FT_BUSY";
        case FT_CANCELED: return "FT_CANCELED";
        default: return "FT_INTERNAL";
    }
}

void reject(napi_env env, napi_deferred deferred, ft_status status) noexcept {
    // 目标属性访问器抛出的异常可能包含凭证。清除原异常，只向调用方返回固定错误码。
    bool pending = false;
    napi_value error, message;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
        napi_get_and_clear_last_exception(env, &error);
    }
    if (napi_create_string_utf8(env, code(status), NAPI_AUTO_LENGTH, &message) == napi_ok &&
        napi_create_error(env, message, message, &error) == napi_ok) {
        napi_reject_deferred(env, deferred, error);
    } else if (napi_get_undefined(env, &error) == napi_ok) {
        napi_reject_deferred(env, deferred, error);
    }
}

// 校验对象长度与 ETag 缓冲区边界，仅返回公开元数据，文件正文留在原生层。
bool resultObject(napi_env env, const ft_s3_result& result, napi_value& out) noexcept {
    const auto length = strnlen(result.etag, sizeof(result.etag));
    napi_value value;
    return result.bytes <= FT_SMALL_OBJECT_MAX && length < sizeof(result.etag) &&
           napi_create_object(env, &out) == napi_ok &&
           napi_create_uint32(env, static_cast<uint32_t>(result.bytes), &value) == napi_ok &&
           napi_set_named_property(env, out, "bytes", value) == napi_ok &&
           napi_create_int32(env, result.http_status, &value) == napi_ok &&
           napi_set_named_property(env, out, "httpStatus", value) == napi_ok &&
           napi_create_string_utf8(env, result.etag, length, &value) == napi_ok &&
           napi_set_named_property(env, out, "etag", value) == napi_ok;
}

// 保留完整的 64 位字节数，避免经过 ArkTS number 后损失精度。完成回调内不分配 C++ 字符串。
bool progressObject(napi_env env, const ft_transfer_progress& progress, napi_value& out) noexcept {
    napi_value value;
    auto bytes = [&](const char* key, uint64_t count) {
        char digits[20];
        const auto converted = std::to_chars(digits, digits + sizeof(digits), count);
        return converted.ec == std::errc{} &&
               napi_create_string_utf8(env, digits, converted.ptr - digits, &value) == napi_ok &&
               napi_set_named_property(env, out, key, value) == napi_ok;
    };
    auto number = [&](const char* key, uint32_t count) {
        return napi_create_uint32(env, count, &value) == napi_ok &&
               napi_set_named_property(env, out, key, value) == napi_ok;
    };
    const auto length = strnlen(progress.etag, sizeof(progress.etag));
    return length < sizeof(progress.etag) && progress.completed <= 1 &&
           progress.confirmed_bytes <= progress.transferred_bytes && progress.transferred_bytes <= progress.total_bytes &&
           napi_create_object(env, &out) == napi_ok &&
           bytes("totalBytes", progress.total_bytes) && bytes("confirmedBytes", progress.confirmed_bytes) &&
           bytes("transferredBytes", progress.transferred_bytes) &&
           number("transferredParts", progress.transferred_parts) && number("reusedParts", progress.reused_parts) &&
           number("peakInFlight", progress.peak_in_flight) &&
           napi_get_boolean(env, progress.completed != 0, &value) == napi_ok &&
           napi_set_named_property(env, out, "completed", value) == napi_ok &&
           napi_create_string_utf8(env, progress.etag, length, &value) == napi_ok &&
           napi_set_named_property(env, out, "etag", value) == napi_ok;
}

bool makeResult(napi_env env, const Work& job, napi_value& result) noexcept {
    if (cleanup(job.operation)) return napi_get_undefined(env, &result) == napi_ok;
    return job.usesOptions() ? progressObject(env, job.progress, result) : resultObject(env, job.result, result);
}

// 完成回调在 ArkTS 线程处理 Promise，同时负责释放成功入队的工作项。
void complete(napi_env env, napi_status status, void* data) noexcept {
    std::unique_ptr<Work> job(static_cast<Work*>(data));
    if (job->channel) job->channel->finish(env);
    // 先归还自动取得的名额，再结束 Promise，避免后续同目标调用误报冲突。
    job->releaseTicket();
    if (!env) return;
    napi_value result;
    if (status != napi_ok) job->status = FT_INTERNAL;
    if (job->status == FT_OK && makeResult(env, *job, result)) {
        napi_resolve_deferred(env, job->deferred, result);
    } else {
        reject(env, job->deferred, job->status);
    }
    if (job->handle) napi_delete_async_work(env, job->handle);
}

// 已获准的长传输不占用 ArkTS 公共工作池。即使 8 个文件同时传输，SQLite 和控制命令也能继续执行。
// 每轮只为已分配名额的任务启动线程，额外计数拦截伪造或重复的 ticket，避免无界创建线程。
struct TransferWorker {
    using Owner = std::shared_ptr<TransferWorker>;
    static inline std::atomic<unsigned> active{0};
    std::atomic<napi_threadsafe_function> signal{nullptr};
    std::unique_ptr<Work> job;

    static void dispatch(napi_env env, napi_value, void* context, void*) noexcept {
        auto& worker = **static_cast<Owner*>(context);
        complete(env, napi_ok, worker.job.release());
    }

    static void finalize(napi_env, void* context, void*) noexcept {
        std::unique_ptr<Owner> owner(static_cast<Owner*>(context));
        (*owner)->signal.store(nullptr);
    }

    static void run(Owner worker) noexcept {
        execute(nullptr, worker->job.get());
        --active;
        const auto signal = worker->signal.exchange(nullptr);
        if (!signal) return;
        if (napi_call_threadsafe_function(signal, nullptr, napi_tsfn_nonblocking) != napi_closing) {
            napi_release_threadsafe_function(signal, napi_tsfn_release);
        }
    }

    static ft_status start(napi_env env, std::unique_ptr<Work>& job) noexcept {
        if (active.fetch_add(1) >= FT_MAX_CONCURRENT_FILES) {
            --active;
            return FT_BUSY;
        }
        Owner worker;
        napi_threadsafe_function signal = nullptr;
        try {
            worker = std::make_shared<TransferWorker>();
            auto owner = std::make_unique<Owner>(worker);
            napi_value name;
            if (napi_create_string_utf8(env, "TransferWorker", NAPI_AUTO_LENGTH, &name) != napi_ok ||
                napi_create_threadsafe_function(env, nullptr, nullptr, name, 1, 1, owner.get(), finalize,
                                                owner.get(), dispatch, &signal) != napi_ok) {
                --active;
                return FT_INTERNAL;
            }
            owner.release();
            worker->signal.store(signal);
            worker->job = std::move(job);
            std::thread(run, worker).detach();
            return FT_OK;
        } catch (...) {
            --active;
            if (signal) {
                job = std::move(worker->job);
                napi_release_threadsafe_function(signal, napi_tsfn_abort);
            }
            return FT_INTERNAL;
        }
    }
};

// 排队期间只保留任务参数与进度订阅，不占用 N-API 工作线程。即使原生调度器同步通知，
// 也通过 TSFN 在 ArkTS 线程派发，避免工作池全部等待名额后无法启动已获准的传输或暂停命令。
struct Admission {
    using Owner = std::shared_ptr<Admission>;
    std::atomic<napi_threadsafe_function> signal{nullptr};
    napi_deferred deferred = nullptr;
    std::unique_ptr<Work> automatic; // 直接调用 ResumableTransfer 的任务，主动申请名额。

    // 仅在 ArkTS 线程调用。等待通知在同步入队后触发，获准通知由 TSFN 持有并在启动工作线程前派发。
    static void report(napi_env env, napi_value listener, bool queued) noexcept {
        if (!listener) return;
        napi_value receiver, value, ignored;
        if (napi_get_undefined(env, &receiver) == napi_ok && napi_get_boolean(env, queued, &value) == napi_ok)
            napi_call_function(env, receiver, listener, 1, &value, &ignored);
        bool pending = false;
        if (napi_is_exception_pending(env, &pending) == napi_ok && pending)
            napi_get_and_clear_last_exception(env, &ignored);
    }

    static void dispatch(napi_env env, napi_value listener, void* context, void* result) noexcept {
        if (!env) return;
        auto& admission = **static_cast<Owner*>(context);
        auto status = static_cast<ft_status>(reinterpret_cast<intptr_t>(result));
        auto job = std::move(admission.automatic);
        if (job) {
            if (status == FT_OK) {
                report(env, listener, false);
                status = TransferWorker::start(env, job);
            }
            if (status == FT_OK) return;
            if (job->channel) job->channel->finish(env);
        } else if (status == FT_OK) {
            napi_value value;
            if (napi_get_undefined(env, &value) == napi_ok) {
                napi_resolve_deferred(env, admission.deferred, value);
                return;
            }
            status = FT_INTERNAL;
        }
        reject(env, admission.deferred, status);
    }

    static void notify(ft_status status, void* context) noexcept {
        std::unique_ptr<Owner> owner(static_cast<Owner*>(context));
        const auto signal = (*owner)->signal.exchange(nullptr);
        if (!signal) return;
        if (napi_call_threadsafe_function(signal, reinterpret_cast<void*>(static_cast<intptr_t>(status)),
                                          napi_tsfn_nonblocking) != napi_closing) {
            napi_release_threadsafe_function(signal, napi_tsfn_release);
        }
    }

    static void finalize(napi_env, void* data, void*) noexcept {
        std::unique_ptr<Owner> owner(static_cast<Owner*>(data));
        (*owner)->signal.store(nullptr);
        (*owner)->automatic.reset();
    }

    static ft_status wait(napi_env env, uint64_t ticket, napi_deferred deferred, std::unique_ptr<Work>& job,
                          napi_value listener = nullptr) noexcept {
        try {
            auto admission = std::make_shared<Admission>();
            auto jsOwner = std::make_unique<Owner>(admission);
            auto callback = std::make_unique<Owner>(admission);
            napi_value name;
            napi_threadsafe_function signal;
            if (napi_create_string_utf8(env, "TransferAdmission", NAPI_AUTO_LENGTH, &name) != napi_ok ||
                napi_create_threadsafe_function(env, listener, nullptr, name, 1, 1, jsOwner.get(), finalize,
                                                jsOwner.get(), dispatch, &signal) != napi_ok) return FT_INTERNAL;
            jsOwner.release();
            admission->signal.store(signal);
            admission->deferred = deferred;
            admission->automatic = std::move(job);
            // 先转交所有权，回调可能在注册返回前直接触发。
            auto raw = callback.release();
            const auto status = ft_scheduler_on_ready(ticket, notify, raw);
            if (status != FT_OK) {
                callback.reset(raw);
                job = std::move(admission->automatic);
                napi_release_threadsafe_function(signal, napi_tsfn_abort);
            }
            return status;
        } catch (const std::bad_alloc&) {
            return FT_OUT_OF_MEMORY;
        } catch (...) {
            return FT_INTERNAL;
        }
    }
};

napi_value failure(napi_env env, ft_status status) noexcept {
    napi_throw_error(env, code(status), code(status));
    return nullptr;
}

napi_value configure(napi_env env, napi_callback_info info) noexcept {
    size_t count = 6;
    napi_value args[6], result;
    int64_t files, parts, requests, uploads, downloads;
    if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || (count != 3 && count != 5) ||
        !integer(env, args[0], FT_MAX_CONCURRENT_FILES, files) ||
        !integer(env, args[1], FT_MAX_CONCURRENT_PARTS, parts) ||
        !integer(env, args[2], FT_MAX_CONCURRENT_REQUESTS, requests) ||
        (count == 5 && (!integer(env, args[3], FT_MAX_CONCURRENT_FILES, uploads) ||
                        !integer(env, args[4], FT_MAX_CONCURRENT_FILES, downloads)))) return failure(env, FT_INVALID);
    const auto status = count == 3 ? ft_scheduler_configure(files, parts, requests)
                                   : ft_scheduler_configure_ex(files, parts, requests, uploads, downloads);
    if (status != FT_OK) return failure(env, status);
    return napi_get_undefined(env, &result) == napi_ok ? result : failure(env, FT_INTERNAL);
}

napi_value stats(napi_env env, napi_callback_info) noexcept {
    uint32_t running, waiting, reserved;
    ft_scheduler_stats(&running, &waiting, &reserved);
    napi_value result;
    auto field = [&](const char* name, uint32_t n) {
        napi_value value;
        return napi_create_uint32(env, n, &value) == napi_ok &&
               napi_set_named_property(env, result, name, value) == napi_ok;
    };
    return napi_create_object(env, &result) == napi_ok && field("running", running) && field("waiting", waiting) &&
           field("reservedRequests", reserved) ? result : failure(env, FT_INTERNAL);
}

// 创建实例只接收任务标识及写入目标，不接收目标的授权、文件描述符等敏感参数。
ft_status claimTask(Work& job, uint64_t* ticket) noexcept {
    job.options.directory = job.directory.c_str();
    job.options.scope = job.scope.c_str();
    job.options.task_id = job.taskId.c_str();
    if (job.operation == Operation::UploadByUrl)
        return ft_scheduler_claim_url_upload(&job.options, job.url.c_str(), ticket);
    if (download(job.operation))
        return ft_scheduler_claim(&job.options, FT_DOWNLOAD, nullptr, nullptr, nullptr, job.destination.c_str(), ticket);
    return ft_scheduler_claim(&job.options, FT_UPLOAD, job.endpoint.c_str(), job.bucket.c_str(), job.key.c_str(),
                              nullptr, ticket);
}

napi_value claim(napi_env env, napi_callback_info info) noexcept {
    try {
        size_t count = 6;
        napi_value args[6], result;
        std::string direction;
        Work job{};
        if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok || (count != 3 && count != 5) ||
            !readString(env, args[1], 8, direction)) return failure(env, FT_INVALID);
        if (direction == "download" && count == 3) {
            job.operation = Operation::Download;
            if (!readString(env, args[2], 255, job.destination) || !validName(job.destination))
                return failure(env, FT_INVALID);
        } else if (direction == "putUrl" && count == 3) {
            job.operation = Operation::UploadByUrl;
            if (!readString(env, args[2], 32768, job.url)) return failure(env, FT_INVALID);
        } else if (direction == "upload" && count == 5) {
            job.operation = Operation::Upload;
            if (!readString(env, args[2], 270, job.endpoint) || !readString(env, args[3], 63, job.bucket) ||
                !readString(env, args[4], 1024, job.key)) return failure(env, FT_INVALID);
        } else return failure(env, FT_INVALID);
        if (!readOptions(env, args[0], job) || job.options.scheduler_ticket) return failure(env, FT_INVALID);
        uint64_t ticket = 0;
        const auto status = claimTask(job, &ticket);
        if (status != FT_OK) return failure(env, status);
        if (napi_create_int64(env, ticket, &result) == napi_ok) return result;
        ft_scheduler_release(ticket);
        return failure(env, FT_INTERNAL);
    } catch (const std::bad_alloc&) {
        return failure(env, FT_OUT_OF_MEMORY);
    } catch (...) {
        return failure(env, FT_INTERNAL);
    }
}

bool readTicket(napi_env env, napi_callback_info info, int64_t& ticket) noexcept {
    size_t count = 2;
    napi_value args[2];
    return napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok && count == 1 &&
           integer(env, args[0], maxSafeInteger, ticket) && ticket != 0;
}

// 在同一次加锁操作中读取当前任务是否入队等待，不能用全局等待数量推断单个任务的状态。
napi_value enqueue(napi_env env, napi_callback_info info) noexcept {
    int64_t ticket;
    napi_value result;
    if (!readTicket(env, info, ticket)) return failure(env, FT_INVALID);
    uint32_t waiting = 0;
    const auto status = ft_scheduler_enqueue_ex(ticket, &waiting);
    if (status != FT_OK) return failure(env, status);
    return napi_get_boolean(env, waiting != 0, &result) == napi_ok ? result : failure(env, FT_INTERNAL);
}

template<ft_status (*action)(uint64_t)>
napi_value change(napi_env env, napi_callback_info info) noexcept {
    int64_t ticket;
    napi_value result;
    if (!readTicket(env, info, ticket)) return failure(env, FT_INVALID);
    const auto status = action(ticket);
    if constexpr (action == ft_scheduler_withdraw || action == ft_scheduler_cancel_url_upload) {
        if (status != FT_OK && status != FT_CONFLICT &&
            !(action == ft_scheduler_cancel_url_upload && status == FT_NOT_FOUND)) return failure(env, status);
        return napi_get_boolean(env, status == FT_OK, &result) == napi_ok ? result : failure(env, FT_INTERNAL);
    }
    if (status != FT_OK) return failure(env, status);
    return napi_get_undefined(env, &result) == napi_ok ? result : failure(env, FT_INTERNAL);
}

napi_value ready(napi_env env, napi_callback_info info) noexcept {
    int64_t ticket;
    napi_deferred deferred;
    napi_value promise;
    if (napi_create_promise(env, &deferred, &promise) != napi_ok) return failure(env, FT_INTERNAL);
    std::unique_ptr<Work> job;
    const auto status = readTicket(env, info, ticket) ? Admission::wait(env, ticket, deferred, job) : FT_INVALID;
    if (status != FT_OK) reject(env, deferred, status);
    return promise;
}

template<Operation operation>
napi_value queue(napi_env env, napi_callback_info info) noexcept {
    napi_deferred deferred;
    napi_value promise;
    if (napi_create_promise(env, &deferred, &promise) != napi_ok) {
        napi_throw_error(env, "FT_INTERNAL", "FT_INTERNAL");
        return nullptr;
    }
    try {
        auto job = std::make_unique<Work>();
        job->operation = operation;
        job->deferred = deferred;
        napi_value observer = nullptr, onAdmission = nullptr;
        const auto status = inputs(env, info, *job, observer, onAdmission);
        if (status != FT_OK) {
            reject(env, deferred, status);
            return promise;
        }
        // 直接调用先申请全局名额。托管任务已持有名额，不能重复申请。
        constexpr bool scheduled = transfer(operation);
        uint32_t waiting = 0;
        if (scheduled && !job->options.scheduler_ticket) {
            auto claimed = claimTask(*job, &job->ownedTicket);
            if (claimed == FT_OK) claimed = ft_scheduler_enqueue_ex(job->ownedTicket, &waiting);
            if (claimed != FT_OK) {
                reject(env, deferred, claimed);
                return promise;
            }
            job->options.scheduler_ticket = job->ownedTicket;
        }
        napi_value name;
        const char* label = operation == Operation::UploadByUrl ? "UrlUpload" :
                            job->usesOptions() ? "ResumableTransfer" : "SmallObjectTransfer";
        if (napi_create_string_utf8(env, label, NAPI_AUTO_LENGTH, &name) != napi_ok ||
            (observer && !ProgressChannel::subscribe(env, observer, name, job->channel)) ||
            (!scheduled && napi_create_async_work(env, nullptr, name, execute, complete, job.get(), &job->handle) != napi_ok)) {
            if (job->channel) job->channel->finish(env);
            reject(env, deferred, FT_INTERNAL);
            return promise;
        }
        ft_status queued;
        if (job->ownedTicket) {
            queued = Admission::wait(env, job->ownedTicket, deferred, job, onAdmission);
            if (queued == FT_OK && waiting) Admission::report(env, onAdmission, true);
        } else if (scheduled) {
            // 外部传入的 ticket 由调用方在 ready 完成后交给本次请求。
            Admission::report(env, onAdmission, false);
            queued = TransferWorker::start(env, job);
        } else {
            queued = napi_queue_async_work(env, job->handle) == napi_ok ? FT_OK : FT_INTERNAL;
            if (queued == FT_OK) job.release();
        }
        if (queued != FT_OK) {
            if (job->handle) napi_delete_async_work(env, job->handle);
            if (job->channel) job->channel->finish(env);
            reject(env, deferred, queued);
        }
    } catch (const std::bad_alloc&) {
        reject(env, deferred, FT_OUT_OF_MEMORY);
    } catch (...) {
        reject(env, deferred, FT_INTERNAL);
    }
    return promise;
}

napi_value init(napi_env env, napi_value exports) noexcept {
    const napi_property_descriptor properties[] = {
        {"configure", nullptr, configure, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"stats", nullptr, stats, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"claim", nullptr, claim, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"enqueue", nullptr, enqueue, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"ready", nullptr, ready, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"withdraw", nullptr, change<ft_scheduler_withdraw>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancelUrlUpload", nullptr, change<ft_scheduler_cancel_url_upload>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"finish", nullptr, change<ft_scheduler_finish>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"release", nullptr, change<ft_scheduler_release>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"put", nullptr, queue<Operation::Put>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"get", nullptr, queue<Operation::Get>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"upload", nullptr, queue<Operation::Upload>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"verifyUpload", nullptr, queue<Operation::VerifyUpload>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"download", nullptr, queue<Operation::Download>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"uploadByUrl", nullptr, queue<Operation::UploadByUrl>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"downloadByUrl", nullptr, queue<Operation::DownloadByUrl>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cleanupByUrl", nullptr, queue<Operation::CleanupByUrl>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cleanup", nullptr, queue<Operation::Cleanup>, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    return napi_define_properties(env, exports, sizeof(properties) / sizeof(properties[0]), properties)
           == napi_ok ? exports : nullptr;
}

napi_module module = {1, 0, nullptr, init, "fts3", nullptr, {nullptr}};
} // 匿名命名空间

extern "C" __attribute__((constructor)) void RegisterSmallObjectTransfer() {
    napi_module_register(&module);
}
