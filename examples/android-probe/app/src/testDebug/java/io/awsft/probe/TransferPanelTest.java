package io.awsft.probe;

import org.junit.Test;

import static io.awsft.probe.TransferPanel.Stage;
import static org.junit.Assert.*;

/** 使用真实界面状态校验按钮互斥、回调口径与本机文件名显示规则。 */
public final class TransferPanelTest {
    private static final long MIB = 1024L * 1024;

    @Test public void playIsDefaultAndDestinationStaysLockedUntilReset() {
        TransferPanel ui = new TransferPanel();
        assertTrue(ui.usePlay());
        assertTrue(ui.canSwitch());
        ui.selectPlay(false);
        assertFalse(ui.usePlay());
        for (Stage stage : Stage.values()) {
            if (stage == Stage.EMPTY || stage == Stage.PICK_FAILED) continue;
            ui.stage = stage;
            assertFalse(stage.name(), ui.canSwitch());
            ui.selectPlay(true);
            assertFalse(stage.name(), ui.usePlay());
        }
        ui.start(Stage.EMPTY);
        assertTrue(ui.canSwitch());
        ui.selectPlay(true);
        ui.stage = Stage.UPLOAD_FAILED;
        ui.selectPlay(false);
        assertTrue(ui.usePlay());
    }

    @Test public void selectionNeedsExplicitUploadAndSuccessfulUploadUnlocksDownload() {
        TransferPanel ui = new TransferPanel();
        assertTrue(ui.canPick());
        assertFalse(ui.canUpload());
        assertFalse(ui.canDownload());
        assertFalse(ui.canReset());
        ui.stage = Stage.READY;
        assertTrue(ui.canPick());
        assertTrue(ui.canUpload());
        assertFalse(ui.canDownload());
        ui.stage = Stage.UPLOADED;
        assertFalse(ui.canPick());
        assertFalse(ui.canUpload());
        assertTrue(ui.canDownload());
        ui.stage = Stage.VERIFIED;
        assertTrue(ui.canPick());
        assertFalse(ui.canDownload());
        assertTrue(ui.canReset());
    }

    @Test public void inFlightDisablesAllActionsIncludingReset() {
        TransferPanel ui = new TransferPanel();
        for (Stage stage : new Stage[]{Stage.PREPARING, Stage.CHECK_SOURCE, Stage.CONNECTING, Stage.UPLOADING,
                Stage.CHECK_UPLOAD, Stage.MERGING, Stage.DOWNLOADING, Stage.PUBLISHING, Stage.VERIFYING, Stage.RESETTING}) {
            ui.stage = stage;
            assertTrue(stage.name(), ui.busy());
            assertFalse(ui.canPick());
            assertFalse(ui.canUpload());
            assertFalse(ui.canDownload());
            assertFalse(ui.canReset());
        }
    }

    @Test public void progressIsCumulativeAndFullBytesAloneDoNotUnlockSuccess() {
        TransferPanel ui = new TransferPanel();
        ui.total = 13 * MIB;
        ui.progress(true, 5 * MIB, 5 * MIB, null, null);
        assertEquals(384, ui.permille());
        ui.progress(true, 10 * MIB, 10 * MIB, 5.0 * MIB, 1L);
        assertEquals(769, ui.permille());
        assertEquals(Long.valueOf(1L), ui.seconds);
        ui.progress(true, 13 * MIB, 13 * MIB, null, null);
        assertEquals(1000, ui.permille());
        assertEquals(Stage.MERGING, ui.stage);
        assertFalse(ui.canDownload());
        ui.start(Stage.CONNECTING);
        assertEquals(0, ui.permille());
        ui.progress(false, 13 * MIB, 13 * MIB, null, null);
        assertEquals(Stage.PUBLISHING, ui.stage);
        assertTrue(ui.busy());
    }

    @Test public void liveBytesMoveBeforeConfirmationAndCanRollBackOnRetry() {
        for (boolean upload : new boolean[] {true, false}) {
            TransferPanel ui = new TransferPanel();
            ui.total = 10 * MIB;
            ui.progress(upload, 7 * MIB, 5 * MIB, 2.0 * MIB, 2L);
            assertEquals(700, ui.permille());
            assertEquals(5 * MIB, ui.confirmed);
            ui.progress(upload, 5 * MIB, 5 * MIB, null, null);
            assertEquals(500, ui.permille());
            ui.progress(upload, ui.total, 5 * MIB, null, null);
            assertEquals(1000, ui.permille());
            assertEquals(upload ? Stage.UPLOADING : Stage.DOWNLOADING, ui.stage);
            assertFalse(ui.canDownload());
            ui.progress(upload, ui.total, ui.total, null, null);
            assertEquals(upload ? Stage.MERGING : Stage.PUBLISHING, ui.stage);
        }
    }

    @Test public void failedRequestsCanRetryOnlyTheirOwnDirection() {
        TransferPanel ui = new TransferPanel();
        ui.stage = Stage.UPLOAD_FAILED;
        assertTrue(ui.canUpload());
        assertFalse(ui.canDownload());
        ui.stage = Stage.UNCERTAIN;
        assertFalse(ui.canDownload());
        assertTrue(ui.canReset());
        ui.stage = Stage.DOWNLOAD_FAILED;
        assertFalse(ui.canUpload());
        assertTrue(ui.canDownload());
        for (Stage value : new Stage[]{Stage.VERIFY_FAILED, Stage.SOURCE_FAILED, Stage.CLEANUP_FAILED}) {
            ui.stage = value;
            assertTrue(ui.canReset());
            assertFalse(ui.canUpload());
            assertFalse(ui.canDownload());
        }
    }

    @Test public void resetAndReplacementClearFileAndPreviousReadings() {
        for (Stage value : new Stage[]{Stage.EMPTY, Stage.PREPARING}) {
            TransferPanel ui = new TransferPanel();
            ui.name = "example.bin";
            ui.total = 50000 * MIB;
            ui.progress(false, ui.total, ui.total, 1.0, 0L);
            assertEquals(1000, ui.permille());
            ui.start(value);
            assertNull(ui.name);
            assertNull(ui.speed);
            assertNull(ui.seconds);
            assertEquals(0, ui.total);
            assertEquals(0, ui.permille());
        }
    }

    @Test public void externalDisplayNameCannotEchoUriPathOrHideExtension() {
        assertEquals("test.bin", TransferPanel.displayName("/private/path/test.bin", "?"));
        assertEquals("test.bin", TransferPanel.displayName("file\\test.bin", "?"));
        assertEquals("test.bin", TransferPanel.displayName("test\n\u202E.bin", "?"));
        assertEquals("?", TransferPanel.displayName("content://a/b", "?"));
        assertEquals("?", TransferPanel.displayName("sensitive?id=123", "?"));
        assertEquals("?", TransferPanel.displayName(null, "?"));
        assertEquals("?", TransferPanel.displayName(" ", "?"));
    }
}
