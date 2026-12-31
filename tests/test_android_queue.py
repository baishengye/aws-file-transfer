"""通过实际的 Android Java 入口和传输 JNI 验证排队、取消、续签、恢复及进度。"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "platforms/android/transfer/src/main"
JAVA = SOURCE / "java/io/awsft/transfer"

# 以首片断点开始，第一次调用可以触发明确过期或拒绝。整个测试无网络或设备依赖。
STUB = r"""
#include "file_transfer_multipart.h"
#include "runtime/scheduler.h"
#include <cstring>
#include <initializer_list>
#include <jni.h>

ft_status ft_s3_upload_fd_observed(const ft_s3_target* t, int, const ft_transfer_options* options,
                                  ft_progress_callback cb, void* data, ft_transfer_progress* out) {
    out->total_bytes = 13;
    out->confirmed_bytes = out->transferred_bytes = 5;
    if (cb) cb(out, data);
    if (!strcmp(t->session_token, "expired")) return FT_EXPIRED;
    if (!strcmp(t->session_token, "denied")) return FT_S3_FAILED;
    if (options->max_parts) return FT_OK;
    // 在途进度可重复或回退。即使总传输量不变，分片确认也必须独立送达。
    for (unsigned n : {8u, 8u, 5u, 10u}) {
        out->transferred_bytes = n;
        if (cb) cb(out, data);
    }
    out->confirmed_bytes = 10;
    if (cb) cb(out, data);
    out->transferred_bytes = 13;
    if (cb) cb(out, data);
    out->confirmed_bytes = 13;
    if (cb) cb(out, data);
    out->completed = 1;
    if (cb) cb(out, data);
    return FT_OK;
}

ft_status ft_s3_download_file_observed(const ft_s3_target* t, const char*, const ft_transfer_options* options,
                                      ft_progress_callback cb, void* data, ft_transfer_progress* out) {
    return ft_s3_upload_fd_observed(t, -1, options, cb, data, out);
}
ft_status ft_s3_get_fd(const ft_s3_target*, int, const char*, ft_s3_result*) { return FT_INTERNAL; }
ft_status ft_s3_put_fd(const ft_s3_target*, int, ft_s3_result*) { return FT_INTERNAL; }
ft_status ft_s3_verify_upload_fd(const ft_s3_target*, int, const ft_transfer_options*, ft_transfer_progress*) {
    return FT_INTERNAL;
}
ft_status ft_s3_cleanup_cancelled(const ft_s3_target*, const ft_transfer_options*) { return FT_INTERNAL; }

// 由实际的 TransferStore.Snapshot 解码合成记录。任务 a/b 运行，c/d 暂停或取消，e/f 正在合并或发布。
extern "C" JNIEXPORT jobjectArray JNICALL Java_io_awsft_transfer_TransferStore_nativeList(
        JNIEnv* env, jclass, jbyteArray, jbyteArray scope, jboolean) {
    jsize size = env->GetArrayLength(scope) == 1 ? 7 : 0;
    auto list = env->NewObjectArray(size, env->FindClass("[B"), nullptr);
    for (jsize i = 0; i < size; ++i) {
        jbyte ch = 'a' + i;
        auto bytes = env->NewByteArray(1);
        env->SetByteArrayRegion(bytes, 0, 1, &ch);
        env->SetObjectArrayElement(list, i, bytes);
    }
    return list;
}

extern "C" JNIEXPORT jbyteArray JNICALL Java_io_awsft_transfer_TransferStore_nativeGet(
        JNIEnv* env, jclass, jbyteArray, jbyteArray, jbyteArray id, jlongArray out) {
    jbyte ch = 0;
    env->GetByteArrayRegion(id, 0, 1, &ch);
    const jlong fields[] = {13, 5, ch == 'c' ? FT_PAUSE : ch == 'd' ? FT_CANCEL : FT_RUN,
        ch == 'g' ? FT_SUCCEEDED : ch >= 'e' ? FT_FINALIZING : FT_ACTIVE,
        ch == 'f' ? FT_DOWNLOAD : FT_UPLOAD, ch == 'g'};
    env->SetLongArrayRegion(out, 0, 6, fields);
    return env->NewByteArray(0);
}
"""


PROBE = r"""
import io.awsft.transfer.S3Transfer;
import io.awsft.transfer.S3Transfer.*;
import io.awsft.transfer.TransferQueue;
import io.awsft.transfer.TransferStore;
import java.util.*;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicInteger;

public final class QueueCheck {
    static Target target(String token) {
        return new Target("https://example.invalid", "region", "bucket", "key", "id", "secret", token, 123456789L);
    }
    static final Target OK = target("ok"), EXPIRED = target("expired");
    static Target object(String key) {
        return new Target("https://example.invalid", "region", "bucket", key, "id", "secret", "ok", 123456789L);
    }
    static Options plan(String id, int count) { return new Options("/sandbox", "x", id, 5242880, count, 0); }

    static void failure(Future<Progress> job, String expected) throws Exception {
        try {
            job.get(3, TimeUnit.SECONDS);
            throw new AssertionError("missing " + expected);
        } catch (ExecutionException e) {
            assert e.getCause() instanceof IllegalStateException;
            assert expected.equals(e.getCause().getMessage());
            assert e.getCause().getCause() == null;
        }
    }
    static void await(CountDownLatch latch) {
        try {
            if (!latch.await(3, TimeUnit.SECONDS)) throw new AssertionError("timeout");
        } catch (InterruptedException e) { throw new AssertionError(e); }
    }

    static void fifo() throws Exception {
        TransferQueue queue = new TransferQueue();
        CountDownLatch running = new CountDownLatch(1), next = new CountDownLatch(1), release = new CountDownLatch(1);
        try {
            Future<Progress> first = queue.upload(OK, 0, plan("a", 1), null,
                    s -> { running.countDown(); await(release); });
            await(running);
            Future<Progress> both = queue.download(OK, "file", plan("b", 2), null, null);
            Future<Progress> last = queue.upload(object("other"), 0, plan("other", 1), null,
                    s -> { next.countDown(); await(release); });
            failure(queue.download(OK, "file", plan("a", 1), null, null), "FT_BUSY");
            failure(queue.upload(OK, 0, plan("b", 1), null, null), "FT_BUSY");
            failure(queue.upload(OK, 0, new Options("/sandbox", "x", "h", 5242880, 1, 1), null, null), "FT_INVALID");
            TransferStore.Snapshot[] found = queue.recoverable("/sandbox", "x");
            assert found.length == 1 && found[0].taskId.equals("f");
            assert queue.recoverable("/sandbox", "other").length == 0;
            assert !first.cancel(true) && !queue.cancelQueued("/sandbox", "x", "a");
            assert !queue.cancelQueued("/sandbox", "z", "b") && !queue.cancelQueued("/other", "x", "b");
            assert !next.await(50, TimeUnit.MILLISECONDS);
            assert queue.cancelQueued("/sandbox", "x", "b") && both.isCancelled();
            try { both.get(); throw new AssertionError(); } catch (CancellationException expected) {}
            await(next);
            Future<Progress> fresh = queue.upload(object("b"), 0, plan("b", 1), null, null);
            assert !both.cancel(true) && fresh.cancel(true);
            release.countDown();
            assert first.get().completed && last.get().completed;
            assert queue.recoverable("/sandbox", "x").length == 3;
        } finally {
            release.countDown();
            queue.close().get(3, TimeUnit.SECONDS);
        }
    }

    static void refresh() throws Exception {
        TransferQueue queue = new TransferQueue();
        try {
            List<TransferQueue.Sample> samples = new ArrayList<>();
            AtomicInteger renewals = new AtomicInteger();
            TransferQueue.Renew renew = () -> { renewals.incrementAndGet(); return OK; };
            Progress done = queue.download(EXPIRED, "file", plan("a", 2), renew, s -> {
                samples.add(s);
                throw new RuntimeException("listener_error");
            }).get();
            long[] transferred = {5, 8, 5, 10, 10, 13, 13, 13};
            long[] confirmed = {5, 5, 5, 5, 10, 10, 13, 13};
            assert done.completed && samples.size() == transferred.length && renewals.get() == 1;
            for (int i = 0; i < samples.size(); ++i) {
                Progress p = samples.get(i).progress;
                assert p.transferredBytes == transferred[i] && p.confirmedBytes == confirmed[i];
                assert p.completed == (i == samples.size() - 1);
            }
            assert samples.get(0).bytesPerSecond == null && samples.get(0).remainingSeconds == null;
            assert samples.get(1).bytesPerSecond > 0 && samples.get(1).remainingSeconds > 0;
            assert samples.get(2).bytesPerSecond == null && samples.get(2).remainingSeconds == null;
            assert samples.get(3).bytesPerSecond > 0 && samples.get(3).remainingSeconds > 0;
            assert samples.get(5).remainingSeconds == null && samples.get(6).remainingSeconds == null;
            assert samples.get(7).remainingSeconds == 0L;
            failure(queue.upload(target("denied"), 0, plan("a", 1), renew, null), "FT_S3_FAILED");
            assert renewals.get() == 1;
            failure(queue.upload(EXPIRED, 0, plan("a", 1), () -> {
                renewals.incrementAndGet(); return EXPIRED;
            }, null), "FT_EXPIRED");
            assert renewals.get() == 2;
            failure(queue.upload(EXPIRED, 0, plan("a", 1), () -> {
                throw new Exception("private_refresh_data");
            }, null), "FT_EXPIRED");
            for (int i = 0; i < 4; ++i) {
                String[] path = {"https://example.invalid", "region", "bucket", "key"};
                path[i] += "other";
                Target changed = new Target(path[0], path[1], path[2], path[3], "id", "secret", "ok", 123456789L);
                failure(queue.upload(EXPIRED, 0, plan("a", 1), () -> changed, null), "FT_CHANGED");
            }
        } finally {
            queue.close().get(3, TimeUnit.SECONDS);
        }
    }

    static void closeOrder() throws Exception {
        TransferQueue queue = new TransferQueue();
        CountDownLatch running = new CountDownLatch(1), release = new CountDownLatch(1);
        try {
            Future<Progress> first = queue.upload(OK, 0, plan("a", 1), null,
                    s -> { running.countDown(); await(release); });
            await(running);
            Future<Progress> head = queue.download(OK, "first", plan("b", 2), null, null);
            Future<Progress> tail = queue.download(OK, "second", plan("c", 1), null, null);
            assert S3Transfer.stats().waiting == 2;
            // 保持队列锁，确保异步派发再退出的假撤回不能通过断言。
            synchronized (queue) {
                assert !queue.close().isDone();
                assert head.isDone() && tail.isDone();
                Stats stats = S3Transfer.stats();
                assert stats.running == 1 && stats.reservedRequests == 1 && stats.waiting == 0;
            }
            failure(head, "FT_CLOSED");
            failure(tail, "FT_CLOSED");
            release.countDown();
            assert first.get().completed;
        } finally {
            release.countDown();
            queue.close().get(3, TimeUnit.SECONDS);
        }
    }

    static void closeConcurrent() throws Exception {
        TransferQueue queue = new TransferQueue();
        CountDownLatch started = new CountDownLatch(2), release = new CountDownLatch(1);
        try {
            Future<Progress> first = queue.upload(EXPIRED, 0, plan("a", 1), () -> {
                started.countDown(); await(release); return OK;
            }, null);
            AtomicInteger seen = new AtomicInteger();
            Future<Progress> second = queue.download(OK, "file", plan("b", 1), null, s -> {
                seen.incrementAndGet(); started.countDown(); await(release);
            });
            await(started);
            Future<Progress> other = queue.upload(object("h"), 0, plan("h", 1), null, null);
            Future<Void> closing = queue.close();
            assert queue.close() == closing && !closing.isDone() && !closing.cancel(true);
            failure(other, "FT_CLOSED");
            failure(queue.download(OK, "file", plan("b", 1), null, null), "FT_CLOSED");
            release.countDown();
            closing.get(3, TimeUnit.SECONDS);
            failure(first, "FT_CLOSED");
            assert second.get().completed && seen.get() == 1;
        } finally {
            release.countDown();
            queue.close().get(3, TimeUnit.SECONDS);
        }
    }

    static void global() throws Exception {
        TransferQueue a = new TransferQueue(), b = new TransferQueue();
        CountDownLatch running = new CountDownLatch(1), release = new CountDownLatch(1);
        S3Transfer.configure(1, 1, 1);
        try {
            Future<Progress> first = a.upload(OK, 0, plan("a", 2), null,
                    s -> { running.countDown(); await(release); });
            await(running);
            Target same = new Target("https://EXAMPLE.invalid:0443", "r", "bucket", "key", "b", "c", "d", 1);
            failure(b.upload(same, 0, plan("b", 1), null, null), "FT_CONFLICT");
            failure(b.download(OK, "📄", plan("a", 1), null, null), "FT_BUSY");
            Future<Progress> next = b.download(OK, "📄", plan("next", 1), null, null);
            failure(a.download(OK, "📄", plan("conflict", 1), null, null), "FT_CONFLICT");
            Stats stats = S3Transfer.stats();
            assert stats.running == 1 && stats.reservedRequests == 1 && stats.waiting == 1;
            assert !a.cancelQueued("/sandbox", "x", "next");
            release.countDown();
            assert first.get().completed && next.get().completed;
            stats = S3Transfer.stats();
            assert stats.running == 0 && stats.reservedRequests == 0 && stats.waiting == 0;
        } finally {
            release.countDown();
            a.close().get(3, TimeUnit.SECONDS);
            b.close().get(3, TimeUnit.SECONDS);
            S3Transfer.configure(2, 2, 2);
        }
    }

    static void reject(String code, Runnable work) {
        try { work.run(); throw new AssertionError("missing " + code); }
        catch (IllegalStateException failure) { assert code.equals(failure.getMessage()); }
    }

    static void limits() throws Exception {
        reject("FT_INVALID", () -> plan("small", 0));
        reject("FT_INVALID", () -> plan("large", 5));
        reject("FT_INVALID", () -> S3Transfer.configure(9, 4, 32));
        reject("FT_INVALID", () -> S3Transfer.configure(8, 5, 32));
        reject("FT_INVALID", () -> S3Transfer.configure(8, 4, 33));
        reject("FT_INVALID", () -> S3Transfer.configure(8, 4, 32, 0, 1));
        reject("FT_INVALID", () -> S3Transfer.configure(8, 4, 32, 1, 9));
        // 上传名额已满时，排在另一个上传之后的下载可执行，仍受下载方向上限约束。
        S3Transfer.configure(8, 4, 32, 1, 2);
        try (Task first = Task.claimUpload(plan("a", 4), object("a"));
             Task second = Task.claimUpload(plan("b", 4), object("b"));
             Task one = Task.claimDownload(plan("x", 3), "x");
             Task two = Task.claimDownload(plan("y", 2), "y");
             Task three = Task.claimDownload(plan("z", 1), "z")) {
            first.enqueue();
            second.enqueue();
            one.enqueue();
            two.enqueue();
            three.enqueue();
            Stats stats = S3Transfer.stats();
            assert stats.running == 3 && stats.waiting == 2 && stats.reservedRequests == 9;
            assert !one.withdraw() && !two.withdraw() && three.withdraw();
            reject("FT_BUSY", () -> S3Transfer.configure(2, 2, 2, 1, 1));
            first.finish();
            assert !second.withdraw();
            stats = S3Transfer.stats();
            assert stats.running == 3 && stats.waiting == 0 && stats.reservedRequests == 9;
        }
        // 默认两个总名额，四片请求只能占两个。三参数配置应清除旧方向限制。
        S3Transfer.configure();
        try (Task a = Task.claimUpload(plan("a", 4), object("a"));
             Task b = Task.claimUpload(plan("b", 1), object("b"))) {
            a.enqueue();
            b.enqueue();
            Stats stats = S3Transfer.stats();
            assert stats.running == 1 && stats.waiting == 1 && stats.reservedRequests == 2;
        }
        S3Transfer.configure(8, 4, 32);
        TransferQueue queue = new TransferQueue();
        CountDownLatch started = new CountDownLatch(8), release = new CountDownLatch(1);
        List<Future<Progress>> jobs = new ArrayList<>();
        try {
            for (int i = 0; i < 8; i++) {
                String key = "parallel-" + i;
                jobs.add(queue.upload(object(key), 0, plan(key, 4), null,
                        sample -> { started.countDown(); await(release); }));
            }
            await(started);
            Stats stats = S3Transfer.stats();
            assert stats.running == 8 && stats.waiting == 0 && stats.reservedRequests == 32;
            release.countDown();
            for (Future<Progress> job : jobs) assert job.get().completed;
        } finally {
            release.countDown();
            queue.close().get(3, TimeUnit.SECONDS);
            S3Transfer.configure();
        }
    }

    static void states() throws Exception {
        S3Transfer.configure(1, 1, 1);
        TransferQueue queue = new TransferQueue();
        List<String> events = new CopyOnWriteArrayList<>();
        try {
            Future<Progress> resumed;
            try (Task busy = Task.claimUpload(plan("hold", 1), object("hold"))) {
                assert !busy.enqueueAndCheckQueued();
                // queued 内重入撤回，不能在队列锁中执行回调或发送迟到的 running。
                Future<Progress> canceled = queue.upload(OK, 0, plan("withdraw", 1), null, null, state -> {
                    assert !Thread.holdsLock(queue);
                    events.add(state);
                    if (state.equals("queued")) assert queue.cancelQueued("/sandbox", "x", "withdraw");
                });
                assert canceled.isCancelled();
                assert events.equals(Arrays.asList("queued", "canceled")) : events;
                events.clear();
                resumed = queue.download(EXPIRED, "fresh", plan("renew", 1), () -> {
                    assert events.get(events.size() - 1).equals("retrying");
                    return OK;
                }, sample -> {
                    assert events.get(events.size() - 1).equals("running");
                }, state -> {
                    assert !Thread.holdsLock(queue);
                    events.add(state);
                    throw new IllegalStateException("listener");
                });
                assert events.equals(Arrays.asList("queued")) : events;
            }
            assert resumed.get(3, TimeUnit.SECONDS).completed;
            assert events.equals(Arrays.asList("queued", "running", "retrying", "running", "completed")) : events;
            events.clear();
            failure(queue.upload(target("denied"), 0, plan("bad", 1), null, null, events::add), "FT_S3_FAILED");
            assert events.equals(Arrays.asList("running", "failed")) : events;
            events.clear();
            try (Task busy = Task.claimUpload(plan("hold", 1), object("hold"))) {
                busy.enqueue();
                Future<Progress> pending = queue.download(OK, "close", plan("close", 1), null, null, events::add);
                queue.close().get(3, TimeUnit.SECONDS);
                failure(pending, "FT_CLOSED");
                assert events.equals(Arrays.asList("queued", "closed")) : events;
                events.clear();
                // 验证同步 API 的入队由真实调度结果决定，回调发生在实际执行之前。
                CountDownLatch waiting = new CountDownLatch(1);
                CompletableFuture<Progress> direct = CompletableFuture.supplyAsync(() ->
                    S3Transfer.download(OK, "direct", plan("direct", 1), null, state -> {
                        events.add(state);
                        if (state.equals("queued")) waiting.countDown();
                    }));
                await(waiting);
                assert !direct.isDone() && events.equals(Arrays.asList("queued"));
                busy.finish();
                assert direct.get(3, TimeUnit.SECONDS).completed;
                assert events.equals(Arrays.asList("queued", "running", "completed")) : events;
            }
            events.clear();
            Options batch = new Options("/sandbox", "x", "batch", 5242880, 1, 1);
            assert !S3Transfer.upload(OK, 0, batch, null, events::add).completed;
            assert events.equals(Arrays.asList("running", "partial")) : events;
            assert S3Transfer.stats().running == 0 && S3Transfer.stats().waiting == 0;
        } finally {
            queue.close().get(3, TimeUnit.SECONDS);
            S3Transfer.configure();
        }
    }

    public static void main(String[] args) throws Exception {
        states();
        limits();
        global();
        fifo();
        refresh();
        closeOrder();
        closeConcurrent();
    }
}
"""


class AndroidQueueTests(unittest.TestCase):
    def test_weighted_queue(self):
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
            (folder / "QueueCheck.java").write_text(PROBE, encoding="utf-8")
            (folder / "stub.cpp").write_text(STUB, encoding="utf-8")
            library = "libawsft.dylib" if platform == "darwin" else "libawsft.so"
            opts = dict(cwd=folder, timeout=45, check=True)
            subprocess.run(["clang++", "-std=c++17", "-shared", "-fPIC", "-I", jdk / "include",
                            "-I", jdk / "include" / platform, "-I", ROOT / "include",
                            "-I", ROOT / "src", SOURCE / "cpp/transfer_jni.cpp", SOURCE / "cpp/scheduler_jni.cpp",
                            "stub.cpp", "-o", library], **opts)
            subprocess.run([jdk / "bin/javac", "--release", "8", "-Xlint:all,-options", "-Werror", "-d", ".",
                            JAVA / "S3Transfer.java", JAVA / "TransferStore.java", JAVA / "TransferQueue.java",
                            "QueueCheck.java"], **opts)
            test = subprocess.run([jdk / "bin/java", "-ea", "-Xcheck:jni", "-Djava.library.path=.", "-cp", ".",
                                   "QueueCheck"], cwd=folder, timeout=30, stdin=subprocess.DEVNULL, capture_output=True)
            output = test.stdout + test.stderr
            self.assertEqual(test.returncode, 0, output)
            for marker in (b"WARNING in native method", b"listener_error", b"private_refresh_data"):
                self.assertNotIn(marker, output)


if __name__ == "__main__":
    unittest.main()
