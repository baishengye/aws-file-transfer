package io.awsft.transfer;

import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * 独立的 S3 文件传输入口。请在宿主工作线程调用，所有操作和进度回调均同步执行。
 * 文件描述符由宿主打开并关闭，调用结束前应保持描述符有效、源文件内容稳定。
 * 仅接受可随机读写的完整普通文件，内容提供者返回的管道或子文件区间需由宿主另行处理。
 *
 * <p>参数或操作失败抛出 IllegalStateException，消息为固定 FT_ 错误码。
 * 凭证过期后由宿主重新获取临时授权，使用同一任务和对象继续。
 * 生产包只接受 HTTPS，调试包另支持带端口的本机回环 HTTP。
 */
public final class S3Transfer {
    static {
        System.loadLibrary("awsft");
    }

    private S3Transfer() {}

    /** 存储目标与一次临时授权。凭证仅在内存中使用，禁止写入持久化任务或日志。 */
    public static final class Target {
        private final byte[][] fields;
        private final long expiration;

        /**
         * @param endpoint 存储端点，仅含协议、主机和可选端口
         * @param region 签名区域
         * @param bucket 存储桶名
         * @param key 未预先转义的原始对象键，最多 1024 个 UTF-8 字节
         * @param access 临时访问密钥标识
         * @param secret 临时访问密钥
         * @param token 会话令牌
         * @param expirationUnixSeconds 授权到期时间，单位为 Unix 秒
         */
        public Target(String endpoint, String region, String bucket, String key, String access,
                      String secret, String token, long expirationUnixSeconds) {
            if (expirationUnixSeconds <= 0) throw invalid();
            this.fields = new byte[][] {
                utf8(endpoint, 270), utf8(region, 63), utf8(bucket, 63), utf8(key, 1024),
                utf8(access, 1024), utf8(secret, 4096), utf8(token, 65536)
            };
            this.expiration = expirationUnixSeconds;
        }

        // 续签只允许改变授权信息。按实际传给原生层的字节比较端点、区域、桶和对象键。
        boolean sameResource(Target other) {
            for (int i = 0; i < 4; ++i) {
                if (!Arrays.equals(fields[i], other.fields[i])) return false;
            }
            return true;
        }
    }

    /** 任务身份及本次传输预算。账号切换时须使用独立的 scope。 */
    public static final class Options {
        private final byte[][] fields;
        private final long partBytes;
        private final int concurrency;
        private final int maxParts;

        /**
         * @param directory 已创建的应用私有目录绝对路径，用于保存任务和下载文件
         * @param scope 隔离环境、租户和账号的非敏感标识
         * @param taskId 同一作用域内唯一的任务标识，恢复时保持不变
         * @param partBytes 每片字节数，下载 256 KiB 至 8 MiB，上传和上传核实 5 至 8 MiB，恢复时沿用原片长
         * @param concurrency 单任务并发数，1 或 2
         * @param maxParts 本次最多新传的片数，0 表示传输全部缺片
         */
        public Options(String directory, String scope, String taskId, long partBytes, int concurrency, int maxParts) {
            if (directory == null || !directory.startsWith("/") || !acceptsPartBytes(partBytes, false) ||
                    concurrency < 1 || concurrency > 2 ||
                    maxParts < 0 || maxParts > 10000) throw invalid();
            this.fields = new byte[][] {utf8(directory, 4095), utf8(scope, 100), utf8(taskId, 255)};
            this.partBytes = partBytes;
            this.concurrency = concurrency;
            this.maxParts = maxParts;
        }

        // 构造参数时尚无传输方向，实际进入 JNI 前再校验上传特有的最小片长。
        static boolean acceptsPartBytes(long bytes, boolean upload) {
            long minimum = upload ? 5L * 1024 * 1024 : 256L * 1024;
            return bytes >= minimum && bytes <= 8L * 1024 * 1024;
        }

        // 仅向同包调度器提供不可变值，避免暴露可写的 JNI 字节数组。
        String directory() { return new String(fields[0], StandardCharsets.UTF_8); }
        String scope() { return new String(fields[1], StandardCharsets.UTF_8); }
        String taskId() { return new String(fields[2], StandardCharsets.UTF_8); }
        int concurrency() { return concurrency; }
        int maxParts() { return maxParts; }
    }

    /** 整个小对象请求成功后的字节数、HTTP 状态码和带双引号的 ETag。 */
    public static final class Result {
        public final long bytes;
        public final int httpStatus;
        public final String etag;

        private Result(long bytes, int httpStatus, byte[] etag) {
            this.bytes = bytes;
            this.httpStatus = httpStatus;
            this.etag = new String(etag, StandardCharsets.UTF_8);
        }
    }

    /** 不可变的传输进度快照，字节数含已复用部分。 */
    public static final class Progress {
        /** 文件总字节数。 */
        public final long totalBytes;
        /** 已持久化回执的累计字节数，恢复任务时只复用核验通过的分片。 */
        public final long confirmedBytes;
        /**
         * 用于显示进度的累计字节数，已包含 confirmedBytes 和当前分片的在途数据。
         * 重试时在途部分可能回退。不能累加各次回调，也不能据此判断任务已成功。
         */
        public final long transferredBytes;
        /** 本次调用新增的已确认片数。 */
        public final int transferredParts;
        /** 本次调用复用的已确认片数。 */
        public final int reusedParts;
        /** 本次调用实测的并发请求峰值，尚未完成采样时为 0。 */
        public final int peakInFlight;
        /** 合并或发布且成功记录提交后才为 true。 */
        public final boolean completed;
        /** 成功后的对象版本标识，尚未完成时为空字符串。 */
        public final String etag;

        private Progress(long totalBytes, long confirmedBytes, long transferredBytes, int transferredParts,
                         int reusedParts, int peakInFlight, boolean completed, byte[] etag) {
            this.totalBytes = totalBytes;
            this.confirmedBytes = confirmedBytes;
            this.transferredBytes = transferredBytes;
            this.transferredParts = transferredParts;
            this.reusedParts = reusedParts;
            this.peakInFlight = peakInFlight;
            this.completed = completed;
            this.etag = new String(etag, StandardCharsets.UTF_8);
        }
    }

    /**
     * 分片传输中有字节变化时，约每 200 毫秒在调用工作线程报告一次进度。
     * 起点、分片确认和任务完成另行通知。请快速返回，界面更新应派发到主线程。
     */
    @FunctionalInterface
    public interface Listener {
        /** 同步异常不影响传输结果或后续进度，传输方法返回后不再回调。 */
        void onProgress(Progress progress);
    }

    /** 上传最多 8 MiB 的完整普通文件，支持空文件，不创建任务。 */
    public static Result put(Target target, int fd) {
        if (target == null) throw invalid();
        return nativeObject(target.fields, target.expiration, fd, false, null);
    }

    /**
     * 条件下载最多 8 MiB 的对象。fd 必须指向权限 0600 的新建空文件，禁止追加模式。
     * expectedETag 需保留双引号。调用失败时丢弃临时文件，成功后由宿主发布。
     */
    public static Result get(Target target, int fd, String expectedETag) {
        if (target == null) throw invalid();
        return nativeObject(target.fields, target.expiration, fd, true, utf8(expectedETag, 255));
    }

    /** 创建或继续分片上传。listener 可为 null。若返回 FT_UNCERTAIN，应先核实合并结果。 */
    public static Progress upload(Target target, int fd, Options options, Listener listener) {
        return transfer(UPLOAD, target, fd, null, options, listener);
    }

    /** 创建或继续分段下载。destination 是任务目录下的单个文件名，发布时拒绝覆盖。listener 可为 null。 */
    public static Progress download(Target target, String destination, Options options, Listener listener) {
        return transfer(DOWNLOAD, target, -1, utf8(destination, 255), options, listener);
    }

    /** 仅核实合并结果未知的上传。宿主先确认对象归属和独占写入权。逐段只读核对，不再发送合并请求。 */
    public static Progress verifyUpload(Target target, int fd, Options options) {
        return transfer(VERIFY, target, fd, null, options, null);
    }

    /** 持久化取消意图并等待传输退出后，清理远端上传会话或未发布的本地下载文件。可重复调用。 */
    public static void cleanup(Target target, Options options) {
        transfer(CLEANUP, target, -1, null, options, null);
    }

    private static final int UPLOAD = 1, DOWNLOAD = 2, VERIFY = 3, CLEANUP = 4;

    private static Progress transfer(int operation, Target target, int fd, byte[] destination,
                                     Options options, Listener listener) {
        if (target == null || options == null) throw invalid();
        boolean upload = operation == UPLOAD || operation == VERIFY;
        if (!Options.acceptsPartBytes(options.partBytes, upload)) throw invalid();
        return nativeParts(operation, target.fields, target.expiration, fd, destination, options.fields,
                options.partBytes, options.concurrency, options.maxParts, listener);
    }

    private static IllegalStateException invalid() {
        return new IllegalStateException("FT_INVALID");
    }

    // JNI 的修改版 UTF-8 与 S3 签名需要的标准 UTF-8 在补充平面字符上不兼容。
    // 在 Java 侧编码并拒绝 NUL 和孤立的代理项，避免 C 字符串截断或编码器静默替换对象键。
    private static byte[] utf8(String value, int limit) {
        if (value == null || value.isEmpty() || value.length() > limit) throw invalid();
        for (int i = 0; i < value.length();) {
            int cp = value.codePointAt(i);
            if (cp == 0 || (cp >= 0xd800 && cp <= 0xdfff)) throw invalid();
            i += Character.charCount(cp);
        }
        byte[] bytes = value.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > limit) throw invalid();
        return bytes;
    }

    private static native Result nativeObject(byte[][] target, long expiration, int fd,
                                              boolean download, byte[] expectedETag);
    private static native Progress nativeParts(int operation, byte[][] target, long expiration, int fd,
                                               byte[] destination, byte[][] options, long partBytes,
                                               int concurrency, int maxParts, Listener listener);
}
