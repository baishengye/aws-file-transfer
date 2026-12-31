"""以真实 JNI、调度器和 SQLite 验证 Android 托管任务，合成传输可在首次进度前精确停住。"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / 'platforms/android/transfer/src/main'
JAVA = MAIN / 'java/io/awsft/transfer'

TRANSPORT = r"""
#include "runtime/scheduler.h"
#include <jni.h>
#include <cassert>
#include <cstring>
#include <memory>

std::condition_variable arrived;
std::mutex lock;
bool entered = false, allowed = false;

extern "C" JNIEXPORT void JNICALL Java_ManagedCheck_gate(JNIEnv*, jclass, jboolean open) {
    std::unique_lock<std::mutex> guard(lock);
    if (!open) arrived.wait(guard, [] { return entered; });
    else { allowed = true; arrived.notify_all(); }
}

ft_status ft_s3_upload_fd_observed(const ft_s3_target* target, int, const ft_transfer_options* input,
                                  ft_progress_callback callback, void* data, ft_transfer_progress* out) {
    auto options = *input;
    assert(options.scheduler_ticket);
    ft::schedule::Permit permit;
    assert(permit.acquire(options, *target, nullptr) == FT_OK && options.concurrency == 1);
    if (!strcmp(options.task_id, "slow")) {
        std::unique_lock<std::mutex> guard(lock);
        entered = true;
        arrived.notify_all();
        arrived.wait(guard, [] { return allowed; });
    }
    ft_store* raw = nullptr;
    assert(ft_store_open(options.directory, options.scope, &raw) == FT_OK);
    std::unique_ptr<ft_store, decltype(&ft_store_close)> db(raw, ft_store_close);
    ft_task_view row{};
    row.struct_size = sizeof(row);
    row.abi_version = FT_ABI_VERSION;
    if (ft_store_get(raw, options.task_id, &row) == FT_NOT_FOUND)
        assert(ft_store_create_upload(raw, options.task_id, "sample", 1, options.part_bytes) == FT_OK);
    out->total_bytes = 1;
    if (callback) callback(out, data);
    assert(ft_store_get(raw, options.task_id, &row) == FT_OK);
    if (row.intent != FT_RUN) return FT_CONFLICT;
    out->confirmed_bytes = out->transferred_bytes = out->completed = 1;
    return FT_OK;
}

ft_status ft_s3_download_file_observed(const ft_s3_target* target, const char* name, const ft_transfer_options* input,
                                      ft_progress_callback, void*, ft_transfer_progress* out) {
    auto options = *input;
    ft::schedule::Permit permit;
    assert(options.scheduler_ticket && permit.acquire(options, *target, name) == FT_OK);
    if (!strcmp(target->session_token, "expired")) return FT_EXPIRED;
    out->total_bytes = out->confirmed_bytes = out->transferred_bytes = out->completed = 1;
    return FT_OK;
}
ft_status ft_s3_get_fd(const ft_s3_target*, int, const char*, ft_s3_result*) { return FT_INTERNAL; }
ft_status ft_s3_put_fd(const ft_s3_target*, int, ft_s3_result*) { return FT_INTERNAL; }
ft_status ft_s3_verify_upload_fd(const ft_s3_target*, int, const ft_transfer_options*, ft_transfer_progress*) {
    return FT_INTERNAL;
}
ft_status ft_s3_cleanup_cancelled(const ft_s3_target*, const ft_transfer_options*) { return FT_OK; }
"""

PROBE = r"""
import io.awsft.transfer.*;
import io.awsft.transfer.S3Transfer.*;
import java.util.concurrent.*;
import java.util.*;

public final class ManagedCheck {
    static final String ACCOUNT = "独立🌱";
    static String directory;
    static Target target(String key, String token) {
        return new Target("https://example.invalid", "region", "bucket", key, "id", "hidden", token, 1);
    }
    static Options plan(String id) { return new Options(directory, ACCOUNT, id, 5242880, 2, 0); }
    static native void gate(boolean open);
    static void reject(String code, Runnable work) {
        try { work.run(); throw new AssertionError("missing " + code); }
        catch (IllegalStateException e) { assert code.equals(e.getMessage()) : e.getMessage(); }
    }
    static <T> T await(CompletionStage<T> outcome) throws Exception {
        return outcome.toCompletableFuture().get(5, TimeUnit.SECONDS);
    }
    static void rejected(String code, CompletionStage<?> outcome) throws Exception {
        try { await(outcome); throw new AssertionError("missing " + code); }
        catch (ExecutionException e) {
            assert code.equals(e.getCause().getMessage()) : e.getCause();
        }
    }
    public static void main(String[] args) throws Exception {
        directory = args[0];
        S3Transfer.configure(1, 1, 1);
        Target remote = target("file", "current");
        List<String> states = new CopyOnWriteArrayList<>();
        if (args.length == 1) {
            // 第一个 JVM 在文件尚未获得名额时退出，既没有分片断点也没有落盘文件位置。
            Task busy = Task.claimUpload(plan("busy"), remote);
            busy.enqueue();
            await(busy.ready());
            ManagedTask first = ManagedTask.download(remote, "out", plan("下载📄"), false);
            // 等待中的任务允许在通知内部暂停。旧一轮的就绪事件不能影响恢复后的状态。
            CompletionStage<Progress> previous = first.start(null, state -> {
                assert !Thread.holdsLock(first);
                states.add(state);
                if (states.size() == 1) first.pause();
            });
            assert states.equals(Arrays.asList("queued", "paused")) : states;
            CompletionStage<Progress> resumed = first.start(null);
            rejected("FT_CONFLICT", previous);
            assert S3Transfer.stats().waiting == 1;
            first.pause();
            rejected("FT_CONFLICT", resumed);
            assert states.equals(Arrays.asList("queued", "paused", "queued", "paused")) : states;
            first.close();
            assert states.get(states.size() - 1).equals("closed");
            reject("FT_BUSY", () -> ManagedTask.download(remote, "out", plan("下载📄"), false));
            ManagedTask restored = ManagedTask.download(remote, "out", plan("下载📄"), true);
            reject("FT_CONFLICT", () -> Task.claimDownload(plan("other"), "out"));
            ManagedTask second = ManagedTask.download(remote, "other", plan("b"), false);
            second.start(null);
            assert S3Transfer.stats().waiting == 1;
            return;
        }
        TransferStore.QueueRecord[] saved = TransferStore.queueList(directory, ACCOUNT);
        assert saved.length == 2 && saved[0].taskId.equals("下载📄") && saved[0].paused;
        assert saved[0].direction == TransferStore.DOWNLOAD && saved[1].taskId.equals("b") && !saved[1].paused;
        assert TransferStore.queueList(directory, "other").length == 0;
        reject("FT_CONFLICT", () -> ManagedTask.upload(remote, 0, plan("b"), true));
        reject("FT_BUSY", () -> ManagedTask.download(remote, "other", plan("b"), false));
        reject("FT_NOT_FOUND", () -> ManagedTask.download(remote, "other", plan("missing"), true));
        try (ManagedTask second = ManagedTask.download(remote, "other", plan("b"), true, states::add)) {
            second.cancel();
            assert states.equals(Arrays.asList("canceled")) : states;
            states.clear();
            reject("FT_CLOSED", () -> second.start(null));
        }
        try (ManagedTask first = ManagedTask.download(target("file", "expired"), "out", plan("下载📄"), true,
                states::add)) {
            rejected("FT_EXPIRED", first.start(null));
            reject("FT_CHANGED", () -> first.renew(target("other", "updated")));
            first.renew(remote);
            assert await(first.start(null)).completed;
            assert states.equals(Arrays.asList("paused", "running", "failed", "retrying", "running", "completed")) : states;
            states.clear();
        }
        assert TransferStore.queueList(directory, ACCOUNT).length == 0;
        try (ManagedTask task = ManagedTask.upload(remote, 0, plan("slow"), false)) {
            CompletionStage<Progress> running = task.start(null, state -> {
                assert !Thread.holdsLock(task);
                states.add(state);
                throw new RuntimeException("observer");
            });
            gate(false);
            assert states.equals(Arrays.asList("running")) : states;
            reject("FT_BUSY", task::close);
            CompletionStage<Void> paused = task.pauseWhenReady();
            assert !paused.toCompletableFuture().isDone();
            gate(true);
            await(paused);
            rejected("FT_CONFLICT", running);
            assert TransferStore.get(directory, ACCOUNT, "slow").intent == TransferStore.PAUSE;
            assert TransferStore.queueList(directory, ACCOUNT)[0].paused;
            rejected("FT_CONFLICT", task.start(value -> task.cancel()));
            assert TransferStore.get(directory, ACCOUNT, "slow").intent == TransferStore.CANCEL;
            assert states.equals(Arrays.asList("running", "paused", "running", "canceled")) : states;
        }
        assert TransferStore.queueList(directory, ACCOUNT).length == 0;
        S3Transfer.configure(2, 2, 2);
    }
}
"""


class AndroidManagerTests(unittest.TestCase):
    def test_managed_task_restart_and_control(self):
        platform = {"darwin": "darwin", "linux": "linux"}.get(sys.platform)
        paths = [Path(os.getenv("JAVA_HOME", "")), Path("/Applications/DevEco-Studio.app/Contents/jbr/Contents/Home")]
        if shutil.which("javac"):
            paths.append(Path(shutil.which("javac")).resolve().parents[1])
        jdk = next((d for d in paths if platform and (d / "include" / platform / "jni_md.h").exists()
                    and (d / "bin/javac").is_file()), None)
        if jdk is None or not shutil.which("clang++"):
            self.skipTest("此项离线测试需要 JDK 开发头文件和 clang++")
        work = ROOT / ".work"
        work.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=work) as temp:
            folder = Path(temp).resolve()
            (folder / "ManagedCheck.java").write_text(PROBE, encoding="utf-8")
            (folder / "fixture.cpp").write_text(TRANSPORT, encoding="utf-8")
            library = "libawsft.dylib" if platform == "darwin" else "libawsft.so"
            opts = dict(cwd=folder, timeout=45, check=True)
            subprocess.run(["clang++", "-std=c++17", "-shared", "-fPIC", "-I", jdk / "include",
                            "-I", jdk / "include" / platform, "-I", ROOT / "include", "-I", ROOT / "src",
                            *sorted((MAIN / "cpp").glob("*_jni.cpp")), ROOT / "src/api/file_transfer.cpp",
                            ROOT / "src/adapters/sqlite/task_store.cpp", "fixture.cpp", "-lsqlite3", "-o", library], **opts)
            subprocess.run([jdk / "bin/javac", "--release", "8", "-encoding", "UTF-8", "-Xlint:all,-options",
                            "-Werror", "-d", ".", JAVA / "S3Transfer.java", JAVA / "TransferStore.java",
                            JAVA / "ManagedTask.java", "ManagedCheck.java"], **opts)
            for extra in ([], ["restore"]):
                probe = subprocess.run([jdk / "bin/java", "-ea", "-Xcheck:jni", "-Djava.library.path=.", "-cp", ".",
                                       "ManagedCheck", folder, *extra], stdin=subprocess.DEVNULL, cwd=folder,
                                       timeout=20, capture_output=True)
                self.assertEqual(probe.returncode, 0, probe.stderr + probe.stdout)
                self.assertNotIn(b"WARNING in native method", probe.stdout + probe.stderr)
