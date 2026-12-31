#include "multipart.h"
#include "domain/recovery.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <future>
#include <memory>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__ANDROID__) && __ANDROID_API__ < 30
#include <sys/syscall.h>
#endif

namespace ft::mp {
namespace {
using std::string;
using Store = std::unique_ptr<ft_store, decltype(&ft_store_close)>;

void check(ft_status status) {
    if (status != FT_OK) throw Failure{status};
}

struct File {
    int fd = -1;
    explicit File(int value = -1) : fd(value) {}
    ~File() { if (fd >= 0) close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

bool sameFile(const struct stat& a, const struct stat& b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool existsAt(int parent, const string& name, struct stat& st) {
    if (!fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW)) return true;
    require(errno == ENOENT, FT_FILE_ERROR);
    return false;
}

/// 每个任务一个非阻塞文件锁。进程被终止时由内核释放，重启无需等待租约过期。
class Lease {
    int parent_;
    string name_;
    File file_;
    bool ownsName() const {
        struct stat file{}, entry{};
        return !fstat(file_.fd, &file) && file.st_nlink == 1 && S_ISREG(file.st_mode) &&
               !fstatat(parent_, name_.c_str(), &entry, AT_SYMLINK_NOFOLLOW) && sameFile(file, entry);
    }
public:
    Lease(int parent, const string& prefix)
        : parent_(parent), name_(prefix + ".lock"),
          file_(openat(parent, name_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) {
        require(file_.fd >= 0, FT_FILE_ERROR);
        if (flock(file_.fd, LOCK_EX | LOCK_NB)) throw Failure{errno == EWOULDBLOCK ? FT_BUSY : FT_FILE_ERROR};
        // 另一个进程可能刚刚释放并删除旧锁文件。此时不可继续使用旧 inode。
        require(ownsName(), FT_BUSY);
    }
    ~Lease() { if (ownsName()) unlinkat(parent_, name_.c_str(), 0); }
};

struct Snapshot {
    uint64_t epoch = 0, confirmed = 0, size = 0, partSize = 0;
    uint32_t phase = FT_ACTIVE, direction = FT_UPLOAD, intent = FT_RUN;
    string resource, session, version, temporary, result;
};

struct Job {
    Transport& remote;
    const ft_transfer_options& options;
    ft_transfer_progress& progress;
    ft_store* db;
    const char* id;
    ft_progress_callback callback;
    void* context;
    uint64_t epoch = 0;

    // 始终在调度线程、事务退出之后回调。通知失败不得使已经提交的任务退回失败状态。
    void notify() const noexcept {
        if (!callback) return;
        const auto copy = progress;
        try { callback(&copy, context); } catch (...) {}
    }

    bool snapshot(Snapshot& row) {
        ft_task_view view{};
        view.struct_size = sizeof(view);
        view.abi_version = FT_ABI_VERSION;
        const auto rc = ft_store_get(db, id, &view);
        if (rc == FT_NOT_FOUND) return false;
        check(rc);
        // C 接口的字符串只借用到下一次调用，必须先复制再向任务库提交变更。
        row = {view.epoch, view.confirmed_bytes, view.size_bytes, view.part_bytes, view.phase, view.direction,
               view.intent, view.resource_id, view.upload_id, view.object_version, view.temporary_id, view.result_id};
        return true;
    }

    void active() {
        Snapshot row;
        require(snapshot(row) && row.intent == FT_RUN && row.phase == FT_ACTIVE && row.epoch == epoch, FT_CONFLICT);
    }

    void resume(Snapshot& row, const string& resource, uint32_t direction, uint64_t size) {
        require(row.direction == direction && row.partSize == options.part_bytes, FT_CONFLICT);
        require(row.resource == resource && row.size == size, FT_CHANGED);
        if (row.phase == FT_FINALIZING) throw Failure{FT_UNCERTAIN};
        require(row.intent == FT_RUN && row.phase == FT_ACTIVE, FT_CONFLICT);
        check(ft_store_reopen(db, id, row.epoch));
        epoch = row.epoch + 1;
    }

    Receipts saved(const PartPlan& plan) {
        Receipts result;
        for (uint32_t n = 1; n <= plan.count(); ++n) {
            uint64_t bytes = 0;
            const char* tag = nullptr;
            const auto rc = ft_store_get_part(db, id, n, &bytes, &tag);
            if (rc == FT_NOT_FOUND) continue;
            check(rc);
            require(tag && *tag, FT_STORAGE_ERROR);
            result.emplace(n, Receipt{bytes, tag});
        }
        return result;
    }

    // 一次只派发一个有界批次。工作线程只做数据请求，不跨线程共享 SQLite 句柄。
    // 同批的一片失败时仍收割另一片的成功回执，退出前等待所有在途工作结束。
    template<class Fetch, class Commit>
    void schedule(const PartPlan& plan, const Recovery& recovery, Fetch fetch, Commit commit) {
        const auto& missing = recovery.pending;
        progress.total_bytes = plan.size();
        progress.transferred_bytes = progress.confirmed_bytes = recovery.confirmed;
        progress.reused_parts = plan.count() - static_cast<uint32_t>(missing.size());
        notify();
        constexpr auto interval = std::chrono::milliseconds(200);
        const bool live = callback && progress.struct_size >= sizeof(progress);
        const size_t count = options.max_parts ? std::min<size_t>(missing.size(), options.max_parts) : missing.size();
        const size_t width = remote.sequential() ? 1 : options.concurrency;
        for (size_t i = 0; i < count; i += width) {
            active();
            const size_t batch = std::min<size_t>(width, count - i);
            // 每个请求独占一个计数槽，生命周期覆盖 future 的析构和 CRT shutdown。
            // 只有用户订阅实时进度才把首片移到后台。调度线程负责采样、入库及所有宿主回调。
            std::atomic<uint32_t> running[FT_MAX_CONCURRENT_PARTS];
            for (auto& bytes : running) bytes.store(0, std::memory_order_relaxed);
            std::future<string> pending[FT_MAX_CONCURRENT_PARTS];
            for (size_t k = 0; k < batch; ++k) {
                const auto mode = live || k ? std::launch::async : std::launch::deferred;
                pending[k] = std::async(mode, fetch, missing[i + k], live ? &running[k] : nullptr);
            }
            auto transferred = [&] {
                auto bytes = progress.confirmed_bytes;
                for (size_t k = 0; k < batch; ++k) {
                    bytes += std::min<uint64_t>(running[k].load(std::memory_order_relaxed),
                                                plan.at(missing[i + k]).length);
                }
                return bytes;
            };
            std::exception_ptr failed;
            for (size_t k = 0; k < batch; ++k) {
                try {
                    // HTTP 层可能成批交付字节。没有新数据时约每秒补报原值，绝不插值。
                    // 重试清零时允许实时值回退，但不更改已确认值。
                    using Clock = std::chrono::steady_clock;
                    auto last = Clock::now();
                    while (live && pending[k].wait_for(interval) == std::future_status::timeout) {
                        const auto bytes = transferred();
                        const auto now = Clock::now();
                        if (bytes == progress.transferred_bytes && now - last < std::chrono::seconds(1)) continue;
                        last = now;
                        progress.transferred_bytes = bytes;
                        notify();
                    }
                    auto data = pending[k].get();
                    running[k].store(0, std::memory_order_relaxed);
                    active();
                    const auto n = missing[i + k];
                    commit(n, data);
                    progress.confirmed_bytes += plan.at(n).length;
                    ++progress.transferred_parts;
                    progress.transferred_bytes = transferred();
                    notify();
                } catch (...) {
                    running[k].store(0, std::memory_order_relaxed);
                    if (!failed) failed = std::current_exception();
                }
            }
            if (failed) std::rethrow_exception(failed);
        }
    }

    void completed(const string& etag) {
        require(!etag.empty() && etag.size() < sizeof(progress.etag), FT_S3_FAILED);
        // 无版本的单流响应只使用内部占位标记，不能把它当成对象 ETag 返回给宿主。
        if (etag != "unversioned-stream") std::memcpy(progress.etag, etag.c_str(), etag.size() + 1);
        progress.completed = 1;
    }
};

PartPlan makePlan(uint64_t bytes, uint64_t partBytes) {
    require(bytes != 0, FT_INVALID);
    require(bytes <= 10000 * partBytes, FT_TOO_LARGE);
    return PartPlan(bytes, partBytes);
}

void unchanged(int fd, const struct stat& initial) {
    struct stat current{};
    require(fstat(fd, &current) == 0, FT_FILE_ERROR);
#ifdef __APPLE__
    const auto a = initial.st_mtimespec, b = current.st_mtimespec;
    const auto c = initial.st_ctimespec, d = current.st_ctimespec;
#else
    const auto a = initial.st_mtim, b = current.st_mtim;
    const auto c = initial.st_ctim, d = current.st_ctim;
#endif
    require(sameFile(initial, current) && initial.st_size == current.st_size &&
            a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec && c.tv_sec == d.tv_sec && c.tv_nsec == d.tv_nsec,
            FT_CHANGED);
}

void readExactly(int fd, char* dst, size_t length, uint64_t offset) {
    for (size_t pos = 0; pos < length;) {
        const auto n = pread(fd, dst + pos, length - pos, offset + pos);
        if (n < 0 && errno == EINTR) continue;
        require(n > 0, n == 0 ? FT_CHANGED : FT_FILE_ERROR);
        pos += static_cast<size_t>(n);
    }
}

string readPart(int fd, Part part, const struct stat& initial) {
    string payload(part.length, '\0');
    readExactly(fd, payload.data(), payload.size(), part.offset);
    unchanged(fd, initial);
    return payload;
}

// 取消后宿主可能已经没有源文件访问权，先用目标摘要验证清理请求，再按方向操作。
string binding(const string& storage, uint32_t direction) {
    return (direction == FT_UPLOAD ? "u1:" : "d1:") + digest(storage) + ":";
}

string uploadResource(const string& storage, int fd) {
    return binding(storage, FT_UPLOAD) + digest(storage + "\n" + sourceIdentity(fd));
}

// 完整比对仅由宿主显式触发。对每一段都使用首次 HEAD 取得的版本约束，
// 比对之后再次核对首尾版本和长度，任何失败都不会撤销原有的合并意图。
void verifyUpload(Job& job, int fd, const string& storage) {
    Snapshot row;
    require(job.snapshot(row), FT_NOT_FOUND);
    require(row.direction == FT_UPLOAD && row.phase == FT_FINALIZING && row.intent == FT_RUN &&
            row.partSize == job.options.part_bytes && !row.session.empty(), FT_CONFLICT);
    struct stat file{};
    require(!fstat(fd, &file) && S_ISREG(file.st_mode) && file.st_size >= 0, FT_FILE_ERROR);
    require(static_cast<uint64_t>(file.st_size) == row.size && row.resource == uploadResource(storage, fd),
            FT_CHANGED);
    unchanged(fd, file);
    const auto plan = makePlan(row.size, row.partSize);
    const auto first = job.remote.head();
    require(first.length == row.size && !first.etag.empty(), FT_CHANGED);
    // 远端每段已在内存中。核实源文件时只复用一个 64 KiB 缓冲区，避免再分配整片 5~8 MiB。
    string scratch(64 * 1024, '\0');
    for (uint32_t n = 1; n <= plan.count(); ++n) {
        const auto part = plan.at(n);
        const auto bytes = job.remote.read(plan, n, first.etag);
        require(bytes.size() == part.length, FT_CHANGED);
        for (size_t pos = 0; pos < bytes.size();) {
            const auto amount = std::min(scratch.size(), bytes.size() - pos);
            readExactly(fd, scratch.data(), amount, part.offset + pos);
            require(!std::memcmp(bytes.data() + pos, scratch.data(), amount), FT_CHANGED);
            pos += amount;
        }
        unchanged(fd, file);
    }
    const auto last = job.remote.head();
    require(first.length == last.length && first.etag == last.etag, FT_CHANGED);
    unchanged(fd, file);
    check(ft_store_finish(job.db, job.id, row.epoch, row.session.c_str(), first.etag.c_str()));
    job.progress.total_bytes = job.progress.confirmed_bytes = plan.size();
    job.progress.reused_parts = plan.count();
    job.completed(first.etag);
}

void upload(Job& job, int fd, const string& storage) {
    Snapshot row;
    const bool resume = job.snapshot(row);
    if (resume) {
        require(row.direction == FT_UPLOAD && row.intent == FT_RUN, FT_CONFLICT);
        if (row.phase == FT_FINALIZING) throw Failure{FT_UNCERTAIN};
        require(row.phase == FT_ACTIVE, FT_CONFLICT);
    }
    struct stat file{};
    require(!fstat(fd, &file) && S_ISREG(file.st_mode) && file.st_size >= 0, FT_FILE_ERROR);
    const auto plan = makePlan(file.st_size, job.options.part_bytes);
    const auto resource = uploadResource(storage, fd);
    unchanged(fd, file);
    if (resume) {
        job.resume(row, resource, FT_UPLOAD, plan.size());
    } else {
        check(ft_store_create_upload(job.db, job.id, resource.c_str(), plan.size(), job.options.part_bytes));
        job.epoch = 1;
    }
    auto session = row.session;
    // 新建任务尚无回执，跳过最多一万次逐片查库。恢复时仍与服务端完整列片进行交叉核对。
    auto receipts = resume ? job.saved(plan) : Receipts{};
    Receipts server;
    if (session.empty()) {
        job.active();
        session = job.remote.create();
        try {
            // 上传会话必须先提交到任务库，之后才允许派发第一片。
            check(ft_store_bind_upload(job.db, job.id, job.epoch, session.c_str()));
        } catch (...) {
            try { job.remote.abort(session); } catch (...) {}
            throw;
        }
    } else {
        server = job.remote.list(session, plan.count());
    }
    const auto recovery = reconcileUpload(plan, receipts, server);
    server.clear();
    for (auto n : recovery.pending) {
        if (receipts.erase(n)) check(ft_store_discard_part(job.db, job.id, job.epoch, session.c_str(), n));
    }
    job.schedule(plan, recovery, [&](uint32_t n, std::atomic<uint32_t>* transferred) {
        return job.remote.send(session, n, readPart(fd, plan.at(n), file), transferred);
    }, [&](uint32_t n, const string& tag) {
        unchanged(fd, file);
        const auto bytes = plan.at(n).length;
        check(ft_store_commit_part(job.db, job.id, job.epoch, session.c_str(), n, bytes, tag.c_str()));
        receipts.emplace(n, Receipt{bytes, tag});
    });
    if (job.progress.confirmed_bytes != plan.size()) return;
    unchanged(fd, file);
    require(reconcileUpload(plan, receipts, job.remote.list(session, plan.count())).pending.empty(), FT_CHANGED);
    unchanged(fd, file);
    check(ft_store_finalizing(job.db, job.id, job.epoch, session.c_str()));
    try {
        // 合并可能已在远端完成。若回应丢失，持久化的 FINALIZING 阻止自动重放。
        const auto etag = job.remote.complete(session, receipts);
        check(ft_store_finish(job.db, job.id, job.epoch, session.c_str(), etag.c_str()));
        job.completed(etag);
    } catch (const Failure& error) {
        if (error.status == FT_EXPIRED) {
            // 只对确定未执行的过期请求回退。保留全部分片，允许续签后再次列片。
            check(ft_store_rollback_finalizing(job.db, job.id, job.epoch, session.c_str()));
            throw;
        }
        throw Failure{FT_UNCERTAIN};
    } catch (...) {
        throw Failure{FT_UNCERTAIN};
    }
}

void syncFile(int fd) {
    while (fsync(fd) != 0) require(errno == EINTR, FT_FILE_ERROR);
}

void writeRange(int fd, Part part, const string& data) {
    require(data.size() == part.length, FT_CHANGED);
    for (size_t pos = 0; pos < part.length;) {
        const auto n = pwrite(fd, data.data() + pos, part.length - pos, part.offset + pos);
        if (n < 0 && errno == EINTR) continue;
        require(n > 0, FT_FILE_ERROR);
        pos += static_cast<size_t>(n);
    }
    syncFile(fd);
}

string fileId(const struct stat& info) {
    return std::to_string(info.st_dev) + "-" + std::to_string(info.st_ino);
}

bool isPrivateFile(const struct stat& info) {
    return S_ISREG(info.st_mode) && info.st_nlink == 1 && !(info.st_mode & 0077) && info.st_uid == geteuid();
}

bool ownsTemporary(const struct stat& info, const string& temporary) {
    return isPrivateFile(info) && temporary.rfind(fileId(info) + ":", 0) == 0;
}

// 目录内的原子改名必须由内核排除同名目标。检查后普通 rename 不能排除并发创建。
int publishExclusive(int dir, const char* from, const char* to) {
#ifdef __APPLE__
    return renameatx_np(dir, from, dir, to, RENAME_EXCL);
#elif defined(__ANDROID__) && __ANDROID_API__ < 30
    // 低版本 bionic 没有公开 renameat2 包装。内核不支持时返回错误，绝不降级成覆盖式改名。
    return static_cast<int>(syscall(SYS_renameat2, dir, from, dir, to, RENAME_NOREPLACE));
#else
    return renameat2(dir, from, dir, to, RENAME_NOREPLACE);
#endif
}

// 只有完整覆盖且锁定发布意图的任务才能到这里。进程若在改名后被终止，恢复时
// 以原文件身份核对最终文件，不要求远端对象仍然存在，也不发起新的 Range 请求。
void publish(Job& job, int directory, const string& partName, const char* destination,
             const string& version, const string& temporary) {
    struct stat staged{}, published{};
    if (existsAt(directory, partName, staged)) {
        require(ownsTemporary(staged, temporary) &&
                static_cast<uint64_t>(staged.st_size) == job.progress.total_bytes, FT_CHANGED);
        if (publishExclusive(directory, partName.c_str(), destination)) {
            const auto error = errno;
            // 只有确认临时文件仍在原处时才能开放控制操作和下次重试。
            struct stat after{};
            if (existsAt(directory, partName, after) && sameFile(after, staged))
                check(ft_store_rollback_finalizing(job.db, job.id, job.epoch, temporary.c_str()));
            throw Failure{error == EEXIST ? FT_CONFLICT : FT_FILE_ERROR};
        }
    }
    require(existsAt(directory, destination, published) && ownsTemporary(published, temporary) &&
            static_cast<uint64_t>(published.st_size) == job.progress.total_bytes, FT_CHANGED);
    syncFile(directory);
    check(ft_store_finish_download(job.db, job.id, job.epoch, version.c_str(), temporary.c_str(), destination));
    job.completed(version);
}

void download(Job& job, int directory, const string& prefix, const string& storage, const char* destination) {
    const auto resource = binding(storage, FT_DOWNLOAD) + digest(storage + "\n" + destination);
    const string partName = prefix + ".part";
    Snapshot row;
    const bool resume = job.snapshot(row);
    if (resume) {
        require(row.direction == FT_DOWNLOAD && row.intent == FT_RUN &&
                row.partSize == job.options.part_bytes && row.phase != FT_SUCCEEDED, FT_CONFLICT);
        require(row.resource == resource, FT_CHANGED);
        if (row.phase == FT_FINALIZING) {
            const auto plan = makePlan(row.size, row.partSize);
            require(row.confirmed == row.size &&
                    reconcileDownload(plan, job.saved(plan), row.version, row.size).pending.empty(), FT_STORAGE_ERROR);
            job.epoch = row.epoch;
            job.progress.total_bytes = job.progress.confirmed_bytes = row.size;
            job.progress.reused_parts = plan.count();
            publish(job, directory, partName, destination, row.version, row.temporary);
            return;
        }
    }
    struct stat before{}, published{};
    const bool exists = existsAt(directory, partName, before);
    require(!existsAt(directory, destination, published), FT_CONFLICT);
    if (exists) require(resume && isPrivateFile(before), FT_CONFLICT);
    const auto head = job.remote.head();
    const auto plan = makePlan(head.length, job.options.part_bytes);
    const bool sequential = job.remote.sequential();
    // 单连接下载不能跨连接复用分段，也不能按小于总片数的预算反复返回同一段。
    if (sequential && job.options.max_parts && job.options.max_parts < plan.count()) throw Failure{FT_INVALID};
    if (resume) {
        require(head.etag == row.version, FT_CHANGED);
        job.resume(row, resource, FT_DOWNLOAD, plan.size());
    } else {
        // 先持久化任务，再创建文件。两步之间退出时，下次仍可绑定空文件并继续。
        check(ft_store_create_download(job.db, job.id, resource.c_str(), plan.size(), job.options.part_bytes,
                                       head.etag.c_str(), "pending"));
        job.epoch = 1;
    }
    const int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | (exists ? 0 : O_CREAT | O_EXCL);
    File file(openat(directory, partName.c_str(), flags, 0600));
    struct stat info{};
    require(file.fd >= 0 && !fstat(file.fd, &info) && isPrivateFile(info) &&
            (!exists || sameFile(before, info)), FT_FILE_ERROR);
    string temporary = row.temporary;
    Recovery recovery{};
    bool reset = sequential || !exists || !ownsTemporary(info, temporary) || info.st_size < 0 ||
                 static_cast<uint64_t>(info.st_size) > plan.size();
    if (!reset) {
        const auto receipts = job.saved(plan);
        recovery = reconcileDownload(plan, receipts, head.etag, info.st_size);
        // 同时检查总进度和逐片回执，不能因为查询结果为空就跳过进度校验。
        reset = recovery.confirmed != row.confirmed || receipts.size() != plan.count() - recovery.pending.size();
    }
    if (reset) {
        // 先撤销旧回执后再截断。即使随后写盘失败，旧进度也不会用于新文件。
        temporary = fileId(info) + ":" + std::to_string(job.epoch);
        check(ft_store_reset_download(job.db, job.id, job.epoch, temporary.c_str()));
        ++job.epoch;
        require(ftruncate(file.fd, 0) == 0, FT_FILE_ERROR);
        recovery = reconcileDownload(plan, {}, head.etag, 0);
    }
    job.schedule(plan, recovery, [&](uint32_t n, std::atomic<uint32_t>* transferred) {
        return job.remote.read(plan, n, head.etag, transferred);
    }, [&](uint32_t n, const string& data) {
        writeRange(file.fd, plan.at(n), data);
        check(ft_store_commit_range(job.db, job.id, job.epoch, head.etag.c_str(), temporary.c_str(), n, data.size()));
    });
    if (job.progress.confirmed_bytes != plan.size()) return;
    struct stat end{};
    require(existsAt(directory, partName, end) && sameFile(end, info) &&
            static_cast<uint64_t>(end.st_size) == plan.size(), FT_CHANGED);
    check(ft_store_publishing(job.db, job.id, job.epoch, head.etag.c_str(), temporary.c_str()));
    publish(job, directory, partName, destination, head.etag, temporary);
}

// 取消意图已经独立提交。清理在获取任务锁后执行，失败或中途退出可再次调用。
// 不删除任务历史、不删除最终文件，也不允许用不同端点的凭证操作旧会话。
void cleanupCancelled(Job& job, int directory, const string& prefix, const string& storage) {
    Snapshot row;
    require(job.snapshot(row), FT_NOT_FOUND);
    require(row.intent == FT_CANCEL && row.phase == FT_ACTIVE && row.partSize == job.options.part_bytes, FT_CONFLICT);
    require(row.resource.rfind(binding(storage, row.direction), 0) == 0, FT_CHANGED);
    if (row.direction == FT_UPLOAD) {
        if (!row.session.empty()) job.remote.abort(row.session);
    } else if (!row.temporary.empty()) {
        struct stat info{};
        const auto name = prefix + ".part";
        if (existsAt(directory, name, info)) {
            require(ownsTemporary(info, row.temporary) ||
                    (row.temporary == "pending" && isPrivateFile(info) && info.st_size == 0), FT_CHANGED);
            require(!unlinkat(directory, name.c_str(), 0), FT_FILE_ERROR);
        }
        syncFile(directory);
    }
    // 只有远端确认中止或本地目录变更完成同步，才从未完成列表中移除此取消任务。
    check(ft_store_mark_cleaned(job.db, job.id, row.epoch));
}
} // namespace

void run(Transport& remote, const string& storage, int source, const char* destination,
         const ft_transfer_options& options, ft_transfer_progress& progress, Operation operation,
         ft_progress_callback callback, void* context) {
    ft_store* handle = nullptr;
    check(ft_store_open(options.directory, options.scope, &handle));
    Store db(handle, ft_store_close);
    File dir(open(options.directory, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY));
    require(dir.fd >= 0, FT_FILE_ERROR);
    const string scope = options.scope;
    const auto prefix = ".ft-" + digest(std::to_string(scope.size()) + ":" + scope + options.task_id);
    Lease lease(dir.fd, prefix);
    Job job{remote, options, progress, db.get(), options.task_id, callback, context};
    switch (operation) {
        case Operation::Upload: upload(job, source, storage); break;
        case Operation::VerifyUpload: verifyUpload(job, source, storage); break;
        case Operation::Download: download(job, dir.fd, prefix, storage, destination); break;
        case Operation::Cleanup: cleanupCancelled(job, dir.fd, prefix, storage); break;
    }
    progress.transferred_bytes = progress.confirmed_bytes;
    progress.peak_in_flight = remote.peak();
    if (progress.completed) job.notify();
}
} // namespace ft::mp
