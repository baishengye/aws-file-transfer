// 通过 USB 访问临时 RustFS 测试桶。此处的定长缓冲区和简化 XML 解析仅适用于诊断数据。
#include "verify.h"
#include "store_test.h"
#include "adapters/aws_crt/file_identity.h"
#include "credential_test.h"
#include "runtime/credential_refresh.h"
#include <atomic>
#include "domain/recovery.h"
#include "domain/task_control.h"
#include <hilog/log.h>
#include <sys/resource.h>
#include <cctype>
#include <cerrno>
#include "crt/transport.h"
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <dlfcn.h>
#include <dirent.h>
#include <future>
#include <memory>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace std;
using probe::Response;
using probe::Transport;
using ft::Intent;
using ft::TaskControl;
constexpr size_t MiB = 1 << 20;
constexpr size_t total = 13 * MiB;
constexpr size_t unit = 5 * MiB;
constexpr size_t block = 64 * 1024;
const ft::PartPlan plan(total, unit);
size_t partSize(int n) { return plan.at(n).length; }
off_t offset(int n) { return plan.at(n).offset; }
static_assert(sizeof(off_t) >= 8);

void check(bool ok, const string& step) {
    if (!ok) throw runtime_error("step=" + step);
}

Response expect(Response response, int status, const string& step) {
    if (response.status != status || (status < 400 && response.error)) {
        throw runtime_error("step=" + step + " http=" + to_string(response.status) +
                            " error=" + to_string(response.error));
    }
    return response;
}

struct File {
    int fd;
    File(const string& path, int flags) : fd(open(path.c_str(), flags | O_NOFOLLOW | O_CLOEXEC, 0600)) {
        check(fd >= 0, "open_file");
    }
    ~File() { close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

// 每轮测试使用独立的诊断库，跨进程保存上传会话和分片回执。
// 该库用于构造故障和核对远端状态，SDK 的持久化任务另存于任务库。
class Ledger {
    sqlite3* db = nullptr;
    using Stmt = unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
    Stmt prepare(const char* sql, const string& key) {
        sqlite3_stmt* ptr = nullptr;
        check(sqlite3_prepare_v2(db, sql, -1, &ptr, nullptr) == SQLITE_OK, "prepare");
        Stmt stmt(ptr, sqlite3_finalize);
        check(sqlite3_bind_text(ptr, 1, key.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK, "bind");
        return stmt;
    }
public:
    explicit Ledger(const string& path) {
        int rc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        if (rc != SQLITE_OK || sqlite3_exec(db,
                "PRAGMA synchronous=FULL; CREATE TABLE IF NOT EXISTS state(k TEXT PRIMARY KEY,v TEXT NOT NULL)",
                nullptr, nullptr, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            throw runtime_error("step=open_ledger");
        }
    }
    ~Ledger() { sqlite3_close(db); }
    Ledger(const Ledger&) = delete;
    Ledger& operator=(const Ledger&) = delete;

    void save(const string& key, const string& value) {
        auto stmt = prepare("INSERT OR REPLACE INTO state VALUES(?,?)", key);
        check(sqlite3_bind_text(stmt.get(), 2, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
              sqlite3_step(stmt.get()) == SQLITE_DONE, "commit");
    }
    void beginUpload(const string& id) {
        // 会话变更时旧的 pN 分片记录全部失效，清除记录与保存新会话在同一事务内完成。
        check(sqlite3_exec(db, "BEGIN; DELETE FROM state WHERE k GLOB 'p[0-9]*'",
                           nullptr, nullptr, nullptr) == SQLITE_OK, "clear_parts");
        save("upload", id);
        check(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK, "save_upload");
    }

    void finishUpload(const string& etag) {
        check(sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK, "begin_finish");
        save("object", etag);
        save("upload", "");
        save("completing", "");
        check(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK, "finish_upload");
    }

    string read(const string& key) {
        auto stmt = prepare("SELECT v FROM state WHERE k=?", key);
        int rc = sqlite3_step(stmt.get());
        if (rc == SQLITE_DONE) return {};
        check(rc == SQLITE_ROW, "read_ledger");
        return reinterpret_cast<const char*>(sqlite3_column_text(stmt.get(), 0));
    }

    void control(const TaskControl& state) {
        auto flag = state.intent() == Intent::Run ? "R" : state.intent() == Intent::Pause ? "P" : "C";
        save("control", flag + to_string(state.epoch()));
    }

    TaskControl control() {
        auto value = read("control");
        check(value.size() >= 2 && value.find_first_not_of("0123456789", 1) == string::npos &&
              value.find_first_of("RPC") == 0, "control_state");
        auto intent = value[0] == 'R' ? Intent::Run : value[0] == 'P' ? Intent::Pause : Intent::Cancel;
        return TaskControl(intent, stoull(value.substr(1)));
    }

    // 分片回执和控制命令由同一线程串行处理，过期代次的回执不能推进进度。
    bool acknowledge(uint64_t epoch, unsigned n, const string& etag) {
        if (!control().accepts(epoch)) return false;
        save("p" + to_string(n), etag);
        return true;
    }
};

string sample(const string& run, size_t start, size_t length) {
    string bytes(length, '\0');
    // 按轮次和偏移生成可重现的合成数据，便于重启后逐字节检查错位。
    for (size_t i = 0; i < length; ++i) {
        size_t at = start + i;
        bytes[i] = static_cast<char>(run[at % run.size()] ^ (at % 251) ^ (at >> 16));
    }
    return bytes;
}

void sparseCheck(const string& path) {
    File file(path, O_RDWR | O_CREAT | O_TRUNC);
    check(unlink(path.c_str()) == 0, "unlink_sparse");
    constexpr off_t high = (1LL << 31) + 97;
    char marker = 0;
    check(pwrite(file.fd, "x", 1, high) == 1 && pread(file.fd, &marker, 1, high) == 1 &&
          marker == 'x' && pread(file.fd, &marker, 1, 97) == 1 && marker == 0, "offset64");
}

string identityTest(const string& path, const string& run) {
    ft::FileIdentity original, reopened, changed;
    {
        File source(path, O_RDWR | O_CREAT | O_EXCL);
        check(write(source.fd, "abc", 3) == 3 && ft::identifyFile(source.fd, original) == ft::FileStatus::Ok &&
              string_view(original.sha256) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "known_digest");
        auto data = sample(run, 0, 3 * block + 13);
        check(pwrite(source.fd, data.data(), data.size(), 0) == static_cast<ssize_t>(data.size()) &&
              fsync(source.fd) == 0 && ft::identifyFile(source.fd, original) == ft::FileStatus::Ok &&
              original.length == data.size() && lseek(source.fd, 0, SEEK_CUR) == 3, "digest");
    }
    File again(path, O_RDWR);
    check(unlink(path.c_str()) == 0, "identity_cleanup");
    check(ft::identifyFile(again.fd, reopened) == ft::FileStatus::Ok &&
          original.length == reopened.length && !strcmp(original.sha256, reopened.sha256), "identity_reopen");
    // 修改头部、中部和尾部采样之外的字节，验证同长度替换也能由全文摘要识别。
    char byte = 0;
    check(pread(again.fd, &byte, 1, block + 9) == 1, "identity_read");
    byte ^= 1;
    check(pwrite(again.fd, &byte, 1, block + 9) == 1 && fsync(again.fd) == 0 &&
          ft::identifyFile(again.fd, changed) == ft::FileStatus::Ok &&
          original.length == changed.length && strcmp(original.sha256, changed.sha256), "same_size");
    int ends[2];
    check(pipe(ends) == 0, "pipe");
    const auto result = ft::identifyFile(ends[0], changed);
    close(ends[0]);
    close(ends[1]);
    check(result == ft::FileStatus::RandomAccessRequired, "nonseekable");
    return "PASS known_digest=1 reopened=1 changed_same_size=1 nonseekable=1";
}

string xml(const string& body, const string& name) {
    const string tag = "<" + name + ">";
    size_t start = body.find(tag);
    check(start != string::npos, "xml_" + name);
    start += tag.size();
    size_t end = body.find("</" + name + ">", start);
    check(end != string::npos && end > start, "xml_" + name);
    return body.substr(start, end - start);
}

string normalizeTag(string value) {
    for (const char* quote : {"&quot;", "&#34;", "&#x22;"}) {
        size_t at;
        while ((at = value.find(quote)) != string::npos) value.replace(at, strlen(quote), "\"");
    }
    if (value.size() > 1 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    check(!value.empty() && value.size() < 128 &&
          value.find_first_not_of("0123456789abcdefABCDEF-") == string::npos, "etag");
    return value;
}

string encode(const string& text) {
    constexpr char hex[] = "0123456789ABCDEF";
    string out;
    for (unsigned char c : text) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

// 各传输阶段在新进程中向本地服务申请短期会话。只将返回的临时凭证传给传输客户端。
string issue(Transport& issuer) {
    auto result = expect(issuer.request("AssumeRole", "POST", "/",
        "Action=AssumeRole&Version=2011-06-15&DurationSeconds=900"), 200, "assume");
    auto credentials = xml(result.body, "Credentials");
    check(!xml(credentials, "Expiration").empty(), "expiration");
    return credentials;
}

unique_ptr<Transport> temporary(Transport& issuer) {
    const auto credentials = issue(issuer);
    return make_unique<Transport>(xml(credentials, "AccessKeyId"), xml(credentials, "SecretAccessKey"),
                                  xml(credentials, "SessionToken"));
}

struct Verification {
    string run, base, file;
    Ledger& ledger;
    Transport& client;

    string roundtrip() {
        sparseCheck(file + ".sparse");
        const auto payload = sample(run, 0, block);
        auto put = expect(client.request("PutObject", "PUT", base, payload), 200, "put");
        auto head = expect(client.request("HeadObject", "HEAD", base), 200, "head");
        check(head.contentLength == to_string(block) && normalizeTag(put.etag) == normalizeTag(head.etag),
              "head_identity");
        expect(client.request("GetObject", "GET", base, {}, {}, {}, true), 403, "anonymous");
        auto result = expect(client.request("GetObject", "GET", base), 200, "get");
        check(result.body == payload, "compare");
        expect(client.request("DeleteObject", "DELETE", base), 204, "delete");
        expect(client.request("HeadObject", "HEAD", base), 404, "deleted");
        return "bytes=65536 anonymous=403 deleted=404 offset64=1";
    }

    string create() {
        check(ledger.read("upload").empty(), "existing_upload");
        auto result = expect(client.request("CreateMultipartUpload", "POST", base + "?uploads"), 200, "create");
        auto id = xml(result.body, "UploadId");
        check(id.size() < 2048, "upload_id");
        ledger.beginUpload(id);
        return encode(id);
    }

    struct Part {
        string etag;
        chrono::steady_clock::time_point begin, end;
    };

    Part send(const string& id, int n) {
        auto payload = sample(run, offset(n), partSize(n));
        auto path = base + "?partNumber=" + to_string(n) + "&uploadId=" + id;
        auto start = chrono::steady_clock::now();
        auto response = expect(client.request("UploadPart", "PUT", path, payload), 200, "part" + to_string(n));
        return {normalizeTag(response.etag), start, chrono::steady_clock::now()};
    }

    ft::Receipts saved(const string& prefix) {
        ft::Receipts result;
        for (unsigned n = 1; n <= plan.count(); ++n) {
            auto value = ledger.read(prefix + to_string(n));
            if (!value.empty()) result.emplace(n, ft::Receipt{partSize(n), value});
        }
        return result;
    }

    ft::Recovery reconcile(const string& id) {
        ft::Receipts remote;
        unsigned marker = 0;
        for (;;) {
            auto query = "?max-parts=1&part-number-marker=" + to_string(marker) + "&uploadId=" + id;
            auto page = expect(client.request("ListParts", "GET", base + query), 200, "list");
            auto more = xml(page.body, "IsTruncated");
            check(more == "true" || more == "false", "truncated");
            if (page.body.find("<Part>") == string::npos) {
                check(more == "false", "empty_page");
                break;
            }
            auto part = xml(page.body, "Part");
            const auto number = stoull(xml(part, "PartNumber"));
            check(number > marker && number <= plan.count(), "part_number");
            marker = static_cast<unsigned>(number);
            remote.emplace(marker, ft::Receipt{stoull(xml(part, "Size")), normalizeTag(xml(part, "ETag"))});
            if (more == "false") break;
            check(xml(page.body, "NextPartNumberMarker") == to_string(marker), "marker");
        }
        return ft::reconcileUpload(plan, saved("p"), remote);
    }

    string upload1() {
        auto db = probe::openStore(file + ".tasks", "a");
        check(ft_store_create_upload(db.get(), run.c_str(), "synthetic", total, unit) == FT_OK, "task_create");
        auto id = create();
        const auto upload = ledger.read("upload");
        check(ft_store_bind_upload(db.get(), run.c_str(), 1, upload.c_str()) == FT_OK, "task_session");
        auto part = send(id, 1);
        check(ft_store_commit_part(db.get(), run.c_str(), 1, upload.c_str(), 1, unit, part.etag.c_str())
              == FT_OK, "task_part1");
        // 首片回执已提交。保留数据库和客户端，等待运行器强制结束本进程。
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "S3Verify",
            "S3VERIFY %{public}s upload1 READY confirmed=1 bytes=5242880", run.c_str());
        sleep(45);
        throw runtime_error("step=stop_timeout");
    }

    string upload2() {
        auto db = probe::openStore(file + ".tasks", "a");
        auto task = probe::snapshot(db.get(), run.c_str());
        const string upload = task.upload_id;
        const auto id = encode(upload);
        check(!id.empty() && upload == ledger.read("upload") && task.confirmed_bytes == unit &&
              ft_store_reopen(db.get(), run.c_str(), task.epoch) == FT_OK, "lost_session");
        const auto epoch = probe::snapshot(db.get(), run.c_str()).epoch;
        uint64_t length = 0;
        const char* etag = nullptr;
        check(epoch == 2 && ft_store_get_part(db.get(), run.c_str(), 1, &length, &etag) == FT_OK &&
              length == unit && etag && *etag, "lost_receipt");
        // 将从 SDK 任务库恢复的首片回执复制到诊断库，用于核对远端分页列片结果。
        ledger.save("p1", etag);
        auto recovery = reconcile(id);
        check(recovery.confirmed == unit && recovery.pending == vector<uint32_t>{2, 3}, "restart_parts");
        auto other = async(launch::async, [&] { return send(id, recovery.pending[0]); });
        auto third = send(id, recovery.pending[1]);
        check(ft_store_commit_part(db.get(), run.c_str(), epoch, upload.c_str(), 3, partSize(3),
                                   third.etag.c_str()) == FT_OK, "task_part3");
        ledger.save("p" + to_string(recovery.pending[1]), third.etag);
        auto second = other.get();
        check(ft_store_commit_part(db.get(), run.c_str(), epoch, upload.c_str(), 2, partSize(2),
                                   second.etag.c_str()) == FT_OK, "task_part2");
        ledger.save("p" + to_string(recovery.pending[0]), second.etag);
        auto overlap = min(second.end, third.end) - max(second.begin, third.begin);
        check(overlap > chrono::steady_clock::duration::zero(), "no_overlap");
        check(reconcile(id).confirmed == total, "remote_parts");
        check(client.peakInFlight() == 2, "network_overlap");
        check(ft_store_finalizing(db.get(), run.c_str(), epoch, upload.c_str()) == FT_OK, "task_finalizing");
        complete(id, 3);
        check(ft_store_finish(db.get(), run.c_str(), epoch, upload.c_str(), ledger.read("object").c_str())
              == FT_OK, "task_finish");
        return "reused=1 sent=2,3 pages=3 peak=2 overlap_us=" +
               to_string(chrono::duration_cast<chrono::microseconds>(overlap).count());
    }

    void complete(const string& id, unsigned count, bool discardReply = false) {
        string body = "<CompleteMultipartUpload>";
        for (unsigned n = 1; n <= count; ++n) {
            body += "<Part><PartNumber>" + to_string(n) + "</PartNumber><ETag>\"" +
                    ledger.read("p" + to_string(n)) + "\"</ETag></Part>";
        }
        body += "</CompleteMultipartUpload>";
        ledger.save("completing", id);
        auto result = expect(client.request("CompleteMultipartUpload", "POST", base + "?uploadId=" + id,
                                            body), 200, "complete");
        if (discardReply) return;
        check(result.body.find("<CompleteMultipartUploadResult") != string::npos, "complete_result");
        ledger.finishUpload(normalizeTag(xml(result.body, "ETag")));
    }

    string identity(uint64_t length = total) {
        auto head = expect(client.request("HeadObject", "HEAD", base), 200, "head_mpu");
        check(head.contentLength == to_string(length) &&
              normalizeTag(head.etag) == ledger.read("object"), "changed");
        return head.etag;
    }

    // 未收到 HTTP 响应且连接关闭或被拒绝时，仅重试相同的 UploadPart 或条件 Range 请求。
    // 创建会话、合并等控制操作不得自动重放。
    template<class Request>
    Response transfer(Request request, unsigned* retries) {
        for (unsigned attempt = 0;; ++attempt) {
            auto reply = request();
            if (!retries || !(reply.socketClosed || reply.connectionRefused) || attempt == 2) return reply;
            ++*retries;
            sleep(5 * (attempt + 1));
        }
    }

    string range(unsigned n, const string& tag, const ft::PartPlan& layout = plan, unsigned* retries = nullptr) {
        auto reply = expect(transfer([&] {
            return client.request("GetObject", "GET", base, {}, "bytes=" + layout.at(n).bounds(), tag);
        }, retries), 206, "range");
        check(layout.accepts(n, reply.status, reply.contentRange, reply.body.size(), tag, reply.etag),
              "range_identity");
        return std::move(reply.body);
    }

    enum class DiskFault { None, Full, Sync };

    struct Download {
        probe::Store db;
        string id, version, temporary = "initial";
        uint64_t epoch = 1;

        Download(const string& path, const string& run, const string& tag, bool resume)
            : db(probe::openStore(path + ".tasks", "a")), id(run + "-download"), version(normalizeTag(tag)) {
            if (!resume) {
                check(ft_store_create_download(db.get(), id.c_str(), "synthetic", total, unit,
                                               version.c_str(), temporary.c_str()) == FT_OK, "download_create");
                return;
            }
            const auto row = probe::snapshot(db.get(), id.c_str());
            check(row.direction == FT_DOWNLOAD && row.phase == FT_ACTIVE && row.intent == FT_RUN &&
                  version == row.object_version && temporary == row.temporary_id &&
                  row.confirmed_bytes == 8 * MiB &&
                  ft_store_reopen(db.get(), id.c_str(), row.epoch) == FT_OK, "download_resume");
            epoch = probe::snapshot(db.get(), id.c_str()).epoch;
            check(epoch == 2, "download_epoch");
        }

        ft::Recovery recover(uint64_t length) const {
            ft::Receipts receipts;
            for (unsigned n = 1; n <= plan.count(); ++n) {
                uint64_t bytes = 0;
                const char* tag = nullptr;
                auto status = ft_store_get_part(db.get(), id.c_str(), n, &bytes, &tag);
                if (status == FT_NOT_FOUND) continue;
                check(status == FT_OK && tag, "download_part");
                receipts.emplace(n, ft::Receipt{bytes, tag});
            }
            return ft::reconcileDownload(plan, receipts, version, length);
        }

        void replace() {
            check(ft_store_reset_download(db.get(), id.c_str(), epoch, "replacement") == FT_OK, "reset_file");
            auto row = probe::snapshot(db.get(), id.c_str());
            check(row.epoch == epoch + 1 && row.confirmed_bytes == 0 && recover(total).confirmed == 0,
                  "reset_progress");
            check(ft_store_commit_range(db.get(), id.c_str(), epoch, version.c_str(), temporary.c_str(), 1, unit)
                  == FT_CONFLICT, "old_file_callback");
            temporary = "replacement";
            ++epoch;
        }
    };

    void commitRange(Download& task, int fd, int n, const string& data, DiskFault fault = DiskFault::None) {
        check(data.size() == partSize(n), "write_length");
        size_t pos = 0;
        while (pos < data.size()) {
            // 先实际写入一小段，再注入空间不足错误，避免占满设备存储。
            const bool full = fault == DiskFault::Full;
            auto bytes = full && pos > 0 ? (errno = ENOSPC, ssize_t{-1}) :
                pwrite(fd, data.data() + pos, full ? 1024 : data.size() - pos, offset(n) + pos);
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes < 0 && errno == ENOSPC) throw runtime_error("step=no_space");
            check(bytes > 0, "pwrite");
            pos += bytes;
        }
        // 同步失败时不得提交区间，即使文件长度已符合预期。
        check(fault != DiskFault::Sync && fsync(fd) == 0, "sync");
        check(ft_store_commit_range(task.db.get(), task.id.c_str(), task.epoch, task.version.c_str(),
                                    task.temporary.c_str(), n, data.size()) == FT_OK, "save_range");
    }

    void failedWrites(Download& task, int fd, const string& data) {
        for (auto failure : {DiskFault::Full, DiskFault::Sync}) {
            try {
                commitRange(task, fd, 2, data, failure);
                throw runtime_error("step=write_accepted");
            } catch (const runtime_error& error) {
                const auto expected = failure == DiskFault::Full ? "step=no_space" : "step=sync";
                if (string_view(error.what()) != expected) throw;
            }
            auto pending = task.recover(total);
            check(pending.pending == vector<uint32_t>{2} && pending.confirmed == 8 * MiB, "bad_receipt");
        }
    }

    string download1() {
        auto tag = identity();
        Download task(file, run, tag, false);
        File dst(file, O_RDWR | O_CREAT | O_EXCL);
        auto first = async(launch::async, [&] { return range(1, tag); });
        commitRange(task, dst.fd, 3, range(3, tag));
        commitRange(task, dst.fd, 1, first.get());
        check(client.peakInFlight() == 2, "download_peak");
        return "confirmed=1,3 missing=2 bytes=8388608 peak=2";
    }

    string download2() {
        auto tag = identity();
        Download task(file, run, tag, true);
        File dst(file, O_RDWR);
        struct stat st{};
        check(fstat(dst.fd, &st) == 0 && st.st_size == total, "temporary_size");
        auto recovery = task.recover(st.st_size);
        check(recovery.confirmed == 8 * MiB && recovery.pending == vector<uint32_t>{2}, "range_ledger");
        for (auto n : recovery.pending) {
            const auto data = range(n, tag);
            failedWrites(task, dst.fd, data);
            commitRange(task, dst.fd, n, data);
        }
        array<char, block> received{};
        for (size_t at = 0; at < total; at += block) {
            check(pread(dst.fd, received.data(), block, at) == static_cast<ssize_t>(block) &&
                memcmp(received.data(), sample(run, at, block).data(), block) == 0, "byte_compare");
        }
        check(task.recover(total).confirmed == total, "progress");
        // 删除已全部确认的临时文件，验证新文件不会继承旧回执和进度。
        check(unlink(file.c_str()) == 0, "discard_temp");
        const auto restart = task.recover(0);
        check(restart.confirmed == 0 && restart.pending.size() == 3, "missing_temp");
        task.replace();
        File replacement(file, O_RDWR | O_CREAT | O_EXCL);
        for (auto n : {3, 1, 2}) {
            auto data = range(n, tag);
            check(data == sample(run, offset(n), partSize(n)), "repeat_bytes");
            commitRange(task, replacement.fd, n, data);
            if (n == 3) {
                auto partial = task.recover(total);
                check(partial.pending == vector<uint32_t>{1, 2}, "stale_receipts");
            }
        }
        check(task.recover(total).confirmed == total &&
              rename(file.c_str(), (file + ".ready").c_str()) == 0, "publish");
        check(ft_store_finish_download(task.db.get(), task.id.c_str(), task.epoch, task.version.c_str(),
                                       task.temporary.c_str(), "published") == FT_OK, "download_success");
        expect(client.request("PutObject", "PUT", base, sample(run, 0, block)), 200, "replace");
        expect(client.request("GetObject", "GET", base, {}, "bytes=0-15", tag), 412, "version");
        // 用整文件 GET 的 200 响应和构造的错误区间，验证两类响应都会被区间校验拒绝。
        auto full = expect(client.request("GetObject", "GET", base), 200, "full_control");
        ft::PartPlan one(block, block);
        check(one.accepts(1, 206, "bytes 0-65535/65536", block, full.etag, full.etag) &&
              !one.accepts(1, 200, "bytes 0-65535/65536", block, full.etag, full.etag) &&
              !one.accepts(1, full.status, full.contentRange, full.body.size(), full.etag, full.etag) &&
              !one.accepts(1, 206, "bytes 1-65536/65536", block, full.etag, full.etag), "unsafe_range");
        return "repaired=2 verified=13631488 changed=412 rejected=200 missing_refetch=3 enospc=1 sync_error=1 "
               "durable=1 published=1 reset_epoch=3";

    }

    string faults() {
        auto id = create();
        // 第 1 片仅 RustFS 有记录，第 2 片仅 SQLite 有记录，第 3 片两端一致。
        send(id, 1);
        ledger.save("p2", "unconfirmed");
        ledger.save("p3", send(id, 3).etag);
        auto recovery = reconcile(id);
        check(recovery.pending == vector<uint32_t>{1, 2} && recovery.confirmed == 3 * MiB, "reconcile_gap");
        for (auto n : recovery.pending) ledger.save("p" + to_string(n), send(id, n).etag);
        check(reconcile(id).confirmed == total, "reconcile_failed");
        // 丢弃合并成功的响应。即使会话已关闭、对象大小相同，也要按版本分段核对内容。
        complete(id, plan.count(), true);
        const auto pending = ledger.read("completing");
        check(!pending.empty() && pending == encode(ledger.read("upload")), "pending_complete");
        expect(client.request("ListParts", "GET", base + "?uploadId=" + pending), 404, "closed");
        auto head = expect(client.request("HeadObject", "HEAD", base), 200, "verify_complete");
        check(head.contentLength == to_string(total), "complete_length");
        auto tag = head.etag;
        for (unsigned n = 1; n <= plan.count(); ++n) {
            check(range(n, tag) == sample(run, offset(n), partSize(n)), "reconcile_bytes");
        }
        ledger.finishUpload(normalizeTag(tag));
        check(ledger.read("completing").empty() && ledger.read("upload").empty() &&
              identity() == tag, "finish_recovery");
        return "reused=3 repaired=1,2 verified=13631488 recovered_complete=1";
    }

    string refresh(Transport& issuer, const shared_ptr<Transport>& initial) {
        verifyCredentialRefresh();
        using Broker = ft::CredentialRefresh<Transport>;
        Broker broker(base, initial);
        auto previous = broker.current();
        atomic_uint calls{0};
        auto provider = [&]() {
            ++calls;
            return Broker::Grant{base, shared_ptr<Transport>(temporary(issuer))};
        };
        // 向两个线程注入 ExpiredToken。刷新与两次签名 GET 均访问真实测试服务，
        // 无需修改系统时钟或持久化密钥。
        auto replay = [&](unsigned n) {
            auto fresh = broker.onExpired(previous.generation, 0, provider);
            check(fresh.generation == 2 && fresh.value != initial, "session");
            auto bounds = plan.at(n).bounds();
            auto tag = "\"" + ledger.read("object") + "\"";
            auto response = expect(fresh.value->request("GetObject", "GET", base, {},
                                   "bytes=" + bounds, tag), 206, "retry");
            check(plan.accepts(n, response.status, response.contentRange, response.body.size(), tag, response.etag)
                  && response.body == sample(run, offset(n), partSize(n)), "retry_content");
        };
        auto worker = async(launch::async, [&] { replay(1); });
        replay(2);
        worker.get();
        auto late = broker.onExpired(previous.generation, 0, provider);
        check(late.generation == 2 && calls == 1, "refresh_count");
        return "workers=2 refreshes=1 stale=1 refused=1";
    }

    string pauseTest() {
        const auto id = create();
        const TaskControl running;
        ledger.control(running);
        check(ledger.acknowledge(running.epoch(), 1, send(id, 1).etag), "first_ack");
        auto pending = async(launch::async, [&] { return send(id, 2); });
        ledger.control(running.change(Intent::Pause));
        // 等待已派发的请求结束。即使远端已收片，暂停前的回执也不能推进本地进度。
        check(!ledger.acknowledge(running.epoch(), 2, pending.get().etag) &&
              ledger.read("p2").empty() && !ledger.control().canDispatch(), "pause_late");
        return "confirmed=1 paused=1 stale=1";
    }

    string resumeTest() {
        const auto paused = ledger.control().reopen();
        check(paused.intent() == Intent::Pause && !paused.canDispatch(), "auto_resumed");
        const auto running = paused.change(Intent::Run);
        ledger.control(running);
        const auto id = encode(ledger.read("upload"));
        check(!id.empty() && running.canDispatch() && !running.accepts(1), "resume_epoch");
        auto before = reconcile(id);
        check(before.confirmed == unit && before.pending == vector<uint32_t>{2, 3}, "resume_parts");
        check(ledger.acknowledge(running.epoch(), 2, send(id, 2).etag), "resume_ack");
        auto pending = async(launch::async, [&] { return send(id, 3); });
        ledger.control(running.change(Intent::Cancel));
        check(!ledger.acknowledge(running.epoch(), 3, pending.get().etag) &&
              ledger.read("p3").empty(), "cancel_late");
        expect(client.request("AbortMultipartUpload", "DELETE", base + "?uploadId=" + id), 204, "cancel");
        expect(client.request("ListParts", "GET", base + "?uploadId=" + id), 404, "cancel_check");
        ledger.save("upload", "");
        return "resumed=1 repaired=2 canceled=1 stale=1 listed=404";
    }

    string abortTest() {
        const auto canceled = ledger.control().reopen();
        check(canceled.intent() == Intent::Cancel && !canceled.change(Intent::Run).canDispatch() &&
              ledger.read("upload").empty(), "canceled_restart");
        // 新建独立的串行上传会话，作为双并发测试的对照。
        auto id = create();
        for (int n = 1; n <= 2; ++n) ledger.save("p" + to_string(n), send(id, n).etag);
        check(reconcile(id).confirmed == 2 * unit, "serial_parts");
        expect(client.request("AbortMultipartUpload", "DELETE", base + "?uploadId=" + id), 204, "abort");
        expect(client.request("ListParts", "GET", base + "?uploadId=" + id), 404, "abort_check");
        ledger.save("upload", "");
        check(client.peakInFlight() == 1, "serial_peak");
        return "serial=2 peak=1 aborted=204 listed=404 blocked=1";
    }

    string reconnectTest() {
        // STS 凭证已在内存中。发送 ARMED 后等待运行器移除本轮测试隧道，
        // 使新客户端的首次请求遇到真实的连接拒绝。运行器收到 REFUSED 后恢复隧道。
        auto tag = "\"" + ledger.read("object") + "\"";
        const string bounds = "bytes=" + plan.at(1).bounds();
        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "S3Verify", "S3VERIFY %{public}s reconnect ARMED", run.c_str());
        sleep(4);
        unsigned retries = 0;
        auto response = expect(transfer([&] {
            auto reply = client.request("GetObject", "GET", base, {}, bounds, tag);
            if (retries == 0) {
                if (!reply.connectionRefused)
                    throw runtime_error("step=disconnect http=" + to_string(reply.status) +
                                        " error=" + to_string(reply.error));
                OH_LOG_Print(LOG_APP, LOG_INFO, 0, "S3Verify",
                             "S3VERIFY %{public}s reconnect REFUSED", run.c_str());
            }
            return reply;
        }, &retries), 206, "reconnect");
        check(retries == 1 && plan.accepts(1, response.status, response.contentRange, response.body.size(),
                                           tag, response.etag) &&
              response.body == sample(run, 0, unit), "reconnect_body");
        return "refused=1 retry_count=1 verified=5242880";
    }

    string scale(bool huge) {
        const uint64_t length = (huge ? 2049ULL : 200ULL) * MiB;
        const ft::PartPlan layout(length, 8 * MiB);
        File source(file + ".source", O_RDWR | O_CREAT | O_EXCL);
        // 打开后立即解除文件名关联。描述符关闭或进程被终止时，系统即可回收大文件。
        check(unlink((file + ".source").c_str()) == 0, "unlink_source");
        check(ftruncate(source.fd, length) == 0, "source_size");
        for (size_t at = 0; at < length; at += huge ? MiB : block) {
            // 大偏移用例用稀疏文件节省磁盘空间，网络传输和比对仍覆盖全部逻辑字节。
            auto data = sample(run, at, block);
            check(pwrite(source.fd, data.data(), block, at) == static_cast<ssize_t>(block), "source_write");
        }
        check(fsync(source.fd) == 0, "source_sync");
        auto readPart = [&](unsigned n) {
            const auto part = layout.at(n);
            string bytes(part.length, '\0');
            size_t pos = 0;
            while (pos < part.length) {
                auto got = pread(source.fd, bytes.data() + pos, part.length - pos, part.offset + pos);
                if (got < 0 && errno == EINTR) continue;
                check(got > 0, "source_read");
                pos += got;
            }
            if (huge && n == layout.count()) {
                constexpr uint64_t high = 2048ULL * MiB;
                check(part.offset == high && bytes.compare(0, block, sample(run, high, block)) == 0,
                      "high_offset");
            }
            return bytes;
        };
        const auto id = create();
        unsigned retries = 0;
        for (unsigned n = 1; n <= layout.count(); ++n) {
            auto part = readPart(n);
            auto result = expect(transfer([&] {
                return client.request("UploadPart", "PUT",
                    base + "?partNumber=" + to_string(n) + "&uploadId=" + id, part);
            }, &retries), 200, "scale_put");
            ledger.save("p" + to_string(n), normalizeTag(result.etag));
        }
        complete(id, layout.count());
        const auto tag = identity(length);
        for (unsigned n = 1; n <= layout.count(); ++n) {
            auto bytes = range(n, tag, layout, &retries);
            check(bytes == readPart(n), "scale_compare");
        }
        const auto peak = client.peakInFlight();
        if (!huge) {
            // 故意省略 Range 请求整个 200 MiB 对象，验证接收上限能中止超大响应。
            auto full = client.request("GetObject", "GET", base, {}, {}, tag);
            if (!full.bufferLimit || !full.body.empty())
                throw runtime_error("step=limit http=" + to_string(full.status) + " error=" + to_string(full.error));
            // 丢弃超大响应后，复用同一客户端验证后续区间读取仍然可用。
            check(range(1, tag, layout) == readPart(1), "post_limit");
        }
        return "verified=" + to_string(length) + " parts=" + to_string(layout.count()) +
               " peak=" + to_string(peak) + " retry_count=" + to_string(retries) +
               (huge ? " high_offset=1" : " limit_bytes=16777216 after_limit=1");
    }

    string cleanup() {
        probe::cleanStore(file + ".tasks");
        const auto mp = file + ".mp";
        // 中途退出时可能留下锁和未发布文件。仅删除本轮目录中符合 SDK 命名的文件。
        if (auto* opened = opendir(mp.c_str())) {
            unique_ptr<DIR, decltype(&closedir)> dir(opened, closedir);
            while (const auto* entry = readdir(dir.get())) {
                const string name(entry->d_name);
                const bool internal = name.size() == 73 && name.rfind(".ft-", 0) == 0 &&
                    name.find_first_not_of("0123456789abcdef", 4) == 68 &&
                    (name.substr(68) == ".part" || name.substr(68) == ".lock");
                if (internal || name == "download.bin" || name == "recovered.bin" || name == "renewed.bin" ||
                    name == "cancel.bin" || name == "ignored.bin" || name == "denied.bin")
                    check(!unlinkat(dirfd(dir.get()), name.c_str(), 0), "remove_mp_file");
            }
        } else check(errno == ENOENT, "open_mp_dir");
        probe::cleanStore(mp);
        check(unlink((file + ".ready").c_str()) == 0 || errno == ENOENT, "remove_published");
        check(unlink((file + ".identity").c_str()) == 0 || errno == ENOENT, "remove_identity");
        auto id = encode(ledger.read("upload"));
        if (!id.empty()) {
            auto response = client.request("AbortMultipartUpload", "DELETE", base + "?uploadId=" + id);
            check(response.status == 204 || response.status == 404, "cleanup_upload");
        }
        expect(client.request("DeleteObject", "DELETE", base + "-verify"), 204, "cleanup_check_object");
        expect(client.request("HeadObject", "HEAD", base + "-verify"), 404, "cleanup_check_deleted");
        expect(client.request("DeleteObject", "DELETE", base), 204, "cleanup_delete");
        expect(client.request("HeadObject", "HEAD", base), 404, "cleanup_verify");
        check(unlink(file.c_str()) == 0 || errno == ENOENT, "cleanup_file");
        return "deleted=404";
    }
};
} // namespace

std::string runS3Verification(const std::string& directory, const std::string& run, const std::string& stage) {
    if (run.size() != 32 || run.find_first_not_of("0123456789abcdef") != std::string::npos ||
        directory.empty() || directory[0] != '/') return "FAIL step=input";
    const auto path = directory + "/verify-" + run;
    try {
        if (stage == "host1" || stage == "host2" || stage == "hostclean") {
            // 仅宿主共存测试包携带此动态库。数据库后端可能注册线程局部存储，
            // 因此让库句柄存活至进程结束，避免线程退出时访问已卸载的代码。
            static void* host = dlopen("libfthost.so", RTLD_NOW | RTLD_LOCAL);
            if (!host) return "FAIL step=host_load";
            using Entry = void (*)(const char*, const char*, const char*, char*, size_t);
            const auto entry = reinterpret_cast<Entry>(dlsym(host, "ft_probe_host"));
            if (!entry) return "FAIL step=host_symbol";
            char result[256]{};
            entry(directory.c_str(), run.c_str(), stage == "hostclean" ? "cleanup" : stage.c_str(),
                  result, sizeof(result));
            return result;
        }
        if (stage == "identity") return identityTest(path + ".part.identity", run);
        if (stage == "armfinish" || stage == "disarmfinish") {
            probe::rejectUploadFinish(path + ".part.mp", stage == "armfinish");
            return "PASS";
        }
        if (stage == "store1" || stage == "store2" || stage == "store3")
            return probe::checkStore(path + ".part.tasks", run, stage);
        std::string result;
        {
            Ledger db(path + ".db");
            probe::Transport fixture;
            std::shared_ptr<probe::Transport> session;
            if (stage != "cleanup") session = temporary(fixture);
            Verification test{run, "/ft-harmony-test/" + run + "/data", path + ".part", db,
                              session ? *session : fixture};
            if (stage == "roundtrip") result = test.roundtrip();
            else if (stage == "upload1") result = test.upload1();
            else if (stage == "upload2") result = test.upload2();
            else if (stage == "download1") result = test.download1();
            else if (stage == "download2") result = test.download2();
            else if (stage == "refresh") result = test.refresh(fixture, session);
            else if (stage == "faults") result = test.faults();
            else if (stage == "pause") result = test.pauseTest();
            else if (stage == "resume") result = test.resumeTest();
            else if (stage == "abort") result = test.abortTest();
            else if (stage == "reconnect") result = test.reconnectTest();
            else if (stage == "large" || stage == "huge") result = test.scale(stage == "huge");
            else if (stage == "cleanup") result = test.cleanup();
            else return "FAIL step=stage";
            if (session) result += " sts=1";
        }
        if (stage == "cleanup") check(unlink((path + ".db").c_str()) == 0, "cleanup_db");
        struct rusage usage{};
        if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0)
            result += " maxrss_kib=" + std::to_string(usage.ru_maxrss);
        return "PASS " + result;
    } catch (const std::runtime_error& error) {
        if (std::string(error.what()).rfind("step=", 0) == 0) return std::string("FAIL ") + error.what();
    } catch (...) {}
    return "FAIL step=exception";
}

SmallFixture::~SmallFixture() {
    if (source >= 0) close(source);
    if (destination >= 0) close(destination);
}

bool requestTestGrant(SmallFixture& out) noexcept {
    try {
        probe::Transport issuer;
        const auto credentials = issue(issuer);
        out.id = xml(credentials, "AccessKeyId");
        out.secret = xml(credentials, "SecretAccessKey");
        out.token = xml(credentials, "SessionToken");
        out.expiration = xml(credentials, "Expiration");
        return !out.id.empty() && !out.secret.empty() && !out.token.empty() && !out.expiration.empty();
    } catch (...) {
        return false;
    }
}

bool deleteManualObject(const std::string& run) noexcept {
    // 不允许调用方指定桶名、对象路径、端点或其他请求参数。
    if (run.size() != 32 || run.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
    try {
        probe::Transport issuer;
        auto session = temporary(issuer);
        const auto path = "/ft-harmony-test/" + run + "/data";
        expect(session->request("DeleteObject", "DELETE", path), 204, "manual_delete");
        expect(session->request("HeadObject", "HEAD", path), 404, "manual_deleted");
        return true;
    } catch (...) {
        return false;
    }
}

bool prepareTransferFixture(const std::string& directory, const std::string& run,
                            SmallFixture& out, bool multipart) noexcept {
    try {
        if (run.size() != 32 || run.find_first_not_of("0123456789abcdef") != std::string::npos ||
            directory.empty() || directory[0] != '/' || !requestTestGrant(out)) return false;
        // 使用匿名临时文件，描述符交接前后各有唯一持有者。不持久保存授权或测试文件。
        auto openPrivate = [&](int& fd) {
            auto path = directory + "/verify-" + run + "-XXXXXX";
            fd = mkstemp(path.data());
            return fd >= 0 && unlink(path.c_str()) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
        };
        if (!openPrivate(out.source) || !openPrivate(out.destination)) return false;
        // 每个进程重建相同源文件，不保留上一次运行的 fd，也不一次性分配 13 MiB。
        const size_t length = multipart ? total : block;
        for (size_t at = 0; at < length; at += block) {
            const auto chunk = sample(run, at, min(length - at, block));
            size_t offset = 0;
            while (offset < chunk.size()) {
                const auto n = write(out.source, chunk.data() + offset, chunk.size() - offset);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return false;
                offset += static_cast<size_t>(n);
            }
        }
        return fsync(out.source) == 0;
    } catch (...) {
        return false;
    }
}
