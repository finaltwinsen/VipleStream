#pragma once

#include <QString>
#include <QStringList>

// §VIPLE-REPORT：問題回報（GitHub issue 的標題、描述、環境摘要、LogDrop 錯誤字串，以及 QR 網址裡的同一批欄位）
// 送出前的去識別化。原本寫在 ProblemReporter::sanitizeForIssue 裡，抽出來才能不連 UI 單獨測（行為不變）；
// 只依賴 QtCore 與 LogRedactor。
namespace IssueSanitizer
{
// 先套 LogRedactor::redact（IP、MAC、email、使用者目錄、已知名稱、金鑰欄位、token 欄位），
// 再遮使用者可能從 log 貼進描述的帳號路徑、UUID、配對與序號欄位、GitHub token、裝置名稱欄位。
QString sanitize(const QString& text, const QStringList& extraSecrets);
}
