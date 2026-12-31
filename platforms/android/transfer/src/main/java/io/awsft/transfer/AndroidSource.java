package io.awsft.transfer;

import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;

import java.io.FileDescriptor;
import java.io.IOException;

/**
 * 供同步上传借用的完整普通文件。请在工作线程用 try-with-resources 管理。
 * 仅使用宿主已有的读取授权，不保存 URI、不请求新权限、不创建源文件副本。
 * 断点恢复时由宿主重新打开文件，传输期间须保持内容稳定，不可并发关闭。
 *
 * <p>无法使用的来源抛出 IllegalStateException。FT_SOURCE_RANGE 表示子区间，
 * FT_SOURCE_NOT_SEEKABLE 表示非普通文件或不支持随机读取，
 * FT_SOURCE_UNKNOWN_LENGTH 表示无法确认总长度，FT_SOURCE_PERMISSION 表示访问被拒绝。
 */
public final class AndroidSource implements AutoCloseable {
    private AssetFileDescriptor asset;

    /** 打开时核对的完整文件长度，单位为字节。空文件使用整文件接口。 */
    public final long length;

    private AndroidSource(AssetFileDescriptor asset, long length) {
        this.asset = asset;
        this.length = length;
    }

    /**
     * 只读打开宿主已经获得访问权限的 content URI。提供者返回的描述符由返回值管理。
     * @param resolver 宿主的内容解析器
     * @param uri 已授权的完整文件引用
     * @return 持有文件描述符的源，传输结束后关闭
     */
    public static AndroidSource open(ContentResolver resolver, Uri uri) {
        if (resolver == null || uri == null || !ContentResolver.SCHEME_CONTENT.equals(uri.getScheme())) {
            throw new IllegalStateException("FT_INVALID");
        }
        final AssetFileDescriptor descriptor;
        try {
            descriptor = resolver.openAssetFileDescriptor(uri, "r");
        } catch (SecurityException denied) {
            throw new IllegalStateException("FT_SOURCE_PERMISSION");
        } catch (IOException | RuntimeException failure) {
            // 提供者的异常消息可能包含文件路径和 URI，不能保留原异常或将其写入日志。
            throw new IllegalStateException("FT_FILE_ERROR");
        }
        if (descriptor == null) throw new IllegalStateException("FT_FILE_ERROR");
        return take(descriptor);
    }

    /**
     * 接管宿主已打开的资产描述符。调用后宿主不得再使用或关闭它，校验失败也会释放。
     * @param descriptor 只读的完整普通文件，起始偏移必须为零
     * @return 由调用方负责关闭的源
     */
    public static AndroidSource take(AssetFileDescriptor descriptor) {
        if (descriptor == null) throw new IllegalStateException("FT_INVALID");
        boolean accepted = false;
        try {
            AndroidSource source = new AndroidSource(descriptor, inspect(descriptor, -1));
            accepted = true;
            return source;
        } finally {
            if (!accepted) release(descriptor);
        }
    }

    /**
     * 向同步传输接口借出文件描述符。借出前再次核实文件边界，不可单独关闭或缓存返回值。
     * @return 在此源关闭前有效的文件描述符
     */
    public synchronized int fd() {
        if (asset == null) throw new IllegalStateException("FT_CLOSED");
        inspect(asset, length);
        try {
            int fd = asset.getParcelFileDescriptor().getFd();
            if (fd >= 0) return fd;
        } catch (RuntimeException failure) {
            // 不传递底层实现的异常文本。
        }
        throw new IllegalStateException("FT_FILE_ERROR");
    }

    /** 关闭整个资产描述符，重复关闭无副作用。 */
    @Override
    public synchronized void close() {
        AssetFileDescriptor owned = asset;
        asset = null;
        if (owned != null) release(owned);
    }

    private static void release(AssetFileDescriptor descriptor) {
        try {
            descriptor.close();
        } catch (IOException | RuntimeException failure) {
            throw new IllegalStateException("FT_FILE_ERROR");
        }
    }

    // 原生上传从偏移零读取到文件末尾，无法表达容器内部区间。确认边界之前绝不读取数据。
    private static long inspect(AssetFileDescriptor descriptor, long expected) {
        try {
            if (descriptor.getStartOffset() != 0) throw new Rejected("FT_SOURCE_RANGE");
            ParcelFileDescriptor parcel = descriptor.getParcelFileDescriptor();
            FileDescriptor fd = parcel.getFileDescriptor();
            StructStat stat = Os.fstat(fd);
            if (!OsConstants.S_ISREG(stat.st_mode)) throw new Rejected("FT_SOURCE_NOT_SEEKABLE");
            long size = stat.st_size;
            long declared = descriptor.getDeclaredLength();
            if (size < 0 || declared < AssetFileDescriptor.UNKNOWN_LENGTH) {
                throw new Rejected("FT_SOURCE_UNKNOWN_LENGTH");
            }
            if (declared != AssetFileDescriptor.UNKNOWN_LENGTH && declared != size) {
                throw new Rejected("FT_SOURCE_RANGE");
            }
            if (expected >= 0 && expected != size) throw new Rejected("FT_CHANGED");
            // 不移动宿主的文件位置。UNKNOWN_LENGTH 表示延伸至 EOF，须有可信的实际大小。
            Os.lseek(fd, 0, OsConstants.SEEK_CUR);
            byte[] sample = new byte[1];
            if ((size > 0 && Os.pread(fd, sample, 0, 1, size - 1) != 1)
                    || Os.pread(fd, sample, 0, 1, size) != 0 || parcel.getStatSize() != size) {
                throw new Rejected("FT_SOURCE_UNKNOWN_LENGTH");
            }
            return size;
        } catch (Rejected rejected) {
            throw new IllegalStateException(rejected.getMessage());
        } catch (SecurityException denied) {
            throw new IllegalStateException("FT_SOURCE_PERMISSION");
        } catch (ErrnoException error) {
            if (error.errno == OsConstants.ESPIPE || error.errno == OsConstants.EINVAL) {
                throw new IllegalStateException("FT_SOURCE_NOT_SEEKABLE");
            }
            if (error.errno == OsConstants.EACCES || error.errno == OsConstants.EPERM) {
                throw new IllegalStateException("FT_SOURCE_PERMISSION");
            }
            throw new IllegalStateException("FT_FILE_ERROR");
        } catch (IOException | RuntimeException failure) {
            throw new IllegalStateException("FT_FILE_ERROR");
        }
    }

    // 仅将本类产生的固定错误码传递给宿主，隔离提供者可能抛出的同名异常。
    private static final class Rejected extends Exception {
        private static final long serialVersionUID = 1L;
        Rejected(String code) { super(code); }
    }
}
