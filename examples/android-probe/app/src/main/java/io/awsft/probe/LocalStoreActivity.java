package io.awsft.probe;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.widget.Button;
import android.widget.TextView;

import io.awsft.transfer.TransferStore;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** 独立的私有任务库自检页。无需连接电脑，不解析外部传入的任务参数。 */
public final class LocalStoreActivity extends Activity {
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private Button refresh;
    private TextView status, description, unfinished, pending;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        setContentView(R.layout.activity_store);
        TextView device = findViewById(R.id.device);
        device.setText(getString(R.string.device_api, Build.VERSION.SDK_INT));
        status = findViewById(R.id.status);
        description = findViewById(R.id.description);
        unfinished = findViewById(R.id.unfinished);
        pending = findViewById(R.id.pending);
        refresh = findViewById(R.id.refresh);
        refresh.setOnClickListener(view -> checkStore());
        checkStore();
    }

    private void checkStore() {
        refresh.setEnabled(false);
        status.setText(R.string.checking);
        description.setText(R.string.checking_detail);
        unfinished.setText(R.string.unknown_count);
        pending.setText(R.string.unknown_count);
        // 两次 JNI 调用均可能阻塞，包含首次加载原生库和 SQLite 初始化。
        worker.execute(() -> {
            LocalStoreCheck.Result result = LocalStoreCheck.run(getFilesDir(),
                    TransferStore::unfinished, TransferStore::pending);
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) show(result);
            });
        });
    }

    private void show(LocalStoreCheck.Result result) {
        if (result.unfinished >= 0) {
            unfinished.setText(getString(R.string.task_count, result.unfinished));
            pending.setText(getString(R.string.task_count, result.pending));
        }
        status.setText(result.status == LocalStoreCheck.Status.READY ? R.string.ready : R.string.failed);
        switch (result.status) {
            case READY: description.setText(R.string.ready_detail); break;
            case UNEXPECTED_TASKS: description.setText(R.string.unexpected_tasks); break;
            case DIRECTORY_FAILED: description.setText(R.string.directory_failed); break;
            case LIBRARY_FAILED: description.setText(R.string.library_failed); break;
            case QUERY_FAILED: description.setText(R.string.query_failed); break;
        }
        refresh.setEnabled(true);
    }

    @Override protected void onDestroy() {
        worker.shutdownNow();
        super.onDestroy();
    }
}
