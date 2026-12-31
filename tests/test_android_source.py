"""离线执行只读 Android 来源适配器。替身只模拟边界和资源释放，不发起访问授权。"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "platforms/android/transfer/src/main/java/io/awsft/transfer/AndroidSource.java"


STUBS = {
    "android.net.Uri": """
public final class Uri {
    private final String scheme;
    public Uri(String scheme) { this.scheme = scheme; }
    public String getScheme() { return scheme; }
}
""",
    "android.content.ContentResolver": """
import android.net.Uri;
import android.content.res.AssetFileDescriptor;
public abstract class ContentResolver {
    public static final String SCHEME_CONTENT = "content";
    public abstract AssetFileDescriptor openAssetFileDescriptor(Uri uri, String mode)
        throws java.io.FileNotFoundException;
}
""",
    "android.content.res.AssetFileDescriptor": """
import android.os.ParcelFileDescriptor;
public class AssetFileDescriptor implements java.io.Closeable {
    public static final long UNKNOWN_LENGTH = -1;
    public final ParcelFileDescriptor parcel = new ParcelFileDescriptor();
    public long offset, declared = UNKNOWN_LENGTH;
    public int releases;
    public boolean failClose;
    public long getStartOffset() { return offset; }
    public long getDeclaredLength() { return declared; }
    public ParcelFileDescriptor getParcelFileDescriptor() { return parcel; }
    public void close() throws java.io.IOException {
        ++releases;
        if (failClose) throw new java.io.IOException("private");
    }
}
""",
    "android.os.ParcelFileDescriptor": """
import android.system.Os;
public class ParcelFileDescriptor {
    public java.io.FileDescriptor getFileDescriptor() { return Os.fd; }
    public int getFd() { return 42; }
    public long getStatSize() { return Os.st.st_size + Os.drift; }
}
""",
    "android.system.StructStat": """
public class StructStat { public long st_size; public int st_mode; }
""",
    "android.system.OsConstants": """
public class OsConstants {
    public static final int SEEK_CUR=1, ESPIPE=2, EINVAL=3, EACCES=4, EPERM=5;
    public static boolean S_ISREG(int mode) { return mode == 1; }
}
""",
    "android.system.ErrnoException": """
public class ErrnoException extends Exception {
    public final int errno;
    public ErrnoException(int code) { super("private"); errno = code; }
}
""",
    "android.system.Os": """
import java.io.FileDescriptor;
public class Os {
    public static final FileDescriptor fd = new FileDescriptor();
    public static final StructStat st = new StructStat();
    public static long actual;
    public static int reads, drift, error;
    public static StructStat fstat(FileDescriptor d) { assert d == fd; return st; }
    public static long lseek(FileDescriptor d, long delta, int whence) throws ErrnoException {
        assert d == fd && delta == 0 && whence == OsConstants.SEEK_CUR;
        if (error != 0) throw new ErrnoException(error);
        return 5;
    }
    public static int pread(FileDescriptor d, byte[] sample, int off, int len, long at)
            throws java.io.InterruptedIOException {
        assert d == fd && off == 0 && len == 1 && at >= 0;
        ++reads;
        return at < actual ? 1 : 0;
    }
}
""",
}


CHECK = """
import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.system.Os;
import android.system.OsConstants;
import io.awsft.transfer.AndroidSource;

public class SourceCheck {
    static final Uri ref = new Uri("content");

    static AssetFileDescriptor asset(long size) {
        Os.st.st_mode = 1;
        Os.actual = Os.st.st_size = size;
        Os.drift = Os.reads = Os.error = 0;
        return new AssetFileDescriptor();
    }

    static void expect(String code, Runnable run) {
        try {
            run.run();
            throw new AssertionError("missing " + code);
        } catch (IllegalStateException e) {
            assert code.equals(e.getMessage()) && e.getCause() == null && e.getSuppressed().length == 0;
        }
    }

    static void reject(AssetFileDescriptor a, String code) {
        expect("FT_SOURCE_" + code, () -> AndroidSource.take(a));
        assert a.releases == 1;
    }

    static class Resolver extends ContentResolver {
        int calls;
        final AssetFileDescriptor data = asset(13);
        public AssetFileDescriptor openAssetFileDescriptor(Uri uri, String mode) throws java.io.FileNotFoundException {
            assert uri == ref && "r".equals(mode);
            switch (++calls) {
                case 1: return data;
                case 2: return null;
                case 3: throw new SecurityException("private");
                case 4: throw new java.io.FileNotFoundException("private");
                default: throw new IllegalStateException("private");
            }
        }
    }

    public static void main(String[] args) {
        Resolver r = new Resolver();
        expect("FT_INVALID", () -> AndroidSource.open(r, new Uri("file")));
        assert r.calls == 0;
        try (AndroidSource source = AndroidSource.open(r, ref)) {
            assert source.length == 13 && source.fd() == 42 && r.data.releases == 0;
        }
        assert r.data.releases == 1;
        expect("FT_FILE_ERROR", () -> AndroidSource.open(r, ref));
        expect("FT_SOURCE_PERMISSION", () -> AndroidSource.open(r, ref));
        expect("FT_FILE_ERROR", () -> AndroidSource.open(r, ref));
        expect("FT_FILE_ERROR", () -> AndroidSource.open(r, ref));

        for (long size : new long[]{0, 1, 5368709120L}) {
            AssetFileDescriptor a = asset(size);
            a.declared = size;
            AndroidSource source = AndroidSource.take(a);
            assert source.length == size && source.fd() == 42;
            source.close(); source.close();
            assert a.releases == 1;
            expect("FT_CLOSED", () -> source.fd());
        }
        AssetFileDescriptor a = asset(100);
        a.offset = 1; a.declared = 99;
        reject(a, "RANGE"); assert Os.reads == 0;
        for (long length : new long[]{0, 99, 101}) {
            a = asset(100); a.declared = length;
            reject(a, "RANGE"); assert Os.reads == 0;
        }
        a = asset(0); Os.st.st_mode = 0;
        reject(a, "NOT_SEEKABLE"); assert Os.reads == 0;
        a = asset(100); Os.error = OsConstants.ESPIPE;
        reject(a, "NOT_SEEKABLE"); assert Os.reads == 0;
        a = asset(100); Os.error = OsConstants.EACCES;
        reject(a, "PERMISSION");
        a = asset(-1); reject(a, "UNKNOWN_LENGTH");
        a = asset(0); Os.actual = 10; reject(a, "UNKNOWN_LENGTH");
        a = asset(10); Os.actual = 9; reject(a, "UNKNOWN_LENGTH");
        a = asset(10); Os.drift = 1; reject(a, "UNKNOWN_LENGTH");
        a = asset(10);
        try (AndroidSource s = AndroidSource.take(a)) {
            Os.st.st_size = Os.actual = 11;
            expect("FT_CHANGED", () -> s.fd());
        }
        assert a.releases == 1;
        a = asset(10); a.failClose = true;
        AndroidSource failing = AndroidSource.take(a);
        expect("FT_FILE_ERROR", () -> failing.close());
        failing.close();
        assert a.releases == 1;
    }
}
"""


class AndroidSourceTests(unittest.TestCase):
    def test_read_only_source(self):
        jdk = Path(os.getenv("ANDROID_JAVA_HOME", "/Applications/Android Studio.app/Contents/jbr/Contents/Home"))
        if not (jdk / "bin/javac").is_file() and shutil.which("javac"):
            jdk = Path(shutil.which("javac")).resolve().parents[1]
        if not (jdk / "bin/javac").is_file():
            self.skipTest("只读来源契约测试需要 JDK")
        with tempfile.TemporaryDirectory() as folder:
            files = []
            for name, src in STUBS.items():
                package, simple = name.rsplit(".", 1)
                path = Path(folder) / (simple + ".java")
                path.write_text("package " + package + ";\n" + src, encoding="utf-8")
                files.append(path)
            (Path(folder) / "SourceCheck.java").write_text(CHECK, encoding="utf-8")
            subprocess.run([jdk / "bin/javac", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8",
                            "-d", ".", SOURCE, *files, "SourceCheck.java"], cwd=folder, check=True, timeout=30)
            subprocess.run([jdk / "bin/java", "-ea", "-cp", ".", "SourceCheck"], cwd=folder,
                           check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
