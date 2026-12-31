package io.awsft.transfer;

import android.content.res.AssetFileDescriptor;
import android.os.ParcelFileDescriptor;

import androidx.test.platform.app.InstrumentationRegistry;

import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;

import static org.junit.Assert.*;

/** 仅使用应用缓存中的合成数据与手机本地回环地址，不接触真实密钥或外部文件。 */
public final class UrlUploadInstrumentedTest {
    @Rule public final TemporaryFolder files = new TemporaryFolder(
            InstrumentationRegistry.getInstrumentation().getTargetContext().getCacheDir());

    private S3Transfer.Options options(String id) throws Exception {
        return new S3Transfer.Options(files.getRoot().getCanonicalPath(), "direct", id, 5242880, 1, 0);
    }

    private static void expect(String code, Runnable action) {
        try {
            action.run();
            fail("missing " + code);
        } catch (IllegalStateException error) {
            assertEquals(code, error.getMessage());
        }
    }

    private static AndroidSource open(File file) throws IOException {
        return AndroidSource.take(new AssetFileDescriptor(ParcelFileDescriptor.open(file,
                ParcelFileDescriptor.MODE_READ_ONLY), 0, file.length()));
    }

    @Test public void rejectsChangesAndCancelsBeforeOpeningConnection() throws Exception {
        S3Transfer.Options first = options("first"), second = options("second");
        String url = "https://example.invalid/bucket/name%2Bvalue";
        try (AndroidSource file = open(files.newFile());
             S3Transfer.Task task = S3Transfer.Task.claimUrlUpload(first, url)) {
            expect("FT_CONFLICT", () -> S3Transfer.Task.claimUrlUpload(second, url + "?signature=2"));
            expect("FT_BUSY", () -> S3Transfer.Task.claimDownload(first, "result.bin"));
            assertFalse(task.cancelUrlUpload());
            task.enqueue();
            task.ready().toCompletableFuture().get(5, TimeUnit.SECONDS);
            assertEquals(1, S3Transfer.stats().reservedRequests);
            expect("FT_INVALID", () -> task.uploadByUrl(url, file.fd(), Collections.singletonMap("Host", "a"), null));
            expect("FT_INVALID", () -> task.uploadByUrl(url, file.fd(), Collections.singletonMap("X-Key", "b\0a"), null));
            expect("FT_CONFLICT", () -> task.uploadByUrl(url + "x", file.fd(), null, null));
            assertTrue(task.cancelUrlUpload());
            expect("FT_CANCELED", () -> task.uploadByUrl(url + "?signature=3", file.fd(), null, null));
        }
        assertEquals(0, S3Transfer.stats().reservedRequests);
    }

    private static String line(InputStream in) throws IOException {
        ByteArrayOutputStream buffer = new ByteArrayOutputStream();
        while (buffer.size() < 4096) {
            int b = in.read();
            if (b < 0) throw new IOException("truncated header");
            if (b == '\n') return buffer.toString("US-ASCII").trim();
            buffer.write(b);
        }
        throw new IOException("oversized header");
    }

    // 读取指定长度的原始请求体并逐字节比对。限制接收速度，确保能观察到完成前的进度。
    private static void receive(ServerSocket server, String path, long length, byte[] pattern) throws Exception {
        try (Socket peer = server.accept()) {
            peer.setSoTimeout(15000);
            InputStream in = new BufferedInputStream(peer.getInputStream());
            assertEquals("PUT " + path + " HTTP/1.1", line(in));
            List<String> headers = new ArrayList<>();
            for (String h; !(h = line(in)).isEmpty();) headers.add(h.toLowerCase(Locale.ROOT));
            assertTrue(headers.contains("content-length: " + length));
            assertTrue(headers.contains("content-type: application/octet-stream"));
            for (String h : headers) assertFalse(h.startsWith("authorization:") || h.startsWith("transfer-encoding:"));
            byte[] block = new byte[pattern.length];
            for (long offset = 0; offset < length; offset += block.length) {
                int count = 0;
                while (count < block.length) {
                    int n = in.read(block, count, block.length - count);
                    if (n < 0) throw new IOException("truncated body");
                    count += n;
                }
                assertTrue(Arrays.equals(pattern, block));
                Thread.sleep(4);
            }
            peer.getOutputStream().write(("HTTP/1.1 200 OK\r\nContent-Length: 0\r\nETag: \"stored\"\r\n"
                    + "Connection: close\r\n\r\n").getBytes(StandardCharsets.US_ASCII));
        }
    }

    @Test public void streamsOnePutBeyondSmallObjectLimit() throws Exception {
        File generated = files.newFile("普通文件.bin");
        byte[] pattern = new byte[32768];
        for (int i = 0; i < pattern.length; ++i) pattern[i] = (byte) (i * 19 + 1);
        try (FileOutputStream out = new FileOutputStream(generated)) {
            for (int i = 0; i < 288; i++) out.write(pattern);
        }
        String path = "/bucket/a%2Bb?x=first&x=second&signature=a%2Fb%3D";
        ExecutorService receiver = Executors.newSingleThreadExecutor();
        try (ServerSocket server = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"));
             AndroidSource source = open(generated)) {
            server.setSoTimeout(15000);
            Future<Void> received = receiver.submit(() -> {
                receive(server, path, source.length, pattern);
                return null;
            });
            List<S3Transfer.Progress> events = new ArrayList<>();
            List<String> states = new ArrayList<>();
            String url = "http://127.0.0.1:" + server.getLocalPort() + path;
            S3Transfer.Progress result = S3Transfer.uploadByUrl(url, source.fd(),
                    Collections.singletonMap("Content-Type", "application/octet-stream"), options("direct"),
                    events::add, states::add);
            received.get(15, TimeUnit.SECONDS);
            assertEquals(Arrays.asList("running", "completed"), states);
            assertEquals("\"stored\"", result.etag);
            assertEquals(source.length, result.totalBytes);
            assertEquals(source.length, result.confirmedBytes);
            assertTrue(result.completed);
            assertEquals(0, events.get(0).transferredBytes);
            assertTrue(events.get(events.size() - 1).completed);
            assertTrue(events.stream().anyMatch(p -> p.transferredBytes > 0 && !p.completed && p.confirmedBytes == 0));
            assertEquals(0, S3Transfer.stats().running);
            assertEquals(0, TransferStore.unfinished(files.getRoot().getCanonicalPath(), "direct").length);
        } finally {
            receiver.shutdownNow();
        }
    }
}
