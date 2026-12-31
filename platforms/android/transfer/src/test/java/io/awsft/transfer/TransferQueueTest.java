package io.awsft.transfer;

import org.junit.Test;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.Assert.*;

/** 只验证进入 JNI 前的队列行为。测试机不需要 Android 动态库。 */
public final class TransferQueueTest {
    private static void expectFailure(Future<?> result, String code) {
        assertTrue(result.isDone());
        assertFalse(result.isCancelled());
        ExecutionException failure = assertThrows(ExecutionException.class, result::get);
        assertTrue(failure.getCause() instanceof IllegalStateException);
        assertEquals(code, failure.getCause().getMessage());
        assertNull(failure.getCause().getCause());
    }

    @Test public void downloadAndUploadPartLimitsAreIndependent() {
        long min = 256 * 1024L, uploadMin = 5 * 1024 * 1024L, max = 8 * 1024 * 1024L;
        assertFalse(S3Transfer.Options.acceptsPartBytes(min - 1, false));
        assertTrue(S3Transfer.Options.acceptsPartBytes(min, false));
        assertTrue(S3Transfer.Options.acceptsPartBytes(min + 1, false));
        assertFalse(S3Transfer.Options.acceptsPartBytes(min, true));
        assertFalse(S3Transfer.Options.acceptsPartBytes(uploadMin - 1, true));
        assertTrue(S3Transfer.Options.acceptsPartBytes(uploadMin, true));
        for (boolean upload : new boolean[]{false, true}) {
            assertTrue(S3Transfer.Options.acceptsPartBytes(max, upload));
            assertFalse(S3Transfer.Options.acceptsPartBytes(max + 1, upload));
        }
    }

    @Test public void invalidInputCannotStartWorkOrInvokeHost() throws Exception {
        TransferQueue queue = new TransferQueue();
        AtomicInteger callbacks = new AtomicInteger();
        TransferQueue.Renew renew = () -> { callbacks.incrementAndGet(); return null; };
        TransferQueue.Listener listener = sample -> callbacks.incrementAndGet();
        try {
            expectFailure(queue.upload(null, -1, null, renew, listener), "FT_INVALID");
            expectFailure(queue.download(null, "sample", null, renew, listener), "FT_INVALID");
            assertFalse(queue.cancelQueued("directory", "scope", "unsubmitted"));
            assertEquals(0, callbacks.get());
        } finally {
            queue.close().get(2, TimeUnit.SECONDS);
        }
    }

    @Test public void closedQueueRejectsNewWorkBeforeAnyDiskAccess() throws Exception {
        TransferQueue queue = new TransferQueue();
        Future<Void> drained = queue.close();
        assertFalse(drained.cancel(true));
        assertNull(drained.get(2, TimeUnit.SECONDS));
        assertSame(drained, queue.close());
        expectFailure(queue.upload(null, -1, null, null, null), "FT_CLOSED");
        expectFailure(queue.download(null, null, null, null, null), "FT_CLOSED");
        IllegalStateException failure = assertThrows(IllegalStateException.class,
                () -> queue.recoverable(null, null));
        assertEquals("FT_CLOSED", failure.getMessage());
    }

    @Test public void concurrentCloseUsesOneDrainAndCannotReopen() throws Exception {
        TransferQueue queue = new TransferQueue();
        ExecutorService callers = Executors.newFixedThreadPool(4);
        CountDownLatch ready = new CountDownLatch(4);
        CountDownLatch go = new CountDownLatch(1);
        List<Future<Future<Void>>> requests = new ArrayList<>();
        try {
            for (int i = 0; i < 4; ++i) {
                requests.add(callers.submit(() -> {
                    ready.countDown();
                    go.await();
                    Future<Void> closed = queue.close();
                    expectFailure(queue.upload(null, -1, null, null, null), "FT_CLOSED");
                    return closed;
                }));
            }
            assertTrue(ready.await(5, TimeUnit.SECONDS));
            go.countDown();
            Future<Void> first = requests.get(0).get(5, TimeUnit.SECONDS);
            for (Future<Future<Void>> request : requests) assertSame(first, request.get(5, TimeUnit.SECONDS));
            assertSame(first, queue.close());
            assertTrue(first.isDone());
        } finally {
            go.countDown();
            callers.shutdownNow();
            queue.close();
        }
    }
}
