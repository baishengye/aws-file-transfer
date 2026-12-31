package io.awsft.probe;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;

/** 本机自检只读取专用空任务库。结果不保留任务标识、文件路径或异常原文。 */
final class LocalStoreCheck {
    private static final String SCOPE = "launcher";

    enum Status { READY, UNEXPECTED_TASKS, DIRECTORY_FAILED, LIBRARY_FAILED, QUERY_FAILED }

    interface Query {
        String[] read(String directory, String scope);
    }

    static final class Result {
        final Status status;
        final int unfinished;
        final int pending;

        private Result(Status status, int unfinished, int pending) {
            this.status = status;
            this.unfinished = unfinished;
            this.pending = pending;
        }

        private Result(Status failure) {
            this(failure, -1, -1);
        }
    }

    private LocalStoreCheck() {}

    static Result run(File filesDir, Query unfinished, Query pending) {
        if (filesDir == null) return new Result(Status.DIRECTORY_FAILED);
        final String directory;
        try {
            // Android 上应用私有目录可能有别名。只解析系统给出的根路径，拒绝自检目录的符号链接。
            Path root = filesDir.getCanonicalFile().toPath().resolve("local-store-check");
            Files.createDirectories(root);
            if (!Files.isDirectory(root, LinkOption.NOFOLLOW_LINKS)) return new Result(Status.DIRECTORY_FAILED);
            directory = root.toString();
        } catch (IOException | SecurityException failure) {
            return new Result(Status.DIRECTORY_FAILED);
        }
        try {
            String[] active = unfinished.read(directory, SCOPE);
            String[] results = pending.read(directory, SCOPE);
            if (active == null || results == null) return new Result(Status.QUERY_FAILED);
            Status state = active.length == 0 && results.length == 0 ? Status.READY : Status.UNEXPECTED_TASKS;
            return new Result(state, active.length, results.length);
        } catch (LinkageError failure) {
            return new Result(Status.LIBRARY_FAILED);
        } catch (RuntimeException failure) {
            return new Result(Status.QUERY_FAILED);
        }
    }
}
