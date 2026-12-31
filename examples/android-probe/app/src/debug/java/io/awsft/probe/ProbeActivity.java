package io.awsft.probe;

import android.app.Activity;
import android.content.res.AssetFileDescriptor;
import io.awsft.transfer.AndroidSource;
import io.awsft.transfer.TransferQueue;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.atomic.AtomicInteger;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.widget.TextView;
import io.awsft.transfer.S3Transfer;
import io.awsft.transfer.S3Transfer.Progress;
import io.awsft.transfer.TransferStore;
import io.awsft.transfer.TransferStore.Snapshot;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

/** 由 adb 显式启动。每个进程只执行一个阶段，跨进程只保留应用沙盒文件和 SDK 任务库。 */
public final class ProbeActivity extends Activity {
    private static final int MIB = 1024 * 1024, PART = 5 * MIB, TOTAL = 13 * MIB;
    private static final String SCOPE = "a", DOWNLOAD = "download.bin";
    private static final AtomicBoolean STARTED = new AtomicBoolean();
    private String step = "load";

    // 夹具只能访问 adb reverse 映射的测试服务。实际传输全部使用公开 Java 接口。
    private static native String[] issue();
    static native boolean deleteRemote(String run, String directory);
    private static native long checkSparse(int fd);

    // 公共 Play 的入口仅由手动验证会话调用。脚本诊断阶段仍只使用上面的 USB 夹具。
    static native String[] playIssue(String run, boolean createBucket);
    static native boolean playDelete(String run, String directory);

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        String run = getIntent().getStringExtra("run");
        String stage = getIntent().getStringExtra("stage");
        if (run == null || !run.matches("[0-9a-f]{32}") || stage == null ||
                !stage.matches("up1|up2|down1|down2|p0|cleanup")) {
            finish();
            return;
        }
        TextView view = new TextView(this);
        view.setPadding(40, 100, 40, 40);
        String title = getString(R.string.stage_title, stage);
        view.setText(title);
        setContentView(view);
        if (state != null || !STARTED.compareAndSet(false, true)) return;
        new Thread(() -> {
            String result;
            try {
                System.loadLibrary("awsft");
                // 双架构设备可能使用 32 位进程，不能从设备首选 ABI 推断实际运行位数。
                result = "PASS " + execute(run, stage) + " bits=" + (android.os.Process.is64Bit() ? 64 : 32);
            } catch (Exception | LinkageError failure) {
                // 不记录异常文本、文件路径、凭证、摘要或服务端原始响应。
                result = "FAIL step=" + step;
            }
            Log.i("FTProbe", "FTPROBE " + run + " " + stage + " " + result);
            String summary = getString(R.string.stage_result, title, result);
            runOnUiThread(() -> view.setText(summary));
        }, "ft-probe").start();
    }

    private static void check(boolean ok) {
        if (!ok) throw new IllegalStateException();
    }

    private String execute(String run, String stage) throws Exception {
        step = "directory";
        File folder = new File(getFilesDir().getCanonicalFile(), "ft-probe-" + run);
        String directory = folder.getAbsolutePath();
        if (stage.equals("cleanup")) {
            step = "remote_cleanup";
            boolean exists = Files.isDirectory(folder.toPath(), LinkOption.NOFOLLOW_LINKS);
            check(deleteRemote(run, exists ? directory : ""));
            step = "local_cleanup";
            remove(folder.toPath());
            check(Files.notExists(folder.toPath(), LinkOption.NOFOLLOW_LINKS));
            return "deleted=404 local=1";
        }

        boolean upload = stage.startsWith("up"), resume = stage.endsWith("2");
        String task = run + (upload ? "-up" : "-down");
        File source = new File(folder, "source.bin");
        if (stage.equals("up1")) {
            check(folder.mkdir());
            step = "source";
            generate(source, run);
        }
        check(Files.isDirectory(folder.toPath(), LinkOption.NOFOLLOW_LINKS) &&
              Files.isRegularFile(source.toPath(), LinkOption.NOFOLLOW_LINKS) && source.length() == TOTAL);

        if (resume) {
            step = "reopen";
            String[] unfinished = TransferStore.unfinished(directory, SCOPE);
            check(unfinished.length == 1 && task.equals(unfinished[0]));
            checkPaused(directory, task, upload);
            step = "resume";
            TransferStore.resume(directory, SCOPE, task);
            check(TransferStore.get(directory, SCOPE, task).intent == TransferStore.RUN);
        }
        step = "sts";
        S3Transfer.Target target = grant(run, "data");
        if (stage.equals("p0")) return extra(run, folder, source, target);
        S3Transfer.Options options = new S3Transfer.Options(directory, SCOPE, task, PART,
                resume ? 2 : 1, resume ? 0 : 1);

        List<Progress> events = new ArrayList<>();
        long start = System.nanoTime();
        S3Transfer.Listener record = value -> {
            events.add(value);
            // 调试阶段只记录合成文件的在途读数和相对时间，便于检查分片内部的更新频率。
            if (value.transferredBytes > value.confirmedBytes) {
                Log.i("FTLive", stage + " ms=" + ((System.nanoTime() - start) / 1_000_000L) +
                        " transferred=" + value.transferredBytes + " confirmed=" + value.confirmedBytes);
            }
        };
        Progress result;
        if (upload) {
            step = "upload";
            // 每次进程启动都重新打开源文件，在阻塞调用结束后才关闭描述符。
            try (ParcelFileDescriptor file = ParcelFileDescriptor.open(source, ParcelFileDescriptor.MODE_READ_ONLY)) {
                result = S3Transfer.upload(target, file.getFd(), options, record);
            }
        } else {
            step = "download";
            result = S3Transfer.download(target, DOWNLOAD, options, record);
        }
        step = "progress";
        int checkpoints = checkProgress(events, result, resume);
        if (!resume) {
            step = "pause";
            TransferStore.pause(directory, SCOPE, task);
            checkPaused(directory, task, upload);
            if (!upload) check(Files.notExists(new File(folder, DOWNLOAD).toPath(), LinkOption.NOFOLLOW_LINKS));
        } else {
            step = "snapshot";
            check(TransferStore.unfinished(directory, SCOPE).length == 0);
            checkSuccess(directory, task, upload, result.etag, true);
        }
        String metrics = "bytes=" + result.confirmedBytes + " sent=" + result.transferredParts +
                " reused=" + result.reusedParts + " complete=" + (result.completed ? 1 : 0) +
                " sts=1 " + (resume ? "resumed=1" : "paused=1") + " callbacks=" + checkpoints +
                " initial=" + events.get(0).confirmedBytes + (resume ? " final=1" : "");
        if (stage.equals("down2")) {
            step = "digest";
            check(MessageDigest.isEqual(digest(source), digest(new File(folder, DOWNLOAD))));
            step = "ack";
            List<String> pending = Arrays.asList(TransferStore.pending(directory, SCOPE));
            check(pending.size() == 2 && pending.contains(run + "-up") && pending.contains(task));
            // 再次查询跨进程保存的上传结果，并与下载时固定的远端版本核对。
            for (String id : pending) checkSuccess(directory, id, id.endsWith("-up"), result.etag, true);
            for (String id : pending) {
                TransferStore.acknowledge(directory, SCOPE, id);
                checkSuccess(directory, id, id.endsWith("-up"), result.etag, false);
            }
            check(TransferStore.pending(directory, SCOPE).length == 0);
            metrics += " verified=" + TOTAL + " ack=" + pending.size();
        }
        return metrics;
    }

    static S3Transfer.Target grant(String run, String route) {
        String[] token = issue();
        check(token != null && token.length == 4);
        long expiry = Instant.parse(token[3]).getEpochSecond();
        check(expiry > Instant.now().getEpochSecond());
        String host = "http://127.0.0.1:" + (route.equals("data") ? "19640" : "19641");
        return new S3Transfer.Target(host, "us-east-1", "ft-harmony-test", run + "/" + route,
                token[0], token[1], token[2], expiry);
    }

    private static void rejectAsset(AssetFileDescriptor asset, String expected) {
        try (AndroidSource unexpected = AndroidSource.take(asset)) {
            throw new IllegalStateException("unexpected asset");
        } catch (IllegalStateException error) {
            check(expected.equals(error.getMessage()));
        }
    }

    // 完整文件可以直接借 fd。容器内部的片段和管道必须在上传前拒绝。
    private static void checkAssets(File source) throws Exception {
        for (long offset : new long[]{0, 7}) {
            ParcelFileDescriptor part = ParcelFileDescriptor.open(source, ParcelFileDescriptor.MODE_READ_ONLY);
            rejectAsset(new AssetFileDescriptor(part, offset, TOTAL - 8), "FT_SOURCE_RANGE");
        }
        ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
        try (ParcelFileDescriptor writer = pipe[1]) {
            rejectAsset(new AssetFileDescriptor(pipe[0], 0, AssetFileDescriptor.UNKNOWN_LENGTH),
                    "FT_SOURCE_NOT_SEEKABLE");
        }
    }

    // 在本轮私有目录中验证 JNI 与 AndroidSource 对 4 GiB 以上偏移的理解一致。
    // 稀疏文件不参与网络传输和摘要遍历，异常退出也立即尝试清理。
    private static long checkLargeOffsets(File folder) throws IOException {
        File sparse = File.createTempFile("offset-", ".bin", folder);
        try {
            long length;
            try (ParcelFileDescriptor fd = ParcelFileDescriptor.open(sparse, ParcelFileDescriptor.MODE_READ_WRITE)) {
                length = checkSparse(fd.getFd());
                check(length == (1L << 32) + 97 && fd.getStatSize() == length);
            }
            ParcelFileDescriptor reader = ParcelFileDescriptor.open(sparse, ParcelFileDescriptor.MODE_READ_ONLY);
            try (AndroidSource source = AndroidSource.take(new AssetFileDescriptor(reader, 0, length))) {
                check(source.length == length && source.fd() >= 0);
            }
            return length;
        } finally {
            Files.delete(sparse.toPath());
        }
    }

    // 只使用当前轮次的对象。先做两次故障下载，再用小对象覆盖已核对过的合成数据。
    private String extra(String run, File folder, File source, S3Transfer.Target target) throws Exception {
        step = "abi";
        long sparse = checkLargeOffsets(folder);
        step = "assets";
        checkAssets(source);
        String dir = folder.getAbsolutePath();
        String scope = "p0";
        AtomicInteger renewals = new AtomicInteger();
        TransferQueue queue = new TransferQueue();
        try {
            step = "fault";
            for (String route : new String[]{"ignored","denied"}) {
                S3Transfer.Target faulty = grant(run, route);
                S3Transfer.Options opts = new S3Transfer.Options(dir, scope, route, PART, 1, 0);
                try {
                    queue.download(faulty, route, opts, () -> {
                        renewals.incrementAndGet();
                        return grant(run, route);
                    }, null).get();
                    throw new IllegalStateException();
                } catch (ExecutionException error) {
                    check("FT_S3_FAILED".equals(error.getCause().getMessage()));
                }
                check(renewals.get() == 0 && TransferStore.get(dir, scope, route).confirmedBytes == 0);
                TransferStore.cancel(dir, scope, route);
                S3Transfer.cleanup(faulty, opts);
            }
            step = "queue";
            List<TransferQueue.Sample> renewed = new ArrayList<>(), recovered = new ArrayList<>();
            List<String> firstStates = new ArrayList<>(), secondStates = new ArrayList<>(), skipStates = new ArrayList<>();
            S3Transfer.Target old = grant(run, "expired");
            S3Transfer.Target drop = grant(run, "drop");
            Future<Progress> first = queue.download(old, "renewed.bin",
                    new S3Transfer.Options(dir, scope, "renewed", PART, 2, 0), () -> {
                        renewals.incrementAndGet();
                        // 等待下一秒签发，避免本机服务在同秒内给出相同的临时令牌。
                        Thread.sleep(1100);
                        return grant(run, "expired");
                    }, renewed::add, firstStates::add);
            Future<Progress> second = queue.download(drop, "recovered.bin",
                    new S3Transfer.Options(dir, scope, "recovered", PART, 1, 0), null, recovered::add, secondStates::add);
            Future<Progress> unused = queue.download(drop, "unused.bin",
                    new S3Transfer.Options(dir, scope, "unused", PART, 1, 0), null, null, skipStates::add);
            check(queue.cancelQueued(dir, scope, "unused") && unused.isCancelled());
            check(first.get().completed && second.get().completed && renewals.get() == 1);
            // 续签前后复用名额。另一个下载排队后才能开始，被撤回的文件没有 running。
            check(firstStates.equals(Arrays.asList("running", "retrying", "running", "completed")));
            check(secondStates.equals(Arrays.asList("queued", "running", "completed")));
            check(skipStates.equals(Arrays.asList("queued", "canceled")));
            for (List<TransferQueue.Sample> events : Arrays.asList(renewed, recovered)) {
                check(events.size() >= 4 && events.get(0).bytesPerSecond == null &&
                      Long.valueOf(0).equals(events.get(events.size() - 1).remainingSeconds));
                check(events.stream().anyMatch(s -> s.bytesPerSecond != null && s.bytesPerSecond > 0 &&
                      s.remainingSeconds != null && s.remainingSeconds > 0));
            }
            check(queue.recoverable(dir, scope).length == 0 && TransferStore.pending(dir, scope).length == 2);
            for (String id : new String[]{"renewed", "recovered"}) {
                check(MessageDigest.isEqual(digest(source), digest(new File(folder, id + ".bin"))));
                TransferStore.acknowledge(dir, scope, id);
            }
            check(TransferStore.pending(dir, scope).length == 0);
        } finally {
            queue.close().get();
        }
        step = "small";
        File small = new File(folder, "small.bin"), copy = new File(folder, "readback.bin");
        byte[] sample = new byte[64 * 1024];
        try (java.io.DataInputStream in = new java.io.DataInputStream(new FileInputStream(source))) {
            in.readFully(sample);
        }
        Files.write(small.toPath(), sample);
        S3Transfer.Result put;
        ParcelFileDescriptor file = ParcelFileDescriptor.open(small, ParcelFileDescriptor.MODE_READ_ONLY);
        try (AndroidSource input = AndroidSource.take(new AssetFileDescriptor(file, 0, sample.length))) {
            check(input.length == sample.length);
            put = S3Transfer.put(target, input.fd());
        }
        check(put.bytes == sample.length && copy.createNewFile());
        try (ParcelFileDescriptor out = ParcelFileDescriptor.open(copy, ParcelFileDescriptor.MODE_READ_WRITE)) {
            try {
                S3Transfer.get(target, out.getFd(), "\"different\"");
                throw new IllegalStateException();
            } catch (IllegalStateException changed) {
                check("FT_CHANGED".equals(changed.getMessage()) && copy.length() == 0);
            }
            check(S3Transfer.get(target, out.getFd(), put.etag).bytes == sample.length);
        }
        check(Arrays.equals(sample, Files.readAllBytes(copy.toPath())));
        return "assets=4 small=65536 stale=1 canceled=1 meters=2 refreshes=1 recovered=3 verified=13631488" +
                " off_t=64 sparse=" + sparse;
    }

    private static void checkPaused(String dir, String task, boolean upload) {
        Snapshot row = TransferStore.get(dir, SCOPE, task);
        check(task.equals(row.taskId) && row.direction == (upload ? TransferStore.UPLOAD : TransferStore.DOWNLOAD) &&
              row.intent == TransferStore.PAUSE && row.phase == TransferStore.ACTIVE && !row.pendingAck &&
              row.totalBytes == TOTAL && row.confirmedBytes == PART && row.resultId.isEmpty());
    }

    private static void checkSuccess(String dir, String task, boolean upload, String etag, boolean pending) {
        Snapshot row = TransferStore.get(dir, SCOPE, task);
        check(task.equals(row.taskId) && row.direction == (upload ? TransferStore.UPLOAD : TransferStore.DOWNLOAD) &&
              row.phase == TransferStore.SUCCEEDED && row.pendingAck == pending && row.totalBytes == TOTAL &&
              row.confirmedBytes == TOTAL && (upload ? etag : DOWNLOAD).equals(row.resultId));
    }

    private static int checkProgress(List<Progress> events, Progress result, boolean resume) {
        // 原有回执的 callbacks 只统计起点、分片确认及最终成功，额外在途通知另行核对。
        long[] bytes = resume ? new long[]{PART, 2 * PART, TOTAL, TOTAL} : new long[]{0, PART};
        check(!events.isEmpty() && result.totalBytes == TOTAL &&
              result.confirmedBytes == (resume ? TOTAL : PART) && result.reusedParts == (resume ? 1 : 0) &&
              result.transferredBytes == result.confirmedBytes && result.transferredParts == (resume ? 2 : 1) &&
              result.completed == resume && result.etag.isEmpty() != resume);
        int count = 0;
        Progress previous = null;
        for (Progress value : events) {
            check(value.totalBytes == TOTAL && value.reusedParts == result.reusedParts &&
                  value.confirmedBytes <= value.transferredBytes && value.transferredBytes <= result.confirmedBytes);
            if (previous != null && value.confirmedBytes == previous.confirmedBytes && !value.completed) {
                // 并发时后片可能在前片确认前送达，实时读数可领先一个以上的分片。
                check(!previous.completed && value.transferredParts == previous.transferredParts &&
                      value.etag.isEmpty());
            } else {
                boolean done = resume && count == bytes.length - 1;
                check(count < bytes.length && value.confirmedBytes == bytes[count] && value.completed == done &&
                      value.transferredParts == (done ? count - 1 : count) &&
                      (done ? result.etag : "").equals(value.etag));
                ++count;
            }
            previous = value;
        }
        check(count == bytes.length && events.get(0).transferredBytes == bytes[0]);
        return count;
    }

    static void generate(File source, String run) throws IOException {
        // 与 HarmonyOS 探针使用相同的字节模式，以轮次和绝对偏移生成，按小块写入。
        byte[] block = new byte[64 * 1024];
        try (FileOutputStream output = new FileOutputStream(source)) {
            for (int start = 0; start < TOTAL; start += block.length) {
                for (int i = 0; i < block.length; ++i) {
                    int at = start + i;
                    block[i] = (byte) (run.charAt(at % 32) ^ (at % 251) ^ (at >>> 16));
                }
                output.write(block);
            }
            output.getFD().sync();
        }
    }

    private static byte[] digest(File file) throws Exception {
        check(Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS) && file.length() == TOTAL);
        MessageDigest sha = MessageDigest.getInstance("SHA-256");
        byte[] block = new byte[64 * 1024];
        int length = 0;
        try (FileInputStream input = new FileInputStream(file)) {
            for (int n; (n = input.read(block)) != -1; ) {
                sha.update(block, 0, n);
                length += n;
            }
        }
        check(length == TOTAL);
        return sha.digest();
    }

    // 只清理私有目录中本轮专用的子树，绝不沿符号链接进入其他路径。
    static void remove(Path path) throws IOException {
        if (Files.isDirectory(path, LinkOption.NOFOLLOW_LINKS)) {
            try (DirectoryStream<Path> entries = Files.newDirectoryStream(path)) {
                for (Path entry : entries) remove(entry);
            }
        }
        Files.deleteIfExists(path);
    }
}
