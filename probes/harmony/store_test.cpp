#include "store_test.h"
#include <sqlite3.h>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace probe {
namespace {
constexpr uint64_t part = 5ULL << 20;
constexpr uint64_t size = 13ULL << 20;
constexpr auto sample = "same-task";
constexpr auto session = "test-session";

void require(bool ok, const char* stage) {
    if (!ok) throw std::runtime_error(std::string("step=") + stage);
}

// 先关闭 HAR 对该测试库的所有句柄，再用触发器让分片提交事务的第二次写入失败，
// 检查分片回执与汇总进度是否一起回滚。
void trigger(const std::string& base, const char* sql) {
    sqlite3* raw = nullptr;
    int rc = sqlite3_open_v2((base + "/ft-61/file-transfer.db").c_str(), &raw,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> db(raw, sqlite3_close_v2);
    require(rc == SQLITE_OK, "trigger_open");
    require(sqlite3_exec(raw, sql, nullptr, nullptr, nullptr) == SQLITE_OK, "trigger");
}

void faultTrigger(const std::string& base, bool enable) {
    trigger(base, enable ?
        "CREATE TRIGGER fail_progress BEFORE UPDATE OF confirmed_bytes ON transfer_tasks "
        "BEGIN SELECT RAISE(ABORT, 'injected'); END" : "DROP TRIGGER fail_progress");
}

void pending(ft_store* store, const std::string& run, bool expected) {
    const char* const* rows = nullptr;
    uint32_t count = 0;
    require(ft_store_pending(store, &rows, &count) == FT_OK &&
            (expected ? count == 2 && run == rows[0] && run + "-download" == rows[1] : count == 0), "pending");
}

void verifyOther(ft_store* store, const std::string& run) {
    auto task = snapshot(store, sample);
    require(std::strcmp(task.resource_id, "resource-b") == 0 && task.confirmed_bytes == 0 &&
            task.epoch == 1 && task.phase == FT_ACTIVE, "other_resource");
    ft_task_view missing{};
    missing.struct_size = sizeof(missing);
    missing.abi_version = FT_ABI_VERSION;
    require(ft_store_get(store, run.c_str(), &missing) == FT_NOT_FOUND, "scope_leak");
    pending(store, run, false);
}
} // namespace

void rejectUploadFinish(const std::string& base, bool enable) {
    // 仅在隔离诊断库中注入故障。允许发片并进入合并阶段，但拒绝成功记录的写入。
    trigger(base, enable ?
        "CREATE TRIGGER fail_finish BEFORE UPDATE OF phase ON transfer_tasks "
        "WHEN OLD.phase=1 AND NEW.phase=2 AND OLD.direction=0 "
        "BEGIN SELECT RAISE(ABORT, 'injected'); END" : "DROP TRIGGER fail_finish");
}

Store openStore(const std::string& base, const char* scope) {
    require(ft_abi_version() == FT_ABI_VERSION, "abi");
    require(mkdir(base.c_str(), 0700) == 0 || errno == EEXIST, "task_dir");
    ft_store* ptr = nullptr;
    require(ft_store_open(base.c_str(), scope, &ptr) == FT_OK, "store_open");
    return Store(ptr, ft_store_close);
}

ft_task_view snapshot(ft_store* store, const char* task) {
    ft_task_view view{};
    view.struct_size = sizeof(view);
    view.abi_version = FT_ABI_VERSION;
    require(ft_store_get(store, task, &view) == FT_OK, "store_query");
    return view;
}

std::string checkStore(const std::string& base, const std::string& run, const std::string& stage) {
    auto a = openStore(base, "a");
    auto b = openStore(base, "b");
    const auto transferred = snapshot(a.get(), run.c_str());
    const bool acknowledged = stage == "store3";
    require(transferred.direction == FT_UPLOAD && transferred.phase == FT_SUCCEEDED &&
            transferred.pending_ack == !acknowledged &&
            transferred.confirmed_bytes == size && !*transferred.upload_id &&
            *transferred.result_id, "network_outcome");
    const auto downloaded = snapshot(a.get(), (run + "-download").c_str());
    require(downloaded.direction == FT_DOWNLOAD && downloaded.phase == FT_SUCCEEDED &&
            downloaded.pending_ack == !acknowledged && downloaded.confirmed_bytes == size &&
            downloaded.epoch == 3 && !strcmp(downloaded.result_id, "published"), "download_outcome");
    pending(a.get(), run, !acknowledged);
    if (stage == "store1") {
        require(ft_store_create_upload(a.get(), sample, "resource-a", size, part) == FT_OK &&
                ft_store_create_upload(b.get(), sample, "resource-b", size, part) == FT_OK,
                "scope_create");
        verifyOther(b.get(), run);
        require(ft_store_bind_upload(a.get(), sample, 1, session) == FT_OK, "bind");
        for (int i = 0; i < 2; ++i) {
            require(ft_store_commit_part(a.get(), sample, 1, session, 1, part, "tag1") == FT_OK, "duplicate");
        }
        a.reset();
        faultTrigger(base, true);
        a = openStore(base, "a");
        require(ft_store_commit_part(a.get(), sample, 1, session, 2, part, "tag2") == FT_STORAGE_ERROR,
                "rollback_expected");
        a.reset();
        faultTrigger(base, false);
        a = openStore(base, "a");
        uint64_t length = 0;
        const char* tag = nullptr;
        require(ft_store_get_part(a.get(), sample, 2, &length, &tag) == FT_NOT_FOUND &&
                snapshot(a.get(), sample).confirmed_bytes == part, "rollback");
        return "PASS isolated=1 confirmed=5242880 duplicate=1 rollback=1";
    }
    verifyOther(b.get(), run);
    const auto row = snapshot(a.get(), sample);
    require(std::strcmp(row.resource_id, "resource-a") == 0 &&
            std::strcmp(row.upload_id, session) == 0 && row.confirmed_bytes == part, "saved");
    if (stage == "store2") {
        require(row.epoch == 1 && ft_store_reopen(a.get(), sample, row.epoch) == FT_OK &&
                ft_store_commit_part(a.get(), sample, row.epoch, session, 2, part, "tag2") == FT_CONFLICT &&
                snapshot(a.get(), sample).confirmed_bytes == part, "stale");
        return "PASS reopened=1 stale=1 pending=1 isolated=1";
    }
    require(stage == "store3" && row.epoch == 2, "post_ack");
    return "PASS acknowledged=1 idempotent=1 isolated=1 download_ack=1";
}

void cleanStore(const std::string& base) {
    // 只删除本轮诊断已知文件，禁止递归清空目录。
    // 诊断任务只使用 a、b 和队列恢复测试的 other。空账号查询同样会创建库。
    for (auto suffix : {"/ft-61", "/ft-62", "/ft-6f74686572"}) {
        auto path = base + suffix;
        for (auto ext : {"-journal", "-shm", "-wal", ""}) {
            require(unlink((path + "/file-transfer.db" + ext).c_str()) == 0 || errno == ENOENT,
                    "remove_store");
        }
        require(rmdir(path.c_str()) == 0 || errno == ENOENT, "remove_scope");
    }
    require(rmdir(base.c_str()) == 0 || errno == ENOENT, "remove_base");
}
} // namespace probe
