package com.limelight.utils;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;

/**
 * §LOGDROP-REC（2026-12-19）：串流期間把自己的 log 寫進私有資料夾的檔案，不靠系統 logcat 緩衝區
 * （小米平板只留約 6 分鐘，37 分鐘的場次上傳時前 31 分鐘全沒了）。
 *
 * 版面：head.log 留開場前 HEAD_LIMIT 位元組（版面、更新率、補幀協商都在開場）；之後寫 tail.0.log，
 * 滿 TAIL_LIMIT 就換成 tail.1.log、開新的 tail.0.log，原本的 tail.1.log 丟掉，並在新檔開頭寫一行丟了多少。
 * 讀回＝head＋tail.1＋tail.0，最多約 HEAD_LIMIT＋2×TAIL_LIMIT。
 * 純 Java（沒有 Android 相依），單元測試在 RecorderFilesTest。
 */
public final class RecorderFiles {
    public static final int HEAD_LIMIT = 256 * 1024;
    public static final int TAIL_LIMIT = 512 * 1024;
    static final String HEAD = "head.log";
    static final String TAIL0 = "tail.0.log";
    static final String TAIL1 = "tail.1.log";

    private final File dir;
    private final int headLimit;
    private final int tailLimit;
    private OutputStream headOut;
    private OutputStream tailOut;
    private long headBytes;
    private long tailBytes;
    private boolean headFull;
    private long droppedBytes;

    public RecorderFiles(File dir) {
        this(dir, HEAD_LIMIT, TAIL_LIMIT);
    }

    RecorderFiles(File dir, int headLimit, int tailLimit) {
        this.dir = dir;
        this.headLimit = headLimit;
        this.tailLimit = tailLimit;
    }

    /** 清掉上一場的檔案，從頭開始。 */
    public void reset() throws IOException {
        close();
        if (!dir.isDirectory() && !dir.mkdirs()) {
            throw new IOException("mkdirs failed");
        }
        delete(HEAD);
        delete(TAIL0);
        delete(TAIL1);
        headBytes = tailBytes = droppedBytes = 0;
        headFull = false;
    }

    /** 寫一行（呼叫端給的字串要含換行）。每行都 flush，行程被系統殺掉時已寫的都在磁碟上。 */
    public void write(String line) throws IOException {
        byte[] raw = line.getBytes(StandardCharsets.UTF_8);
        if (!headFull && headBytes + raw.length <= headLimit) {
            if (headOut == null) {
                headOut = new FileOutputStream(new File(dir, HEAD), true);
            }
            headOut.write(raw);
            headOut.flush();
            headBytes += raw.length;
            return;
        }
        headFull = true;
        if (tailOut != null && tailBytes + raw.length > tailLimit) {
            rotate();
        }
        if (tailOut == null) {
            tailOut = new FileOutputStream(new File(dir, TAIL0), true);
        }
        tailOut.write(raw);
        tailOut.flush();
        tailBytes += raw.length;
    }

    private void rotate() throws IOException {
        tailOut.close();
        tailOut = null;
        File t1 = new File(dir, TAIL1);
        if (t1.exists()) {
            droppedBytes += t1.length();
            if (!t1.delete()) {
                throw new IOException("delete failed");
            }
        }
        if (!new File(dir, TAIL0).renameTo(t1)) {
            throw new IOException("rename failed");
        }
        tailBytes = 0;
        if (droppedBytes > 0) {
            tailOut = new FileOutputStream(new File(dir, TAIL0), true);
            byte[] note = ("[VIPLE-LOGDROP] recorder dropped " + droppedBytes
                    + " bytes of older lines between the session start and here\n").getBytes(StandardCharsets.UTF_8);
            tailOut.write(note);
            tailOut.flush();
            tailBytes += note.length;
        }
    }

    public void close() {
        try {
            if (headOut != null) {
                headOut.close();
            }
        } catch (IOException ignored) {
        }
        try {
            if (tailOut != null) {
                tailOut.close();
            }
        } catch (IOException ignored) {
        }
        headOut = null;
        tailOut = null;
    }

    /** 讀回 head＋tail.1＋tail.0；沒有檔案回空字串。 */
    public static String read(File dir) {
        StringBuilder out = new StringBuilder();
        append(out, new File(dir, HEAD));
        append(out, new File(dir, TAIL1));
        append(out, new File(dir, TAIL0));
        return out.toString();
    }

    private static void append(StringBuilder out, File file) {
        if (!file.isFile()) {
            return;
        }
        InputStream in = null;
        try {
            in = new FileInputStream(file);
            java.io.ByteArrayOutputStream buf = new java.io.ByteArrayOutputStream((int) Math.min(file.length(), 1 << 20));
            byte[] chunk = new byte[16384];
            int n;
            while ((n = in.read(chunk)) > 0) {
                buf.write(chunk, 0, n);
            }
            out.append(new String(buf.toByteArray(), StandardCharsets.UTF_8));
        } catch (IOException ignored) {
        } finally {
            if (in != null) {
                try {
                    in.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    private void delete(String name) throws IOException {
        File f = new File(dir, name);
        if (f.exists() && !f.delete()) {
            throw new IOException("delete failed");
        }
    }
}
