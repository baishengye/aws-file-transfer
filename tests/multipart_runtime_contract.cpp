// 链接公开 C 接口与真实任务库，仅替换网络和指纹端口。各次启动不共享内存。
#include "file_transfer_multipart.h"
#include "ports/multipart.h"
#include "ports/object_request.h"

#include <algorithm>
#include <atomic>
#include <future>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
    std::exit(EXIT_FAILURE); \
} } while (0)
#define EXPECT(expr, expected) do { \
    const ft_status rc = (expr); \
    if (rc != (expected)) { \
        std::fprintf(stderr, "%s:%d: %s returned %d, expected %s\n", __FILE__, __LINE__, \
                     #expr, static_cast<int>(rc), #expected); \
        std::exit(EXIT_FAILURE); \
    } \
} while (0)

namespace {
using std::string;
constexpr size_t MiB = 1024 * 1024, total = 13 * MiB, unit = 5 * MiB;
constexpr char object[] = "remote/object", destination[] = "finished.bin";
// 并发测试中每个文件使用独立进程、工作目录与会话，两个进程共用同一任务库。
string session = "upload-A";
constexpr char path[] = "/fixture-bucket/docs/data%20%2B%25";
// 核实请求只拿到不透明的版本号，不能根据源文件摘要猜测远端内容。
constexpr char verifiedTag[] = "\"opaque-version-3\"";
constexpr uint32_t legacySize = offsetof(ft_transfer_progress, transferred_bytes);
constexpr uint64_t canary = 0xdeadbeef12345678ULL;

// 数据和上传会话保存在本用例的 remote 子目录，下一进程必须复用原会话。
bool exists(const string& name) { return access(name.c_str(), F_OK) == 0; }

string load(const string& name) {
    std::ifstream file(name, std::ios::binary | std::ios::ate);
    CHECK(file && file.tellg() >= 0);
    string data(static_cast<size_t>(file.tellg()), '\0');
    CHECK(file.seekg(0) && file.read(data.data(), data.size()));
    return data;
}

void save(const string& name, const string& data) {
    std::ofstream file(name, std::ios::binary | std::ios::trunc);
    CHECK(file.write(data.data(), data.size()) && file.flush());
}

string partPath(uint32_t n) { return "remote/" + std::to_string(n); }
string etag(const string& data) { return "\"" + ft::mp::digest(data).substr(0, 32) + "\""; }

// 测试传输端等待调度线程真正观察到指定读数，再推进下一步。避免靠 sleep 猜测采样时机。
struct LiveSequence {
    std::mutex lock;
    std::condition_variable changed;
    uint64_t confirmed = 0, transferred = 0;
    unsigned firstSamples = 0;

    void await(uint64_t savedMiB, uint64_t liveMiB) {
        std::unique_lock<std::mutex> guard(lock);
        CHECK(changed.wait_for(guard, std::chrono::seconds(5), [&] {
            return confirmed == savedMiB * MiB && transferred == liveMiB * MiB;
        }));
    }

    void received(const ft_transfer_progress& event) {
        std::lock_guard<std::mutex> guard(lock);
        confirmed = event.confirmed_bytes;
        transferred = event.transferred_bytes;
        if (confirmed == 0 && transferred == MiB) ++firstSamples;
        changed.notify_all();
    }

    void transfer(uint32_t n, std::atomic<uint32_t>* bytes) {
        CHECK(bytes && bytes->load() == 0);
        if (n == 1) {
            bytes->store(MiB);
            await(0, 3);  // 两个在途分片各传了 1 和 2 MiB。
            bytes->store(0);
            await(0, 2);  // 仅第一片重试，第二片的读数必须保留。
            bytes->store(unit);
            await(0, 7);
        } else if (n == 2) {
            // 首个字节读数保持不动，等到一秒的同值补报才恢复传输。
            {
                std::unique_lock<std::mutex> guard(lock);
                CHECK(changed.wait_for(guard, std::chrono::seconds(5), [&] { return firstSamples >= 2; }));
            }
            bytes->store(2 * MiB);
            await(5, 7);  // 第一片提交只改变确认值，不能把它的字节加两次。
            bytes->store(unit);
            await(5, 10);
        } else {
            CHECK(n == 3);
            bytes->store(unit);  // 模拟过大读数，尾片最多只能计入 3 MiB。
            await(10, 13);
        }
    }
};

struct {
    std::mutex lock;
    LiveSequence* live = nullptr;
    bool legacy = false;
    std::vector<uint32_t> sent, read;
    int creates = 0, completes = 0, lists = 0, heads = 0, connections = 0, expirations = 0;
    int aborts = 0, alreadyGone = 0;
    uint32_t sampledPeak = 0;
    bool expectAbort = false;
    bool loseReply = false;
    bool expireBeforeComplete = false;
    bool holdUpload = false;
    bool failSecondPart = false;
    bool verifying = false;
    bool changeLastHead = false;
    bool changeLastSize = false;
    bool changeDuringRead = false;
    bool changeSourceAtLastHead = false;
    string competingFile;
} calls;

void checkSession(const string& id) {
    CHECK(id == session && load("remote/session") == session);
}

class Remote final : public ft::mp::Transport {
public:
    string create() override {
        CHECK(!exists("remote/session") && !exists(object));
        ++calls.creates;
        save("remote/session", session);
        return session;
    }

    ft::Receipts list(const string& id, uint32_t count) override {
        checkSession(id);
        ++calls.lists;
        CHECK(count == 3);
        ft::Receipts receipts;
        for (uint32_t n = 1; n <= count; ++n) {
            if (!exists(partPath(n))) continue;
            const auto data = load(partPath(n));
            receipts.emplace(n, ft::Receipt{data.size(), etag(data)});
        }
        return receipts;
    }

    string send(const string& id, uint32_t n, const string& data, std::atomic<uint32_t>* transferred) override {
        if (calls.legacy) CHECK(!transferred);
        if (calls.live) calls.live->transfer(n, transferred);
        checkSession(id);
        CHECK(n >= 1 && n <= 3 && data.size() == (n == 3 ? 3 * MiB : unit));
        if (calls.failSecondPart && n == 2) throw ft::mp::Failure{FT_S3_FAILED};
        if (calls.holdUpload && n == 1) {
            // 等待测试进程核实首片重叠或同任务的重复接管被拒绝。
            CHECK(std::puts("sending") >= 0 && std::fflush(stdout) == 0);
            CHECK(std::getchar() == 'x');
        }
        const auto tag = etag(data);
        std::lock_guard<std::mutex> guard(calls.lock);
        calls.sent.push_back(n);
        save(partPath(n), data);
        return tag;
    }

    string complete(const string& id, const ft::Receipts& parts) override {
        checkSession(id);
        CHECK(parts.size() == 3 && !exists(object));
        // 凭据检查发生在发送前。区别于下方已合并但响应丢失的不可重放场景。
        if (calls.expireBeforeComplete) {
            ++calls.expirations;
            throw ft::mp::Failure{FT_EXPIRED};
        }
        ++calls.completes;
        string merged;
        for (const auto& [n, receipt] : parts) {
            const auto data = load(partPath(n));
            CHECK(receipt.length == data.size() && receipt.etag == etag(data));
            merged += data;
        }
        CHECK(merged.size() == total);
        save(object, merged);
        CHECK(unlink("remote/session") == 0);
        // 先完成远端操作再模拟响应丢失。再次合并或重新建会话会直接导致测试失败。
        if (calls.loseReply) throw ft::mp::Failure{FT_S3_FAILED};
        return etag(merged);
    }

    void abort(const string& id) override {
        CHECK(calls.expectAbort && id == session);
        ++calls.aborts;
        if (!exists("remote/session")) {
            // 模拟服务端返回 404。生产适配器将已不存在的会话视为清理成功。
            ++calls.alreadyGone;
            return;
        }
        checkSession(id);
        for (uint32_t n = 1; n <= 3; ++n)
            if (exists(partPath(n))) CHECK(unlink(partPath(n).c_str()) == 0);
        CHECK(unlink("remote/session") == 0);
    }

    ft::Receipt head() override {
        ++calls.heads;
        if (calls.verifying) {
            const std::vector<uint32_t> all{1, 2, 3};
            CHECK((calls.heads == 1 && calls.read.empty()) || (calls.heads == 2 && calls.read == all));
            if (!exists(object)) throw ft::mp::Failure{FT_NOT_FOUND};
            const auto bytes = load(object).size();
            if (calls.heads == 2 && calls.changeLastHead) return {bytes, "\"newer\""};
            if (calls.heads == 2 && calls.changeLastSize) return {bytes + 1, verifiedTag};
            if (calls.heads == 2 && calls.changeSourceAtLastHead) {
                // 所有区间已比对完，模拟其他写入者在成功记录落库前截短原文件。
                CHECK(truncate("source", total - 1) == 0);
            }
            return {bytes, verifiedTag};
        }
        const auto data = load(object);
        return {data.size(), etag(data)};
    }

    string read(const ft::PartPlan& plan, uint32_t n, const string& expected, std::atomic<uint32_t>* transferred) override {
        if (calls.legacy) CHECK(!transferred);
        if (calls.live) calls.live->transfer(n, transferred);
        const auto data = load(object);
        CHECK(!expected.empty());
        if (calls.verifying) {
            // 必须先读取版本，再在每个区间请求中携带第一次 HEAD 的 If-Match。
            CHECK(calls.heads == 1 && expected == verifiedTag);
        } else if (expected != etag(data)) throw ft::mp::Failure{FT_CHANGED};
        CHECK(plan.size() == total && (plan.count() == 3 || plan.count() == 52));
        const auto part = plan.at(n);
        const uint64_t interval = plan.count() == 52 ? 256 * 1024 : unit;
        CHECK(part.offset == (n - 1) * interval && part.length == std::min(interval, total - part.offset));
        std::lock_guard<std::mutex> guard(calls.lock);
        calls.read.push_back(n);
        if (calls.changeDuringRead && n == 2) throw ft::mp::Failure{FT_CHANGED};
        // 模拟目标名在最后一段返回时被别的任务占用，覆盖发布前检查的竞态窗口。
        if (n == 3 && !calls.competingFile.empty()) save(calls.competingFile, "competing");
        return data.substr(part.offset, part.length);
    }

    // 默认无 HTTP 采样。回调用例可注入传输端口报告的峰值。
    uint32_t peak() const override { return calls.sampledPeak; }
};
} // namespace

namespace ft {
ObjectReply requestObject(const ft_s3_target&, bool, const string&, const string&, const string&) {
    // 禁止通过整文件接口绕过分片预算。
    throw mp::Failure{FT_INTERNAL};
}

namespace mp {
void putUrl(const string&, const string&, const char*, int, const char* const*, uint32_t,
            const std::atomic<bool>&, ft_transfer_progress&, ft_progress_callback, void*) {
    throw Failure{FT_INTERNAL};
}
std::unique_ptr<Transport> connectUrl(const string&, const string&, const char*) {
    return std::make_unique<Remote>();
}
std::unique_ptr<Transport> connect(const ft_s3_target&, const string& encoded) {
    ++calls.connections;
    CHECK(encoded == (session == "upload-B" ? "/fixture-bucket/docs/other" : path));
    return std::make_unique<Remote>();
}

string digest(const string& bytes) {
    // 只用来区分测试数据。固定返回 64 个小写十六进制字符。
    uint64_t value = 14695981039346656037ULL;
    for (unsigned char byte : bytes) value = (value ^ byte) * 1099511628211ULL;
    string token(64, '0');
    for (size_t i = 0; i < token.size(); ++i)
        token[i] = "0123456789abcdef"[(value >> (4 * (i % 16))) & 15];
    return token;
}

string sourceIdentity(int fd) {
    struct stat info{};
    CHECK(fstat(fd, &info) == 0 && info.st_size == static_cast<off_t>(total));
    string data(total, '\0');
    for (size_t pos = 0; pos < total;) {
        const auto got = pread(fd, data.data() + pos, total - pos, pos);
        CHECK(got > 0);
        pos += static_cast<size_t>(got);
    }
    return digest(data);
}
} // namespace mp
} // namespace ft

namespace {
void invalid(ft_s3_target target, int fd, const ft_transfer_options& options, ft_transfer_progress& out) {
    EXPECT(ft_s3_cleanup_cancelled(nullptr, &options), FT_INVALID);
    EXPECT(ft_s3_cleanup_cancelled(&target, nullptr), FT_INVALID);
    EXPECT(ft_s3_upload_fd(nullptr, fd, &options, &out), FT_INVALID);
    EXPECT(ft_s3_upload_fd(&target, fd, nullptr, &out), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(nullptr, fd, &options, &out), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, nullptr, &out), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, &options, nullptr), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, -1, &options, &out), FT_FILE_ERROR);
    EXPECT(ft_s3_download_file(&target, destination, &options, nullptr), FT_INVALID);
    EXPECT(ft_s3_download_file(&target, nullptr, &options, &out), FT_INVALID);
    auto badOut = out;
    badOut.struct_size--;
    EXPECT(ft_s3_upload_fd(&target, fd, &options, &badOut), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, &options, &badOut), FT_INVALID);
    badOut.struct_size = legacySize - 1;
    EXPECT(ft_s3_download_file(&target, destination, &options, &badOut), FT_INVALID);
    badOut = out;
    badOut.abi_version++;
    EXPECT(ft_s3_download_file(&target, destination, &options, &badOut), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, &options, &badOut), FT_INVALID);
    auto badTarget = target;
    badTarget.struct_size--;
    EXPECT(ft_s3_upload_fd(&badTarget, fd, &options, &out), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&badTarget, fd, &options, &out), FT_INVALID);
    badTarget = target;
    badTarget.object_key = "docs/../unwanted";
    EXPECT(ft_s3_download_file(&badTarget, destination, &options, &out), FT_INVALID);
    auto reject = [&](const ft_transfer_options& bad) {
        EXPECT(ft_s3_upload_fd(&target, fd, &bad, &out), FT_INVALID);
        EXPECT(ft_s3_verify_upload_fd(&target, fd, &bad, &out), FT_INVALID);
        EXPECT(ft_s3_download_file(&target, destination, &bad, &out), FT_INVALID);
        EXPECT(ft_s3_cleanup_cancelled(&target, &bad), FT_INVALID);
    };
    auto opt = options;
    opt.struct_size--;
    reject(opt);
    opt = options;
    opt.abi_version++;
    reject(opt);
    opt = options;
    opt.part_bytes = unit - 1;
    EXPECT(ft_s3_upload_fd(&target, fd, &opt, &out), FT_INVALID);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, &opt, &out), FT_INVALID);
    opt.part_bytes = 256 * 1024 - 1;
    reject(opt);
    opt.part_bytes = 8 * MiB + 1;
    reject(opt);
    opt = options;
    opt.concurrency = 0;
    reject(opt);
    opt.concurrency = FT_MAX_CONCURRENT_PARTS + 1;
    reject(opt);
    opt = options;
    opt.max_parts = 10001;
    reject(opt);
    opt = options;
    opt.task_id = "";
    reject(opt);
    const string longTask(256, 'a');
    opt.task_id = longTask.c_str();
    reject(opt);
    opt = options;
    opt.directory = "relative";
    reject(opt);
    opt = options;
    opt.scope = nullptr;
    reject(opt);
    for (const char* name : {"", ".", "..", "a/b", "../a", ".ft-private", "a\nb"})
        EXPECT(ft_s3_download_file(&target, name, &options, &out), FT_INVALID);
    target.expiration_unix_seconds = std::time(nullptr) - 1;
    EXPECT(ft_s3_upload_fd(&target, fd, &options, &out), FT_EXPIRED);
    EXPECT(ft_s3_verify_upload_fd(&target, fd, &options, &out), FT_EXPIRED);
    EXPECT(ft_s3_download_file(&target, destination, &options, &out), FT_EXPIRED);
    EXPECT(ft_s3_cleanup_cancelled(&target, &options), FT_EXPIRED);
    CHECK(!calls.connections);
}

void progress(const ft_transfer_progress& p, uint32_t sent, uint32_t reused, uint64_t bytes,
              const char* expectedFile = object) {
    CHECK(p.total_bytes == total && p.confirmed_bytes == bytes);
    if (p.struct_size == sizeof(p)) CHECK(p.transferred_bytes == bytes);
    CHECK(p.transferred_parts == sent && p.reused_parts == reused);
    CHECK(p.completed == (bytes == total));
    if (p.completed) CHECK(p.etag == (calls.verifying ? string(verifiedTag) : etag(load(expectedFile))));
    else CHECK(!p.etag[0]);
}

void checkState(const ft_transfer_options& options, uint32_t phase, uint64_t bytes,
                uint32_t intent = UINT32_MAX, bool cleaned = false) {
    ft_store* db = nullptr;
    EXPECT(ft_store_open(options.directory, options.scope, &db), FT_OK);
    ft_task_view view{};
    view.struct_size = sizeof(view);
    view.abi_version = FT_ABI_VERSION;
    EXPECT(ft_store_get(db, options.task_id, &view), FT_OK);
    CHECK(view.phase == phase && view.confirmed_bytes == bytes);
    if (intent != UINT32_MAX) CHECK(view.intent == intent);
    if (cleaned) CHECK(!*view.upload_id && !*view.temporary_id);
    CHECK(view.pending_ack == (phase == FT_SUCCEEDED));
    if (phase == FT_SUCCEEDED && view.direction == FT_DOWNLOAD) CHECK(!std::strcmp(view.result_id, destination));
    if (phase == FT_SUCCEEDED && calls.verifying) CHECK(!std::strcmp(view.result_id, verifiedTag));
    const char* const* tasks = nullptr;
    uint32_t count = 0;
    EXPECT(ft_store_pending(db, &tasks, &count), FT_OK);
    CHECK(count == (phase == FT_SUCCEEDED));
    if (count) CHECK(tasks && !std::strcmp(tasks[0], options.task_id));
    // 已取消且尚未清理的任务仍需要宿主处理。清理只移出列表，保留取消记录和原有进度。
    EXPECT(ft_store_unfinished(db, &tasks, &count), FT_OK);
    CHECK(count == (phase != FT_SUCCEEDED && !cleaned));
    if (count) CHECK(tasks && !std::strcmp(tasks[0], options.task_id));
    else CHECK(tasks == nullptr);
    ft_store_close(db);
}

struct ProgressWatch {
    ft_store* reader;
    const char* task;
    uint32_t direction, reused;
    bool pause;
    std::thread::id caller = std::this_thread::get_id();
    uint32_t count = 0, ticks = 0;
    std::chrono::steady_clock::time_point lastTime{};
    ft_transfer_progress last{};
};

// 通过独立连接查看当前事务的可见性。只复制回调快照，不在返回后持有其借用指针。
void observe(const ft_transfer_progress* p, void* context) noexcept {
    CHECK(p && context);
    auto& watch = *static_cast<ProgressWatch*>(context);
    CHECK(std::this_thread::get_id() == watch.caller);
    CHECK(p->struct_size == (calls.legacy ? legacySize : sizeof(*p)) && p->abi_version == FT_ABI_VERSION);
    const auto now = std::chrono::steady_clock::now();
    // 只有起点、分片确认和完成通知推进原来的计数。所有在途回调也要核对实际数据库回执。
    const bool tick = watch.count && !p->completed && p->confirmed_bytes == watch.last.confirmed_bytes;
    if (tick) {
        CHECK(calls.live && !watch.last.completed);
        if (watch.last.transferred_bytes == p->transferred_bytes) {
            CHECK(p->confirmed_bytes == 0 && p->transferred_bytes == MiB);
            CHECK(now - watch.lastTime >= std::chrono::milliseconds(950));
        }
        CHECK(now - watch.lastTime >= std::chrono::milliseconds(150));
        ++watch.ticks;
    }
    if (!calls.legacy) {
        CHECK(p->confirmed_bytes <= p->transferred_bytes && p->transferred_bytes <= total);
        if (!watch.count || !calls.live || p->completed) CHECK(p->transferred_bytes == p->confirmed_bytes);
    }
    const uint32_t index = watch.count - (tick ? 1 : 0);
    CHECK(index <= 4 - watch.reused);
    const auto sent = std::min(index, 3u - watch.reused);
    const auto confirmed = std::min((sent + watch.reused) * unit, total);
    CHECK(p->total_bytes == total && p->confirmed_bytes == confirmed);
    CHECK(p->reused_parts == watch.reused && p->transferred_parts == sent);
    // 所有字节已确认与任务完成是两次通知，中间还可能发生合并或发布失败。
    CHECK(p->completed == (index == 4 - watch.reused));
    CHECK(p->peak_in_flight == 0 || p->peak_in_flight == calls.sampledPeak);
    CHECK(p->completed ? p->etag[0] != '\0' : p->etag[0] == '\0');
    if (!watch.count) {
        std::lock_guard<std::mutex> guard(calls.lock);
        CHECK(calls.sent.empty() && calls.read.empty());
    }

    ft_task_view view{};
    view.struct_size = sizeof(view);
    view.abi_version = FT_ABI_VERSION;
    EXPECT(ft_store_get(watch.reader, watch.task, &view), FT_OK);
    CHECK(view.direction == watch.direction && view.intent == FT_RUN);
    CHECK(view.size_bytes == p->total_bytes && view.confirmed_bytes == p->confirmed_bytes);
    CHECK(view.phase == (p->completed ? FT_SUCCEEDED : FT_ACTIVE) && view.pending_ack == p->completed);
    if (p->completed)
        CHECK(!std::strcmp(p->etag, watch.direction == FT_UPLOAD ? view.result_id : view.object_version));
    uint64_t sum = 0;
    uint32_t receipts = 0;
    for (uint32_t n = 1; n <= 3; ++n) {
        uint64_t length = 0;
        const char* tag = nullptr;
        const auto rc = ft_store_get_part(watch.reader, watch.task, n, &length, &tag);
        if (rc == FT_NOT_FOUND) continue;
        CHECK(rc == FT_OK && tag && *tag && length == (n == 3 ? total - 2 * unit : unit));
        ++receipts;
        sum += length;
    }
    CHECK(receipts == sent + watch.reused && sum == p->confirmed_bytes);
    std::memcpy(&watch.last, p, p->struct_size);
    watch.lastTime = now;
    if (!tick) ++watch.count;
    if (calls.live) calls.live->received(*p);
    if (watch.pause && sent == 1)
        EXPECT(ft_store_change(watch.reader, watch.task, view.epoch, FT_PAUSE), FT_OK);
}

void observedTransfer(const string& action, ft_s3_target target, int fd, ft_transfer_options opt,
                      ft_transfer_progress& out) {
    const bool upload = action.rfind("observe-upload-", 0) == 0;
    CHECK(upload || action.rfind("observe-download-", 0) == 0);
    const auto mode = action.substr(action.rfind('-') + 1);
    const bool pause = mode == "pause", resume = mode == "resume", fail = mode == "fail";
    const bool budget = mode == "budget", silent = mode == "null";
    LiveSequence sequence;
    if (mode == "live") calls.live = &sequence;
    if (mode == "legacy") {
        // 用新字段占据旧版缓冲区紧邻的字节，捕获初始化与成功返回时的越界写入。
        calls.legacy = true;
        out.struct_size = legacySize;
        out.transferred_bytes = canary;
    }
    CHECK(pause || resume || fail || budget || silent || mode == "full" || calls.live || calls.legacy);
    ft_store* db = nullptr;
    EXPECT(ft_store_open(opt.directory, opt.scope, &db), FT_OK);
    ProgressWatch watch{db, opt.task_id, upload ? FT_UPLOAD : FT_DOWNLOAD, resume ? 1u : 0u, pause};
    const ft_progress_callback callback = silent ? nullptr : observe;
    void* context = silent ? nullptr : &watch;
    auto invoke = [&] {
        return upload ? ft_s3_upload_fd_observed(&target, fd, &opt, callback, context, &out)
                      : ft_s3_download_file_observed(&target, destination, &opt, callback, context, &out);
    };
    // 暂停操作使用单并发，下一进程必须先显式恢复意图，不能在暂停时开始报告或发请求。
    if (resume) {
        EXPECT(invoke(), FT_CONFLICT);
        CHECK(!watch.count && !calls.heads && !calls.lists && calls.read.empty() && calls.sent.empty());
        ft_task_view view{};
        view.struct_size = sizeof(view);
        view.abi_version = FT_ABI_VERSION;
        EXPECT(ft_store_get(db, opt.task_id, &view), FT_OK);
        CHECK(view.intent == FT_PAUSE && view.confirmed_bytes == unit);
        EXPECT(ft_store_change(db, opt.task_id, view.epoch, FT_RUN), FT_OK);
        target.session_token = "renewed-token";
    }
    if (budget) opt.max_parts = 1;
    if (mode == "full" || resume || calls.live || calls.legacy) opt.concurrency = calls.sampledPeak = 2;
    if (fail && upload) calls.loseReply = true;
    if (fail && !upload) calls.competingFile = string(opt.directory) + "/" + destination;
    const auto expected = pause ? FT_CONFLICT : fail ? (upload ? FT_UNCERTAIN : FT_CONFLICT) : FT_OK;
    EXPECT(invoke(), expected);
    CHECK(watch.ticks == (calls.live ? 7u : 0u));
    if (calls.legacy) CHECK(out.struct_size == legacySize && out.transferred_bytes == canary);
    else CHECK(out.struct_size == sizeof(out));
    calls.live = nullptr;
    const bool completed = !pause && !budget && !fail;
    const uint32_t sent = pause || budget ? 1 : 3 - watch.reused;
    const uint64_t bytes = pause || budget ? unit : total;
    CHECK(watch.count == (silent ? 0 : 1 + sent + completed));
    CHECK((upload ? calls.sent : calls.read).size() == sent);
    if (!silent) CHECK(watch.last.completed == completed && watch.last.confirmed_bytes == bytes);
    if (expected == FT_OK) {
        progress(out, sent, watch.reused, bytes);
        CHECK(out.peak_in_flight == calls.sampledPeak);
        if (!silent) {
            CHECK(out.peak_in_flight == watch.last.peak_in_flight);
            CHECK(!std::strcmp(out.etag, watch.last.etag));
        }
    }
    ft_store_close(db);
    const auto phase = completed ? FT_SUCCEEDED : fail && upload ? FT_FINALIZING : FT_ACTIVE;
    checkState(opt, phase, bytes, pause ? FT_PAUSE : FT_RUN);
}

void verifyUpload(const string& action, ft_s3_target target, int fd, ft_transfer_options opt,
                  ft_transfer_progress& out) {
    // 即使凭据已轮换，片数预算为 1，也必须串行核对三段完整内容才能提交成功。
    calls.verifying = true;
    target.session_token = "verification-token";
    opt.concurrency = 2;
    opt.max_parts = 1;
    const std::vector<uint32_t> all{1, 2, 3}, firstTwo{1, 2};
    auto invoke = [&] { return ft_s3_verify_upload_fd(&target, fd, &opt, &out); };
    if (action == "verify-active" || action == "verify-download" || action == "verify-completed") {
        EXPECT(invoke(), FT_CONFLICT);
        CHECK(!calls.heads && calls.read.empty());
        const auto phase = action == "verify-active" ? FT_ACTIVE :
                           action == "verify-completed" ? FT_SUCCEEDED : FT_FINALIZING;
        checkState(opt, phase, total, FT_RUN);
    } else if (action == "verify-target" || action == "verify-source" || action == "verify-plan") {
        if (action == "verify-target") target.region = "us-west-2";
        if (action == "verify-plan") opt.part_bytes += MiB;
        EXPECT(invoke(), action == "verify-plan" ? FT_CONFLICT : FT_CHANGED);
        CHECK(!calls.heads && calls.read.empty());
        checkState(opt, FT_FINALIZING, total, FT_RUN);
    } else if (action == "verify-size" || action == "verify-missing") {
        EXPECT(invoke(), action == "verify-missing" ? FT_NOT_FOUND : FT_CHANGED);
        CHECK(calls.heads == 1 && calls.read.empty());
        checkState(opt, FT_FINALIZING, total, FT_RUN);
    } else if (action == "verify-content" || action == "verify-range-version") {
        calls.changeDuringRead = action == "verify-range-version";
        EXPECT(invoke(), FT_CHANGED);
        CHECK(calls.heads == 1 && calls.read == (calls.changeDuringRead ? firstTwo : all));
        checkState(opt, FT_FINALIZING, total, FT_RUN);
    } else {
        calls.changeLastHead = action == "verify-last-version";
        calls.changeLastSize = action == "verify-last-size";
        calls.changeSourceAtLastHead = action == "verify-last-source";
        if (action == "verify-success") {
            EXPECT(invoke(), FT_OK);
            progress(out, 0, 3, total);
            checkState(opt, FT_SUCCEEDED, total, FT_RUN);
        } else {
            CHECK(calls.changeLastHead || calls.changeLastSize || calls.changeSourceAtLastHead);
            EXPECT(invoke(), FT_CHANGED);
            checkState(opt, FT_FINALIZING, total, FT_RUN);
        }
        CHECK(calls.heads == 2 && calls.read == all);
    }
    CHECK(!calls.creates && !calls.lists && !calls.completes && !calls.aborts && calls.sent.empty());
}

// 用真实任务库提交中间状态，然后退出。下一进程只能依据磁盘记录恢复。
void prepareInterrupted(const ft_transfer_options& opt, const string& action) {
    ft_store* db = nullptr;
    EXPECT(ft_store_open(opt.directory, opt.scope, &db), FT_OK);
    ft_task_view view{};
    view.struct_size = sizeof(view);
    view.abi_version = FT_ABI_VERSION;
    EXPECT(ft_store_get(db, opt.task_id, &view), FT_OK);
    CHECK(view.direction == (action == "upload-cancel" ? FT_UPLOAD : FT_DOWNLOAD));
    CHECK(view.phase == FT_ACTIVE && view.confirmed_bytes == unit);
    if (action == "download-publishing") {
        // Python 已经补齐并同步临时文件的后两段，先复制借用的版本及文件标识。
        const string version = view.object_version, temporary = view.temporary_id;
        for (uint32_t n : {2u, 3u}) {
            EXPECT(ft_store_commit_range(db, opt.task_id, view.epoch, version.c_str(), temporary.c_str(),
                                         n, n == 2 ? unit : total - 2 * unit), FT_OK);
        }
        EXPECT(ft_store_publishing(db, opt.task_id, view.epoch, version.c_str(), temporary.c_str()), FT_OK);
    } else {
        EXPECT(ft_store_change(db, opt.task_id, view.epoch,
                               action == "download-pause" ? FT_PAUSE : FT_CANCEL), FT_OK);
    }
    ft_store_close(db);
    if (action == "download-publishing") checkState(opt, FT_FINALIZING, total);
    else checkState(opt, FT_ACTIVE, unit, action == "download-pause" ? FT_PAUSE : FT_CANCEL);
    CHECK(!calls.connections);
}

// 清理无需源文件描述符，且只有已取消的上传允许访问远端。
void cleanup(const string& action, ft_s3_target target, ft_transfer_options opt) {
    auto invoke = [&] { return ft_s3_cleanup_cancelled(&target, &opt); };
    if (action == "cleanup-wrong-target") {
        target.endpoint = "https://other.example.test";
        EXPECT(invoke(), FT_CHANGED);
    } else if (action == "cleanup-wrong-plan") {
        opt.part_bytes += MiB;
        EXPECT(invoke(), FT_CONFLICT);
    } else if (action == "cleanup-replaced") {
        EXPECT(invoke(), FT_CHANGED);
        checkState(opt, FT_ACTIVE, unit, FT_CANCEL);
    } else if (action == "cleanup-refused") {
        EXPECT(invoke(), FT_CONFLICT);
    } else if (action == "cleanup-missing") {
        EXPECT(invoke(), FT_NOT_FOUND);
    } else {
        calls.expectAbort = action == "cleanup-upload" || action == "cleanup-upload-gone";
        CHECK(calls.expectAbort || action == "cleanup-upload-again" || action == "cleanup-download");
        target.session_token = "renewed-token";
        EXPECT(invoke(), FT_OK);
        CHECK(calls.aborts == int(calls.expectAbort));
        CHECK(calls.alreadyGone == int(action == "cleanup-upload-gone"));
        checkState(opt, FT_ACTIVE, unit, FT_CANCEL, true);
    }
    CHECK(!calls.creates && !calls.lists && !calls.completes && !calls.heads);
    CHECK(calls.sent.empty() && calls.read.empty());
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 3);
    const string action = argv[1];
    ft_s3_target target{sizeof(target), FT_ABI_VERSION, "https://objects.example.test", "us-east-1",
                        "fixture-bucket", "docs/data +%", "test-id", "test-secret", "test-token",
                        std::time(nullptr) + 3600, "/system/etc/security/certificates"};
    ft_transfer_options opt{sizeof(opt), FT_ABI_VERSION, argv[2], "account", "task-A", unit, 1, 0, 0};
    if (action.rfind("cleanup-", 0) == 0) {
        cleanup(action, target, opt);
        return 0;
    }
    ft_transfer_progress out{};
    out.struct_size = sizeof(out);
    out.abi_version = FT_ABI_VERSION;
    const int fd = open("source", O_RDONLY);
    CHECK(fd >= 0 && lseek(fd, 123, SEEK_SET) == 123);
    auto upload = [&] { return ft_s3_upload_fd(&target, fd, &opt, &out); };
    auto download = [&] { return ft_s3_download_file(&target, destination, &opt, &out); };
    const std::vector<uint32_t> first{1}, firstTwo{1, 2}, lastTwo{2, 3}, outer{1, 3};
    if (action == "direction-limits") {
        // 上传占满后允许下载先走。两个方向都有可用名额时，恢复全局先来先服务。
        EXPECT(ft_scheduler_configure_ex(8, 4, 32, 2, 8), FT_OK);
        EXPECT(ft_scheduler_configure_ex(9, 4, 32, 1, 1), FT_INVALID);
        EXPECT(ft_scheduler_configure_ex(8, 4, 32, 0, 1), FT_INVALID);
        EXPECT(ft_scheduler_configure_ex(8, 4, 32, 1, 9), FT_INVALID);
        EXPECT(ft_scheduler_configure(8, 5, 32), FT_INVALID);
        EXPECT(ft_scheduler_configure(8, 4, 33), FT_INVALID);
        uint64_t ids[10]{};
        int ready[10]{};
        opt.concurrency = 4;
        for (unsigned i = 0; i < 10; ++i) {
            auto name = std::to_string(i);
            opt.task_id = name.c_str();
            EXPECT(ft_scheduler_claim(&opt, i < 3 ? FT_UPLOAD : FT_DOWNLOAD, target.endpoint, target.bucket,
                                      name.c_str(), name.c_str(), &ids[i]), FT_OK);
            // 第三个上传受方向上限约束，后续下载可直接运行，第十个任务受总上限约束。
            uint32_t waiting = 99;
            EXPECT(ft_scheduler_enqueue_ex(ids[i], nullptr), FT_INVALID);
            EXPECT(ft_scheduler_enqueue_ex(ids[i], &waiting), FT_OK);
            CHECK(waiting == (i == 2 || i == 9 ? 1u : 0u));
            EXPECT(ft_scheduler_enqueue_ex(ids[i], &waiting), FT_BUSY);
            CHECK(waiting == 0);
            EXPECT(ft_scheduler_on_ready(ids[i], [](ft_status rc, void* data) {
                CHECK(rc == FT_OK);
                ++*static_cast<int*>(data);
            }, &ready[i]), FT_OK);
        }
        uint32_t active, queued, used;
        ft_scheduler_stats(&active, &queued, &used);
        CHECK(active == 8 && queued == 2 && used == 32);
        CHECK(ready[0] && ready[1] && !ready[2] && ready[8] && !ready[9]);
        EXPECT(ft_scheduler_configure_ex(1, 1, 1, 1, 1), FT_BUSY);
        EXPECT(ft_scheduler_release(ids[0]), FT_OK);
        CHECK(ready[2] == 1 && !ready[9]);
        EXPECT(ft_scheduler_release(ids[3]), FT_OK);
        CHECK(ready[9] == 1);
        for (unsigned i = 0; i < 10; ++i) {
            CHECK(ready[i] == 1);
            if (i != 0 && i != 3) EXPECT(ft_scheduler_release(ids[i]), FT_OK);
        }
        ft_scheduler_stats(&active, &queued, &used);
        CHECK(!active && !queued && !used);
        EXPECT(ft_scheduler_configure(2, 2, 2), FT_OK);
    } else if (action == "four-ranges") {
        EXPECT(ft_scheduler_configure(8, 4, 32), FT_OK);
        opt.part_bytes = 256 * 1024;
        opt.concurrency = 4;
        EXPECT(download(), FT_OK);
        progress(out, 52, 0, total);
        std::sort(calls.read.begin(), calls.read.end());
        CHECK(calls.read.size() == 52);
        for (unsigned i = 0; i < 52; ++i) CHECK(calls.read[i] == i + 1);
    } else if (action == "scheduler-stress") {
        // 12 个生产者轮流争用 3 份名额。通知可能从另一个线程到达，撤回和就绪只能成功其一。
        EXPECT(ft_scheduler_configure(3, 2, 3), FT_OK);
        std::atomic<unsigned> slots{0}, peak{0}, completed{0}, canceled{0};
        std::vector<std::thread> producers;
        for (unsigned n = 0; n < 12; ++n) producers.emplace_back([&, n, config = opt]() mutable {
            auto task = "task-" + std::to_string(n);
            config.task_id = task.c_str();
            config.concurrency = 1 + n % 2;
            for (unsigned round = 0; round < 200; ++round) {
                uint64_t ticket = 0;
                EXPECT(ft_scheduler_claim(&config, FT_DOWNLOAD, nullptr, nullptr, nullptr, task.c_str(), &ticket), FT_OK);
                EXPECT(ft_scheduler_enqueue(ticket), FT_OK);
                std::promise<ft_status> notice;
                auto result = notice.get_future();
                EXPECT(ft_scheduler_on_ready(ticket, [](ft_status status, void* data) {
                    static_cast<std::promise<ft_status>*>(data)->set_value(status);
                }, &notice), FT_OK);
                bool withdrawn = round % 4 == 0 && ft_scheduler_withdraw(ticket) == FT_OK;
                CHECK(result.get() == (withdrawn ? FT_CONFLICT : FT_OK));
                if (withdrawn) ++canceled;
                else {
                    unsigned current = slots.fetch_add(config.concurrency) + config.concurrency;
                    CHECK(current <= 3);
                    auto old = peak.load();
                    while (current > old && !peak.compare_exchange_weak(old, current)) {}
                    std::this_thread::yield();
                    slots -= config.concurrency;
                    ++completed;
                }
                EXPECT(ft_scheduler_release(ticket), FT_OK);
            }
        });
        for (auto& producer : producers) producer.join();
        uint32_t r, w, used;
        ft_scheduler_stats(&r, &w, &used);
        CHECK(completed + canceled == 2400 && completed >= 1800 && slots == 0 && !r && !w && !used);
        std::printf("native scheduler: completed=%u withdrawn=%u peak=%u remaining=%u\n",
                    completed.load(), canceled.load(), peak.load(), used);
    } else if (action == "scheduler") {
        uint64_t a, b, c, extra;
        EXPECT(ft_scheduler_configure(0, 2, 2), FT_INVALID);
        EXPECT(ft_scheduler_configure(3, 2, 2), FT_OK);
        auto claim = [&](uint64_t& id, const char* endpoint) {
            return ft_scheduler_claim(&opt, FT_UPLOAD, endpoint, target.bucket, target.object_key, nullptr, &id);
        };
        // 同一 HTTP 主机省略端口和显式 80 共享写锁。HTTPS、非默认端口仍是不同端点。
        EXPECT(claim(a, "http://objects.example.test"), FT_OK);
        opt.task_id = "other-http";
        EXPECT(claim(extra, "http://OBJECTS.EXAMPLE.test:00080"), FT_CONFLICT);
        EXPECT(claim(extra, "http://objects.example.test:443"), FT_OK);
        EXPECT(ft_scheduler_release(extra), FT_OK);
        EXPECT(claim(extra, target.endpoint), FT_OK);
        EXPECT(ft_scheduler_release(extra), FT_OK);
        EXPECT(ft_scheduler_release(a), FT_OK);
        opt.task_id = "task-A";
        EXPECT(claim(a, target.endpoint), FT_OK);
        EXPECT(claim(extra, target.endpoint), FT_BUSY);
        EXPECT(ft_scheduler_configure(1, 1, 1), FT_BUSY);
        opt.scope = "other";
        opt.task_id = "B";
        EXPECT(claim(extra, "https://OBJECTS.EXAMPLE.test:0443"), FT_CONFLICT);
        EXPECT(upload(), FT_CONFLICT); // 普通同步 API 也受实例占用约束。
        opt.concurrency = 2;
        EXPECT(ft_scheduler_claim(&opt, FT_DOWNLOAD, nullptr, nullptr, nullptr, "out", &b), FT_OK);
        opt.scope = "account";
        opt.task_id = "C";
        opt.concurrency = 1;
        EXPECT(ft_scheduler_claim(&opt, FT_DOWNLOAD, nullptr, nullptr, nullptr, "out", &extra), FT_CONFLICT);
        EXPECT(ft_scheduler_claim(&opt, FT_DOWNLOAD, nullptr, nullptr, nullptr, "out-2", &c), FT_OK);
        auto stats = [](unsigned r, unsigned w, unsigned n) {
            uint32_t active, waiters, slots;
            ft_scheduler_stats(&active, &waiters, &slots);
            CHECK(active == r && waiters == w && slots == n);
        };
        EXPECT(ft_scheduler_enqueue(a), FT_OK);
        EXPECT(ft_scheduler_enqueue(b), FT_OK);
        EXPECT(ft_scheduler_enqueue(c), FT_OK);
        stats(1, 2, 1);
        auto observe = [](ft_status status, void* p) {
            ft_scheduler_stats(nullptr, nullptr, nullptr); // 验证通知已退出临界区。
            CHECK(*static_cast<int*>(p) == -1);
            *static_cast<int*>(p) = status;
        };
        int first = -1, second = -1, third = -1;
        EXPECT(ft_scheduler_on_ready(a, observe, &first), FT_OK);
        EXPECT(ft_scheduler_on_ready(a, observe, &first), FT_BUSY);
        EXPECT(ft_scheduler_on_ready(b, observe, &second), FT_OK);
        EXPECT(ft_scheduler_on_ready(c, observe, &third), FT_OK);
        CHECK(first == FT_OK && second == -1 && third == -1);
        EXPECT(ft_scheduler_withdraw(a), FT_CONFLICT);
        EXPECT(ft_scheduler_withdraw(b), FT_OK);
        CHECK(second == FT_CONFLICT && third == FT_OK);
        stats(2, 0, 2);
        uint32_t again = 0;
        EXPECT(ft_scheduler_enqueue_ex(b, &again), FT_OK);
        CHECK(again == 1);
        EXPECT(ft_scheduler_release(c), FT_OK);
        stats(1, 1, 1);
        opt.scheduler_ticket = a;
        EXPECT(upload(), FT_CONFLICT); // 错误任务不能借他人名额。
        opt.task_id = "task-A";
        opt.concurrency = 2;
        auto checkBusy = [](const ft_transfer_progress*, void* data) {
            EXPECT(ft_scheduler_release(*static_cast<uint64_t*>(data)), FT_BUSY);
        };
        EXPECT(ft_s3_upload_fd_observed(&target, fd, &opt, checkBusy, &a, &out), FT_OK);
        CHECK(out.completed && out.peak_in_flight <= 1);
        EXPECT(ft_scheduler_finish(a), FT_OK);
        stats(1, 0, 2);
        EXPECT(upload(), FT_CONFLICT);
        EXPECT(ft_scheduler_release(a), FT_OK);
        EXPECT(ft_scheduler_release(b), FT_OK);
        EXPECT(ft_scheduler_enqueue(a), FT_NOT_FOUND);
        EXPECT(ft_scheduler_enqueue_ex(a, &again), FT_NOT_FOUND);
        CHECK(again == 0);
        stats(0, 0, 0);
    } else if (action == "legacy-options") {
        opt.struct_size = offsetof(ft_transfer_options, scheduler_ticket);
        opt.scheduler_ticket = UINT64_MAX;
        EXPECT(upload(), FT_OK);
        CHECK(out.completed);
    } else if (action == "invalid") {
        invalid(target, fd, opt, out);
    } else if (action == "short-range" || action == "short-resume") {
        opt.part_bytes = 256 * 1024;
        if (action == "short-range") {
            opt.max_parts = 1;
            EXPECT(download(), FT_OK);
            progress(out, 1, 0, opt.part_bytes);
            checkState(opt, FT_ACTIVE, opt.part_bytes);
        } else {
            opt.concurrency = 2;
            EXPECT(download(), FT_OK);
            progress(out, 51, 1, total);
            std::sort(calls.read.begin(), calls.read.end());
            CHECK(calls.read.size() == 51 && calls.read.front() == 2 && calls.read.back() == 52);
            checkState(opt, FT_SUCCEEDED, total);
        }
    } else if (action.rfind("observe-", 0) == 0) {
        observedTransfer(action, target, fd, opt, out);
    } else if (action.rfind("verify-", 0) == 0) {
        verifyUpload(action, target, fd, opt, out);
    } else if (action.rfind("pair-", 0) == 0) {
        CHECK(action == "pair-a" || action == "pair-b" || action == "pair-fail" || action == "pair-retry");
        if (action != "pair-a") {
            opt.task_id = "task-B";
            target.object_key = "docs/other";
            session = "upload-B";
        }
        const bool retry = action == "pair-retry";
        if (!retry) {
            // 同步起跑，两个进程均进入首片发送后才放行，不能用先后完成冒充并发。
            CHECK(std::puts("ready") >= 0 && std::fflush(stdout) == 0);
            CHECK(std::getchar() == 'x');
            calls.holdUpload = true;
        }
        calls.failSecondPart = action == "pair-fail";
        std::vector<ft_transfer_progress> events;
        auto record = [](const ft_transfer_progress* p, void* data) {
            static_cast<std::vector<ft_transfer_progress>*>(data)->push_back(*p);
        };
        EXPECT(ft_s3_upload_fd_observed(&target, fd, &opt, record, &events, &out),
               calls.failSecondPart ? FT_S3_FAILED : FT_OK);
        CHECK(calls.creates == (retry ? 0 : 1));
        CHECK(!events.empty() && events.front().confirmed_bytes == (retry ? unit : 0));
        CHECK(events.back().confirmed_bytes == (calls.failSecondPart ? unit : total));
        CHECK(events.back().completed == !calls.failSecondPart);
        if (calls.failSecondPart) {
            CHECK(calls.sent == first && !calls.completes && !exists(object));
        } else {
            const std::vector<uint32_t> all{1, 2, 3};
            CHECK(calls.sent == (retry ? lastTwo : all) && calls.completes == 1);
            progress(out, retry ? 2 : 3, retry ? 1 : 0, total);
        }
    } else if (action == "upload-busy") {
        EXPECT(upload(), FT_BUSY);
        EXPECT(ft_s3_verify_upload_fd(&target, fd, &opt, &out), FT_BUSY);
        EXPECT(ft_s3_cleanup_cancelled(&target, &opt), FT_BUSY);
        CHECK(!calls.creates && !calls.lists && !calls.completes && calls.sent.empty());
    } else if (action == "upload-stopped") {
        EXPECT(upload(), FT_CONFLICT);
        CHECK(!calls.creates && !calls.lists && !calls.completes && calls.sent.empty());
        checkState(opt, FT_ACTIVE, unit, FT_CANCEL, true);
    } else if (action == "upload-first" || action == "upload-two" || action == "upload-hold") {
        calls.holdUpload = action == "upload-hold";
        opt.max_parts = action == "upload-two" ? 2 : 1;
        EXPECT(upload(), FT_OK);
        progress(out, opt.max_parts, 0, opt.max_parts * unit);
        CHECK(calls.creates == 1 && calls.sent == (opt.max_parts == 1 ? first : firstTwo));
        CHECK(!calls.completes);
        checkState(opt, FT_ACTIVE, opt.max_parts * unit);
    } else if (action == "upload-resume" || action == "upload-missing" || action == "upload-altered") {
        target.access_key_id = "renewed-id";
        target.secret_access_key = "renewed-secret";
        target.session_token = "renewed-token";
        opt.concurrency = 2;
        EXPECT(upload(), FT_OK);
        progress(out, 2, 1, total);
        std::sort(calls.sent.begin(), calls.sent.end());
        CHECK(calls.sent == (action == "upload-missing" ? outer : lastTwo));
        CHECK(!calls.creates && calls.lists && calls.completes == 1);
        checkState(opt, FT_SUCCEEDED, total);
    } else if (action == "source-changed" || action == "target-changed" || action == "plan-changed") {
        if (action == "target-changed") target.region = "us-west-2";
        if (action == "plan-changed") opt.part_bytes = 6 * MiB;
        EXPECT(upload(), action == "plan-changed" ? FT_CONFLICT : FT_CHANGED);
        CHECK(!calls.creates && !calls.completes && calls.sent.empty());
        checkState(opt, FT_ACTIVE, unit);
    } else if (action == "lose-complete" || action == "uncertain") {
        calls.loseReply = action == "lose-complete";
        EXPECT(upload(), FT_UNCERTAIN);
        CHECK(calls.completes == (calls.loseReply ? 1 : 0));
        if (!calls.loseReply)
            CHECK(!calls.creates && !calls.lists && !calls.heads && calls.sent.empty() && calls.read.empty());
        checkState(opt, FT_FINALIZING, total);
    } else if (action == "expire-before-complete") {
        calls.expireBeforeComplete = true;
        EXPECT(upload(), FT_EXPIRED);
        const std::vector<uint32_t> all{1, 2, 3};
        CHECK(calls.sent == all && calls.creates == 1 && calls.expirations == 1 && !calls.completes);
        checkSession(session);
        checkState(opt, FT_ACTIVE, total);
    } else if (action == "renew-complete") {
        target.access_key_id = "renewed-id";
        target.secret_access_key = "renewed-secret";
        target.session_token = "renewed-token";
        EXPECT(upload(), FT_OK);
        progress(out, 0, 3, total);
        CHECK(!calls.creates && calls.sent.empty() && calls.lists && calls.completes == 1);
        checkState(opt, FT_SUCCEEDED, total);
    } else if (action == "download-publishing" || action == "download-pause" ||
               action == "download-cancel" || action == "upload-cancel") {
        prepareInterrupted(opt, action);
    } else if (action == "download-stopped" || action == "download-cleaned") {
        EXPECT(download(), FT_CONFLICT);
        CHECK(!calls.heads && calls.read.empty());
        if (action == "download-cleaned") checkState(opt, FT_ACTIVE, unit, FT_CANCEL, true);
        else checkState(opt, FT_ACTIVE, unit);
    } else if (action == "download-publish-local") {
        EXPECT(download(), FT_OK);
        CHECK(!calls.heads && calls.read.empty());
        progress(out, 0, 3, total, "source");
        checkState(opt, FT_SUCCEEDED, total);
    } else if (action == "download-different-name") {
        EXPECT(ft_s3_download_file(&target, "other.bin", &opt, &out), FT_CHANGED);
        CHECK(!calls.heads && calls.read.empty());
        checkState(opt, FT_FINALIZING, total);
    } else if (action == "download-replaced") {
        EXPECT(download(), FT_CHANGED);
        CHECK(!calls.heads && calls.read.empty());
        checkState(opt, FT_FINALIZING, total);
    } else if (action == "download-first") {
        opt.max_parts = 1;
        EXPECT(download(), FT_OK);
        progress(out, 1, 0, unit);
        CHECK(calls.heads && calls.read == first);
        checkState(opt, FT_ACTIVE, unit);
    } else if (action == "download-resume") {
        opt.concurrency = 2;
        EXPECT(download(), FT_OK);
        progress(out, 2, 1, total);
        std::sort(calls.read.begin(), calls.read.end());
        CHECK(calls.heads && calls.read == lastTwo);
        checkState(opt, FT_SUCCEEDED, total);
    } else if (action == "download-occupied") {
        EXPECT(download(), FT_CONFLICT);
    } else if (action == "download-lost") {
        EXPECT(download(), FT_OK);
        progress(out, 3, 0, total);
        const std::vector<uint32_t> all{1, 2, 3};
        CHECK(calls.read == all);
        checkState(opt, FT_SUCCEEDED, total);
    } else if (action == "download-race") {
        calls.competingFile = string(opt.directory) + "/" + destination;
        EXPECT(download(), FT_CONFLICT);
        CHECK(calls.read == lastTwo);
    } else if (action == "download-changed") {
        EXPECT(download(), FT_CHANGED);
        CHECK(calls.read.empty());
        checkState(opt, FT_ACTIVE, unit);
    } else CHECK(false);
    CHECK(lseek(fd, 0, SEEK_CUR) == 123 && close(fd) == 0);
    return 0;
}
