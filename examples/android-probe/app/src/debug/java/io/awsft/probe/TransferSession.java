package io.awsft.probe;

import android.content.Context;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;

import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

import static io.awsft.probe.TransferPanel.Stage;

/**
 * 持有当前验证任务。配置变化时只替换界面订阅者，不重新打开选择器或再次提交任务。
 * 主线程只改界面状态，文件、授权和 SDK 操作统一排到同一个后台执行器。
 */
final class TransferSession {
    final TransferPanel panel = new TransferPanel();
    private final Context app;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private ManualTransfer item;
    private Runnable render;
    boolean picking;

    TransferSession(Context app) {
        this.app = app;
        panel.note = serviceHelp();
        worker.execute(() -> ManualTransfer.pruneCache(app));
    }

    private int serviceHelp() {
        return panel.usePlay() ? R.string.play_help : R.string.service_help;
    }

    void selectPlay(boolean play) {
        if (!picking && panel.canSwitch()) {
            panel.selectPlay(play);
            state(Stage.EMPTY, serviceHelp());
        }
    }

    void observe(Runnable listener) {
        render = listener;
        update();
    }

    private void update() {
        if (render != null) render.run();
    }

    private void state(Stage stage, int note) {
        panel.stage = stage;
        panel.note = note;
        update();
    }

    void prepare(Uri uri, boolean sample) {
        if (picking || !panel.canPick()) return;
        // 在主线程捕获当前目的地，此后重试、续签和删除始终由同一轮次处理。
        boolean play = panel.usePlay();
        panel.start(Stage.PREPARING);
        state(Stage.PREPARING, R.string.hash_help);
        worker.execute(() -> {
            if (item != null) item.cleanup();
            item = null;
            try {
                ManualTransfer ready = new ManualTransfer(app, uri, sample, play);
                item = ready;
                main.post(() -> {
                    panel.name = ready.name;
                    panel.total = ready.length;
                    state(Stage.READY, serviceHelp());
                });
            } catch (Exception | LinkageError failure) {
                int reason = failure instanceof IllegalArgumentException && "size".equals(failure.getMessage())
                        ? R.string.size_failed : sample ? R.string.sample_failed : R.string.picker_failed;
                main.post(() -> state(Stage.PICK_FAILED, reason));
            }
        });
    }

    void start(boolean upload) {
        if (picking || !(upload ? panel.canUpload() : panel.canDownload())) return;
        boolean verifyOnly = panel.stage == Stage.UNCERTAIN;
        panel.start(upload ? Stage.CHECK_SOURCE : Stage.CONNECTING);
        state(panel.stage, upload ? R.string.hash_help : serviceHelp());
        worker.execute(() -> {
            if (upload) {
                try {
                    item.checkSource();
                } catch (Exception | LinkageError error) {
                    main.post(() -> state(Stage.SOURCE_FAILED, R.string.source_failed));
                    return;
                }
                main.post(() -> state(Stage.CONNECTING, serviceHelp()));
            }
            try {
                item.transfer(upload, verifyOnly,
                        () -> main.post(() -> state(verifyOnly ? Stage.CHECK_UPLOAD :
                                upload ? Stage.UPLOADING : Stage.DOWNLOADING,
                                verifyOnly ? R.string.hash_help : R.string.part_help)),
                        sample -> main.post(() -> {
                            panel.progress(upload, sample.progress.transferredBytes, sample.progress.confirmedBytes,
                                    sample.bytesPerSecond, sample.remainingSeconds);
                            update();
                        }));
            } catch (Exception | LinkageError error) {
                // 仅匹配公开 SDK 错误码，禁止回显服务端内容、凭证、系统路径及 URI。
                Throwable cause = error instanceof ExecutionException ? error.getCause() : error;
                boolean uncertain = verifyOnly || (upload && cause != null && "FT_UNCERTAIN".equals(cause.getMessage()));
                boolean changed = cause != null && "FT_CHANGED".equals(cause.getMessage());
                main.post(() -> {
                    // 失败退出时清除尚未确认的在途字节及速度，避免把失效的读数当作断点。
                    panel.transferred = panel.confirmed;
                    panel.speed = null;
                    panel.seconds = null;
                    if (uncertain) state(Stage.UNCERTAIN, R.string.uncertain_help);
                    else if (changed) state(Stage.SOURCE_FAILED, R.string.changed);
                    else {
                        boolean connecting = panel.stage == Stage.CONNECTING;
                        int note = panel.usePlay()
                                ? (connecting ? R.string.play_connection_failed : R.string.play_transfer_failed)
                                : (connecting ? R.string.connection_failed : R.string.transfer_failed);
                        state(upload ? Stage.UPLOAD_FAILED : Stage.DOWNLOAD_FAILED, note);
                    }
                });
                return;
            }
            main.post(() -> {
                panel.transferred = panel.confirmed = panel.total;
                panel.seconds = 0L;
                state(upload ? Stage.UPLOADED : Stage.VERIFYING,
                        upload ? R.string.download_help : R.string.hash_help);
            });
            if (!upload) verifyAndClear();
        });
    }

    private void verifyAndClear() {
        try {
            item.verify();
        } catch (Exception | LinkageError failure) {
            main.post(() -> state(Stage.VERIFY_FAILED, R.string.verify_failed));
            return;
        }
        main.post(() -> state(Stage.RESETTING, R.string.cleaning_help));
        boolean ok = item.cleanup();
        if (ok) item = null;
        main.post(() -> {
            int note = panel.usePlay()
                    ? (ok ? R.string.play_verified : R.string.play_verified_cleanup_failed)
                    : (ok ? R.string.verified_help : R.string.verified_cleanup_failed);
            state(ok ? Stage.VERIFIED : Stage.CLEANUP_FAILED, note);
        });
    }

    void reset() {
        if (picking || !panel.canReset()) return;
        boolean play = panel.usePlay();
        state(Stage.RESETTING, R.string.cleaning_help);
        worker.execute(() -> {
            boolean ok = item == null || item.cleanup();
            if (!ok && play) {
                main.post(() -> state(Stage.CLEANUP_FAILED, R.string.play_cleanup_failed));
                return;
            }
            item = null;
            main.post(() -> {
                panel.start(Stage.EMPTY);
                state(Stage.EMPTY, ok ? R.string.reset_done : R.string.cleanup_warning);
            });
        });
    }

    void close() {
        // 等原生调用及回调完成后再释放描述符。应用返回桌面不会触发上传。
        worker.execute(() -> {
            if (item != null) item.cleanup();
            item = null;
        });
        worker.shutdown();
    }
}
