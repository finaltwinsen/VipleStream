package com.limelight.utils;

import android.content.Context;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * §LOGDROP-REC：串流畫面開著時，用 `logcat --pid` 持續把自己的 log（過濾規則同上傳）寫進
 * files/logdrop_rec/。場次結束上傳時讀這份，再用 {@link LogcatMerge} 接上結束當下的 logcat。
 * 行程當掉時檔案留在磁碟上，下次啟動的當機上傳一起帶。沒同意上傳就不錄。
 */
public final class LogcatRecorder {
    private static final String TAG = "VipleStream";
    private static final String DIR = "logdrop_rec";
    private static final Object LOCK = new Object();
    private static java.lang.Process process;
    private static Thread pump;
    private static long generation;
    private static File activeDir;

    private LogcatRecorder() {
    }

    public static void start(Context ctx) {
        if (ctx == null || !LogDrop.isAutoEnabled(ctx)) {
            return;
        }
        final File dir = new File(ctx.getApplicationContext().getFilesDir(), DIR);
        synchronized (LOCK) {
            stopLocked();
            final long gen = ++generation;
            final RecorderFiles files = new RecorderFiles(dir);
            try {
                files.reset();
                // 往前多抓 30 秒：畫面建立前（挑更新率、版面）已經印了一些
                String since = new SimpleDateFormat("MM-dd HH:mm:ss.SSS", Locale.US)
                        .format(new Date(System.currentTimeMillis() - 30000L));
                process = Runtime.getRuntime().exec(new String[] {
                        "logcat", "-v", "threadtime", "-T", since, "--pid=" + android.os.Process.myPid()
                });
            } catch (Exception error) {
                Log.w(TAG, "[VIPLE-LOGDROP] recorder start failed " + error.getClass().getSimpleName());
                files.close();
                process = null;
                return;
            }
            activeDir = dir;
            final java.lang.Process proc = process;
            pump = new Thread(new Runnable() {
                @Override
                public void run() {
                    pumpLines(proc, files, gen);
                }
            }, "viple-logdrop-rec");
            pump.setDaemon(true);
            pump.start();
            Log.i(TAG, "[VIPLE-LOGDROP] recorder started");
        }
    }

    private static void pumpLines(java.lang.Process proc, RecorderFiles files, long gen) {
        BufferedReader reader = null;
        try {
            reader = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8));
            boolean previousKept = false;
            String line;
            while ((line = reader.readLine()) != null) {
                synchronized (LOCK) {
                    if (gen != generation) {
                        break;
                    }
                }
                boolean keep = LogDrop.keepLogcatLine(line, previousKept);
                previousKept = keep;
                if (keep) {
                    files.write(line + "\n");
                }
            }
        } catch (Exception ignored) {
            // 行程被 stop() 收掉時讀取會丟例外，正常
        } finally {
            files.close();
            if (reader != null) {
                try {
                    reader.close();
                } catch (Exception ignored) {
                }
            }
        }
    }

    /** 停止錄製，檔案留著。 */
    public static void stop() {
        synchronized (LOCK) {
            stopLocked();
        }
    }

    private static void stopLocked() {
        ++generation;
        if (process != null) {
            process.destroy();
            process = null;
        }
        Thread t = pump;
        pump = null;
        if (t != null && t != Thread.currentThread()) {
            try {
                t.join(500);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            }
        }
    }

    /** 場次結束：停止並讀回這一場錄到的內容（沒錄回空字串）。 */
    public static String stopAndRead() {
        File dir;
        synchronized (LOCK) {
            stopLocked();
            dir = activeDir;
            activeDir = null;
        }
        return dir == null ? "" : RecorderFiles.read(dir);
    }

    /** 當機上傳：讀上一個行程留下的檔案（這個行程正在錄就不讀，那是這一場的）。 */
    public static String readLeftover(Context ctx) {
        if (ctx == null) {
            return "";
        }
        synchronized (LOCK) {
            if (process != null) {
                return "";
            }
        }
        return RecorderFiles.read(new File(ctx.getApplicationContext().getFilesDir(), DIR));
    }
}
