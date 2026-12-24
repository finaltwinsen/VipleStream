package com.limelight.binding.video;

import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES30;
import android.os.Process;
import android.util.Log;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.ArrayDeque;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * §FRUC-ANDROID-PRESENTER（2.1.137）：把畫好的畫面送上螢幕的執行緒。
 *
 * <p>系統只給視窗三個左右的顯示緩衝，影像排在約 30 ms 後顯示時，eglSwapBuffers 會一直等到前面的顯示完。原本
 * 跟補幀在同一條執行緒，小米平板 120 Hz 三倍每 25 ms 有 24.6 ms 卡在送出（兩倍每 16.7 ms 約 13 ms），下一張主機畫面
 * 只能在解碼器裡排隊，延遲多出 10～25 ms。分開之後，補幀不必等顯示。</p>
 *
 * <p>這條執行緒有自己的 EGL context（跟補幀的共用貼圖與 program），視窗 surface 只由它使用。</p>
 */
final class FrucPresenter {
    private static final String TAG = "FRUC";
    private static final long REPORT_NS = 10_000_000_000L;
    private static final long GPU_WAIT_NS = 100_000_000L;

    private static final int EGL_CONTEXT_PRIORITY_LEVEL_IMG = 0x3100;
    private static final int EGL_CONTEXT_PRIORITY_HIGH_IMG = 0x3101;

    private static final class Item {
        int tex;
        long fence;
        long presentNs;
        boolean scheduled;

        void set(int tex, long fence, long presentNs, boolean scheduled) {
            this.tex = tex;
            this.fence = fence;
            this.presentNs = presentNs;
            this.scheduled = scheduled;
        }
    }

    private static final Item STOP = new Item();
    private static final float[] IDENTITY = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

    private final EGLDisplay display;
    private final EGLSurface window;
    private final EGLContext context;
    private final FrucTexturePool pool;
    private final int program;
    private final int uTexMatrix;
    private final int aPosition;
    private final int aTexCoord;
    private final int fallbackW;
    private final int fallbackH;

    // 用可重用的 Item 佇列：LinkedBlockingQueue 每送一張會配置 Item 與 linked node，補幀期間每幀送兩三張，
    // 這裡改成 ArrayDeque＋wait/notify，處理完的 Item 放回 recycled，穩態不再配置。
    private final Object queueLock = new Object();
    private final ArrayDeque<Item> queue = new ArrayDeque<>();
    private final ArrayDeque<Item> recycled = new ArrayDeque<>();
    private final CountDownLatch ready = new CountDownLatch(1);
    private final boolean highPriority;
    private final FrucLeadTuner leadTuner = new FrucLeadTuner();
    private volatile boolean usable = false;
    private volatile boolean stopping = false;
    private volatile long deadlineNs = FrucPresentPacer.DEFAULT_DEADLINE_NS;
    private Thread thread;

    private final FloatBuffer quad;
    private final int[] size = new int[2];
    private int lastW = -1;
    private int lastH = -1;
    private boolean swapFailedLogged = false;

    FrucPresenter(EGLDisplay display, EGLConfig config, EGLContext share, EGLSurface window, FrucTexturePool pool,
                  int program, int uTexMatrix, int aPosition, int aTexCoord, int videoW, int videoH) {
        this.display = display;
        this.window = window;
        this.pool = pool;
        this.program = program;
        this.uTexMatrix = uTexMatrix;
        this.aPosition = aPosition;
        this.aTexCoord = aTexCoord;
        this.fallbackW = videoW;
        this.fallbackH = videoH;
        // 高優先權：貼上螢幕只要不到 1 ms，不該排在第二張補幀的計算（可達 10 ms）後面。驅動不支援就用一般的
        final String ext = EGL14.eglQueryString(display, EGL14.EGL_EXTENSIONS);
        EGLContext c = null;
        if (ext != null && ext.contains("EGL_IMG_context_priority")) {
            c = EGL14.eglCreateContext(display, config, share, new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 3,
                    EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL14.EGL_NONE}, 0);
        }
        this.highPriority = c != null && c != EGL14.EGL_NO_CONTEXT;
        this.context = highPriority ? c : EGL14.eglCreateContext(display, config, share,
                new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE}, 0);
        final float[] v = {
            -1f, -1f, 0f, 1f,
            -1f, 1f, 0f, 0f,
            1f, -1f, 1f, 1f,
            1f, 1f, 1f, 0f,
        };
        quad = ByteBuffer.allocateDirect(v.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(v).position(0);
    }

    /** @return false＝這台裝置建不起來，呼叫端要 stop() 後改回單執行緒 */
    boolean start() {
        if (context == null || context == EGL14.EGL_NO_CONTEXT) {
            return false;
        }
        thread = new Thread(new Runnable() {
            @Override
            public void run() {
                loop();
            }
        }, "viple-fruc-present");
        thread.start();
        try {
            return ready.await(1, TimeUnit.SECONDS) && usable;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return false;
        }
    }

    boolean isHighPriority() { return highPriority; }

    /** 依實際趕不上的比例多排的提前量。 */
    long extraLeadNs() { return leadTuner.extraNs(); }

    void setPresentDeadline(long ns) {
        deadlineNs = ns > 0 && ns <= FrucPresentPacer.MAX_DEADLINE_NS ? ns : FrucPresentPacer.DEFAULT_DEADLINE_NS;
    }

    /**
     * 補幀執行緒呼叫：這張已經畫好（指令已送出），排在 presentNs 顯示。
     * scheduled＝false：沒有補幀、收到就直接顯示的（連線差、第一張）。它的時間就是「現在」，本來就不會趕上，
     * 不可以拿來推高提前量——否則連線恢復之後還會多延遲一分多鐘。
     */
    void submit(int tex, long presentNs, boolean scheduled) {
        if (stopping) {
            return;
        }
        pool.retain(tex);
        final long fence = GLES30.glFenceSync(GLES30.GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        GLES30.glFlush();
        synchronized (queueLock) {
            if (stopping) {
                // stop() 已送出 STOP，消費者不會再取這一張；不要留下沒人刪的 fence。
                GLES30.glDeleteSync(fence);
                pool.release(tex);
                return;
            }
            Item it = recycled.pollFirst();
            if (it == null) {
                it = new Item();
            }
            it.set(tex, fence, presentNs, scheduled);
            queue.addLast(it);
            queueLock.notifyAll();
        }
    }

    /** @return false＝執行緒沒有在時限內結束 */
    boolean stop() {
        stopping = true;
        pool.close();
        synchronized (queueLock) {
            queue.addLast(STOP);
            queueLock.notifyAll();
        }
        boolean ended = true;
        if (thread != null) {
            try {
                thread.join(1000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
            ended = !thread.isAlive();
            if (!ended) {
                Log.w(TAG, "[VIPLE-FRUC-PRESENT] present thread did not stop in time");
            }
        }
        if (context != null && context != EGL14.EGL_NO_CONTEXT) {
            EGL14.eglDestroyContext(display, context);
        }
        return ended;
    }

    private void loop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
        usable = EGL14.eglMakeCurrent(display, window, window, context);
        if (usable) {
            EGL14.eglSwapInterval(display, 1);
        }
        ready.countDown();
        if (!usable) {
            Log.w(TAG, "[VIPLE-FRUC-PRESENT] eglMakeCurrent failed (0x" + Integer.toHexString(EGL14.eglGetError()) + ")");
            return;
        }
        long windowStart = System.nanoTime();
        int presented = 0;
        int behind = 0;
        long swapNs = 0;
        long swapMaxNs = 0;
        boolean interrupted = false;
        while (true) {
            final Item it;
            synchronized (queueLock) {
                while (queue.isEmpty() && !interrupted) {
                    try {
                        queueLock.wait();
                    } catch (InterruptedException e) {
                        interrupted = true;
                    }
                }
                if (interrupted) {
                    break;
                }
                it = queue.removeFirst();
            }
            if (it == STOP) {
                break;
            }
            if (stopping) {
                GLES30.glDeleteSync(it.fence);
                pool.release(it.tex);
                recycleItem(it);
                continue;
            }
            // 等 GPU 真的畫完才送出：系統不必再等，也才知道有沒有趕上排定的時間
            if (it.fence != 0L) {
                GLES30.glClientWaitSync(it.fence, 0, GPU_WAIT_NS);
                GLES30.glDeleteSync(it.fence);
            }
            final long readyNs = System.nanoTime();
            final boolean late = readyNs + deadlineNs > it.presentNs;
            if (it.scheduled) {
                if (late) {
                    behind++;
                }
                leadTuner.note(late);
            }
            draw(it.tex);
            final long done = GLES30.glFenceSync(GLES30.GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            final long old = pool.setFence(it.tex, done);
            if (old != 0L) {
                GLES30.glDeleteSync(old);
            }
            EGLExt.eglPresentationTimeANDROID(display, window, it.presentNs);
            if (!EGL14.eglSwapBuffers(display, window) && !swapFailedLogged) {
                swapFailedLogged = true;
                Log.w(TAG, "[VIPLE-FRUC-PRESENT] eglSwapBuffers failed (0x" + Integer.toHexString(EGL14.eglGetError()) + ")");
            }
            pool.release(it.tex);
            recycleItem(it);
            final long now = System.nanoTime();
            presented++;
            swapNs += now - readyNs;
            swapMaxNs = Math.max(swapMaxNs, now - readyNs);
            if (now - windowStart >= REPORT_NS) {
                Log.i(TAG, String.format(java.util.Locale.US,
                        "[VIPLE-FRUC-PRESENT] 10s: presented=%d behind=%d swap_ms avg=%.2f max=%.2f queued=%d extra_lead_ms=%.1f",
                        presented, behind, swapNs / 1_000_000.0 / presented, swapMaxNs / 1_000_000.0, queueSize(),
                        leadTuner.extraNs() / 1_000_000.0));
                windowStart = now;
                presented = 0;
                behind = 0;
                swapNs = 0;
                swapMaxNs = 0;
            }
        }
        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
        EGL14.eglReleaseThread();
    }

    private void recycleItem(Item it) {
        synchronized (queueLock) {
            recycled.addLast(it);
        }
    }

    private int queueSize() {
        synchronized (queueLock) {
            return queue.size();
        }
    }

    private void draw(int tex) {
        // §ASPECT-1610：用顯示 Surface 的實際尺寸（跟 FrucRenderer.blitToScreen 一致）
        int w = fallbackW;
        int h = fallbackH;
        EGL14.eglQuerySurface(display, window, EGL14.EGL_WIDTH, size, 0);
        EGL14.eglQuerySurface(display, window, EGL14.EGL_HEIGHT, size, 1);
        if (size[0] > 0 && size[1] > 0) {
            w = size[0];
            h = size[1];
        }
        if (w != lastW || h != lastH) {
            lastW = w;
            lastH = h;
            Log.i(TAG, "[VIPLE-ASPECT] FRUC output surface " + w + "x" + h + " (video " + fallbackW + "x" + fallbackH + ")");
        }
        GLES30.glBindFramebuffer(GLES30.GL_FRAMEBUFFER, 0);
        GLES30.glViewport(0, 0, w, h);
        GLES30.glUseProgram(program);
        GLES30.glActiveTexture(GLES30.GL_TEXTURE0);
        GLES30.glBindTexture(GLES30.GL_TEXTURE_2D, tex);
        GLES30.glUniformMatrix4fv(uTexMatrix, 1, false, IDENTITY, 0);
        quad.position(0);
        GLES30.glVertexAttribPointer(aPosition, 2, GLES30.GL_FLOAT, false, 16, quad);
        GLES30.glEnableVertexAttribArray(aPosition);
        quad.position(2);
        GLES30.glVertexAttribPointer(aTexCoord, 2, GLES30.GL_FLOAT, false, 16, quad);
        GLES30.glEnableVertexAttribArray(aTexCoord);
        GLES30.glDrawArrays(GLES30.GL_TRIANGLE_STRIP, 0, 4);
    }
}
