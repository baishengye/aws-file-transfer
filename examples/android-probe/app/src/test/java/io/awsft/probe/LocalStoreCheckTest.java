package io.awsft.probe;

import org.junit.Assume;
import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;

import static io.awsft.probe.LocalStoreCheck.Status;
import static org.junit.Assert.*;

/** 在临时文件系统检查桌面入口的隔离和错误处理。实际 JNI 由设备上的诊断应用验证。 */
public final class LocalStoreCheckTest {
    @Rule public final TemporaryFolder temp = new TemporaryFolder();
    private static final LocalStoreCheck.Query EMPTY = (directory, scope) -> new String[0];
    private static final LocalStoreCheck.Query NEVER = (directory, scope) -> {
        throw new AssertionError("不应再访问任务库");
    };

    @Test public void refreshUsesDedicatedDirectoryAndSameScopeForBothQueries() throws Exception {
        File root = temp.getRoot();
        File transfer = temp.newFolder("ft-probe-123");
        File marker = new File(transfer, "source.bin");
        assertTrue(marker.createNewFile());
        List<String> seen = new ArrayList<>();
        LocalStoreCheck.Query read = (directory, scope) -> {
            assertTrue(new File(directory).isDirectory());
            assertEquals("launcher", scope);
            seen.add(directory);
            return new String[0];
        };
        for (int i = 0; i < 2; ++i) {
            LocalStoreCheck.Result result = LocalStoreCheck.run(root, read, read);
            assertEquals(Status.READY, result.status);
            assertEquals(0, result.unfinished);
            assertEquals(0, result.pending);
        }
        assertEquals(4, seen.size());
        for (String path : seen) assertEquals(new File(root, "local-store-check").getCanonicalPath(), path);
        assertTrue(marker.isFile());
    }

    @Test public void unexpectedIdsAreCountedWithoutChangingTheTaskLists() {
        String[] active = {"alpha", "beta"};
        String[] pending = {"finished"};
        LocalStoreCheck.Result result = LocalStoreCheck.run(temp.getRoot(), (d, s) -> active, (d, s) -> pending);
        assertEquals(Status.UNEXPECTED_TASKS, result.status);
        assertEquals(2, result.unfinished);
        assertEquals(1, result.pending);
        assertArrayEquals(new String[]{"alpha", "beta"}, active);
        assertArrayEquals(new String[]{"finished"}, pending);
    }

    @Test public void secondQueryFailureDoesNotShowPartialCounts() {
        LocalStoreCheck.Result result = LocalStoreCheck.run(temp.getRoot(), (d, s) -> new String[]{"first"},
                (d, s) -> { throw new IllegalStateException("FT_STORAGE_ERROR"); });
        assertEquals(Status.QUERY_FAILED, result.status);
        assertEquals(-1, result.unfinished);
        assertEquals(-1, result.pending);
        assertEquals(Status.QUERY_FAILED, LocalStoreCheck.run(temp.getRoot(), EMPTY, (d, s) -> null).status);
    }

    @Test public void initialLoadAndRepeatedLinkageFailuresAreReportedAsNativeErrors() {
        for (LinkageError error : new LinkageError[]{new UnsatisfiedLinkError(), new NoClassDefFoundError()}) {
            LocalStoreCheck.Result result = LocalStoreCheck.run(temp.getRoot(), (d, s) -> { throw error; }, NEVER);
            assertEquals(Status.LIBRARY_FAILED, result.status);
        }
    }

    @Test public void unusableDirectoryDoesNotReachNativeCalls() throws Exception {
        assertEquals(Status.DIRECTORY_FAILED, LocalStoreCheck.run(null, NEVER, NEVER).status);
        File existing = temp.newFile("local-store-check");
        assertEquals(Status.DIRECTORY_FAILED, LocalStoreCheck.run(temp.getRoot(), NEVER, NEVER).status);
        assertTrue(existing.isFile());
    }

    @Test public void symbolicLinkCannotRedirectChecksToAnotherTaskDirectory() throws Exception {
        File other = temp.newFolder("ft-probe-other");
        Path link = temp.getRoot().toPath().resolve("local-store-check");
        try {
            Files.createSymbolicLink(link, other.toPath());
        } catch (UnsupportedOperationException | IOException denied) {
            Assume.assumeNoException(denied);
        }
        assertEquals(Status.DIRECTORY_FAILED, LocalStoreCheck.run(temp.getRoot(), NEVER, NEVER).status);
        assertTrue(Files.isSymbolicLink(link));
        assertArrayEquals(new String[0], other.list());
    }
}
