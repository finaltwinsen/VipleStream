#pragma once

#include <QString>
#include <QStringList>

// §LOGDROP：規則與 moonlight-android 的 LogRedactor 逐條相同，給上傳前遮罩用。
// 例外是 §LOG-KEYFIELD（請求網址裡的金鑰欄位）：只有這裡有，Android 的 log 本來就不寫 /pair、/launch、/resume 的網址。
// §REPORT-TOKEN（token 欄位、Authorization／Bearer）也只有這裡有：檔案傳輸的 token 只在這個 client 出現，問題回報的
// 文字（issuesanitizer.cpp）也經過這裡。
class LogRedactor
{
public:
    static QString redact(const QString& text, const QStringList& extraSecrets);

private:
    LogRedactor() = delete;
};
