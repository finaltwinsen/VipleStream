package com.limelight.nvstream;

import com.limelight.binding.video.FrucSession;

public interface NvConnectionListener {
    void stageStarting(String stage);
    void stageComplete(String stage);
    void stageFailed(String stage, int portFlags, int errorCode);

    // §LOGFIX-1215 LD-010：host 用 HTTP 拒絕 /launch 或 /resume 時，在 displayMessage、stageFailed 之前呼叫。
    // httpCode 是 host 回的 status_code，hostReason 是清理過的 status_message（純文字、已限長；沒有就是空字串）。
    // 以前只有數字代碼到得了失敗畫面，host 說的原因在半路被丟掉。
    default void launchRejected(int httpCode, String hostReason) {
    }

    // §TAKEOVER-ASK：主機上的場次是別台裝置（ownerName）開的，要不要接手。在連線執行緒呼叫，等使用者回答才返回。
    // 不接手時由實作的那一方自己離開畫面；不問的實作回 false，照舊顯示主機給的拒絕原因。
    default boolean confirmTakeover(String ownerName) {
        return false;
    }

    // 這一場不補幀，主機會送完整的 fullFps（主機不支援、太舊或拒絕）。在 stageComplete 之前、解碼器 setup 之前呼叫。
    default void interpolationDropped(FrucSession.Reason reason, int fullFps) {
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
