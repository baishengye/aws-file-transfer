package io.awsft.probe;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.os.Bundle;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.ProgressBar;
import android.widget.RadioButton;
import android.widget.TextView;
import android.widget.Toast;

import static io.awsft.probe.TransferPanel.Stage;

/** 调试应用默认入口。只接受用户在系统选择器中返回的只读文件，忽略外部启动参数。 */
public final class MainActivity extends Activity {
    private static final int PICK_DOCUMENT = 1;
    private TransferSession session;
    private Button pick, generate, upload, download, reset, store;
    private RadioButton play, usb;
    private TextView route, privacy;
    private ProgressBar progress;
    private TextView name, size, stage, percent, bytes, speed, eta, note;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_main);
        play = findViewById(R.id.route_play);
        usb = findViewById(R.id.route_usb);
        route = findViewById(R.id.transfer_route);
        privacy = findViewById(R.id.privacy);
        pick = findViewById(R.id.pick_file);
        generate = findViewById(R.id.generate_sample);
        upload = findViewById(R.id.start_upload);
        download = findViewById(R.id.start_download);
        reset = findViewById(R.id.reset);
        store = findViewById(R.id.check_store);
        progress = findViewById(R.id.transfer_progress);
        name = findViewById(R.id.file_name);
        size = findViewById(R.id.file_size);
        stage = findViewById(R.id.transfer_stage);
        percent = findViewById(R.id.transfer_percent);
        bytes = findViewById(R.id.transfer_size);
        speed = findViewById(R.id.transfer_speed);
        eta = findViewById(R.id.transfer_eta);
        note = findViewById(R.id.transfer_note);

        session = (TransferSession) getLastNonConfigurationInstance();
        if (session == null) session = new TransferSession(getApplicationContext());
        play.setOnClickListener(v -> session.selectPlay(true));
        usb.setOnClickListener(v -> session.selectPlay(false));
        pick.setOnClickListener(v -> choose());
        generate.setOnClickListener(v -> session.prepare(null, true));
        upload.setOnClickListener(v -> session.start(true));
        download.setOnClickListener(v -> session.start(false));
        reset.setOnClickListener(v -> session.reset());
        store.setOnClickListener(v -> startActivity(new Intent(this, LocalStoreActivity.class)));
        session.observe(this::show);
    }

    private void choose() {
        if (!session.panel.canPick() || session.picking) return;
        session.picking = true;
        show();
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                .setType("*/*")
                .putExtra(Intent.EXTRA_LOCAL_ONLY, true);
        try {
            startActivityForResult(intent, PICK_DOCUMENT);
        } catch (ActivityNotFoundException | SecurityException failure) {
            session.picking = false;
            show();
            Toast.makeText(this, R.string.picker_failed, Toast.LENGTH_LONG).show();
        }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_DOCUMENT || !session.picking) return;
        session.picking = false;
        if (result == RESULT_OK && data != null && data.getData() != null) {
            // 只读取元数据和本地摘要。选择后仍需用户主动点击上传。
            session.prepare(data.getData(), false);
        } else show();
    }

    private void show() {
        TransferPanel ui = session.panel;
        boolean active = ui.busy();
        if (active) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // 单选按钮不自行恢复状态，以会话中锁定的服务为准，避免旋转后界面与实际目标不同。
        play.setChecked(ui.usePlay());
        usb.setChecked(!ui.usePlay());
        play.setEnabled(!session.picking && ui.canSwitch());
        usb.setEnabled(play.isEnabled());
        route.setText(ui.usePlay() ? R.string.play_route : R.string.transfer_route);
        privacy.setText(ui.usePlay() ? R.string.play_privacy : R.string.privacy);
        privacy.setTextColor(getColor(ui.usePlay() ? R.color.warning : R.color.secondary));
        pick.setEnabled(!session.picking && ui.canPick());
        generate.setEnabled(pick.isEnabled());
        upload.setEnabled(!session.picking && ui.canUpload());
        download.setEnabled(!session.picking && ui.canDownload());
        reset.setEnabled(!session.picking && ui.canReset());
        store.setEnabled(!session.picking && !active);
        upload.setText(ui.stage == Stage.UNCERTAIN ? R.string.check_upload :
                ui.stage == Stage.UPLOAD_FAILED ? R.string.retry_upload : R.string.start_upload);
        download.setText(ui.stage == Stage.DOWNLOAD_FAILED ? R.string.retry_download : R.string.start_download);
        name.setText(ui.name == null ? getString(R.string.no_file) : ui.name);
        size.setText(ui.total == 0 ? getString(R.string.pick_help) : TransferPanel.size(ui.total));
        stage.setText(ui.usePlay() && ui.stage == Stage.CONNECTING ? R.string.stage_connect_play : title(ui.stage));
        stage.setTextColor(getColor(ui.stage == Stage.VERIFIED || ui.stage == Stage.UPLOADED
                ? R.color.success : (ui.stage.name().endsWith("_FAILED") || ui.stage == Stage.UNCERTAIN)
                ? R.color.warning : R.color.ink));
        progress.setProgress(ui.permille());
        percent.setText(getString(R.string.transfer_percent, ui.permille() / 10));
        bytes.setText(ui.total == 0 ? getString(R.string.no_progress)
                : getString(R.string.transfer_bytes, TransferPanel.size(ui.transferred),
                        TransferPanel.size(ui.total), TransferPanel.size(ui.confirmed)));
        speed.setText(getString(R.string.transfer_speed, ui.speed == null ? getString(R.string.unknown_count)
                : getString(R.string.rate, TransferPanel.size(ui.speed))));
        eta.setText(getString(R.string.transfer_eta, ui.seconds == null ? getString(R.string.unknown_count)
                : getString(R.string.seconds, ui.seconds)));
        if (ui.usePlay() && ui.note == R.string.part_help
                && (ui.stage == Stage.DOWNLOADING || ui.stage == Stage.PUBLISHING)) {
            note.setText(getString(R.string.download_part_help, TransferPanel.size(PlayBucket.downloadBytes(ui.total))));
        } else note.setText(ui.note);
    }

    private static int title(Stage value) {
        switch (value) {
            case EMPTY: return R.string.stage_idle;
            case PREPARING: return R.string.stage_prepare;
            case READY: return R.string.stage_ready;
            case CONNECTING: return R.string.stage_connect;
            case CHECK_SOURCE: return R.string.stage_check_source;
            case CHECK_UPLOAD: return R.string.stage_check_upload;
            case UNCERTAIN: return R.string.stage_uncertain;
            case UPLOADING: return R.string.stage_up;
            case MERGING: return R.string.stage_merge;
            case UPLOADED: return R.string.stage_uploaded;
            case DOWNLOADING: return R.string.stage_down;
            case PUBLISHING: return R.string.stage_publish;
            case VERIFYING: return R.string.stage_verify;
            case VERIFIED: return R.string.stage_verified;
            case RESETTING: return R.string.stage_reset;
            case SOURCE_FAILED:
            case PICK_FAILED: return R.string.stage_fail_pick;
            case UPLOAD_FAILED: return R.string.stage_fail_upload;
            case DOWNLOAD_FAILED: return R.string.stage_fail_download;
            case VERIFY_FAILED: return R.string.stage_fail_verify;
            case CLEANUP_FAILED: return R.string.stage_fail_reset;
            default: throw new AssertionError();
        }
    }

    @Override public Object onRetainNonConfigurationInstance() {
        return session;
    }

    @Override protected void onDestroy() {
        session.observe(null);
        if (!isChangingConfigurations()) session.close();
        super.onDestroy();
    }
}
