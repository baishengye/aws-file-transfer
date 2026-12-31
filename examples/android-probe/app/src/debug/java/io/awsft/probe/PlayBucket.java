package io.awsft.probe;

/**
 * 每次手动选择使用独立的随机桶。仅在原生层明确确认创建成功后登记所有权，
 * 创建结果不明时禁止下载、续签和删除。授权失败绝不切换到其他服务。
 */
final class PlayBucket {
    interface Issuer {
        String[] issue(String run, boolean createBucket);
    }

    interface Remover {
        boolean delete(String run, String directory);
    }

    private final String run;
    private boolean owned;

    PlayBucket(String run) {
        if (run == null || !run.matches("[0-9a-f]{32}")) throw new IllegalArgumentException();
        this.run = run;
    }

    /** 公网按较短的区间读取，向上取整到字节，保持分段总数不超过 10000。 */
    static long downloadBytes(long length) {
        if (length <= 0) throw new IllegalArgumentException();
        return Math.max(256L * 1024, 1L + (length - 1) / 10000);
    }

    String name() {
        return "ft-" + run;
    }

    String[] issue(boolean upload, Issuer issuer) {
        if (!owned && !upload) throw new IllegalStateException();
        String[] grant = issuer.issue(run, !owned);
        if (grant == null || grant.length != 4) throw new IllegalStateException();
        owned = true;
        return grant;
    }

    boolean clear(String directory, Remover remover) {
        if (owned && remover.delete(run, directory)) owned = false;
        return !owned;
    }
}
