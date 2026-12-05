#pragma once

#include "nvaddress.h"

#include <QSslCertificate>
#include <QString>

// §TS-RELAY（2026-12-05）：開 VR 串流前的往返時間檢查發現 VPN 走中繼時，請主機那一端也對這台打洞
// （主機的 HTTPS 端點 /viple/tspunch：已配對才打得到，主機用連線的來源位址當對象，有頻率限制）。
// 打洞要兩端同時做才打得通；串流還沒開始時主機沒有場次、不會自己打，所以要有這一個請求。
// 串流開始之後兩端各自的 §TS-PATH 監看會自己重複打，不經過這裡。
//
// 全部在 GUI 執行緒呼叫；請求丟到 QThreadPool 做，不等結果。主機是舊版（沒有這個端點）時只記一行 log。
class TailscaleHostPunch
{
public:
    // 接下來要開的那一場的主機（AppModel::vrLaunchTarget() 每次開 VR 串流前都會設）。address 是空的＝清掉。
    // 順便把 VrPreflightCheck 的打洞函式接到 TailscalePath 與這個類別（只接一次）
    static void setTarget(const NvAddress& address, quint16 httpsPort, const QSslCertificate& serverCert);

    // 請主機打一輪。host 必須是 setTarget() 的那個位址（不含埠），否則不送；上一個請求還沒回來也不送
    static void request(const QString& host);
};
