package io.awsft.probe;

import java.util.Locale;

/** 仅在主线程修改的界面数据。状态决定可按下的按钮，避免重复提交及未上传就下载。 */
final class TransferPanel {
    enum Stage {
        EMPTY, PREPARING, READY, CHECK_SOURCE, CONNECTING, CHECK_UPLOAD, UNCERTAIN, UPLOADING, MERGING, UPLOADED,
        DOWNLOADING, PUBLISHING, VERIFYING, VERIFIED, RESETTING,
        PICK_FAILED, SOURCE_FAILED, UPLOAD_FAILED, DOWNLOAD_FAILED, VERIFY_FAILED, CLEANUP_FAILED
    }

    Stage stage = Stage.EMPTY;
    String name;
    long total, confirmed;
    Double speed;
    Long seconds;
    int note;
    private boolean play = true;

    boolean usePlay() {
        return play;
    }

    // 选文件之前确定唯一目的地。进度更新、失败重试、旋转及返回前台都不能改变它。
    boolean canSwitch() {
        return stage == Stage.EMPTY || stage == Stage.PICK_FAILED;
    }

    void selectPlay(boolean enabled) {
        if (canSwitch()) play = enabled;
    }

    boolean canPick() {
        return stage == Stage.EMPTY || stage == Stage.READY || stage == Stage.PICK_FAILED ||
                stage == Stage.VERIFIED;
    }

    boolean canUpload() {
        return stage == Stage.READY || stage == Stage.UPLOAD_FAILED || stage == Stage.UNCERTAIN;
    }

    boolean canDownload() {
        return stage == Stage.UPLOADED || stage == Stage.DOWNLOAD_FAILED;
    }

    boolean canReset() {
        return canUpload() || canDownload() || stage == Stage.VERIFY_FAILED || stage == Stage.SOURCE_FAILED ||
                stage == Stage.CLEANUP_FAILED || stage == Stage.VERIFIED;
    }

    boolean busy() {
        return !canPick() && !canReset();
    }

    void start(Stage value) {
        stage = value;
        confirmed = 0;
        speed = null;
        seconds = null;
        if (value == Stage.PREPARING || value == Stage.EMPTY) {
            name = null;
            total = 0;
        }
    }

    void progress(boolean upload, long bytes, Double rate, Long eta) {
        // 回调是累计确认量，恢复时可复用之前的分片。即便已全部确认，仍需等待 SDK 完成。
        confirmed = bytes;
        speed = rate;
        seconds = eta;
        if (bytes == total) stage = upload ? Stage.MERGING : Stage.PUBLISHING;
        else stage = upload ? Stage.UPLOADING : Stage.DOWNLOADING;
    }

    int permille() {
        return total > 0 ? (int) (confirmed * 1000 / total) : 0;
    }

    /** 使用二进制单位，保证与 SDK 的分片配置一致。 */
    static String size(double bytes) {
        String[] units = {"B", "KiB", "MiB", "GiB"};
        int i = 0;
        while (bytes >= 1024 && i < units.length - 1) {
            bytes /= 1024;
            i++;
        }
        return String.format(Locale.getDefault(), bytes == Math.rint(bytes) ? "%.0f %s" : "%.2f %s", bytes, units[i]);
    }

    // 文件名来自外部提供者，仅展示单行名称。省略路径、控制符和双向控制字符。
    static String displayName(String raw, String fallback) {
        if (raw == null || raw.contains("://") || raw.contains("?")) return fallback;
        String value = raw.substring(1 + Math.max(raw.lastIndexOf('/'), raw.lastIndexOf('\\')))
                .replaceAll("[\\p{Cc}\\p{Cf}\\p{Zl}\\p{Zp}]", "").trim();
        return value.isEmpty() || value.length() > 256 ? fallback : value;
    }
}
