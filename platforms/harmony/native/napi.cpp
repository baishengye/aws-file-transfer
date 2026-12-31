#include "file_transfer_multipart.h"
#include <napi/native_api.h>

#include <climits>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {
enum class Operation { Pending, Unfinished, Acknowledge, Get, Pause, Resume, Cancel,
                       QueueList, QueueAdd, QueuePause, QueueRemove };

constexpr bool listsTasks(Operation operation) noexcept {
    return operation == Operation::Pending || operation == Operation::Unfinished || operation == Operation::QueueList;
}

// ArkTS 线程复制入参，工作线程仅访问原生副本，完成回调再将结果转换为 ArkTS 值。
struct Work {
    napi_async_work handle = nullptr;
    napi_deferred deferred = nullptr;
    Operation operation;
    std::string directory, scope, task;
    std::vector<std::string> taskIds;
    std::string resource, result, bytes, confirmed, phase, direction, intent;
    struct Record {
        std::string task;
        bool download, paused;
    };
    std::vector<Record> records;
    bool pendingAck = false, paused = false;
    ft_status status = FT_INTERNAL;
};

// 将目录、scope 和任务 ID 传给 C ABI 前，先核对类型、UTF-8 字节数和 UTF-16 代理项。
// 拒绝内嵌 NUL 和截断输入，避免不同标识在 C 字符串边界处变成同一值。
bool readString(napi_env env, napi_value value, size_t maxBytes, std::string& out) {
    napi_valuetype type;
    size_t bytes = 0, units = 0, copied = 0;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_string ||
        napi_get_value_string_utf8(env, value, nullptr, 0, &bytes) != napi_ok ||
        !bytes || bytes > maxBytes ||
        napi_get_value_string_utf16(env, value, nullptr, 0, &units) != napi_ok ||
        !units || units > bytes) return false;
    std::u16string text(units, u'\0');
    if (napi_get_value_string_utf16(env, value, text.data(), units + 1, &copied) != napi_ok ||
        copied != units) return false;
    for (size_t i = 0; i < units; ++i) {
        if (!text[i] || (text[i] >= 0xdc00 && text[i] <= 0xdfff)) return false;
        if (text[i] >= 0xd800 && text[i] <= 0xdbff) {
            if (++i == units || text[i] < 0xdc00 || text[i] > 0xdfff) return false;
        }
    }
    out.resize(bytes);
    return napi_get_value_string_utf8(env, value, out.data(), bytes + 1, &copied) == napi_ok &&
           copied == bytes && out.find('\0') == std::string::npos;
}

// 每次异步操作在同一工作线程打开、使用并关闭任务库句柄，期间不调用 ArkTS 接口。
void execute(napi_env, void* data) noexcept {
    auto& job = *static_cast<Work*>(data);
    try {
        ft_store* raw = nullptr;
        const auto opened = ft_store_open(job.directory.c_str(), job.scope.c_str(), &raw);
        std::unique_ptr<ft_store, decltype(&ft_store_close)> store(raw, ft_store_close);
        if (opened != FT_OK) {
            job.status = opened;
            return;
        }
        // 等待日志与传输断点由同一作用域管理。只复制任务标识、方向和暂停状态。
        if (job.operation == Operation::QueueList) {
            const ft_queue_record* rows = nullptr;
            uint32_t count = 0;
            job.status = ft_store_queue_list(store.get(), &rows, &count);
            if (job.status != FT_OK) return;
            job.records.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                job.records.push_back({rows[i].task_id, rows[i].direction == FT_DOWNLOAD, rows[i].paused != 0});
            }
            return;
        }
        if (job.operation == Operation::QueueAdd) {
            job.status = ft_store_queue_add(store.get(), job.task.c_str(),
                                            job.direction == "upload" ? FT_UPLOAD : FT_DOWNLOAD, job.paused);
            return;
        }
        if (job.operation == Operation::QueuePause) {
            job.status = ft_store_queue_pause(store.get(), job.task.c_str(), job.paused);
            return;
        }
        if (job.operation == Operation::QueueRemove) {
            job.status = ft_store_queue_remove(store.get(), job.task.c_str());
            return;
        }
        if (job.operation == Operation::Acknowledge) {
            job.status = ft_store_acknowledge(store.get(), job.task.c_str());
            return;
        }
        if (!listsTasks(job.operation)) {
            ft_task_view view{};
            view.struct_size = sizeof(view);
            view.abi_version = FT_ABI_VERSION;
            job.status = ft_store_get(store.get(), job.task.c_str(), &view);
            if (job.status != FT_OK) return;
            if (job.operation != Operation::Get) {
                // 只允许控制活动任务。上传合并或下载发布一旦开始，不能再改写执行意图。
                if (view.phase != FT_ACTIVE) {
                    job.status = FT_CONFLICT;
                    return;
                }
                const auto intent = job.operation == Operation::Pause ? FT_PAUSE :
                                    job.operation == Operation::Cancel ? FT_CANCEL : FT_RUN;
                // 由事务再次核对阶段与代次。重复设置相同意图不增加代次，冲突时不覆盖并发修改。
                job.status = ft_store_change(store.get(), job.task.c_str(), view.epoch, intent);
                return;
            }
            // 视图借用句柄内存。在下一次库调用或关闭前复制公开字段，保留字节数的完整精度。
            job.resource = view.resource_id;
            job.result = view.result_id;
            job.bytes = std::to_string(view.size_bytes);
            job.confirmed = std::to_string(view.confirmed_bytes);
            job.direction = view.direction == FT_DOWNLOAD ? "download" : "upload";
            job.phase = view.phase == FT_SUCCEEDED ? "succeeded" :
                        view.phase == FT_FINALIZING ? "finalizing" : "active";
            job.intent = view.intent == FT_PAUSE ? "pause" : view.intent == FT_CANCEL ? "cancel" : "run";
            job.pendingAck = view.pending_ack != 0;
            return;
        }
        const char* const* ids = nullptr;
        uint32_t count = 0;
        const auto listed = job.operation == Operation::Unfinished
            ? ft_store_unfinished(store.get(), &ids, &count)
            : ft_store_pending(store.get(), &ids, &count);
        if (listed != FT_OK) {
            job.status = listed;
            return;
        }
        // 返回的数组及字符串均归任务库所有，跨线程按原查询顺序传递任务 ID 的副本。
        job.taskIds.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (!ids || !ids[i] || !*ids[i]) return;
            job.taskIds.emplace_back(ids[i]);
        }
        job.status = FT_OK;
    } catch (const std::bad_alloc&) {
        job.status = FT_OUT_OF_MEMORY;
    } catch (...) {
        job.status = FT_INTERNAL;
    }
}

const char* errorCode(ft_status status) noexcept {
    switch (status) {
        case FT_INVALID: return "FT_INVALID";
        case FT_BUSY: return "FT_BUSY";
        case FT_NOT_FOUND: return "FT_NOT_FOUND";
        case FT_CONFLICT: return "FT_CONFLICT";
        case FT_STORAGE_ERROR: return "FT_STORAGE_ERROR";
        case FT_OUT_OF_MEMORY: return "FT_OUT_OF_MEMORY";
        default: return "FT_INTERNAL";
    }
}

// 错误码与消息均为固定代码，避免暴露私有目录、任务参数或 SQLite 诊断信息。
void reject(napi_env env, napi_deferred deferred, ft_status status) noexcept {
    napi_value code, error;
    if (napi_create_string_utf8(env, errorCode(status), NAPI_AUTO_LENGTH, &code) == napi_ok &&
        napi_create_error(env, code, code, &error) == napi_ok) {
        napi_reject_deferred(env, deferred, error);
    } else if (napi_get_undefined(env, &error) == napi_ok) {
        napi_reject_deferred(env, deferred, error);
    }
}

bool makeResult(napi_env env, const Work& job, napi_value* result) noexcept {
    if (!listsTasks(job.operation) && job.operation != Operation::Get) {
        return napi_get_undefined(env, result) == napi_ok;
    }
    if (job.operation == Operation::Get) {
        napi_value value;
        auto field = [&](const char* key, const std::string& text) {
            return napi_create_string_utf8(env, text.data(), text.size(), &value) == napi_ok &&
                   napi_set_named_property(env, *result, key, value) == napi_ok;
        };
        return napi_create_object(env, result) == napi_ok &&
               field("taskId", job.task) && field("resourceId", job.resource) && field("resultId", job.result) &&
               field("totalBytes", job.bytes) && field("confirmedBytes", job.confirmed) &&
               field("direction", job.direction) && field("intent", job.intent) && field("phase", job.phase) &&
               napi_get_boolean(env, job.pendingAck, &value) == napi_ok &&
               napi_set_named_property(env, *result, "pendingAck", value) == napi_ok;
    }
    const bool journal = job.operation == Operation::QueueList;
    const size_t count = journal ? job.records.size() : job.taskIds.size();
    if (napi_create_array_with_length(env, count, result) != napi_ok) return false;
    // 数组属于外层作用域，每轮单独释放元素的临时句柄，防止长列表累积句柄。
    for (uint32_t i = 0; i < count; ++i) {
        napi_handle_scope scope;
        if (napi_open_handle_scope(env, &scope) != napi_ok) return false;
        napi_value item;
        bool ok;
        if (journal) {
            const auto& row = job.records[i];
            napi_value value;
            ok = napi_create_object(env, &item) == napi_ok &&
                 napi_create_string_utf8(env, row.task.data(), row.task.size(), &value) == napi_ok &&
                 napi_set_named_property(env, item, "taskId", value) == napi_ok &&
                 napi_create_string_utf8(env, row.download ? "download" : "upload", NAPI_AUTO_LENGTH, &value) == napi_ok &&
                 napi_set_named_property(env, item, "direction", value) == napi_ok &&
                 napi_get_boolean(env, row.paused, &value) == napi_ok &&
                 napi_set_named_property(env, item, "paused", value) == napi_ok;
        } else {
            const auto& id = job.taskIds[i];
            ok = napi_create_string_utf8(env, id.data(), id.size(), &item) == napi_ok;
        }
        ok = ok && napi_set_element(env, *result, i, item) == napi_ok;
        if (napi_close_handle_scope(env, scope) != napi_ok || !ok) return false;
    }
    return true;
}

// 回到 ArkTS 线程后再创建快照或列表、完成 Promise，并回收本次工作项。
void complete(napi_env env, napi_status status, void* data) noexcept {
    std::unique_ptr<Work> job(static_cast<Work*>(data));
    if (!env) return;
    napi_value result;
    if (status != napi_ok) job->status = FT_INTERNAL;
    if (job->status == FT_OK && makeResult(env, *job, &result)) {
        napi_resolve_deferred(env, job->deferred, result);
    } else {
        reject(env, job->deferred, job->status);
    }
    napi_delete_async_work(env, job->handle);
}

template<Operation operation>
napi_value queue(napi_env env, napi_callback_info info) noexcept {
    napi_deferred deferred;
    napi_value promise;
    if (napi_create_promise(env, &deferred, &promise) != napi_ok) {
        napi_throw_error(env, "FT_INTERNAL", "Cannot create transfer store promise");
        return nullptr;
    }
    try {
        auto job = std::make_unique<Work>();
        job->operation = operation;
        job->deferred = deferred;
        constexpr bool needsId = !listsTasks(operation);
        constexpr bool adding = operation == Operation::QueueAdd;
        constexpr bool withPause = adding || operation == Operation::QueuePause;
        constexpr size_t required = adding ? 5u : withPause ? 4u : needsId ? 3u : 2u;
        napi_value args[6];
        size_t count = 6; // 多留一个位置以识别多余参数。
        if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) != napi_ok ||
            count != required ||
            (adding && (!readString(env, args[3], 8, job->direction) ||
                        (job->direction != "upload" && job->direction != "download"))) ||
            (withPause && napi_get_value_bool(env, args[required - 1], &job->paused) != napi_ok) ||
            !readString(env, args[0], PATH_MAX - 1, job->directory) || job->directory[0] != '/' ||
            !readString(env, args[1], 100, job->scope) ||
            (needsId && !readString(env, args[2], INT_MAX, job->task))) {
            reject(env, deferred, FT_INVALID);
            return promise;
        }
        napi_value name;
        if (napi_create_string_utf8(env, "TransferStore", NAPI_AUTO_LENGTH, &name) != napi_ok ||
            napi_create_async_work(env, nullptr, name, execute, complete, job.get(), &job->handle) != napi_ok ||
            napi_queue_async_work(env, job->handle) != napi_ok) {
            if (job->handle) napi_delete_async_work(env, job->handle);
            reject(env, deferred, FT_INTERNAL);
        } else {
            job.release(); // 仅在入队成功后，才由 complete 接管工作项。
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
        {"queueList", nullptr, queue<Operation::QueueList>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"queueAdd", nullptr, queue<Operation::QueueAdd>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"queuePause", nullptr, queue<Operation::QueuePause>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"queueRemove", nullptr, queue<Operation::QueueRemove>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pending", nullptr, queue<Operation::Pending>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"unfinished", nullptr, queue<Operation::Unfinished>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"get", nullptr, queue<Operation::Get>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"pause", nullptr, queue<Operation::Pause>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"resume", nullptr, queue<Operation::Resume>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"cancel", nullptr, queue<Operation::Cancel>, nullptr, nullptr, nullptr, napi_default, nullptr},
        {"acknowledge", nullptr, queue<Operation::Acknowledge>, nullptr, nullptr, nullptr, napi_default, nullptr}
    };
    return napi_define_properties(env, exports, sizeof(properties) / sizeof(properties[0]), properties)
           == napi_ok ? exports : nullptr;
}

napi_module module = {1, 0, nullptr, init, "ftcore", nullptr, {nullptr}};
} // 匿名命名空间

extern "C" __attribute__((constructor)) void RegisterTransferStore() {
    napi_module_register(&module);
}
