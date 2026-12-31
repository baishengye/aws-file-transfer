package io.awsft.probe;

import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;
import android.system.Os;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.MessageDigest;
import java.time.Instant;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicBoolean;

import io.awsft.transfer.AndroidSource;
import io.awsft.transfer.S3Transfer;
import io.awsft.transfer.TransferQueue;
import io.awsft.transfer.TransferStore;

/**
 * 一个由用户发起的验证轮次，仅在会话的串行工作线程使用。随机标识同时隔离对象和任务库。
 * 不把文件名或 URI 作为对象键、任务 ID 或下载路径，不保存授权，不覆盖外部文件。
 */
final class ManualTransfer {
    private static final int PART = 5 * 1024 * 1024;
    private static final String SCOPE = "a", DOWNLOAD = "download.bin", PREFIX = "manual-";
    private static final AtomicBoolean STARTED = new AtomicBoolean();

    private final String run = UUID.randomUUID().toString().replace("-", "");
    private final File folder;
    private final AndroidSource source;
    private final byte[] selectedDigest;
    final String name;
    final long length;
    private final PlayBucket play;
    private boolean usbRemote;
    private String etag;

    /** 系统强杀后仅在下一次进程启动时回收本应用专用缓存。此处不连接网络。 */
    static void pruneCache(Context app) {
        if (!STARTED.compareAndSet(false, true)) return;
        try (DirectoryStream<Path> files = Files.newDirectoryStream(app.getCacheDir().toPath(), PREFIX + "*")) {
            for (Path entry : files) {
                if (entry.getFileName().toString().matches("manual-[a-f0-9]{32}")) ProbeActivity.remove(entry);
            }
        } catch (IOException | RuntimeException ignored) {
            // 缓存也可能已由系统回收。绝不将包含路径的异常转发到日志或界面。
        }
    }

    /** 只打开文件并核对完整性约束。进入 upload 之前不初始化网络或申请临时凭证。 */
    ManualTransfer(Context app, Uri uri, boolean sample, boolean usePlay) throws Exception {
        play = usePlay ? new PlayBucket(run) : null;
        folder = new File(app.getCacheDir().getCanonicalFile(), PREFIX + run);
        if (!folder.mkdir()) throw new IOException();
        AndroidSource opened = null;
        try {
            if (sample) {
                File file = new File(folder, "sample.bin");
                ProbeActivity.generate(file, run);
                ParcelFileDescriptor fd = ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
                opened = AndroidSource.take(new AssetFileDescriptor(fd, 0, file.length()));
                name = app.getString(R.string.sample_name);
            } else {
                opened = AndroidSource.open(app.getContentResolver(), uri);
                name = title(app, uri);
            }
            length = opened.length;
            if (length <= 0 || length > PART * 10000L) throw new IllegalArgumentException("size");
            source = opened;
            selectedDigest = sourceDigest();
        } catch (Exception | LinkageError failure) {
            try {
                if (opened != null) opened.close();
            } finally {
                ProbeActivity.remove(folder.toPath());
            }
            throw failure;
        }
    }

    private static String title(Context app, Uri uri) {
        String fallback = app.getString(R.string.untitled);
        try (Cursor cursor = app.getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME},
                null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int column = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (column >= 0) return TransferPanel.displayName(cursor.getString(column), fallback);
            }
        } catch (RuntimeException ignored) {
            // 有些提供者只支持打开，不提供文件名。
        }
        return fallback;
    }

    private S3Transfer.Target grant(boolean upload) {
        System.loadLibrary("awsft");
        if (play == null) return ProbeActivity.grant(run, "data");
        String[] token = play.issue(upload, ProbeActivity::playIssue);
        long expires = Instant.parse(token[3]).getEpochSecond();
        if (expires <= Instant.now().getEpochSecond()) throw new IllegalStateException("FT_EXPIRED");
        return new S3Transfer.Target("https://play.min.io", "us-east-1", play.name(), run + "/data",
                token[0], token[1], token[2], expires);
    }

    /** 上传前使用原有描述符验证选择时的内容，拒绝同长度的替换。 */
    void checkSource() throws Exception {
        if (!MessageDigest.isEqual(selectedDigest, sourceDigest())) throw new IllegalStateException("FT_CHANGED");
    }

    /** 重试复用同一任务 ID 和源描述符。仅在点击后调用，凭证只在本轮使用。 */
    void transfer(boolean upload, boolean verifyOnly, Runnable connected, TransferQueue.Listener meter) throws Exception {
        S3Transfer.Target target = grant(upload && !verifyOnly);
        connected.run();
        long partBytes = !upload && play != null ? PlayBucket.downloadBytes(length) : PART;
        S3Transfer.Options options = new S3Transfer.Options(folder.getAbsolutePath(), SCOPE,
                run + (upload ? "-up" : "-down"), partBytes, 2, 0);
        if (verifyOnly) {
            // 合并回应丢失时，仅当用户明确点击“核实上传”后，从独占随机键读取并核实内容。
            S3Transfer.Progress checked = S3Transfer.verifyUpload(target, source.fd(), options);
            if (!checked.completed || checked.confirmedBytes != length) throw new IOException();
            etag = checked.etag;
            return;
        }
        TransferQueue queue = new TransferQueue();
        try {
            usbRemote = play == null;
            S3Transfer.Progress result = upload
                    ? queue.upload(target, source.fd(), options, () -> grant(false), meter).get()
                    : queue.download(target, DOWNLOAD, options, () -> grant(false), meter).get();
            if (!result.completed || result.confirmedBytes != length || result.totalBytes != length) {
                throw new IOException();
            }
            if (upload) etag = result.etag;
            else if (!result.etag.equals(etag)) throw new IllegalStateException("FT_CHANGED");
        } finally {
            queue.close().get();
        }
    }

    /** 分块读取原描述符和私有下载文件，用实际内容对比，ETag 仅用于约束版本。 */
    private byte[] sourceDigest() throws Exception {
        byte[] block = new byte[65536];
        MessageDigest original = MessageDigest.getInstance("SHA-256");
        try (ParcelFileDescriptor copy = ParcelFileDescriptor.fromFd(source.fd())) {
            long offset = 0;
            while (offset < length) {
                int n = Os.pread(copy.getFileDescriptor(), block, 0, (int) Math.min(block.length, length - offset), offset);
                if (n <= 0) throw new IOException();
                original.update(block, 0, n);
                offset += n;
            }
            if (Os.pread(copy.getFileDescriptor(), block, 0, 1, offset) != 0) throw new IOException();
        }
        return original.digest();
    }

    void verify() throws Exception {
        byte[] block = new byte[65536];
        MessageDigest downloaded = MessageDigest.getInstance("SHA-256");
        long read = 0;
        try (FileInputStream input = new FileInputStream(new File(folder, DOWNLOAD))) {
            for (int n; (n = input.read(block)) != -1; ) {
                downloaded.update(block, 0, n);
                read += n;
            }
        }
        if (read != length || !MessageDigest.isEqual(selectedDigest, downloaded.digest())) throw new IOException();
        TransferStore.acknowledge(folder.getAbsolutePath(), SCOPE, run + "-up");
        TransferStore.acknowledge(folder.getAbsolutePath(), SCOPE, run + "-down");
    }

    /** 为删除未完成会话先读取本轮任务库。即使网络不可用，也尽力关闭 fd 和清除手机上的副本。 */
    boolean cleanup() {
        boolean ok = true;
        try {
            source.close();
        } catch (RuntimeException error) {
            ok = false;
        }
        try {
            String directory = folder.exists() ? folder.getAbsolutePath() : "";
            if (play != null) {
                // 未上传或建桶失败时 clear 不会调用 JNI。已完成上传则按本轮随机键清理。
                if (!play.clear(directory, ProbeActivity::playDelete)) ok = false;
            } else if (usbRemote && ProbeActivity.deleteRemote(run, directory)) {
                usbRemote = false;
            }
        } catch (RuntimeException | LinkageError ignored) {
            ok = false;
        }
        // 创建分片会话后断网时，保留本地任务库供再次取消上传。此阶段还没有下载副本。
        if (play != null && !ok && etag == null) return false;
        try {
            ProbeActivity.remove(folder.toPath());
        } catch (IOException | RuntimeException failure) {
            ok = false;
        }
        return ok && !usbRemote;
    }
}
