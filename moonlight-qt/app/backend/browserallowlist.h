#pragma once

#include <QString>
#include <QStringList>
#include <QUrl>

// VipleStream §VR-PLAYER-ALLOW（2026-12-09）：影片模式內建瀏覽器（VideoBrowser.qml）的主框架網址白名單。
//
// 內建瀏覽器只用來在 YouTube 上選片，所以主框架（網址列、點連結、target=_blank、伺服器轉址、上一頁／重新整理）
// 只放行 YouTube 本身，以及登入與 cookie 同意時會轉過去的 Google 帳號頁面。
// 網頁裡的子資源與 iframe 不經過這裡（擋了播放器會壞）。
//
// 比對規則：
//   - 只接受 https（以及 about:blank）；
//   - 不可帶使用者名稱／密碼；埠只能是預設（不寫或 443）；
//   - host 先經 QUrl 正規化（小寫、IDN 轉成 ACE/punycode、去掉結尾的點），
//     等於名單上的網域、或以「.網域」結尾才算符合（youtube.com 符合 www.youtube.com，不符合 evilyoutube.com）。
// 純函式、只用 Qt Core，Windows／Linux 都編得過，單元測試直接編這個檔。
namespace BrowserAllowlist
{

// 名單（ACE、小寫）。每一項的來源寫在 .cpp
const QStringList& domains();

// host 正規化成比對用的形式（小寫 ACE、去掉結尾的點）；沒有 host 回空字串
QString normalizedHost(const QUrl& url);

// 主框架要不要放行。extraOrigin 有效時，scheme／host／埠完全相同的網址也放行
// （dev 參數 --dev-video url= 指定的測試頁；不做網域後綴比對）
bool isAllowed(const QUrl& url, const QUrl& extraOrigin = QUrl());

} // namespace BrowserAllowlist
