package io.awsft.transfer;

import android.content.res.AssetFileDescriptor;
import android.database.sqlite.SQLiteDatabase;
import android.os.ParcelFileDescriptor;

import androidx.test.platform.app.InstrumentationRegistry;

import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.Assert.*;

/** AndroidJUnitRunner 在应用缓存下为每项测试创建新目录。不访问选择器、宿主文件或网络。 */
public final class TransferInstrumentedTest {
    @Rule public final TemporaryFolder files = new TemporaryFolder(
            InstrumentationRegistry.getInstrumentation().getTargetContext().getCacheDir());

    private static void expect(String code, Runnable operation) {
        try {
            operation.run();
            fail("missing " + code);
        } catch (IllegalStateException error) {
            assertEquals(code, error.getMessage());
            assertNull(error.getCause());
        }
    }

    @Test public void storeRejectsInvalidTextAndIsolatesScopes() throws Exception {
        String dir = files.getRoot().getCanonicalPath();
        String scope = "测试账号🌱";
        assertEquals(0, TransferStore.unfinished(dir, scope).length);
        assertEquals(0, TransferStore.pending(dir, scope).length);
        expect("FT_NOT_FOUND", () -> TransferStore.get(dir, scope, "缺失任务"));
        for (String invalid : new String[]{"", "a\0b", "\ud800", "\udc00", null}) {
            expect("FT_INVALID", () -> TransferStore.get(dir, scope, invalid));
            expect("FT_INVALID", () -> TransferStore.pending(dir, invalid));
        }
    }

    @Test public void upgradeAndResumeOnlySafeTasks() throws Exception {
        String dir = files.getRoot().getCanonicalPath();
        String active = "任务📤", done = "已完成", uncertain = "合并待核实";
        // 只在一次性测试目录中构造 v1 格式的记录。后续升级与读写均由 SDK 自己执行。
        File legacy = files.newFolder("ft-61"); // scope "a" 的 UTF-8 十六进制目录
        try (SQLiteDatabase db = SQLiteDatabase.openOrCreateDatabase(new File(legacy, "file-transfer.db"), null)) {
            db.execSQL("CREATE TABLE transfer_tasks(task_id TEXT PRIMARY KEY, resource_id TEXT, upload_id TEXT,"
                    + "result TEXT, total_bytes INTEGER, part_bytes INTEGER, confirmed_bytes INTEGER,"
                    + "intent INTEGER, run_epoch INTEGER, phase INTEGER, pending_ack INTEGER)");
            db.execSQL("CREATE TABLE transfer_parts(task_id TEXT, part_no INTEGER, length INTEGER, etag TEXT,"
                    + "PRIMARY KEY(task_id, part_no))");
            db.execSQL("INSERT INTO transfer_tasks VALUES(?, 'source', 'session', '', 5368709120, 5242880,"
                    + "5242880, 0, 1, 0, 0)", new Object[]{active});
            db.execSQL("INSERT INTO transfer_tasks VALUES(?, 'source', '', '结果✅', 1, 5242880, 1, 0, 1, 2, 1)",
                    new Object[]{done});
            db.execSQL("INSERT INTO transfer_tasks VALUES(?, 'source', 'session', '', 1, 5242880, 1, 0, 1, 1, 0)",
                    new Object[]{uncertain});
            db.execSQL("PRAGMA application_id=0x46545331");
            db.setVersion(1);
        }
        TransferStore.Snapshot saved = TransferStore.get(dir, "a", active);
        assertEquals(5368709120L, saved.totalBytes);
        assertEquals(5242880L, saved.confirmedBytes);
        assertEquals(TransferStore.UPLOAD, saved.direction);
        assertEquals(TransferStore.FINALIZING, TransferStore.get(dir, "a", uncertain).phase);
        expect("FT_NOT_FOUND", () -> TransferStore.get(dir, "b", active));
        assertEquals(0, TransferStore.pending(dir, "b").length);
        TransferQueue queue = new TransferQueue();
        try {
            TransferStore.pause(dir, "a", active);
            assertEquals(TransferStore.PAUSE, TransferStore.get(dir, "a", active).intent);
            assertEquals(0, queue.recoverable(dir, "a").length);
            TransferStore.resume(dir, "a", active);
            TransferStore.Snapshot[] tasks = queue.recoverable(dir, "a");
            assertEquals(1, tasks.length);
            assertEquals(active, tasks[0].taskId);
            assertEquals(5242880L, tasks[0].confirmedBytes);
            TransferStore.cancel(dir, "a", active);
            expect("FT_CONFLICT", () -> TransferStore.resume(dir, "a", active));
            assertEquals(0, queue.recoverable(dir, "a").length);
        } finally {
            queue.close().get(5, TimeUnit.SECONDS);
        }
        assertArrayEquals(new String[]{done}, TransferStore.pending(dir, "a"));
        assertEquals("结果✅", TransferStore.get(dir, "a", done).resultId);
        TransferStore.acknowledge(dir, "a", done);
        TransferStore.acknowledge(dir, "a", done);
        assertEquals(0, TransferStore.pending(dir, "a").length);
        assertFalse(TransferStore.get(dir, "a", done).pendingAck);
    }

    @Test public void presignedDownloadsKeepTheirOwnIdentityAndCleanWithoutUrl() throws Exception {
        String dir = files.getRoot().getCanonicalPath();
        S3Transfer.Options options = new S3Transfer.Options(dir, "a", "signed", 5242880, 1, 0);
        String fileId = "资源🌱";
        String url = "https://example.invalid/file%2Bname?X-Amz-Signature=temporary";
        S3Transfer.Target first = S3Transfer.Target.presigned(url, fileId);
        S3Transfer.Target next = S3Transfer.Target.presigned(url + "2", fileId);
        S3Transfer.Target other = S3Transfer.Target.presigned(url, "other");
        S3Transfer.Target credentials = new S3Transfer.Target("https://example.invalid", "us-east-1",
                "sample-bucket", "key", "access", "secret", "token", 1);
        for (String value : new String[]{null, "", "a\0b", "\ud800", "\udc00"}) {
            expect("FT_INVALID", () -> S3Transfer.Target.presigned(value, fileId));
            expect("FT_INVALID", () -> S3Transfer.Target.presigned(url, value));
        }
        expect("FT_INVALID", () -> S3Transfer.Target.presigned(new String(new char[32769]).replace('\0', 'x'), fileId));
        expect("FT_INVALID", () -> S3Transfer.Target.presigned(url, new String(new char[342]).replace('\0', '文')));
        for (String id : new String[]{url, "a\nb", "a\rb"}) {
            expect("FT_INVALID", () -> S3Transfer.Target.presigned(url, id));
            expect("FT_INVALID", () -> S3Transfer.cleanupByUrl(id, options));
        }

        // 预签名授权不能进入上传或整对象入口，错误不可携带任何 URL 字段。
        expect("FT_INVALID", () -> S3Transfer.put(first, -1));
        expect("FT_INVALID", () -> S3Transfer.get(first, -1, "bad"));
        expect("FT_INVALID", () -> S3Transfer.upload(first, -1, options, null));
        expect("FT_INVALID", () -> S3Transfer.verifyUpload(first, -1, options));
        expect("FT_INVALID", () -> S3Transfer.Task.claimUpload(options, first));
        expect("FT_INVALID", () -> S3Transfer.download(S3Transfer.Target.presigned("file:///local", fileId),
                "file.bin", options, null));

        try (ManagedTask job = ManagedTask.download(first, "file.bin", options, false)) {
            expect("FT_CHANGED", () -> job.renew(other));
            expect("FT_CHANGED", () -> job.renew(credentials));
            expect("FT_CHANGED", () -> job.renew(S3Transfer.Target.presigned("http://example.invalid/file", fileId)));
            job.renew(next);
            expect("FT_CONFLICT", () -> S3Transfer.Task.claimDownload(
                    new S3Transfer.Options(dir, "b", "other", 5242880, 1, 0), "file.bin"));
            job.pause();
        }
        try (ManagedTask restored = ManagedTask.download(next, "file.bin", options, true)) {
            restored.cancel();
        }
        assertEquals(0, TransferStore.queueList(dir, "a").length);
        expect("FT_NOT_FOUND", () -> S3Transfer.cleanupByUrl(fileId, options));
        expect("FT_NOT_FOUND", () -> S3Transfer.cleanup(first, options));
        assertFalse(new File(dir, "file.bin").exists());
    }

    @Test public void expiredAuthorizationStopsBeforeNetworkAndRenewsOnce() throws Exception {
        // 过期时间为 Unix 第 1 秒，C 入口必须在创建客户端前返回 FT_EXPIRED。
        S3Transfer.Target expired = new S3Transfer.Target("https://example.invalid", "us-east-1",
                "sample-bucket", "合成📄", "id", "secret", "token", 1);
        String dir = files.getRoot().getCanonicalPath();
        S3Transfer.Options options = new S3Transfer.Options(dir, "a", "test", 5242880, 1, 0);
        AtomicInteger renewals = new AtomicInteger(), events = new AtomicInteger();
        TransferQueue queue = new TransferQueue();
        try {
            Future<S3Transfer.Progress> result = queue.download(expired, "test.bin", options,
                    () -> { renewals.incrementAndGet(); return expired; }, value -> events.incrementAndGet());
            try {
                result.get(5, TimeUnit.SECONDS);
                fail("missing FT_EXPIRED");
            } catch (ExecutionException failed) {
                assertEquals("FT_EXPIRED", failed.getCause().getMessage());
            }
            assertEquals(1, renewals.get());
            assertEquals(0, events.get());
            assertFalse(new File(dir, "test.bin").exists());
            assertEquals(0, TransferStore.unfinished(dir, "a").length);
        } finally {
            queue.close().get(5, TimeUnit.SECONDS);
        }
    }

    @Test public void rejectPipeOrSubrangeAndReleaseDescriptor() throws Exception {
        File source = files.newFile("fixture.bin");
        try (FileOutputStream out = new FileOutputStream(source)) {
            out.write(new byte[]{1, 2, 3, 4});
        }
        ParcelFileDescriptor range = ParcelFileDescriptor.open(source, ParcelFileDescriptor.MODE_READ_ONLY);
        FileDescriptor fd = range.getFileDescriptor();
        expect("FT_SOURCE_RANGE", () -> AndroidSource.take(new AssetFileDescriptor(range, 1, 2)));
        assertFalse(fd.valid());

        ParcelFileDescriptor[] pipe = ParcelFileDescriptor.createPipe();
        try {
            FileDescriptor read = pipe[0].getFileDescriptor();
            expect("FT_SOURCE_NOT_SEEKABLE", () -> AndroidSource.take(
                    new AssetFileDescriptor(pipe[0], 0, AssetFileDescriptor.UNKNOWN_LENGTH)));
            assertFalse(read.valid());
        } finally {
            pipe[1].close();
        }

        ParcelFileDescriptor whole = ParcelFileDescriptor.open(source, ParcelFileDescriptor.MODE_READ_ONLY);
        AndroidSource input = AndroidSource.take(new AssetFileDescriptor(whole, 0, AssetFileDescriptor.UNKNOWN_LENGTH));
        try {
            assertEquals(4L, input.length);
            assertTrue(input.fd() >= 0);
            try (FileOutputStream append = new FileOutputStream(source, true)) {
                append.write(5);
            }
            expect("FT_CHANGED", input::fd);
        } finally {
            input.close();
        }
        input.close();
        expect("FT_CLOSED", input::fd);
    }
}
