#include "file_transfer.h"
#include "adapters/sqlite/task_store.h"
#include <new>
#include <cstddef>
#include <cstring>
#include <stdexcept>

// 句柄持有最近一次查询的字符串和指针数组，调用方只借用视图。
struct ft_store {
    ft::TaskStore db;
    ft::StoredTask last;
    std::string lastTag;
    std::vector<std::string> ids;
    std::vector<const char*> views;
    std::vector<ft::QueueEntry> queued;
    std::vector<ft_queue_record> records;

    ft_store(const char* path, const char* scope) : db(path, scope) {}
};

namespace {
// 将 C++ 异常转换为稳定的 C 状态码，避免异常和底层诊断信息穿过平台边界。
template<class Fn>
ft_status guard(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (const std::invalid_argument&) {
        return FT_INVALID;
    } catch (const std::bad_alloc&) {
        return FT_OUT_OF_MEMORY;
    } catch (const std::runtime_error&) {
        return FT_STORAGE_ERROR;
    } catch (...) {
        return FT_INTERNAL;
    }
}

template<class Fn>
ft_status mutate(ft_store* store, const char* task, Fn&& fn) noexcept {
    if (!store || !task || !*task) return FT_INVALID;
    return guard([&] { return fn(store->db) ? FT_OK : FT_CONFLICT; });
}

// 未完成任务和待确认结果共用句柄内的借用视图，避免向调用方转移内存所有权。
template<class Fn>
ft_status listTasks(ft_store* store, const char* const** tasks, uint32_t* count, Fn read) noexcept {
    if (!store || !tasks || !count) return FT_INVALID;
    *tasks = nullptr;
    *count = 0;
    return guard([&] {
        store->ids = (store->db.*read)();
        if (store->ids.size() > UINT32_MAX) return FT_INTERNAL;
        store->views.clear();
        for (const auto& id : store->ids) store->views.push_back(id.c_str());
        *count = static_cast<uint32_t>(store->views.size());
        if (*count) *tasks = store->views.data();
        return FT_OK;
    });
}
} // namespace

extern "C" {
uint32_t ft_abi_version(void) { return FT_ABI_VERSION; }

ft_status ft_store_open(const char* path, const char* scope, ft_store** out) {
    if (!out) return FT_INVALID;
    *out = nullptr;
    if (!path || !*path || !scope || !*scope) return FT_INVALID;
    return guard([&] {
        *out = new ft_store(path, scope);
        return FT_OK;
    });
}

void ft_store_close(ft_store* store) { delete store; }

ft_status ft_store_queue_list(ft_store* store, const ft_queue_record** records, uint32_t* count) {
    if (!store || !records || !count) return FT_INVALID;
    *records = nullptr;
    *count = 0;
    return guard([&] {
        store->queued = store->db.queue();
        if (store->queued.size() > UINT32_MAX) return FT_INTERNAL;
        store->records.clear();
        store->records.reserve(store->queued.size());
        for (const auto& row : store->queued)
            store->records.push_back({row.id.c_str(), uint32_t(row.direction), uint32_t(row.paused)});
        *count = static_cast<uint32_t>(store->records.size());
        if (*count) *records = store->records.data();
        return FT_OK;
    });
}

ft_status ft_store_queue_add(ft_store* store, const char* task, uint32_t direction, uint32_t paused) {
    if (!store || !task || direction > FT_DOWNLOAD || paused > 1) return FT_INVALID;
    return guard([&] {
        const ft::QueueEntry row{task, static_cast<ft::Direction>(direction), paused != 0};
        return store->db.enqueue(row) ? FT_OK : FT_BUSY;
    });
}

ft_status ft_store_queue_pause(ft_store* store, const char* task, uint32_t paused) {
    if (!store || !task || paused > 1) return FT_INVALID;
    return guard([&] { return store->db.pauseQueued(task, paused != 0) ? FT_OK : FT_NOT_FOUND; });
}

ft_status ft_store_queue_remove(ft_store* store, const char* task) {
    if (!store || !task) return FT_INVALID;
    return guard([&] {
        store->db.removeQueued(task);
        return FT_OK;
    });
}

ft_status ft_store_create_upload(ft_store* store, const char* task, const char* resource,
                                 uint64_t bytes, uint64_t partBytes) {
    if (!resource) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.create(task, resource, bytes, partBytes); });
}

ft_status ft_store_create_download(ft_store* store, const char* task, const char* resource,
                                   uint64_t bytes, uint64_t partBytes, const char* version, const char* temporary) {
    if (!resource || !version || !temporary) return FT_INVALID;
    return mutate(store, task, [&](auto& db) {
        return db.createDownload(task, resource, bytes, partBytes, version, temporary);
    });
}

ft_status ft_store_reset_download(ft_store* store, const char* task, uint64_t epoch, const char* temporary) {
    if (!temporary) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.resetDownload(task, epoch, temporary); });
}

ft_status ft_store_commit_range(ft_store* store, const char* task, uint64_t epoch, const char* version,
                                const char* temporary, uint32_t number, uint64_t length) {
    if (!version || !temporary) return FT_INVALID;
    return mutate(store, task, [&](auto& db) {
        return db.commitRange(task, epoch, version, temporary, number, length);
    });
}

ft_status ft_store_publishing(ft_store* store, const char* task, uint64_t epoch, const char* version,
                              const char* temporary) {
    if (!version || !temporary) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.publishing(task, epoch, version, temporary); });
}

ft_status ft_store_finish_download(ft_store* store, const char* task, uint64_t epoch,
                                   const char* version, const char* temporary, const char* result) {
    if (!version || !temporary || !result) return FT_INVALID;
    return mutate(store, task, [&](auto& db) {
        return db.finishDownload(task, epoch, version, temporary, result);
    });
}

ft_status ft_store_get(ft_store* store, const char* task, ft_task_view* out) {
    // 首版 arm64 视图以 pending_ack 和 4 字节填充结束。按调用方声明的大小写入，避免覆盖旧缓冲区。
    constexpr uint32_t legacySize = offsetof(ft_task_view, object_version);
    if (!store || !task || !out || (out->struct_size != legacySize && out->struct_size < sizeof(ft_task_view)) ||
        out->abi_version != FT_ABI_VERSION) return FT_INVALID;
    return guard([&] {
        auto found = store->db.get(task);
        if (!found) return FT_NOT_FOUND;
        store->last = std::move(*found);
        const auto& t = store->last;
        const auto intent = t.control.intent() == ft::Intent::Run ? FT_RUN :
                            t.control.intent() == ft::Intent::Pause ? FT_PAUSE : FT_CANCEL;
        const auto phase = t.phase == ft::Phase::Active ? FT_ACTIVE :
                           t.phase == ft::Phase::Finalizing ? FT_FINALIZING : FT_SUCCEEDED;
        const uint32_t size = out->struct_size == legacySize ? legacySize : sizeof(ft_task_view);
        const ft_task_view view = {size, FT_ABI_VERSION, t.resource.c_str(), t.session.c_str(),
                t.result.c_str(), t.bytes, t.partBytes, t.confirmed, t.control.epoch(),
                uint32_t(intent), uint32_t(phase), uint32_t(t.pendingAck),
                t.direction == ft::Direction::Upload ? uint32_t(FT_UPLOAD) : uint32_t(FT_DOWNLOAD),
                t.version.c_str(), t.temporary.c_str()};
        std::memcpy(out, &view, size);
        return FT_OK;
    });
}

ft_status ft_store_change(ft_store* store, const char* task, uint64_t epoch, uint32_t intent) {
    if (intent > FT_CANCEL) return FT_INVALID;
    const auto desired = intent == FT_RUN ? ft::Intent::Run :
                         intent == FT_PAUSE ? ft::Intent::Pause : ft::Intent::Cancel;
    return mutate(store, task, [&](auto& db) { return db.change(task, epoch, desired); });
}

ft_status ft_store_reopen(ft_store* store, const char* task, uint64_t epoch) {
    return mutate(store, task, [&](auto& db) { return db.reopen(task, epoch); });
}

ft_status ft_store_bind_upload(ft_store* store, const char* task, uint64_t epoch, const char* upload) {
    if (!upload) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.bindSession(task, epoch, upload); });
}

ft_status ft_store_commit_part(ft_store* store, const char* task, uint64_t epoch, const char* upload,
                               uint32_t number, uint64_t length, const char* tag) {
    if (!upload || !tag) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.commitPart(task, epoch, upload, {number, length, tag}); });
}

ft_status ft_store_discard_part(ft_store* store, const char* task, uint64_t epoch, const char* upload,
                                uint32_t number) {
    if (!upload) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.discardPart(task, epoch, upload, number); });
}

ft_status ft_store_get_part(ft_store* store, const char* task, uint32_t number, uint64_t* length, const char** tag) {
    if (!store || !task || !number || !length || !tag) return FT_INVALID;
    *tag = nullptr;
    *length = 0;
    return guard([&] {
        auto part = store->db.part(task, number);
        if (!part) return FT_NOT_FOUND;
        store->lastTag = std::move(part->etag);
        *tag = store->lastTag.c_str();
        *length = part->length;
        return FT_OK;
    });
}

ft_status ft_store_finalizing(ft_store* store, const char* task, uint64_t epoch, const char* upload) {
    if (!upload) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.finalizing(task, epoch, upload); });
}

ft_status ft_store_rollback_finalizing(ft_store* store, const char* task, uint64_t epoch, const char* binding) {
    if (!binding) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.rollbackFinalizing(task, epoch, binding); });
}

ft_status ft_store_finish(ft_store* store, const char* task, uint64_t epoch, const char* upload,
                          const char* result) {
    if (!upload || !result) return FT_INVALID;
    return mutate(store, task, [&](auto& db) { return db.finish(task, epoch, upload, result); });
}

ft_status ft_store_unfinished(ft_store* store, const char* const** tasks, uint32_t* count) {
    return listTasks(store, tasks, count, &ft::TaskStore::unfinished);
}

ft_status ft_store_mark_cleaned(ft_store* store, const char* task, uint64_t epoch) {
    return mutate(store, task, [&](auto& db) { return db.markCleaned(task, epoch); });
}

ft_status ft_store_pending(ft_store* store, const char* const** tasks, uint32_t* count) {
    return listTasks(store, tasks, count, &ft::TaskStore::pending);
}

ft_status ft_store_acknowledge(ft_store* store, const char* task) {
    return mutate(store, task, [&](auto& db) { return db.acknowledge(task); });
}
} // extern "C"
