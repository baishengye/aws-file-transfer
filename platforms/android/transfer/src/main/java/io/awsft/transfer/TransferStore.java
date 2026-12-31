package io.awsft.transfer;

import java.nio.ByteBuffer;
import java.nio.CharBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;

/**
 * 查询和控制 SDK 的私有任务库。所有方法同步访问磁盘，请在工作线程执行。
 * 每次调用都使用原任务的私有目录绝对路径和账号作用域，不能将凭证放入标识。
 * 同一任务的操作应串行执行。失败抛出 IllegalStateException，消息为固定的 FT_* 错误码。
 */
public final class TransferStore {
    static {
        System.loadLibrary("awsft");
    }

    private TransferStore() {}

    /** 执行意图，数值与 file_transfer.h 一致。 */
    public static final int RUN = 0, PAUSE = 1, CANCEL = 2;
    /** 持久化阶段。进入 FINALIZING 后，先核实合并或发布结果。 */
    public static final int ACTIVE = 0, FINALIZING = 1, SUCCEEDED = 2;
    /** 任务方向。 */
    public static final int UPLOAD = 0, DOWNLOAD = 1;
    private static final int ACKNOWLEDGE = 3;

    /** 一次查询得到的不可变快照，关闭原生句柄后仍可使用。 */
    public static final class Snapshot {
        /** 当前作用域内的任务标识。 */
        public final String taskId;
        /** 成功时为上传 ETag 或下载文件名，未成功时为空字符串。 */
        public final String resultId;
        /** 文件总字节数。 */
        public final long totalBytes;
        /** 已提交区间的字节总数，可能不连续。 */
        public final long confirmedBytes;
        /** RUN、PAUSE 或 CANCEL。 */
        public final int intent;
        /** ACTIVE、FINALIZING 或 SUCCEEDED。 */
        public final int phase;
        /** UPLOAD 或 DOWNLOAD。 */
        public final int direction;
        /** 成功结果是否尚待宿主确认。 */
        public final boolean pendingAck;

        private Snapshot(String id, String result, long[] fields) {
            taskId = id;
            resultId = result;
            totalBytes = fields[0];
            confirmedBytes = fields[1];
            intent = (int) fields[2];
            phase = (int) fields[3];
            direction = (int) fields[4];
            pendingAck = fields[5] != 0;
        }
    }

    /** 查询单个任务，缺失时抛出消息为 FT_NOT_FOUND 的异常。 */
    public static Snapshot get(String directory, String scope, String taskId) {
        long[] fields = new long[6];
        byte[] result = nativeGet(encode(directory, 4095), encode(scope, 100), encode(taskId, 255), fields);
        return new Snapshot(taskId, decode(result), fields);
    }

    /** 暂停新分片派发，保留断点。已发出的请求可能仍在执行。 */
    public static void pause(String directory, String scope, String taskId) {
        change(directory, scope, taskId, PAUSE);
    }

    /** 恢复执行意图。宿主需重新打开源文件、获取临时凭证并再次调用传输接口。 */
    public static void resume(String directory, String scope, String taskId) {
        change(directory, scope, taskId, RUN);
    }

    /** 不可逆地取消任务。等待在途传输退出后另行清理上传会话或下载临时文件。 */
    public static void cancel(String directory, String scope, String taskId) {
        change(directory, scope, taskId, CANCEL);
    }

    /** 宿主处理成功结果后确认，可重复调用。确认后仍能查询已保存的结果。 */
    public static void acknowledge(String directory, String scope, String taskId) {
        change(directory, scope, taskId, ACKNOWLEDGE);
    }

    /** 列出未完成任务，可能包含暂停、待核实或待清理的任务。请查询快照后再决定是否恢复。 */
    public static String[] unfinished(String directory, String scope) {
        return list(directory, scope, false);
    }

    /** 列出尚待宿主确认的成功任务，进程重启后也可查询。 */
    public static String[] pending(String directory, String scope) {
        return list(directory, scope, true);
    }

    /** 一条待办。可在任务首次执行前存在，不含文件地址、远端对象或临时授权。 */
    public static final class QueueRecord {
        public final String taskId;
        public final int direction;
        public final boolean paused;

        private QueueRecord(byte[] id, int direction, boolean paused) {
            this.taskId = decode(id);
            this.direction = direction;
            this.paused = paused;
        }
    }

    /** 按登记顺序查询等待、执行中及暂停的待办任务。 */
    public static QueueRecord[] queueList(String directory, String scope) {
        return nativeQueueList(encode(directory, 4095), encode(scope, 100));
    }

    /** 先登记再排队。重复的 taskId 返回 FT_BUSY。 */
    public static void queueAdd(String directory, String scope, String taskId, int direction, boolean paused) {
        nativeQueueChange(encode(directory, 4095), encode(scope, 100), encode(taskId, 255), 0, direction, paused);
    }

    /** 只更新待办日志。已启动的传输还需通过 pause 和 resume 更新分片任务的执行意图。 */
    public static void queuePause(String directory, String scope, String taskId, boolean paused) {
        nativeQueueChange(encode(directory, 4095), encode(scope, 100), encode(taskId, 255), 1, 0, paused);
    }

    /** 幂等移除待办，不删除断点也不确认成功结果。 */
    public static void queueRemove(String directory, String scope, String taskId) {
        nativeQueueChange(encode(directory, 4095), encode(scope, 100), encode(taskId, 255), 2, 0, false);
    }

    private static void change(String directory, String scope, String taskId, int operation) {
        nativeChange(encode(directory, 4095), encode(scope, 100), encode(taskId, 255), operation);
    }

    private static String[] list(String directory, String scope, boolean pending) {
        byte[][] ids = nativeList(encode(directory, 4095), encode(scope, 100), pending);
        String[] result = new String[ids.length];
        for (int i = 0; i < ids.length; ++i) result[i] = decode(ids[i]);
        return result;
    }

    // JNI 的 Modified UTF-8 与数据库的标准 UTF-8 对补充平面字符编码不同。
    // 使用严格编码器拒绝未配对代理项，避免无效的标识被静默替换成同一个字符。
    private static byte[] encode(String value, int limit) {
        if (value == null || value.isEmpty() || value.length() > limit || value.indexOf('\0') >= 0) {
            throw new IllegalStateException("FT_INVALID");
        }
        try {
            ByteBuffer bytes = StandardCharsets.UTF_8.newEncoder().encode(CharBuffer.wrap(value));
            if (bytes.remaining() > limit) throw new IllegalStateException("FT_INVALID");
            byte[] result = new byte[bytes.remaining()];
            bytes.get(result);
            return result;
        } catch (CharacterCodingException invalid) {
            throw new IllegalStateException("FT_INVALID");
        }
    }

    private static String decode(byte[] bytes) {
        try {
            return StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(bytes)).toString();
        } catch (CharacterCodingException invalid) {
            throw new IllegalStateException("FT_STORAGE_ERROR");
        }
    }

    private static native QueueRecord[] nativeQueueList(byte[] directory, byte[] scope);
    private static native void nativeQueueChange(byte[] directory, byte[] scope, byte[] taskId, int action,
                                                 int direction, boolean paused);
    private static native byte[] nativeGet(byte[] directory, byte[] scope, byte[] taskId, long[] fields);
    private static native void nativeChange(byte[] directory, byte[] scope, byte[] taskId, int operation);
    private static native byte[][] nativeList(byte[] directory, byte[] scope, boolean pending);
}
