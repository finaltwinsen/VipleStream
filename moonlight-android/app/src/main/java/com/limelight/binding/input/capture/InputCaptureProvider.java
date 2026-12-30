package com.limelight.binding.input.capture;

import android.view.MotionEvent;

public abstract class InputCaptureProvider {
    protected boolean isCapturing;
    protected boolean isCursorVisible;

    public void enableCapture() {
        isCapturing = true;
        hideCursor();
    }
    public void disableCapture() {
        isCapturing = false;
        showCursor();
    }

    public void destroy() {}

    public boolean isCapturingEnabled() {
        return isCapturing;
    }

    public boolean isCapturingActive() {
        return isCapturing;
    }

    public void showCursor() {
        isCursorVisible = true;
    }

    public void hideCursor() {
        isCursorVisible = false;
    }

    // §CLIENT-CURSOR：本機指標模式要放開指標擷取、切回來再抓回去。只有真的有擷取的 provider
    // （AndroidNative）需要覆寫；其他 provider 保持原本行為（no-op）。
    public void beginLocalPointer() {}

    /** 結束本機指標模式；requestCapture＝真的要把指標擷取抓回來（不只是清掉本機圖案）。 */
    public void endLocalPointer(boolean requestCapture) {}

    public boolean isLocalPointerActive() {
        return false;
    }

    public boolean eventHasRelativeMouseAxes(MotionEvent event) {
        return false;
    }

    public float getRelativeAxisX(MotionEvent event) {
        return 0;
    }

    public float getRelativeAxisY(MotionEvent event) {
        return 0;
    }

    public void onWindowFocusChanged(boolean focusActive) {}
}
