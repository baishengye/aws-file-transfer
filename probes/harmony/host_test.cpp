#include "host_test.h"
#include "file_transfer.h"
#include <sqlite3.h>

#include <cerrno>
#include <cstring>
#include <future>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(FT_HOST_SQLCIPHER) || (FT_HOST_SQLCIPHER != 0 && FT_HOST_SQLCIPHER != 1)
#error Select the host SQLite backend with FT_HOST_SQLCIPHER=0 or 1
#endif
#if FT_HOST_SQLCIPHER
extern "C" int sqlite3_key(sqlite3*, const void*, int);
#endif

namespace probe {
namespace {
using std::string;
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
using Store = std::unique_ptr<ft_store, decltype(&ft_store_close)>;
constexpr char scope[] = "s";
constexpr char sdkDirectory[] = "/ft-73"; // 私有作用域 s 的十六进制表示。
constexpr char sdkFile[] = "/file-transfer.db";
constexpr char hostFile[] = "/host.db";
constexpr uint64_t unit = 5ULL << 20;

struct Failure { const char* step; };
void check(bool ok, const char* step) {
    if (!ok) throw Failure{step};
}

bool isDirectory(const string& path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) {
        check(errno == ENOENT, "stat_dir");
        return false;
    }
    check(S_ISDIR(st.st_mode), "not_dir");
    return true;
}

void cleanup(const string& base) {
    if (!isDirectory(base)) return;
    // 只删除本轮已知文件，不递归清空目录也不跟随符号链接。
    auto removeDb = [](const string& path) {
        for (auto ext : {"-journal", "-wal", "-shm", ""}) {
            check(unlink((path + ext).c_str()) == 0 || errno == ENOENT, "remove_file");
        }
    };
    removeDb(base + hostFile);
    const auto child = base + sdkDirectory;
    if (isDirectory(child)) {
        removeDb(child + sdkFile);
        check(rmdir(child.c_str()) == 0, "remove_scope");
    }
    check(rmdir(base.c_str()) == 0, "remove_dir");
}

void distinctFiles(const string& base) {
    struct stat host{}, sdk{};
    check(isDirectory(base + sdkDirectory) &&
          lstat((base + hostFile).c_str(), &host) == 0 && S_ISREG(host.st_mode) && host.st_nlink == 1 &&
          lstat((base + sdkDirectory + sdkFile).c_str(), &sdk) == 0 && S_ISREG(sdk.st_mode) && sdk.st_nlink == 1 &&
          (host.st_dev != sdk.st_dev || host.st_ino != sdk.st_ino), "isolation");
}

string scalar(sqlite3* db, const char* sql, bool optional = false) {
    sqlite3_stmt* raw = nullptr;
    int rc = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    check(rc == SQLITE_OK && raw, "prepare");
    rc = sqlite3_step(raw);
    if (optional && rc == SQLITE_DONE) return {};
    check(rc == SQLITE_ROW, "row");
    const auto* text = sqlite3_column_text(raw, 0);
    check(text != nullptr, "column");
    string result(reinterpret_cast<const char*>(text), sqlite3_column_bytes(raw, 0));
    check(sqlite3_step(raw) == SQLITE_DONE, "extra_rows");
    return result;
}

Db openHost(const string& base, const string& run, bool create, bool wrong = false) {
    sqlite3* raw = nullptr;
    int flags = create ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    const int rc = sqlite3_open_v2((base + hostFile).c_str(), &raw, flags, nullptr);
    Db db(raw, sqlite3_close_v2);
    check(rc == SQLITE_OK, "open");
#if FT_HOST_SQLCIPHER
    // 测试密钥只用于本轮合成数据库。使用原生接口，避免将密钥拼进 SQL 语句。
    const string key = (wrong ? "negative-fixture/" : "host-fixture/") + run;
    check(sqlite3_key(raw, key.data(), static_cast<int>(key.size())) == SQLITE_OK, "set_key");
    if (wrong) return db;
#else
    (void)run;
    (void)wrong;
#endif
    check(sqlite3_libversion_number() == SQLITE_VERSION_NUMBER &&
          scalar(raw, "SELECT sqlite_version()") == sqlite3_libversion(), "version");
    const auto cipher = scalar(raw, "PRAGMA cipher_version", true);
    check(FT_HOST_SQLCIPHER ? !cipher.empty() : cipher.empty(), "backend");
    return db;
}

Store openSdk(const string& base) {
    ft_store* raw = nullptr;
    const auto rc = ft_store_open(base.c_str(), scope, &raw);
    Store db(raw, ft_store_close);
    check(rc == FT_OK && raw && ft_abi_version() == FT_ABI_VERSION, "sdk_open");
    return db;
}

void checkSdk(ft_store* db, const string& run, bool pending) {
    ft_task_view task{};
    task.struct_size = sizeof(task);
    task.abi_version = FT_ABI_VERSION;
    check(ft_store_get(db, run.c_str(), &task) == FT_OK && task.direction == FT_UPLOAD &&
          task.phase == FT_SUCCEEDED && task.size_bytes == unit + 1 && task.confirmed_bytes == unit + 1 &&
          task.result_id && run == task.result_id && task.pending_ack == pending, "sdk_result");
    for (unsigned n : {1u, 2u}) {
        uint64_t length = 0;
        const char* tag = nullptr;
        check(ft_store_get_part(db, run.c_str(), n, &length, &tag) == FT_OK && tag &&
              length == (n == 1 ? unit : 1) && !std::strcmp(tag, n == 1 ? "first" : "last"), "sdk_part");
    }
    const char* const* ids = nullptr;
    uint32_t count = 0;
    check(ft_store_pending(db, &ids, &count) == FT_OK &&
          (pending ? count == 1 && ids && ids[0] && run == ids[0] : count == 0), "sdk_pending");
}

void writeSdk(const string& base, const string& run, std::promise<void> firstPart,
              std::future<void> hostInserted) {
    auto db = openSdk(base);
    const char* id = run.c_str();
    check(ft_store_create_upload(db.get(), id, "fixture", unit + 1, unit) == FT_OK &&
          ft_store_bind_upload(db.get(), id, 1, "session") == FT_OK &&
          ft_store_commit_part(db.get(), id, 1, "session", 1, unit, "first") == FT_OK, "sdk_first");
    firstPart.set_value();
    hostInserted.get();
    check(ft_store_commit_part(db.get(), id, 1, "session", 2, 1, "last") == FT_OK &&
          ft_store_finalizing(db.get(), id, 1, "session") == FT_OK &&
          ft_store_finish(db.get(), id, 1, "session", id) == FT_OK, "sdk_finish");
    checkSdk(db.get(), run, true);
}

void checkHost(sqlite3* db, const string& run) {
    check(scalar(db, "SELECT marker FROM fixture") == run &&
          scalar(db, "SELECT count(*) FROM sqlite_master WHERE name IN ('transfer_tasks','transfer_parts')") == "0",
          "marker");
    check(scalar(db, "PRAGMA integrity_check") == "ok", "integrity");
}

void createBoth(const string& base, const string& run) {
    check(mkdir(base.c_str(), 0700) == 0, "mkdir");
    auto db = openHost(base, run, true);
    check(sqlite3_exec(db.get(), "PRAGMA journal_mode=WAL; BEGIN IMMEDIATE; "
                       "CREATE TABLE fixture(marker TEXT NOT NULL)", nullptr, nullptr, nullptr) == SQLITE_OK, "begin");
    // 宿主写事务跨越 SDK 两次独立提交。两个信号确保中间穿插一次宿主写入，
    // 防止线程恰好串行完成，掩盖数据库隔离问题。
    std::promise<void> started, inserted;
    auto firstPart = started.get_future();
    auto sdk = std::async(std::launch::async, writeSdk, base, run, std::move(started), inserted.get_future());
    try {
        firstPart.get();
        sqlite3_stmt* raw = nullptr;
        int rc = sqlite3_prepare_v2(db.get(), "INSERT INTO fixture VALUES(?)", -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        check(rc == SQLITE_OK && sqlite3_bind_text(raw, 1, run.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
              sqlite3_step(raw) == SQLITE_DONE, "insert");
    } catch (...) {
        inserted.set_exception(std::current_exception());
        sdk.get();
        throw;
    }
    inserted.set_value();
    sdk.get();
    check(sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK, "commit");
    checkHost(db.get(), run);
    distinctFiles(base);
}

void reopenBoth(const string& base, const string& run) {
    check(isDirectory(base), "missing_dir");
    distinctFiles(base);
    checkHost(openHost(base, run, false).get(), run);
#if FT_HOST_SQLCIPHER
    // 设置密钥不会立刻读取数据库。实际读取表结构，核对 SQLCipher 的错误密钥返回值。
    // 文件缺失、权限不足等其他失败原因均不能作为验收通过的证据。
    auto wrong = openHost(base, run, false, true);
    check(sqlite3_exec(wrong.get(), "SELECT count(*) FROM sqlite_master", nullptr, nullptr, nullptr)
          == SQLITE_NOTADB, "wrong_key");
#endif
    auto db = openSdk(base);
    checkSdk(db.get(), run, true);
    for (int i = 0; i < 2; ++i) {
        check(ft_store_acknowledge(db.get(), run.c_str()) == FT_OK, "sdk_ack");
    }
    db.reset();
    checkSdk(openSdk(base).get(), run, false);
}
} // namespace

string hostTest(const string& directory, const string& run, const string& phase) {
    try {
        check(run.size() == 32 && run.find_first_not_of("0123456789abcdef") == string::npos &&
              directory.size() > 1 && directory.front() == '/' && directory.find('\0') == string::npos &&
              (directory + "/").find("/../") == string::npos, "input");
        const auto base = directory + "/host-" + run;
        const auto backend = std::to_string(FT_HOST_SQLCIPHER);
        if (phase == "host1") {
            createBoth(base, run);
            return "PASS backend=" + backend + " parallel=1 isolated=1";
        }
        if (phase == "host2") {
            reopenBoth(base, run);
            return "PASS backend=" + backend + " reopened=1 integrity=1 key_checked=" + backend;
        }
        check(phase == "cleanup", "phase");
        cleanup(base);
        return "PASS";
    } catch (const Failure& error) {
        return string("FAIL step=host_") + error.step;
    } catch (...) {
        return "FAIL step=host_exception";
    }
}
} // namespace probe
