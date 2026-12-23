package com.limelight.transfer;

import java.util.function.LongSupplier;

/**
 * §REVIEW-1224 S3-9：收主機送來的檔時的上限（純邏輯，不碰 Android API）。
 *
 * 檔案大小是主機宣告的，所以要看兩件事：收到的不能比宣告的多；儲存空間也不能被寫滿，宣告得再大都一樣。
 * 與 moonlight-qt 的 streaming/transfer/downloadlimits.h 是同一套規則，改一邊要改另一邊。
 */
final class DownloadLimits {
    /** 輪詢、分段上傳這些端點的回應：正常的不到 1 KB */
    static final long MAX_REPLY_BYTES = 1024 * 1024;
    /** 收完之後要剩這麼多空間，但最多留可用空間的一半：空間快滿的裝置照樣收得到小檔（host 收檔也是這個想法） */
    static final long KEEP_FREE_BYTES = 1024L * 1024 * 1024;
    /** 每寫這麼多就重看一次剩餘空間（同時有別的程式在寫） */
    static final long SPACE_CHECK_STEP = 64L * 1024 * 1024;

    private final long declared;
    private long done;  // 不會超過 declared
    private long nextSpaceCheck;

    /** @param declared 命令裡的 size；沒帶、負數都當 0 */
    DownloadLimits(long declared) {
        this.declared = Math.max(declared, 0);
    }

    /**
     * 接下來要寫 n 位元組（開始前先用 0 問一次）。回 null＝可以寫，否則是中止的原因。
     *
     * @param freeSpace 可用空間的位元組數，負的＝查不到，這一項就不看
     */
    String next(long n, LongSupplier freeSpace) {
        if (n > declared - done) {
            return "size_mismatch";
        }
        if (done >= nextSpaceCheck) {
            nextSpaceCheck = done + SPACE_CHECK_STEP;
            long avail = freeSpace.getAsLong();
            if (avail >= 0 && avail - (declared - done) < Math.min(KEEP_FREE_BYTES, avail / 2)) {
                return "no_space";
            }
        }
        done += n;
        return null;
    }

    /** 收完了。回 null＝大小對得上。宣告 0 就是空的檔，收到任何東西都不對 */
    String finish() {
        return done == declared ? null : "size_mismatch";
    }

    long done() {
        return done;
    }

    /** 進度，0～20（每 5% 一格）；-1＝空的檔，沒有進度 */
    int bucket() {
        return declared == 0 ? -1 : (int) (done * 20.0 / declared);
    }
}
