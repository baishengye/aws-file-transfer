#include "task_store.h"
#include "domain/part_plan.h"

#include <sqlite3.h>
#include <sys/stat.h>
#include <cerrno>
#include <climits>
#include <stdexcept>

namespace ft {
namespace {

void require(bool ok) {
    if (!ok) throw std::invalid_argument("Invalid task store input");
}

void validText(const std::string& value) {
    require(!value.empty() && value.size() <= INT_MAX && value.find('\0') == std::string::npos);
}

void check(bool ok) {
    // 路径、绑定参数和底层错误都有可能包含用户数据，对外只抛出固定描述。
    if (!ok) throw std::runtime_error("Task store operation failed");
}

std::string databasePath(std::string directory, const std::string& scope) {
    validText(directory);
    validText(scope);
    require(directory.front() == '/' && scope.size() <= 100);
    while (directory.size() > 1 && directory.back() == '/') directory.pop_back();
    require(directory != "/");

    // 逐级确认宿主提供的私有目录，拒绝相对路径和符号链接。
    // scope 只作为标识使用，按字节编码后才用作目录名。
    struct stat info{};
    for (size_t start = 1; start < directory.size();) {
        const auto end = directory.find('/', start);
        const auto component = directory.substr(start, end - start);
        require(!component.empty() && component != "." && component != "..");
        check(lstat(directory.substr(0, end).c_str(), &info) == 0 && S_ISDIR(info.st_mode));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    constexpr char hex[] = "0123456789abcdef";
    directory += "/ft-";
    for (unsigned char byte : scope) {
        directory += hex[byte >> 4];
        directory += hex[byte & 15];
    }
    check(mkdir(directory.c_str(), 0700) == 0 || errno == EEXIST);
    check(lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode));
    auto path = directory + "/file-transfer.db";
    if (lstat(path.c_str(), &info) == 0) check(S_ISREG(info.st_mode) && info.st_nlink == 1);
    else check(errno == ENOENT);
    return path;
}

void exec(sqlite3* db, const char* sql) {
    check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK);
}

// 失败或提前返回时由析构回滚，避免只写入分片而遗漏汇总进度。
class Transaction {
    sqlite3* db_;
public:
    explicit Transaction(sqlite3* db) : db_(db) { exec(db_, "BEGIN IMMEDIATE"); }
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction() {
        if (db_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    bool commit() {
        exec(db_, "COMMIT");
        db_ = nullptr;
        return true;
    }
};

class Query {
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt_{nullptr, sqlite3_finalize};
    void bind(int i, const std::string& text) {
        check(sqlite3_bind_text(stmt_.get(), i, text.data(), static_cast<int>(text.size()),
                                SQLITE_TRANSIENT) == SQLITE_OK);
    }
    void bind(int i, uint64_t value) {
        check(value <= INT64_MAX && sqlite3_bind_int64(stmt_.get(), i, static_cast<int64_t>(value)) == SQLITE_OK);
    }
public:
    template<class... Args>
    Query(sqlite3* db, const char* sql, const Args&... args) {
        sqlite3_stmt* raw = nullptr;
        check(sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) == SQLITE_OK);
        stmt_.reset(raw);
        int n = 0;
        (bind(++n, args), ...);
        check(n == sqlite3_bind_parameter_count(raw));
    }
    bool row() {
        int rc = sqlite3_step(stmt_.get());
        check(rc == SQLITE_ROW || rc == SQLITE_DONE);
        return rc == SQLITE_ROW;
    }
    void execute() { check(!row()); }
    uint64_t number(int i) const {
        check(sqlite3_column_type(stmt_.get(), i) == SQLITE_INTEGER);
        const auto value = sqlite3_column_int64(stmt_.get(), i);
        check(value >= 0);
        return static_cast<uint64_t>(value);
    }
    std::string text(int i) const {
        const auto* p = sqlite3_column_text(stmt_.get(), i);
        check(p != nullptr);
        return {reinterpret_cast<const char*>(p), static_cast<size_t>(sqlite3_column_bytes(stmt_.get(), i))};
    }
};

uint64_t scalar(sqlite3* db, const char* sql) {
    Query q(db, sql);
    check(q.row());
    return q.number(0);
}

std::vector<std::string> taskIds(sqlite3* db, const char* sql) {
    Query q(db, sql);
    std::vector<std::string> result;
    while (q.row()) result.push_back(q.text(0));
    return result;
}

// 下列数值属于持久化格式。修改枚举顺序时必须同时考虑旧数据库的解释方式。
static_assert(int(Intent::Run) == 0 && int(Intent::Pause) == 1 && int(Intent::Cancel) == 2);
static_assert(int(Phase::Active) == 0 && int(Phase::Finalizing) == 1 && int(Phase::Succeeded) == 2);
static_assert(int(Direction::Upload) == 0 && int(Direction::Download) == 1);

void initialize(sqlite3* db) {
    exec(db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL; PRAGMA trusted_schema=OFF");
    Transaction tx(db);
    const auto version = scalar(db, "PRAGMA user_version");
    const auto owner = scalar(db, "PRAGMA application_id");
    if (version == 0) {
        check(owner == 0 && scalar(db, "SELECT count(*) FROM sqlite_master") == 0);
        exec(db, R"sql(
            CREATE TABLE transfer_tasks(
                task_id TEXT PRIMARY KEY NOT NULL,
                resource_id TEXT NOT NULL,
                upload_id TEXT NOT NULL DEFAULT '',
                result TEXT NOT NULL DEFAULT '',
                total_bytes INTEGER NOT NULL CHECK(total_bytes > 0),
                part_bytes INTEGER NOT NULL CHECK(part_bytes > 0),
                confirmed_bytes INTEGER NOT NULL DEFAULT 0 CHECK(confirmed_bytes BETWEEN 0 AND total_bytes),
                intent INTEGER NOT NULL DEFAULT 0 CHECK(intent IN (0,1,2)),
                run_epoch INTEGER NOT NULL DEFAULT 1 CHECK(run_epoch > 0),
                phase INTEGER NOT NULL DEFAULT 0 CHECK(phase IN (0,1,2)),
                pending_ack INTEGER NOT NULL DEFAULT 0 CHECK(pending_ack IN (0,1))
            ) STRICT;
            CREATE TABLE transfer_parts(
                task_id TEXT NOT NULL REFERENCES transfer_tasks(task_id) ON DELETE CASCADE,
                part_no INTEGER NOT NULL CHECK(part_no BETWEEN 1 AND 4294967295),
                length INTEGER NOT NULL CHECK(length > 0),
                etag TEXT NOT NULL,
                PRIMARY KEY(task_id, part_no)
            ) STRICT;
            PRAGMA application_id=0x46545331;
        )sql");
    } else {
        check((version == 1 || version == 2) && owner == 0x46545331);
        check(scalar(db, "SELECT count(*) FROM sqlite_master WHERE type='table' "
                         "AND name IN ('transfer_tasks','transfer_parts')") == 2);
    }
    // v1 的记录都是上传任务。字段与版本号在同一事务内升级，
    // 失败时连同版本号一起回滚，原分片回执仍可用。
    if (version < 2) {
        exec(db, R"sql(
            ALTER TABLE transfer_tasks ADD COLUMN direction INTEGER NOT NULL DEFAULT 0 CHECK(direction IN (0,1));
            ALTER TABLE transfer_tasks ADD COLUMN object_version TEXT NOT NULL DEFAULT '';
            ALTER TABLE transfer_tasks ADD COLUMN temporary_id TEXT NOT NULL DEFAULT '';
            PRAGMA user_version=2;
        )sql");
    }
    // 仅增加独立待办表，旧版仍可读取 v2 断点。禁止写入文件 URI、对象键、凭证或回调。
    // 显式 INTEGER PRIMARY KEY 在 VACUUM 后仍保留登记顺序。
    exec(db, R"sql(
        CREATE TABLE IF NOT EXISTS transfer_queue(
            seq INTEGER PRIMARY KEY,
            task_id TEXT UNIQUE NOT NULL CHECK(length(CAST(task_id AS BLOB)) BETWEEN 1 AND 255),
            direction INTEGER NOT NULL CHECK(direction IN (0,1)),
            paused INTEGER NOT NULL CHECK(paused IN (0,1))
        ) STRICT;
        SELECT seq,task_id,direction,paused FROM transfer_queue LIMIT 0;
    )sql");
    exec(db, "SELECT task_id,resource_id,upload_id,result,total_bytes,part_bytes,confirmed_bytes,"
             "intent,run_epoch,phase,pending_ack,direction,object_version,temporary_id FROM transfer_tasks LIMIT 0;"
             "SELECT task_id,part_no,length,etag FROM transfer_parts LIMIT 0");
    tx.commit();
}

bool matches(const std::optional<StoredTask>& task, uint64_t epoch, Direction direction,
             Phase phase = Phase::Active) {
    return task && task->direction == direction && task->phase == phase && task->control.accepts(epoch);
}

// 仅看总字节数无法证明区间连续。完成前核查每个片号及其预期长度。
bool covered(sqlite3* db, const StoredTask& task) {
    if (task.confirmed != task.bytes) return false;
    const PartPlan plan(task.bytes, task.partBytes);
    Query q(db, "SELECT part_no,length,etag FROM transfer_parts WHERE task_id=? ORDER BY part_no", task.id);
    uint32_t n = 0;
    while (q.row()) {
        if (n == plan.count() || q.number(0) != ++n || q.number(1) != plan.at(n).length) return false;
        if (task.direction == Direction::Download && q.text(2) != task.version) return false;
    }
    return n == plan.count();
}

void validateTask(const std::string& id, const std::string& resource, uint64_t bytes, uint64_t partBytes) {
    validText(id);
    validText(resource);
    require(bytes <= INT64_MAX && partBytes <= INT64_MAX);
    (void)PartPlan(bytes, partBytes);
}

} // namespace

struct TaskStore::Impl {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> handle{nullptr, sqlite3_close_v2};
    sqlite3* db() const { return handle.get(); }
    explicit Impl(const std::string& path) {
        sqlite3* raw = nullptr;
        const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW;
        const int rc = sqlite3_open_v2(path.c_str(), &raw, flags, nullptr);
        handle.reset(raw);
        check(rc == SQLITE_OK);
        check(sqlite3_busy_timeout(db(), 2000) == SQLITE_OK);
        initialize(db());
    }
};

TaskStore::TaskStore(const std::string& directory, const std::string& scope)
    : impl_(std::make_unique<Impl>(databasePath(directory, scope))) {}
TaskStore::~TaskStore() = default;

bool TaskStore::create(const std::string& id, const std::string& resource, uint64_t bytes, uint64_t partBytes) {
    validateTask(id, resource, bytes, partBytes);
    auto* db = impl_->db();
    Query(db, "INSERT INTO transfer_tasks(task_id,resource_id,total_bytes,part_bytes) "
              "VALUES(?,?,?,?) ON CONFLICT(task_id) DO NOTHING", id, resource, bytes, partBytes).execute();
    return sqlite3_changes(db) == 1;
}

bool TaskStore::createDownload(const std::string& id, const std::string& resource, uint64_t bytes,
                               uint64_t partBytes, const std::string& version, const std::string& temporary) {
    validateTask(id, resource, bytes, partBytes);
    validText(version);
    validText(temporary);
    auto* db = impl_->db();
    Query(db, "INSERT INTO transfer_tasks(task_id,resource_id,total_bytes,part_bytes,direction,object_version,"
              "temporary_id) VALUES(?,?,?,?,1,?,?) ON CONFLICT(task_id) DO NOTHING",
          id, resource, bytes, partBytes, version, temporary).execute();
    return sqlite3_changes(db) == 1;
}

std::optional<StoredTask> TaskStore::get(const std::string& id) {
    validText(id);
    Query q(impl_->db(), "SELECT resource_id,upload_id,result,total_bytes,part_bytes,confirmed_bytes,"
                         "intent,run_epoch,phase,pending_ack,direction,object_version,temporary_id "
                         "FROM transfer_tasks WHERE task_id=?", id);
    if (!q.row()) return std::nullopt;
    return StoredTask{id, q.text(0), q.text(1), q.text(2), q.number(3), q.number(4), q.number(5),
                      TaskControl(static_cast<Intent>(q.number(6)), q.number(7)),
                      static_cast<Phase>(q.number(8)), q.number(9) != 0,
                      static_cast<Direction>(q.number(10)), q.text(11), q.text(12)};
}

std::optional<StoredPart> TaskStore::part(const std::string& id, uint32_t number) {
    validText(id);
    require(number != 0);
    Query q(impl_->db(), "SELECT length,etag FROM transfer_parts WHERE task_id=? AND part_no=?", id, number);
    if (!q.row()) return std::nullopt;
    return StoredPart{number, q.number(0), q.text(1)};
}

std::vector<StoredPart> TaskStore::parts(const std::string& id) {
    validText(id);
    Query q(impl_->db(), "SELECT part_no,length,etag FROM transfer_parts WHERE task_id=? ORDER BY part_no", id);
    std::vector<StoredPart> result;
    while (q.row()) result.push_back({static_cast<uint32_t>(q.number(0)), q.number(1), q.text(2)});
    return result;
}

bool TaskStore::change(const std::string& id, uint64_t epoch, Intent intent) {
    require(intent == Intent::Run || intent == Intent::Pause || intent == Intent::Cancel);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!task || task->phase != Phase::Active || task->control.epoch() != epoch) return false;
    auto next = task->control.change(intent);
    if (next.intent() != intent) return false;
    Query(db, "UPDATE transfer_tasks SET intent=?,run_epoch=? WHERE task_id=?",
          static_cast<unsigned>(intent), next.epoch(), id).execute();
    return tx.commit();
}

bool TaskStore::reopen(const std::string& id, uint64_t epoch) {
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!task || task->phase != Phase::Active || !task->control.accepts(epoch)) return false;
    Query(db, "UPDATE transfer_tasks SET run_epoch=? WHERE task_id=?", task->control.reopen().epoch(), id).execute();
    return tx.commit();
}

bool TaskStore::bindSession(const std::string& id, uint64_t epoch, const std::string& session) {
    validText(session);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!matches(task, epoch, Direction::Upload)) return false;
    if (task->session != session) {
        Query(db, "DELETE FROM transfer_parts WHERE task_id=?", id).execute();
        Query(db, "UPDATE transfer_tasks SET upload_id=?,confirmed_bytes=0 WHERE task_id=?", session, id).execute();
    }
    return tx.commit();
}

bool TaskStore::commitPart(const std::string& id, uint64_t epoch, const std::string& session, const StoredPart& part) {
    validText(session);
    validText(part.etag);
    Transaction tx(impl_->db());
    auto task = get(id);
    if (!matches(task, epoch, Direction::Upload) || task->session != session) return false;
    return recordPart(*task, part) && tx.commit();
}

bool TaskStore::discardPart(const std::string& id, uint64_t epoch, const std::string& session, uint32_t number) {
    validText(session);
    auto* db = impl_->db();
    Transaction tx(db);
    const auto task = get(id);
    if (!matches(task, epoch, Direction::Upload) || task->session != session) return false;
    if (!number || number > PartPlan(task->bytes, task->partBytes).count()) return false;

    // 以实际回执长度扣减，包括不足整片的尾片。重复撤销不影响其他分片。
    const auto saved = part(id, number);
    if (!saved) return tx.commit();
    if (saved->length > task->confirmed) return false;
    Query(db, "DELETE FROM transfer_parts WHERE task_id=? AND part_no=?", id, number).execute();
    check(sqlite3_changes(db) == 1);
    Query(db, "UPDATE transfer_tasks SET confirmed_bytes=confirmed_bytes-? WHERE task_id=?",
          saved->length, id).execute();
    check(sqlite3_changes(db) == 1);
    return tx.commit();
}

// 调用方持有写事务且已核实代次和资源身份。重复回执不能再次增加进度。
bool TaskStore::recordPart(const StoredTask& task, const StoredPart& part) {
    auto* db = impl_->db();
    const auto& id = task.id;
    const PartPlan plan(task.bytes, task.partBytes);
    if (!part.number || part.number > plan.count() || plan.at(part.number).length != part.length) return false;
    Query(db, "INSERT INTO transfer_parts(task_id,part_no,length,etag) VALUES(?,?,?,?) "
              "ON CONFLICT(task_id,part_no) DO NOTHING", id, part.number, part.length, part.etag).execute();
    if (sqlite3_changes(db) == 1) {
        Query(db, "UPDATE transfer_tasks SET confirmed_bytes=confirmed_bytes+? WHERE task_id=?",
              part.length, id).execute();
    } else {
        auto saved = this->part(id, part.number);
        if (!saved || saved->length != part.length || saved->etag != part.etag) return false;
    }
    return true;
}

bool TaskStore::finalizing(const std::string& id, uint64_t epoch, const std::string& session) {
    validText(session);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!matches(task, epoch, Direction::Upload) || task->session != session || !covered(db, *task)) return false;
    Query(db, "UPDATE transfer_tasks SET phase=1 WHERE task_id=?", id).execute();
    return tx.commit();
}

bool TaskStore::rollbackFinalizing(const std::string& id, uint64_t epoch, const std::string& binding) {
    validText(binding);
    auto* db = impl_->db();
    Transaction tx(db);
    const auto task = get(id);
    if (!task || task->phase != Phase::Finalizing || !task->control.accepts(epoch)) return false;
    const auto& bound = task->direction == Direction::Upload ? task->session : task->temporary;
    if (binding != bound) return false;
    Query(db, "UPDATE transfer_tasks SET phase=0,run_epoch=? WHERE task_id=?",
          task->control.reopen().epoch(), id).execute();
    check(sqlite3_changes(db) == 1);
    return tx.commit();
}

bool TaskStore::finish(const std::string& id, uint64_t epoch, const std::string& session, const std::string& result) {
    validText(session);
    validText(result);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!matches(task, epoch, Direction::Upload, Phase::Finalizing) || task->session != session) return false;
    Query(db, "UPDATE transfer_tasks SET phase=2,upload_id='',result=?,pending_ack=1 WHERE task_id=?",
          result, id).execute();
    return tx.commit();
}

// 临时文件丢失后，在一个事务内换标识、递增代次并清空全部区间。
bool TaskStore::resetDownload(const std::string& id, uint64_t epoch, const std::string& temporary) {
    validText(temporary);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    if (!matches(task, epoch, Direction::Download) || task->temporary == temporary) return false;
    Query(db, "DELETE FROM transfer_parts WHERE task_id=?", id).execute();
    Query(db, "UPDATE transfer_tasks SET temporary_id=?,run_epoch=?,confirmed_bytes=0 WHERE task_id=?",
          temporary, task->control.reopen().epoch(), id).execute();
    return tx.commit();
}

bool TaskStore::commitRange(const std::string& id, uint64_t epoch, const std::string& version,
                            const std::string& temporary, uint32_t number, uint64_t length) {
    validText(version);
    validText(temporary);
    Transaction tx(impl_->db());
    auto task = get(id);
    if (!matches(task, epoch, Direction::Download) || task->version != version || task->temporary != temporary)
        return false;
    return recordPart(*task, {number, length, version}) && tx.commit();
}

bool TaskStore::publishing(const std::string& id, uint64_t epoch, const std::string& version,
                           const std::string& temporary) {
    validText(version);
    validText(temporary);
    auto* db = impl_->db();
    Transaction tx(db);
    const auto task = get(id);
    if (!matches(task, epoch, Direction::Download) || task->version != version || task->temporary != temporary ||
        !covered(db, *task)) return false;
    Query(db, "UPDATE transfer_tasks SET phase=1 WHERE task_id=?", id).execute();
    check(sqlite3_changes(db) == 1);
    return tx.commit();
}

bool TaskStore::finishDownload(const std::string& id, uint64_t epoch, const std::string& version,
                               const std::string& temporary, const std::string& result) {
    validText(version);
    validText(temporary);
    validText(result);
    auto* db = impl_->db();
    Transaction tx(db);
    auto task = get(id);
    // 旧版调用方发布后直接从 Active 确认。两条路径都必须核实同一文件、版本及完整回执。
    if (!matches(task, epoch, Direction::Download, Phase::Finalizing) &&
        !matches(task, epoch, Direction::Download)) return false;
    if (task->version != version || task->temporary != temporary || !covered(db, *task)) return false;
    Query(db, "UPDATE transfer_tasks SET phase=2,result=?,pending_ack=1 WHERE task_id=?", result, id).execute();
    return tx.commit();
}

std::vector<std::string> TaskStore::unfinished() {
    // 成功下载也可能保留临时文件身份用于核验，不能据此把成功任务当成待清理任务。
    return taskIds(impl_->db(), "SELECT task_id FROM transfer_tasks WHERE phase=1 "
                                "OR (phase=0 AND (intent<>2 OR upload_id<>'' OR temporary_id<>'')) ORDER BY task_id");
}

bool TaskStore::markCleaned(const std::string& id, uint64_t epoch) {
    validText(id);
    if (epoch > INT64_MAX) return false;
    auto* db = impl_->db();
    // 同一条语句校验取消状态及代次，重复更新同一行也视为成功。
    Query(db, "UPDATE transfer_tasks SET upload_id='',temporary_id='' "
              "WHERE task_id=? AND phase=0 AND intent=2 AND run_epoch=?", id, epoch).execute();
    return sqlite3_changes(db) == 1;
}

std::vector<std::string> TaskStore::pending() {
    return taskIds(impl_->db(), "SELECT task_id FROM transfer_tasks WHERE phase=2 AND pending_ack=1 ORDER BY task_id");
}

bool TaskStore::acknowledge(const std::string& id) {
    validText(id);
    auto* db = impl_->db();
    Query(db, "UPDATE transfer_tasks SET pending_ack=0 WHERE task_id=? AND phase=2", id).execute();
    return sqlite3_changes(db) == 1;
}

std::vector<QueueEntry> TaskStore::queue() {
    std::vector<QueueEntry> result;
    Query query(impl_->db(), "SELECT task_id,direction,paused FROM transfer_queue ORDER BY seq");
    while (query.row()) {
        auto task = query.text(0);
        auto direction = query.number(1), paused = query.number(2);
        check(!task.empty() && task.size() <= 255 && task.find('\0') == std::string::npos &&
              direction <= 1 && paused <= 1);
        result.push_back({std::move(task), static_cast<Direction>(direction), paused == 1});
    }
    return result;
}

bool TaskStore::enqueue(const QueueEntry& entry) {
    validText(entry.id);
    require(entry.id.size() <= 255);
    auto db = impl_->db();
    Query(db, "INSERT INTO transfer_queue(task_id,direction,paused) VALUES(?,?,?) "
              "ON CONFLICT(task_id) DO NOTHING", entry.id, uint32_t(entry.direction), entry.paused).execute();
    return sqlite3_changes(db) == 1;
}

bool TaskStore::pauseQueued(const std::string& id, bool paused) {
    validText(id);
    require(id.size() <= 255);
    auto db = impl_->db();
    Query(db, "UPDATE transfer_queue SET paused=? WHERE task_id=?", paused, id).execute();
    return sqlite3_changes(db) == 1;
}

void TaskStore::removeQueued(const std::string& id) {
    validText(id);
    require(id.size() <= 255);
    Query(impl_->db(), "DELETE FROM transfer_queue WHERE task_id=?", id).execute();
}

} // namespace ft
