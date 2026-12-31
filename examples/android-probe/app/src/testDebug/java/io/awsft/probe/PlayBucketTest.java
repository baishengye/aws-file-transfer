package io.awsft.probe;

import org.junit.Test;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.Assert.*;

/** 通过可替换的临时授权和删除回调检查桶归属，测试不会访问 MinIO Play。 */
public final class PlayBucketTest {
    private static final String RUN = "aabbccddeeff00112233445566778899";

    @Test public void publicDownloadRangesRespectTheMinimumAndPartCountLimit() {
        long minimum = 256L * 1024;
        assertEquals(minimum, PlayBucket.downloadBytes(1));
        assertEquals(minimum, PlayBucket.downloadBytes(13L * 1024 * 1024));
        assertEquals(minimum, PlayBucket.downloadBytes(minimum * 10000));
        assertEquals(minimum + 1, PlayBucket.downloadBytes(minimum * 10000 + 1));
        assertEquals(5L * 1024 * 1024, PlayBucket.downloadBytes(5L * 1024 * 1024 * 10000));
    }

    @Test public void uploadOwnsExactlyOneBucketAcrossRenewalRetriesAndDownload() {
        PlayBucket bucket = new PlayBucket(RUN);
        assertEquals("ft-" + RUN, bucket.name());
        List<Boolean> created = new ArrayList<>();
        PlayBucket.Issuer fake = (run, create) -> {
            assertEquals(RUN, run);
            created.add(create);
            return new String[]{"id", "secret", "token", "expires"};
        };
        bucket.issue(true, fake);
        bucket.issue(false, fake);
        bucket.issue(true, fake);
        bucket.issue(false, fake);
        assertEquals(Arrays.asList(true, false, false, false), created);
        AtomicInteger deletes = new AtomicInteger();
        PlayBucket.Remover remove = (run, directory) -> {
            assertEquals(RUN, run);
            assertEquals("local", directory);
            return deletes.incrementAndGet() > 1;
        };
        assertFalse(bucket.clear("local", remove));
        assertTrue(bucket.clear("local", remove));
        assertTrue(bucket.clear("local", remove));
        assertEquals(2, deletes.get());
    }

    @Test public void failedCreationAndDownloadWithoutUploadCannotDeleteOtherBuckets() {
        PlayBucket bucket = new PlayBucket(RUN);
        assertThrows(IllegalStateException.class, () -> bucket.issue(false, (run, create) -> {
            throw new AssertionError("download attempted to create bucket");
        }));
        assertThrows(IllegalStateException.class, () -> bucket.issue(true, (run, create) -> null));
        assertThrows(IllegalStateException.class, () -> bucket.issue(true, (run, create) -> new String[0]));
        assertTrue(bucket.clear("local", (run, directory) -> {
            throw new AssertionError("unconfirmed bucket deletion");
        }));
    }

    @Test public void failedRenewalDoesNotForgetOwnershipOrRepeatCreation() {
        PlayBucket bucket = new PlayBucket(RUN);
        bucket.issue(true, (run, create) -> new String[]{"id", "secret", "token", "expires"});
        assertThrows(IllegalStateException.class, () -> bucket.issue(false, (run, create) -> null));
        bucket.issue(true, (run, create) -> {
            assertFalse(create);
            return new String[]{"id", "secret", "token", "expires"};
        });
        assertFalse(bucket.clear("local", (run, directory) -> false));
    }
}
