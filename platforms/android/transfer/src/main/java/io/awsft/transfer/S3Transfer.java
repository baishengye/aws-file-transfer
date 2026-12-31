package io.awsft.transfer;

import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;

/**
 * 独立的 S3 文件传输入口。请在宿主工作线程调用，所有操作和进度回调均同步执行。
 * 文件描述符由宿主打开并关闭，调用结束前应保持描述符有效、源文件内容稳定。
 * 仅接受可随机读写的完整普通文件，内容提供者返回的管道或子文件区间需由宿主另行处理。
 *
 * <p>参数或操作失败抛出 IllegalStateException，消息为固定 FT_ 错误码。
 * 凭证过期后由宿主重新获取临时授权，使用同一任务和对象继续。
 * 端点支持 HTTP 和 HTTPS。建议使用 HTTPS，显式配置 HTTP 时文件和会话令牌将以明文传输。
 */
public final class S3Transfer {
    static {
        System.loadLibrary("awsft");
    }

    private S3Transfer() {}

    /** 全局文件数、上传文件数和下载文件数各自允许的最大值。 */
    public static final int MAX_CONCURRENT_FILES = 8;
    /** 每个任务允许的最大分片请求数。 */
    public static final int MAX_CONCURRENT_PARTS = 4;
    /** 所有分片任务合计允许的最大请求名额。 */
    public static final int MAX_CONCURRENT_REQUESTS = 32;

    /** 存储目标与一次临时授权。凭证仅在内存中使用，禁止写入持久化任务或日志。 */
    public static final class Target {
        private final byte[][] fields;
        private final long expiration;
        // 预签名 GET 与密钥签名互斥。URL 只交给下载 JNI，调度和数据库不会接收它。
        private final byte[] signedUrl, resourceId;
        private final boolean secureUrl;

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
            signedUrl = resourceId = null;
            secureUrl = false;
        }

        private Target(String url, String resourceId) {
            fields = null;
            expiration = 0;
            this.signedUrl = utf8(url, 32768);
            secureUrl = url.startsWith("https://");
            if (!secureUrl && !url.startsWith("http://")) throw invalid();
            this.resourceId = encodeResourceId(resourceId);
        }

        /**
         * 创建仅用于分段下载的预签名授权。直接传给 download、TransferQueue 或 ManagedTask。
         * @param url 服务端返回的完整 GET 地址，最多 32768 字节，不得解码、重排查询参数或写入持久化记录
         * @param resourceId 业务方为同一文件提供的稳定标识，续签时保持不变，最多 1024 个 UTF-8 字节，不含 URL 或换行
         */
        public static Target presigned(String url, String resourceId) {
            return new Target(url, resourceId);
        }

        // 续签只允许改变授权信息。按实际传给原生层的字节比较端点、区域、桶和对象键。
        boolean sameResource(Target other) {
            // 续签允许路径与主机改变，禁止 HTTPS 降级为 HTTP。文件版本由原生层在续传前校验。
            if (signedUrl != null || other.signedUrl != null)
                return (!secureUrl || other.secureUrl) && Arrays.equals(resourceId, other.resourceId);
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
         * @param concurrency 单任务请求的分片并发数，1 至 4，还受全局单文件和总请求上限约束
         * @param maxParts 本次最多新传的片数，0 表示传输全部缺片
         */
        public Options(String directory, String scope, String taskId, long partBytes, int concurrency, int maxParts) {
            if (directory == null || !directory.startsWith("/") || !acceptsPartBytes(partBytes, false) ||
                    concurrency < 1 || concurrency > MAX_CONCURRENT_PARTS ||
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

    /** 空闲时恢复默认预算，最多两个文件、每个文件两片、总计两个请求名额。 */
    public static void configure() { configure(2, 2, 2); }

    /** 进程内分片任务和 URL 直传共享的预算。上传和下载的文件数上限均沿用 files。 */
    public static void configure(int files, int parts, int requests) {
        nativeConfigure(files, parts, requests);
    }

    /**
     * 空闲时设置并发预算。超出范围返回 FT_INVALID，尚有任务实例时返回 FT_BUSY。
     * 两个方向都受文件总数和请求总名额约束。方向名额已满时，另一方向可以继续执行。
     * @param files 同时执行的文件总数，1 至 8
     * @param parts 单个文件的分片并发上限，1 至 4
     * @param requests 全部文件合计的请求名额，1 至 32
     * @param uploads 同时上传的文件数上限，1 至 8
     * @param downloads 同时下载的文件数上限，1 至 8
     */
    public static void configure(int files, int parts, int requests, int uploads, int downloads) {
        nativeConfigureEx(files, parts, requests, uploads, downloads);
    }

    /** 只读调度快照。reservedRequests 是已分配的名额，实际 HTTP 并发还受待传片数限制。 */
    public static final class Stats {
        public final int running, waiting, reservedRequests;
        private Stats(int[] values) {
            running = values[0];
            waiting = values[1];
            reservedRequests = values[2];
        }
    }

    /** 仅查询内存，不执行磁盘操作。不计暂停及尚未排队的任务。 */
    public static Stats stats() { return new Stats(nativeStats()); }

    /**
     * 原生任务实例。占有任务标识及写入目标直到 close，暂停或续签期间也不会被其他任务抢占。
     * 不持有文件和凭证。每轮先 enqueue 和 ready，在获得名额后于工作线程执行 upload 或 download，
     * 调用退出后 finish。需要自动保存待办和控制暂停、恢复时请使用 ManagedTask。
     */
    public static final class Task implements AutoCloseable {
        private static final int ENQUEUE = 0, WITHDRAW = 1, FINISH = 2, RELEASE = 3;
        private final Options options;
        private final long ticket;
        private final byte[] destination;
        private final boolean urlUpload;

        private Task(Options options, String url) {
            if (options == null || options.maxParts != 0) throw invalid();
            this.options = options;
            this.destination = null;
            this.urlUpload = true;
            byte[] address = utf8(url, 32768);
            try {
                ticket = nativeClaimUrlUpload(options.fields, address);
            } finally {
                Arrays.fill(address, (byte) 0);
            }
        }

        /** 登记单次 PUT 上传。可只传去掉查询串的地址，任务实例不保留签名。 */
        public static Task claimUrlUpload(Options options, String url) {
            return new Task(options, url);
        }

        /** 请求取消已获准的直传，返回 true 表示请求已受理。尚在排队时使用 withdraw。 */
        public boolean cancelUrlUpload() {
            return urlUpload && nativeCancelUrlUpload(ticket);
        }

        /** 在 ready 成功后使用已登记的地址和本轮名额发送一次 PUT。 */
        public Progress uploadByUrl(String url, int fd, Map<String, String> headers, Listener listener) {
            if (!urlUpload) throw invalid();
            return putUrl(url, fd, headers, options, listener, ticket);
        }

        private Task(Options options, byte[][] upload, byte[] destination) {
            if (options == null || !Options.acceptsPartBytes(options.partBytes, upload != null)) throw invalid();
            this.options = options;
            this.destination = destination;
            this.urlUpload = false;
            ticket = nativeClaim(options.fields, options.concurrency, upload, destination);
        }

        /** 登记上传，不传入临时授权。跨账号同时写同一对象会被拒绝。 */
        public static Task claimUpload(Options options, String endpoint, String bucket, String objectKey) {
            return new Task(options, new byte[][] {utf8(endpoint, 270), utf8(bucket, 63), utf8(objectKey, 1024)}, null);
        }

        /** 仅从目标中取出端点、桶和对象键，实例不保留 target。 */
        public static Task claimUpload(Options options, Target target) {
            if (target == null || target.signedUrl != null) throw invalid();
            return new Task(options, new byte[][] {target.fields[0], target.fields[2], target.fields[3]}, null);
        }

        /** 登记下载。目标为任务目录下的单个新文件名。 */
        public static Task claimDownload(Options options, String destination) {
            return new Task(options, null, utf8(destination, 255));
        }

        /** 供桥接层关联调用的进程内编号，不能用于重启恢复。 */
        public long ticket() { return ticket; }

        /** 进入全局队列，同方向保持入队顺序。未获得名额前不占用工作线程。 */
        public void enqueue() { enqueueAndCheckQueued(); }

        /** 入队并返回本次调度是否需要等待。返回 false 表示已获准，两个分支都需注册 ready。 */
        public boolean enqueueAndCheckQueued() { return nativeStep(ticket, ENQUEUE); }

        /** 每轮注册一次。完成回调可在任意线程触发，耗时操作须用 thenApplyAsync 等派发。 */
        public CompletionStage<Void> ready() {
            Admission event = new Admission();
            nativeReady(ticket, event);
            return event.result;
        }

        /** 只撤回等待中的本轮，成功后仍持有任务和写入目标。 */
        public boolean withdraw() { return nativeStep(ticket, WITHDRAW); }

        /** 调用结束后释放名额，后续可以再次入队。 */
        public void finish() { nativeStep(ticket, FINISH); }

        /** 归还名额、任务和写入目标，已在传输时先等待本轮退出。 */
        @Override public void close() { nativeStep(ticket, RELEASE); }

        /** 使用本轮名额直接读取已授权的描述符，借用期间由宿主保持有效。 */
        public Progress upload(Target target, int fd, Listener listener) {
            if (destination != null || urlUpload) throw invalid();
            return transfer(UPLOAD, target, fd, null, options, listener, ticket);
        }

        /** 使用本轮名额下载到登记的目标。 */
        public Progress download(Target target, Listener listener) {
            if (destination == null) throw invalid();
            return transfer(DOWNLOAD, target, -1, destination, options, listener, ticket);
        }

        /** 关联桥接请求时同时核对任务标识、传输参数和下载目标，避免串用不同任务。 */
        public boolean matches(Options request, String name) {
            return request != null && Arrays.deepEquals(request.fields, options.fields)
                    && request.partBytes == options.partBytes && request.maxParts == options.maxParts
                    && request.concurrency == options.concurrency
                    && Arrays.equals(destination, name == null ? null : utf8(name, 255));
        }
    }

    private static final class Admission {
        final CompletableFuture<Void> result = new CompletableFuture<>();

        // JNI 只通知派发结果，避免将真实任务数据送进全局调度器。
        @SuppressWarnings("unused")
        private void resolved(boolean ready) {
            if (ready) result.complete(null);
            else result.completeExceptionally(new IllegalStateException("FT_CONFLICT"));
        }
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
        /** 分片任务的已确认回执字节数。单次 PUT 仅在响应成功后确认全部字节。 */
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
        /** 分片任务提交成功或单次 PUT 收到成功响应后才为 true。 */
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
     * 分片传输和单次 PUT 中有字节变化时，约每 200 毫秒在调用工作线程报告一次进度。
     * 起点、分片确认和任务完成另行通知。请快速返回，界面更新应派发到主线程。
     */
    @FunctionalInterface
    public interface Listener {
        /** 同步异常不影响传输结果或后续进度，传输方法返回后不再回调。 */
        void onProgress(Progress progress);
    }

    /**
     * 单个文件的调度与传输状态。queued 仅在需要等待时发出，running 表示已获准执行。
     * 其余通知包括 paused、retrying、completed、partial、failed、canceled 和 closed。
     * 回调可能来自提交、控制或工作线程，请快速返回，避免同步等待传输。
     */
    @FunctionalInterface
    public interface StateListener {
        void onStateChange(String state);
    }

    // 同一线程的状态或进度回调中再次等待名额可能等待自己。
    private static final ThreadLocal<Boolean> insideTransfer = new ThreadLocal<>();

    static void notifyState(StateListener listener, String state) {
        if (listener == null) return;
        boolean outer = insideTransfer.get() == null;
        if (outer) insideTransfer.set(true);
        try {
            listener.onStateChange(state);
        } catch (RuntimeException ignored) {
            // 观察者异常不改变任务结果，也不写入日志。
        } finally {
            if (outer) insideTransfer.remove();
        }
    }

    // 在任务锁内按顺序登记事件，在锁外逐个派发。回调内暂停、取消或重新启动时，新事件排在当前事件后。
    static final class Events {
        private final ArrayDeque<Runnable> pending = new ArrayDeque<>();
        private boolean delivering;

        synchronized void add(Runnable action) { pending.add(action); }

        void add(StateListener listener, String state) {
            if (listener != null) add(() -> notifyState(listener, state));
        }

        void drain() {
            synchronized (this) {
                if (delivering) return;
                delivering = true;
            }
            while (true) {
                Runnable next;
                synchronized (this) {
                    next = pending.poll();
                    if (next == null) {
                        delivering = false;
                        return;
                    }
                }
                next.run();
            }
        }
    }

    static String outcome(Progress progress, Throwable failure) {
        if (failure != null) return "FT_CLOSED".equals(failure.getMessage()) ? "closed" : "failed";
        return progress.completed ? "completed" : "partial";
    }

    /** 上传最多 8 MiB 的完整普通文件，支持空文件，不创建任务。 */
    public static Result put(Target target, int fd) {
        if (target == null || target.signedUrl != null) throw invalid();
        return nativeObject(target.fields, target.expiration, fd, false, null);
    }

    /**
     * 条件下载最多 8 MiB 的对象。fd 必须指向权限 0600 的新建空文件，禁止追加模式。
     * expectedETag 需保留双引号。调用失败时丢弃临时文件，成功后由宿主发布。
     */
    public static Result get(Target target, int fd, String expectedETag) {
        if (target == null || target.signedUrl != null) throw invalid();
        return nativeObject(target.fields, target.expiration, fd, true, utf8(expectedETag, 255));
    }

    /** 创建或继续分片上传。listener 可为 null。若返回 FT_UNCERTAIN，应先核实合并结果。 */
    public static Progress upload(Target target, int fd, Options options, Listener listener) {
        return transfer(UPLOAD, target, fd, null, options, listener);
    }

    /**
     * 直接读取文件并使用预签名 PUT 地址上传。每次只发一个请求，无断点、无自动重试。
     * @param url 服务器签发的完整地址，不要修改查询串或记录到日志
     * @param fd 已授权普通文件描述符，调用结束前保持打开且内容不变
     * @param headers 签名所需请求头，可为 null。不要提供 Host、Content-Length 等协议头
     * @param options 包含任务标识的选项。maxParts 为零，忽略片长，固定占用一个请求名额
     * @param listener 工作线程进度回调，可为 null
     * @return 服务器确认后的进度，缺少 ETag 时 etag 为空字符串
     */
    public static Progress uploadByUrl(String url, int fd, Map<String, String> headers, Options options, Listener listener) {
        return uploadByUrl(url, fd, headers, options, listener, null);
    }

    /** 单次 PUT 并观察排队和运行状态。需要取消时使用 Task.claimUrlUpload 管理实例。 */
    public static Progress uploadByUrl(String url, int fd, Map<String, String> headers, Options options,
                                       Listener listener, StateListener state) {
        if (insideTransfer.get() != null) throw new IllegalStateException("FT_BUSY");
        Progress value;
        // 可能需要等待调度。提前复制原始签名头，避免宿主随后修改 Map。
        if (headers != null && headers.size() > 32) throw invalid();
        Map<String, String> frozen = headers == null ? null : new LinkedHashMap<>(headers);
        try (Task task = Task.claimUrlUpload(options, url)) {
            if (task.enqueueAndCheckQueued()) notifyState(state, "queued");
            task.ready().toCompletableFuture().join();
            notifyState(state, "running");
            value = task.uploadByUrl(url, fd, frozen, listener);
        } catch (RuntimeException | Error failure) {
            notifyState(state, "FT_CANCELED".equals(failure.getMessage()) ? "canceled" : "failed");
            throw failure;
        }
        notifyState(state, "completed");
        return value;
    }

    private static Progress putUrl(String url, int fd, Map<String, String> headers, Options options,
                                   Listener listener, long ticket) {
        if (insideTransfer.get() != null) throw new IllegalStateException("FT_BUSY");
        int count = headers == null ? 0 : headers.size();
        if (count > 32) throw invalid();
        byte[][] pairs = new byte[count * 2][];
        byte[] address = utf8(url, 32768);
        insideTransfer.set(true);
        try {
            if (headers != null) {
                int index = 0;
                for (Map.Entry<String, String> entry : headers.entrySet()) {
                    if (index >= pairs.length) throw invalid();
                    pairs[index++] = utf8(entry.getKey(), 128);
                    pairs[index++] = utf8(entry.getValue(), 8192);
                }
                if (index != pairs.length) throw invalid();
            }
            return nativeUploadByUrl(address, fd, pairs, options.fields, ticket, listener);
        } finally {
            insideTransfer.remove();
            Arrays.fill(address, (byte) 0);
            for (byte[] bytes : pairs) if (bytes != null) Arrays.fill(bytes, (byte) 0);
        }
    }

    /** 创建或继续分段下载。destination 是任务目录下的单个文件名，发布时拒绝覆盖。listener 可为 null。 */
    public static Progress download(Target target, String destination, Options options, Listener listener) {
        return transfer(DOWNLOAD, target, -1, utf8(destination, 255), options, listener);
    }

    /** 同步分片上传，同时观察进度和调度状态。传入 maxParts 时本轮可能以 partial 结束。 */
    public static Progress upload(Target target, int fd, Options options, Listener listener, StateListener state) {
        if (state == null) return upload(target, fd, options, listener);
        return observed(target, fd, null, options, listener, state, true);
    }

    /** 同步分段下载，同时观察进度和调度状态。只有完成最终发布才通知 completed。 */
    public static Progress download(Target target, String destination, Options options, Listener listener,
                                    StateListener state) {
        if (state == null) return download(target, destination, options, listener);
        return observed(target, -1, destination, options, listener, state, false);
    }

    private static Progress observed(Target target, int fd, String destination, Options options, Listener listener,
                                     StateListener state, boolean upload) {
        if (insideTransfer.get() != null) throw new IllegalStateException("FT_BUSY");
        Progress value;
        try (Task task = upload ? Task.claimUpload(options, target) : Task.claimDownload(options, destination)) {
            if (target == null) throw invalid();
            if (task.enqueueAndCheckQueued()) notifyState(state, "queued");
            task.ready().toCompletableFuture().join();
            notifyState(state, "running");
            value = upload ? task.upload(target, fd, listener) : task.download(target, listener);
        } catch (RuntimeException | Error failure) {
            notifyState(state, "failed");
            throw failure;
        }
        notifyState(state, outcome(value, null));
        return value;
    }

    /** 仅核实合并结果未知的上传。宿主先确认对象归属和独占写入权。逐段只读核对，不再发送合并请求。 */
    public static Progress verifyUpload(Target target, int fd, Options options) {
        return transfer(VERIFY, target, fd, null, options, null);
    }

    /** 持久化取消意图并等待传输退出后，清理远端上传会话或未发布的本地下载文件。可重复调用。 */
    public static void cleanup(Target target, Options options) {
        transfer(CLEANUP, target, -1, null, options, null);
    }

    /** 预签名下载取消后只清理本地临时文件。链接过期或重启后不必重新申请 URL。 */
    public static void cleanupByUrl(String resourceId, Options options) {
        if (options == null) throw invalid();
        cleanupByUrl(encodeResourceId(resourceId), options);
    }

    private static void cleanupByUrl(byte[] resourceId, Options options) {
        nativeByUrl(null, resourceId, null, options.fields, options.partBytes,
                options.concurrency, options.maxParts, 0, null);
    }

    private static final int UPLOAD = 1, DOWNLOAD = 2, VERIFY = 3, CLEANUP = 4;

    private static Progress transfer(int operation, Target target, int fd, byte[] destination,
                                     Options options, Listener listener) {
        return transfer(operation, target, fd, destination, options, listener, 0);
    }

    private static Progress transfer(int operation, Target target, int fd, byte[] destination,
                                     Options options, Listener listener, long ticket) {
        if (target == null || options == null) throw invalid();
        if (target.signedUrl != null && operation != DOWNLOAD) {
            if (operation != CLEANUP) throw invalid();
            cleanupByUrl(target.resourceId, options);
            return null;
        }
        boolean upload = operation == UPLOAD || operation == VERIFY;
        if (!Options.acceptsPartBytes(options.partBytes, upload)) throw invalid();
        boolean data = operation == UPLOAD || operation == DOWNLOAD;
        if (data && insideTransfer.get() != null) throw new IllegalStateException("FT_BUSY");
        if (data) insideTransfer.set(true);
        try {
            if (target.signedUrl != null) {
                return nativeByUrl(target.signedUrl, target.resourceId, destination, options.fields,
                        options.partBytes, options.concurrency, options.maxParts, ticket, listener);
            }
            return nativeParts(operation, target.fields, target.expiration, fd, destination, options.fields,
                    options.partBytes, options.concurrency, options.maxParts, ticket, listener);
        } finally {
            if (data) insideTransfer.remove();
        }
    }

    private static IllegalStateException invalid() {
        return new IllegalStateException("FT_INVALID");
    }

    // 在创建托管任务、写入待办前拒绝误传的 URL。清理与下载共用相同的业务标识约束。
    private static byte[] encodeResourceId(String value) {
        byte[] bytes = utf8(value, 1024);
        if (value.contains("://") || value.indexOf('\r') >= 0 || value.indexOf('\n') >= 0) throw invalid();
        return bytes;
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
                                               int concurrency, int maxParts, long ticket, Listener listener);
    private static native Progress nativeByUrl(byte[] url, byte[] resourceId, byte[] destination, byte[][] options,
                                              long partBytes, int concurrency, int maxParts, long ticket, Listener listener);
    private static native boolean nativeCancelUrlUpload(long ticket);
    private static native long nativeClaimUrlUpload(byte[][] options, byte[] url);
    private static native Progress nativeUploadByUrl(byte[] url, int fd, byte[][] headers, byte[][] options,
                                                    long ticket, Listener listener);
    private static native void nativeConfigure(int files, int parts, int requests);
    private static native void nativeConfigureEx(int files, int parts, int requests, int uploads, int downloads);
    private static native int[] nativeStats();
    private static native long nativeClaim(byte[][] options, int concurrency, byte[][] upload, byte[] destination);
    private static native boolean nativeStep(long ticket, int action);
    private static native void nativeReady(long ticket, Admission listener);
}
