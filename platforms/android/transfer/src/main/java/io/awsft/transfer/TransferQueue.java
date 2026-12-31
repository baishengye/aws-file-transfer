package io.awsft.transfer;

import io.awsft.transfer.S3Transfer.Options;
import io.awsft.transfer.S3Transfer.Progress;
import io.awsft.transfer.S3Transfer.Target;
import io.awsft.transfer.TransferStore.Snapshot;

import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

/**
 * 线程安全的分片传输队列。每个实例有两个分片并发名额，按任务的 concurrency 占用，
 * 严格按入队顺序分配，队首需要两个名额时后面的任务不能插队。仅支持 maxParts 为 0 的任务。
 * 等待项只保存在内存中，退出进程后由宿主重新提交。已有断点可通过 recoverable 查询。
 *
 * <p>重复提交同一目录、scope 和 taskId 返回 FT_BUSY，关闭后提交返回 FT_CLOSED。
 * 传输错误通过 Future.get() 抛出的 ExecutionException 的 cause 获取固定 FT_ 错误码。
 * 切勿在主线程或队列回调内等待 Future。使用结束后请调用 close 释放工作线程。
 */
public final class TransferQueue {
    /** 只在收到 FT_EXPIRED 时调用一次。宿主负责控制续签超时，返回同一目标的新授权。 */
    @FunctionalInterface
    public interface Renew {
        Target renew() throws Exception;
    }

    /** 回调运行在本次传输的工作线程。多个并行任务可在不同线程上同时通知宿主。 */
    @FunctionalInterface
    public interface Listener {
        void onProgress(Sample sample);
    }

    /** 单个任务的一次不可变进度快照。 */
    public static final class Sample {
        /** 含在途数据和断点的进度快照。完成状态始终以 progress.completed 为准。 */
        public final Progress progress;
        /** 本次起点之后的实时字节增量除以经过的秒数。回退时重新计时，尚无有效采样时为 null。 */
        public final Double bytesPerSecond;
        /** 按平均速度估计的剩余秒数，向上取整。无法估算或等待发布时为 null，完成时为 0。 */
        public final Long remainingSeconds;

        private Sample(Progress value, Double speed) {
            progress = value;
            bytesPerSecond = speed;
            long left = value.totalBytes - value.transferredBytes;
            if (value.completed) remainingSeconds = 0L;
            else if (speed != null && left > 0) remainingSeconds = (long) Math.ceil(left / speed);
            else remainingSeconds = null;
        }
    }

    private final ExecutorService workers = Executors.newFixedThreadPool(2);
    private final ArrayDeque<Entry> waiting = new ArrayDeque<>();
    private final Map<List<String>, Entry> accepted = new HashMap<>();
    private final Ticket<Void> drained = new Ticket<>();
    private int available = 2;
    private int scans;
    private volatile boolean closing;

    /**
     * 排队上传或从断点恢复。宿主保持 fd 可读且文件不变，直到 Future 完成，包含等待和续签期间。
     * renew 和 listener 均可为空，未提供 renew 时过期错误直接交还给宿主。
     */
    public Future<Progress> upload(Target target, int fd, Options options, Renew renew, Listener listener) {
        return enqueue(target, options, renew, listener,
                (current, meter) -> S3Transfer.upload(current, fd, options, meter));
    }

    /**
     * 排队下载或从断点恢复。destination 为私有目录内的目标文件名。仅当成功发布后文件才可见。
     * renew 和 listener 均可为空。
     */
    public Future<Progress> download(Target target, String destination, Options options, Renew renew, Listener listener) {
        return enqueue(target, options, renew, listener,
                (current, meter) -> S3Transfer.download(current, destination, options, meter));
    }

    /**
     * 仅撤回未分配并发名额的任务，效果与其 Future.cancel(false) 相同。被撤回的 Future.get()
     * 抛出 CancellationException。已启动或不存在时返回 false。已持久化任务的意图不会因此改变。
     */
    public synchronized boolean cancelQueued(String directory, String scope, String taskId) {
        Entry entry = accepted.get(Arrays.asList(directory, scope, taskId));
        return entry != null && entry.cancel(false);
    }

    /**
     * 同步查询指定账号可继续的任务，请在工作线程执行。跳过已排队或正在执行的任务、
     * 暂停、取消、成功和等待核实合并结果的上传。等待发布的下载可继续。
     * 宿主重新取得授权和文件后，用原任务标识再次提交。查询本身不改变任务意图。
     */
    public Snapshot[] recoverable(String directory, String scope) {
        synchronized (this) {
            requireOpen();
            ++scans;
        }
        try {
            List<Snapshot> rows = new ArrayList<>();
            for (String id : TransferStore.unfinished(directory, scope)) {
                synchronized (this) {
                    requireOpen();
                    if (accepted.containsKey(Arrays.asList(directory, scope, id))) continue;
                }
                Snapshot row = TransferStore.get(directory, scope, id);
                if (row.intent == TransferStore.RUN && !row.pendingAck &&
                        (row.phase == TransferStore.ACTIVE ||
                         (row.phase == TransferStore.FINALIZING && row.direction == TransferStore.DOWNLOAD))) {
                    rows.add(row);
                }
            }
            synchronized (this) {
                requireOpen();
                // 查询其他快照时，先前的候选任务可能已被提交。
                rows.removeIf(row -> accepted.containsKey(Arrays.asList(directory, scope, row.taskId)));
                return rows.toArray(new Snapshot[0]);
            }
        } finally {
            synchronized (this) {
                --scans;
                signalDrain();
            }
        }
    }

    /**
     * 停止接收新任务，等待项以 FT_CLOSED 结束。允许已进入的原生调用完成，不再发起续签或重试。
     * 返回同一个不可取消的 Future，所有在途传输、回调与查询离开后完成。
     */
    public synchronized Future<Void> close() {
        if (!closing) {
            closing = true;
            while (!waiting.isEmpty()) {
                Entry entry = waiting.removeFirst();
                accepted.remove(entry.key);
                entry.work = null;
                entry.result.completeExceptionally(error("FT_CLOSED"));
            }
            workers.shutdown();
            signalDrain();
        }
        return drained;
    }

    private static IllegalStateException error(String code) {
        return new IllegalStateException(code);
    }

    private void requireOpen() {
        if (closing) throw error("FT_CLOSED");
    }

    // 对外仅暴露 Future 的等待与状态查询能力，避免外部提前完成任务或中断正处于原生调用的线程。
    private static class Ticket<V> implements Future<V> {
        final CompletableFuture<V> result = new CompletableFuture<>();
        @Override public boolean cancel(boolean interrupt) { return false; }
        @Override public boolean isCancelled() { return result.isCancelled(); }
        @Override public boolean isDone() { return result.isDone(); }
        @Override public V get() throws InterruptedException, ExecutionException { return result.get(); }
        @Override public V get(long timeout, TimeUnit unit)
                throws InterruptedException, ExecutionException, TimeoutException {
            return result.get(timeout, unit);
        }
    }

    private final class Entry extends Ticket<Progress> {
        final List<String> key;
        final int weight;
        java.util.function.Supplier<Progress> work;

        Entry(Options options, java.util.function.Supplier<Progress> work) {
            key = Arrays.asList(options.directory(), options.scope(), options.taskId());
            weight = options.concurrency();
            this.work = work;
        }

        @Override public boolean cancel(boolean interrupt) {
            synchronized (TransferQueue.this) {
                // 用入队对象本身匹配，旧 Future 不能撤回同一标识下的下一次提交。
                if (!waiting.remove(this)) return false;
                accepted.remove(key);
                work = null;
                result.cancel(false);
                dispatch();
                return true;
            }
        }
    }

    @FunctionalInterface
    private interface Attempt {
        Progress send(Target target, S3Transfer.Listener listener);
    }

    private synchronized Future<Progress> enqueue(Target target, Options options, Renew renew,
                                                   Listener listener, Attempt request) {
        if (closing || target == null || options == null || options.maxParts() != 0) {
            Ticket<Progress> failed = new Ticket<>();
            failed.result.completeExceptionally(error(closing ? "FT_CLOSED" : "FT_INVALID"));
            return failed;
        }
        Entry entry = new Entry(options, () -> perform(target, renew, listener, request));
        if (accepted.containsKey(entry.key)) {
            entry.work = null;
            entry.result.completeExceptionally(error("FT_BUSY"));
            return entry;
        }
        accepted.put(entry.key, entry);
        waiting.addLast(entry);
        dispatch();
        return entry;
    }

    // 在同一个锁内检查队首、预留名额并提交线程池。文件 I/O、网络、续签和进度监听均在锁外执行。
    private void dispatch() {
        while (!closing && !waiting.isEmpty() && waiting.getFirst().weight <= available) {
            Entry entry = waiting.removeFirst();
            available -= entry.weight;
            try {
                workers.execute(() -> run(entry));
            } catch (RuntimeException rejected) {
                available += entry.weight;
                accepted.remove(entry.key);
                entry.work = null;
                entry.result.completeExceptionally(error("FT_INTERNAL"));
            }
        }
    }

    private void run(Entry entry) {
        Progress value = null;
        Throwable failure = null;
        try {
            requireOpen();
            value = entry.work.get();
        } catch (Throwable thrown) {
            failure = thrown;
        }
        synchronized (this) {
            available += entry.weight;
            accepted.remove(entry.key);
            entry.work = null;
            if (failure == null) entry.result.complete(value);
            else entry.result.completeExceptionally(failure);
            dispatch();
            signalDrain();
        }
    }

    private void signalDrain() {
        if (closing && accepted.isEmpty() && scans == 0) drained.result.complete(null);
    }

    private Progress perform(Target original, Renew renew, Listener listener, Attempt request) {
        Meter meter = listener == null ? null : new Meter(listener);
        try {
            return request.send(original, meter);
        } catch (IllegalStateException first) {
            if (!"FT_EXPIRED".equals(first.getMessage()) || renew == null) throw first;
        }

        requireOpen();
        Target fresh;
        try {
            fresh = renew.renew();
        } catch (Exception failure) {
            // 宿主异常可能带有凭证，不保留异常消息或 cause。
            if (failure instanceof InterruptedException) Thread.currentThread().interrupt();
            throw error("FT_EXPIRED");
        }
        requireOpen();
        if (fresh == null) throw error("FT_EXPIRED");
        if (!original.sameResource(fresh)) throw error("FT_CHANGED");
        // 续签和第二次调用仍占用原并发名额。第二次过期不再循环。
        return request.send(fresh, meter);
    }

    private final class Meter implements S3Transfer.Listener {
        private final Listener listener;
        private long baseline, since;
        private long previous = -1, confirmed = -1;
        private boolean completed;

        Meter(Listener listener) { this.listener = listener; }

        @Override public void onProgress(Progress value) {
            long bytes = value.transferredBytes;
            // 整片字节已送出时，随后收到回执可能只改变 confirmedBytes。保留这次断点通知。
            if (closing || (bytes == previous && value.confirmedBytes == confirmed && value.completed == completed)) return;
            long now = System.nanoTime();
            if (previous < 0 || bytes < previous) {
                // 不把排队时长、断点或重新核验后失效的字节计入本次平均速度。
                baseline = bytes;
                since = now;
            }
            previous = bytes;
            confirmed = value.confirmedBytes;
            completed = value.completed;
            long elapsed = now - since;
            Double speed = elapsed > 0 && bytes > baseline ? (bytes - baseline) * 1e9 / elapsed : null;
            try {
                listener.onProgress(new Sample(value, speed));
            } catch (RuntimeException ignored) {
                // 单个观测者抛出异常不影响传输或后续通知。
            }
        }
    }
}
