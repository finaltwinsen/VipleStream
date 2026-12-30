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

    // §CLIENT-CURSOR：這場協商結果（host 回 <VipleStreamClientCursor>1）。在 NvConnection 的連線
    // 執行緒呼叫（startApp 成功後、stageComplete 前），實作端要自己轉到 UI 執行緒。
    default void clientCursorNegotiated(boolean enabled) {
    }

    // §CLIENT-CURSOR：host 送來的游標狀態（0x5516 種類 1）。在 common-c 接收執行緒經 JNI 進來，
    // 實作端不可在這個呼叫裡碰 UI；資料已複製，慢工夫排到主執行緒再做。
    default void clientCursorState(int state, int shapeId, int x, int y, int displayWidth, int displayHeight) {
    }

    // §CLIENT-CURSOR：形狀的一段（0x5516 種類 2），data 是這一段的副本（最多 1024 位元組）。
    default void clientCursorChunk(int shapeId, int width, int height, int hotX, int hotY, int offset, byte[] data) {
    }
}
