package com.limelight.nvstream;

public interface NvConnectionListener {
    void stageStarting(String stage);
    void stageComplete(String stage);
    void stageFailed(String stage, int portFlags, int errorCode);

    // §LOGFIX-1215 LD-010：host 用 HTTP 拒絕 /launch 或 /resume 時，在 displayMessage、stageFailed 之前呼叫。
    // httpCode 是 host 回的 status_code，hostReason 是清理過的 status_message（純文字、已限長；沒有就是空字串）。
    // 以前只有數字代碼到得了失敗畫面，host 說的原因在半路被丟掉。
    default void launchRejected(int httpCode, String hostReason) {
    }
    
    void connectionStarted();
    void connectionTerminated(int errorCode);
    void connectionStatusUpdate(int connectionStatus);
    
    void displayMessage(String message);
    void displayTransientMessage(String message);

    void rumble(short controllerNumber, short lowFreqMotor, short highFreqMotor);
    void rumbleTriggers(short controllerNumber, short leftTrigger, short rightTrigger);

    void setHdrMode(boolean enabled, byte[] hdrMetadata);

    void setMotionEventState(short controllerNumber, byte motionType, short reportRateHz);

    void setControllerLED(short controllerNumber, byte r, byte g, byte b);
}
