package io.awsft.transfer;

import io.awsft.transfer.S3Transfer.Listener;
import io.awsft.transfer.S3Transfer.Options;
import io.awsft.transfer.S3Transfer.Progress;
import io.awsft.transfer.S3Transfer.Target;
import io.awsft.transfer.S3Transfer.Task;
import io.awsft.transfer.TransferStore.QueueRecord;
import io.awsft.transfer.TransferStore.Snapshot;

import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

/**
 * 带持久化待办的单个分片任务。创建时登记任务，start 入队，pause 后再次 start 即可恢复。
 * 创建、控制、恢复校验会访问磁盘，取消还可能清理远端会话，请在工作线程调用。
 * 只在内存中持有临时授权及借用的文件描述符。进程重启后通过 TransferStore.queueList 发现任务，
 * 宿主提供原文件、对象及新授权，传入 restore=true 接管。不会自动重新申请文件权限。
 */
public final class ManagedTask implements AutoCloseable {
    // 等待中的任务由共享调度器唤醒。仅获准后才投递到工作线程，空闲线程自动退出。
    private static final ThreadPoolExecutor WORKERS = new ThreadPoolExecutor(
            S3Transfer.MAX_CONCURRENT_FILES, S3Transfer.MAX_CONCURRENT_FILES, 30, TimeUnit.SECONDS,
            new LinkedBlockingQueue<>(), work -> {
                Thread thread = new Thread(work, "awsft-transfer");
                thread.setDaemon(true);
                return thread;
            });
    static { WORKERS.allowCoreThreadTimeOut(true); }

    private final Task task;
    private final Options options;
    private final String directory, scope, taskId;
    private final int direction, fd;
    private Target target;
    private Object round;
    private CompletableFuture<Void> firstProgress;
    private boolean executing, paused, canceled;

    /** 登记分片上传。宿主保持 fd 可读且内容不变，直到任务完成或关闭。 */
    public static ManagedTask upload(Target target, int fd, Options options, boolean restore) {
        if (fd < 0) throw error("FT_FILE_ERROR");
        return new ManagedTask(target, fd, null, options, restore);
    }

    /** 登记分段下载。destination 是任务目录下的单个文件名。 */
    public static ManagedTask download(Target target, String destination, Options options, boolean restore) {
        return new ManagedTask(target, -1, destination, options, restore);
    }

    private ManagedTask(Target target, int fd, String destination, Options options, boolean restore) {
        if (target == null || options == null || options.maxParts() != 0) throw error("FT_INVALID");
        this.target = target;
        this.fd = fd;
        this.options = options;
        directory = options.directory();
        scope = options.scope();
        taskId = options.taskId();
        direction = fd >= 0 ? TransferStore.UPLOAD : TransferStore.DOWNLOAD;
        task = fd >= 0 ? Task.claimUpload(options, target) : Task.claimDownload(options, destination);
        try {
            if (restore) {
                QueueRecord record = null;
                for (QueueRecord entry : TransferStore.queueList(directory, scope)) {
                    if (taskId.equals(entry.taskId)) { record = entry; break; }
                }
                if (record == null) throw error("FT_NOT_FOUND");
                if (record.direction != direction) throw error("FT_CONFLICT");
                paused = record.paused;
            }
            Snapshot snapshot = snapshot();
            if (snapshot != null) {
                if (snapshot.direction != direction || snapshot.phase == TransferStore.SUCCEEDED ||
                        snapshot.intent == TransferStore.CANCEL) throw error("FT_CONFLICT");
                if (snapshot.phase == TransferStore.FINALIZING && direction == TransferStore.UPLOAD) {
                    throw error("FT_UNCERTAIN");
                }
                paused |= snapshot.intent == TransferStore.PAUSE;
            }
            if (!restore) TransferStore.queueAdd(directory, scope, taskId, direction, paused);
            else if (paused) TransferStore.queuePause(directory, scope, taskId, true);
        } catch (RuntimeException | Error failure) {
            task.close();
            throw failure;
        }
    }

    /** 等待首个请求时可能还没有分片断点，此时只有待办日志。 */
    private Snapshot snapshot() {
        try {
            return TransferStore.get(directory, scope, taskId);
        } catch (IllegalStateException failure) {
            if (!"FT_NOT_FOUND".equals(failure.getMessage())) throw failure;
            return null;
        }
    }

    /** 授权过期后，允许在空闲或暂停期间更新同一目标的临时授权。 */
    public synchronized void renew(Target fresh) {
        requireOpen();
        if (round != null) throw error("FT_BUSY");
        if (fresh == null || !target.sameResource(fresh)) throw error("FT_CHANGED");
        target = fresh;
    }

    /** 启动或显式恢复。每次返回本轮结果，暂停或取消导致本轮以 FT_CONFLICT 结束。 */
    public synchronized CompletionStage<Progress> start(Listener listener) {
        requireOpen();
        if (round != null) throw error("FT_BUSY");
        if (canceled) throw error("FT_CONFLICT");
        if (paused) {
            Snapshot row = snapshot();
            if (row != null && row.intent == TransferStore.PAUSE) TransferStore.resume(directory, scope, taskId);
            TransferStore.queuePause(directory, scope, taskId, false);
            paused = false;
        }
        Object token = new Object();
        task.enqueue();
        round = token;
        try {
            CompletionStage<Progress> work = task.ready().handleAsync(
                    (ignored, error) -> run(token, listener, error), WORKERS);
            // 返回独立的观察阶段，调用方取消观察不能跳过名额归还和待办清理。
            return work.thenApply(value -> value);
        } catch (RuntimeException | Error failure) {
            round = null;
            task.finish();
            throw failure;
        }
    }

    private Progress run(Object token, Listener listener, Throwable admissionError) {
        CompletableFuture<Void> first = new CompletableFuture<>();
        synchronized (this) {
            // 暂停后可马上重新入队。迟到的就绪事件不能启动下一轮或归还其名额。
            if (round != token) throw error("FT_CONFLICT");
            executing = true;
            firstProgress = first;
        }
        Progress result = null;
        try {
            if (admissionError != null) throw error("FT_CONFLICT");
            Listener report = progress -> {
                // 首个进度在分片断点落盘之后、派发第一批分片之前触发。
                if (!first.isDone()) first.complete(null);
                if (listener != null) listener.onProgress(progress);
            };
            result = fd >= 0 ? task.upload(target, fd, report) : task.download(target, report);
            return result;
        } finally {
            try {
                synchronized (this) {
                    executing = false;
                    firstProgress = null;
                    round = null;
                    task.finish();
                    if (canceled) cleanCanceled();
                    else if (result != null && result.completed) complete();
                }
            } finally {
                // 鉴权、源文件或网络错误也可能在创建任务行之前提前结束。
                if (!first.isDone()) first.complete(null);
            }
        }
    }

    /**
     * 指纹计算等尚未建库的阶段自动等到首个进度或本轮退出再提交暂停意图。
     * 等待不占线程。其余阶段同步提交。返回值只确认控制操作，请另行等待本轮传输退出。
     */
    public CompletionStage<Void> pauseWhenReady() { return stopWhenReady(false); }

    /** 提交取消意图。与 pauseWhenReady 一样，可以紧接 start 调用，无需轮询。 */
    public CompletionStage<Void> cancelWhenReady() { return stopWhenReady(true); }

    private synchronized CompletionStage<Void> stopWhenReady(boolean discard) {
        Object token = round;
        CompletableFuture<Void> ready = executing ? firstProgress : CompletableFuture.completedFuture(null);
        return ready.thenRun(() -> {
            synchronized (this) {
                if (round != null && round != token) throw error("FT_CONFLICT");
                if (discard) cancel();
                else pause();
            }
        }).thenApply(value -> value);
    }

    /** 暂停并保留待办。若刚开始计算文件身份尚未建立断点，返回 FT_NOT_FOUND，可在首次进度后重试。 */
    public synchronized void pause() {
        requireOpen();
        if (canceled) throw error("FT_CONFLICT");
        Snapshot row = snapshot();
        if (row == null && executing) throw error("FT_NOT_FOUND");
        if (row != null && row.intent != TransferStore.PAUSE) TransferStore.pause(directory, scope, taskId);
        paused = true;
        withdrawIdle();
        TransferStore.queuePause(directory, scope, taskId, true);
    }

    /** 保存取消意图。正在执行时由本轮工作线程在传输退出后清理，空闲时会同步清理。 */
    public synchronized void cancel() {
        requireOpen();
        Snapshot row = snapshot();
        if (row == null && executing) throw error("FT_NOT_FOUND");
        if (row != null && row.intent != TransferStore.CANCEL) TransferStore.cancel(directory, scope, taskId);
        canceled = true;
        withdrawIdle();
        if (!executing) cleanCanceled();
    }

    private void withdrawIdle() {
        if (!executing && round != null) {
            round = null;
            task.finish();
        }
    }

    private void cleanCanceled() {
        if (snapshot() != null) S3Transfer.cleanup(target, options);
        complete();
    }

    private void complete() {
        TransferStore.queueRemove(directory, scope, taskId);
        close();
    }

    private void requireOpen() {
        if (target == null) throw error("FT_CLOSED");
    }

    private static IllegalStateException error(String code) {
        return new IllegalStateException(code);
    }

    /** 关闭实例，保留未完成待办。正在执行时返回 FT_BUSY，应先暂停并等待本轮退出。 */
    @Override public synchronized void close() {
        if (target == null) return;
        if (executing) throw error("FT_BUSY");
        withdrawIdle();
        task.close();
        target = null;
    }
}
