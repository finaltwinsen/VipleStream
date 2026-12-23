package com.limelight.computers;

import java.util.HashSet;
import java.util.Set;

/**
 * §REVIEW-1224 S3-4：自動探索（mDNS）能把清單加到幾台。每一台都會寫進資料庫、多一條輪詢執行緒，而公告是同網段任何
 * 裝置都能送的，所以和桌面版一樣最多到 64 台。手動加入、已經在清單裡的不受限。
 *
 * 查詢一台要好幾秒，查完才進清單；正在查的先佔名額，同時查好幾台才不會一起超過。
 * 不是執行緒安全的：呼叫端要持有清單的鎖。
 */
final class DiscoveryLimit {
    static final int MAX_PCS = 64;

    private final Set<String> adding = new HashSet<>();

    /**
     * @param known 這台已經在清單裡
     * @param listed 清單裡現在有幾台
     * @return 可以加；之後一定要呼叫 release()
     */
    boolean reserve(String uuid, boolean known, int listed) {
        if (!known && !adding.contains(uuid) && listed + adding.size() >= MAX_PCS) {
            return false;
        }
        if (!known) {
            adding.add(uuid);
        }
        return true;
    }

    /** 加完了（已經在清單裡）或放棄了 */
    void release(String uuid) {
        adding.remove(uuid);
    }
}
