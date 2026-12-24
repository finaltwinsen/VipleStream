// 桌面 client 發行檔名的選檔測試（app/backend/updateassetrules.h）。
//
// header 自己說可以離線測：平台用 makePlatform 假造，不呼叫 detectPlatform，
// 也不建 QCoreApplication。建置方式見同目錄的 run_tests.ps1（MSVC + Qt6Core）。
//
// 函式裡的 static QRegularExpression 會活到程序結束。main 返回時 Qt 的靜態清理
// 可能比它們早，產品的 --help 路徑也為了同一件事改走不跑解構的結束方式。
// 結果印完就 quick_exit，避免把選檔結果跟解構順序混在一起。

#include "../../app/backend/updateassetrules.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <vector>

using namespace UpdateAssetRules;

namespace {

int g_Checks = 0;
int g_Failures = 0;
const char* g_Case = "";

void check(bool ok, const char* expr, int line)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        std::printf("FAIL %s (line %d): %s\n", g_Case, line, expr);
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

void beginCase(const char* name)
{
    g_Case = name;
}

const char* kWinNew = "VipleStream-Client-2.0.400-windows-x64.zip";
// §RELEASE-NAMES：2.0.417 以前的舊短檔名，2.1.28 起不再收（kWinOld、kRunOld）
const char* kWinOld = "VipleStream-Client-2.0.400.zip";
const char* kAppImage = "VipleStream-Client-2.0.400-linux-x64.AppImage";
const char* kDebName = "VipleStream-Client-2.0.400-linux-x64.deb";
const char* kFlatpak = "VipleStream-Client-2.0.400-linux-arm64.flatpak";
const char* kRunNew = "VipleStream-SteamFrame-2.0.400-linux-arm64.run";
const char* kRunOld = "VipleStream-SteamFrame-2.0.400.run";
const char* kQuestApk = "VipleStream-Quest-2.0.400-android-arm64.apk";

const char* kWinEvil[] = {
    "VipleStream-Client-2.0.400-evil.zip",
    "VipleStream-Client-2.0.400-debug.zip",
    "VipleStream-Client-2.0.400-windows-x64-evil.zip",
    "VipleStream-Client-2.0.400-windows-x64-debug.zip",
    "VipleStream-Client-2.0.400-windows-arm64.zip",
    "VipleStream-Client-2.0.400-Windows-x64.zip",
    "VipleStream-Client-2.0.400-windows-x64.ZIP",
    "viplestream-client-2.0.400-windows-x64.zip",
    "VipleStream-Client-2.0.399-windows-x64.zip",
    "VipleStream-Client-2.0.400-windows-x64.zip.exe",
    "VipleStream-Client-2.0.400.zip.bak",
    "VipleStream-Client-2.0.400.ZIP",
};

const char* kAppEvil[] = {
    "VipleStream-Client-2.0.400-linux-x64-evil.AppImage",
    "VipleStream-Client-2.0.400-linux-x64-debug.AppImage",
    "VipleStream-Client-2.0.400-linux-x64.appimage",
    "VipleStream-Client-2.0.400-linux-x64.AppImage.bak",
};

const char* kDebEvil[] = {
    "VipleStream-Client-2.0.400-linux-x64-evil.deb",
    "VipleStream-Client-2.0.400-linux-x64-debug.deb",
    "VipleStream-Client-2.0.400-linux-x64.DEB",
    "VipleStream-Client-2.0.400.deb",
    "VipleStream-Client-2.0.400-linux-x64.deb.bak",
};

const char* kRunEvil[] = {
    "VipleStream-SteamFrame-2.0.400-evil.run",
    "VipleStream-SteamFrame-2.0.400-debug.run",
    "VipleStream-SteamFrame-2.0.400-linux-arm64-evil.run",
    "VipleStream-SteamFrame-2.0.400-linux-arm64-debug.run",
    "VipleStream-SteamFrame-2.0.400-linux-arm64.RUN",
    "viplestream-steamframe-2.0.400-linux-arm64.run",
    "VipleStream-SteamFrame-2.0.399-linux-arm64.run",
    "VipleStream-SteamFrame-2.0.400-linux-arm64.run.bak",
    "VipleStream-SteamFrame-Install-2.0.400.sh",
    "VipleStream-SteamFrame-2.0.400-linux-arm64-install.sh",
    "VipleStream-Client-2.0.400-linux-arm64-evil.flatpak",
};

const char* kQuestEvil[] = {
    "VipleStream-Quest-2.0.400-android-arm64-debug.apk",
    "VipleStream-Quest-2.0.400-android-arm.apk",
    "VipleStream-Quest-2.0.400-android-arm64-evil.apk",
    "VipleStream-Quest-2.0.400-Android-arm64.apk",
    "VipleStream-Quest-2.0.400-android-arm64.APK",
    "VipleStream-Quest-2.0.399-android-arm64.apk",
    "VipleStream-Quest-2.0.400-android-arm64.apk.bak",
    "VipleStream-Android-2.0.400-android-arm.apk",
    "VipleStream-Android-2.0.400.apk",
};

QJsonObject releaseOf(const std::vector<const char*>& names)
{
    QJsonObject rel;
    rel.insert(QStringLiteral("tag_name"), QStringLiteral("v2.0.400"));
    QJsonArray assets;
    for (const char* name : names) {
        QJsonObject asset;
        asset.insert(QStringLiteral("name"), QString::fromLatin1(name));
        // 每個 asset 的網址都含自己的檔名。選錯列時，名字對了網址也會對不上。
        asset.insert(QStringLiteral("browser_download_url"),
                     QStringLiteral("https://example.invalid/") + QString::fromLatin1(name));
        assets.append(asset);
    }
    rel.insert(QStringLiteral("assets"), assets);
    return rel;
}

QJsonObject releaseOf(std::initializer_list<const char*> names)
{
    return releaseOf(std::vector<const char*>(names));
}

std::vector<const char*> listed(const char* const* items, std::size_t count, std::initializer_list<const char*> tail)
{
    std::vector<const char*> out(items, items + count);
    out.insert(out.end(), tail.begin(), tail.end());
    return out;
}

void expectOk(const char* caseName, const Platform& platform, const QJsonObject& release,
              const char* assetName, AssetAction action)
{
    beginCase(caseName);
    const ReleasePlan plan = planRelease(release, platform, QStringLiteral("2.0.399"));
    CHECK(plan.result == PlanResult::Ok);
    CHECK(plan.releaseVersion == QLatin1String("2.0.400"));
    CHECK(plan.assetName == QString::fromLatin1(assetName));
    CHECK(plan.assetUrl == QStringLiteral("https://example.invalid/") + QString::fromLatin1(assetName));
    CHECK(plan.action == action);
}

void expectNoMatch(const char* caseName, const Platform& platform, const QJsonObject& release)
{
    beginCase(caseName);
    const ReleasePlan plan = planRelease(release, platform, QStringLiteral("2.0.399"));
    CHECK(plan.result == PlanResult::NoMatch);
    CHECK(plan.assetName.isEmpty());
    CHECK(plan.assetUrl.isEmpty());
    CHECK(plan.action == AssetAction::Skip);
}

void expectClassify(const char* caseName, const char* name, const Platform& platform,
                    AssetAction action)
{
    beginCase(caseName);
    QString reason;
    const AssetAction got = classifyAsset(QString::fromLatin1(name), platform,
                                          QStringLiteral("2.0.400"), &reason);
    CHECK(got == action);
    if (action == AssetAction::Skip) {
        CHECK(!reason.isEmpty());
    }
}

} // namespace

int main()
{
    const Platform win = makePlatform(Os::Windows, QStringLiteral("x86_64"),
                                      QStringLiteral("x86_64"), Packaging::Plain);
    const Platform app = makePlatform(Os::Linux, QStringLiteral("x86_64"),
                                      QStringLiteral("x86_64"), Packaging::AppImage);
    const Platform deb = makePlatform(Os::Linux, QStringLiteral("x86_64"),
                                      QStringLiteral("x86_64"), Packaging::Deb);
    const Platform arm = makePlatform(Os::Linux, QStringLiteral("aarch64"),
                                      QStringLiteral("aarch64"), Packaging::Flatpak);
    const Platform quest = makePlatform(Os::Android, QStringLiteral("arm64"),
                                        QStringLiteral("arm64"), Packaging::Plain);

    expectClassify("classify windows zip", kWinNew, win, AssetAction::AutoInstall);
    expectClassify("classify windows legacy zip is not accepted", kWinOld, win, AssetAction::Skip);
    expectClassify("classify appimage", kAppImage, app, AssetAction::AutoInstall);
    expectClassify("classify deb", kDebName, deb, AssetAction::AutoInstall);
    expectClassify("classify arm64 run", kRunNew, arm, AssetAction::NotifyOnly);
    expectClassify("classify arm64 legacy run is not accepted", kRunOld, arm, AssetAction::Skip);
    expectClassify("classify arm64 flatpak", kFlatpak, arm, AssetAction::NotifyOnly);
    expectClassify("classify android quest apk", kQuestApk, quest, AssetAction::AutoInstall);

    for (const char* name : kWinEvil) {
        expectClassify("classify windows rejects extra segment", name, win, AssetAction::Skip);
    }
    for (const char* name : kAppEvil) {
        expectClassify("classify appimage rejects extra segment", name, app, AssetAction::Skip);
    }
    for (const char* name : kDebEvil) {
        expectClassify("classify deb rejects extra segment", name, deb, AssetAction::Skip);
    }
    for (const char* name : kRunEvil) {
        expectClassify("classify arm64 rejects extra segment", name, arm, AssetAction::Skip);
    }
    for (const char* name : kQuestEvil) {
        expectClassify("classify android rejects other APKs", name, quest, AssetAction::Skip);
    }

    beginCase("install mode android arm64 installs");
    CHECK(installMode(quest) == InstallMode::AutoInstall);
    beginCase("install mode android other arch unsupported");
    CHECK(installMode(makePlatform(Os::Android, QStringLiteral("x86_64"),
                                   QStringLiteral("x86_64"), Packaging::Plain))
          == InstallMode::Unsupported);

    beginCase("classify version mismatch");
    {
        QString reason;
        const AssetAction got = classifyAsset(QString::fromLatin1(kWinNew), win,
                                              QStringLiteral("2.0.401"), &reason);
        CHECK(got == AssetAction::Skip);
        CHECK(reason.contains(QLatin1String("version")));
    }

    expectClassify("appimage platform skips deb", kDebName, app, AssetAction::Skip);
    expectClassify("deb platform skips appimage", kAppImage, deb, AssetAction::Skip);
    expectClassify("windows skips run", kRunNew, win, AssetAction::Skip);
    expectClassify("arm64 skips windows zip", kWinNew, arm, AssetAction::Skip);

    expectNoMatch("windows only the legacy name", win, releaseOf({kWinOld}));
    expectOk("windows only its name", win, releaseOf({kWinNew}), kWinNew, AssetAction::AutoInstall);
    // 2.0.417 那種兩個名字都有的 release：不管順序都選現在的檔名
    expectOk("windows both names, legacy last", win, releaseOf({kWinNew, kWinOld}),
             kWinNew, AssetAction::AutoInstall);
    expectOk("windows both names, legacy first", win, releaseOf({kWinOld, kWinNew}),
             kWinNew, AssetAction::AutoInstall);
    expectOk("windows evil then both", win,
             releaseOf(listed(kWinEvil, sizeof kWinEvil / sizeof kWinEvil[0], {kWinOld, kWinNew})),
             kWinNew, AssetAction::AutoInstall);
    expectOk("windows evil then only new", win,
             releaseOf(listed(kWinEvil, sizeof kWinEvil / sizeof kWinEvil[0], {kWinNew})),
             kWinNew, AssetAction::AutoInstall);
    {
        std::vector<const char*> reversed(kWinEvil, kWinEvil + sizeof kWinEvil / sizeof kWinEvil[0]);
        reversed.insert(reversed.begin(), kWinOld);
        reversed.push_back(kWinNew);
        expectOk("windows old first, evil middle, new last", win, releaseOf(reversed),
                 kWinNew, AssetAction::AutoInstall);
    }
    expectNoMatch("windows wrong version does not fall through to the legacy name", win,
                  releaseOf({"VipleStream-Client-2.0.399-windows-x64.zip", kWinOld}));
    expectNoMatch("windows only evil", win,
                  releaseOf(std::vector<const char*>(kWinEvil, kWinEvil + sizeof kWinEvil / sizeof kWinEvil[0])));
    expectNoMatch("windows wrong case only", win,
                  releaseOf({"viplestream-client-2.0.400.zip", "VipleStream-Client-2.0.400.ZIP"}));

    expectOk("appimage only its name", app, releaseOf({kAppImage}), kAppImage, AssetAction::AutoInstall);
    expectOk("appimage evil first still picks the real name", app,
             releaseOf(listed(kAppEvil, sizeof kAppEvil / sizeof kAppEvil[0], {kDebName, kAppImage})),
             kAppImage, AssetAction::AutoInstall);
    expectOk("appimage real name last", app,
             releaseOf({kDebName, "VipleStream-Client-2.0.400-linux-x64-evil.AppImage", kAppImage}),
             kAppImage, AssetAction::AutoInstall);
    expectNoMatch("appimage does not take deb or evil", app,
                  releaseOf(listed(kAppEvil, sizeof kAppEvil / sizeof kAppEvil[0], {kDebName})));

    expectOk("deb only its name", deb, releaseOf({kDebName}), kDebName, AssetAction::AutoInstall);
    expectOk("deb evil and appimage first still picks deb", deb,
             releaseOf(listed(kDebEvil, sizeof kDebEvil / sizeof kDebEvil[0], {kAppImage, kDebName})),
             kDebName, AssetAction::AutoInstall);
    expectOk("deb real name last", deb,
             releaseOf({kAppImage, "VipleStream-Client-2.0.400-linux-x64-evil.deb", kDebName}),
             kDebName, AssetAction::AutoInstall);
    expectNoMatch("deb does not take appimage or evil", deb,
                  releaseOf(listed(kDebEvil, sizeof kDebEvil / sizeof kDebEvil[0], {kAppImage})));

    expectOk("arm64 legacy run is ignored, flatpak is used", arm, releaseOf({kRunOld, kFlatpak}),
             kFlatpak, AssetAction::NotifyOnly);
    expectNoMatch("arm64 only the legacy run", arm, releaseOf({kRunOld}));
    expectOk("arm64 run beats flatpak", arm, releaseOf({kFlatpak, kRunNew}), kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 run beats flatpak, run first", arm, releaseOf({kRunNew, kRunOld, kFlatpak}),
             kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 run beats flatpak, run last", arm, releaseOf({kFlatpak, kRunOld, kRunNew}),
             kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 evil run does not beat flatpak", arm,
             releaseOf(listed(kRunEvil, sizeof kRunEvil / sizeof kRunEvil[0], {kFlatpak})),
             kFlatpak, AssetAction::NotifyOnly);
    expectNoMatch("arm64 only evil", arm,
                  releaseOf(std::vector<const char*>(kRunEvil, kRunEvil + sizeof kRunEvil / sizeof kRunEvil[0])));
    expectNoMatch("arm64 install scripts are not assets", arm, releaseOf({
        "VipleStream-SteamFrame-2.0.400-linux-arm64-install.sh",
        "VipleStream-SteamFrame-Install-2.0.400.sh",
    }));

    expectOk("android quest only its APK", quest, releaseOf({kQuestApk}),
             kQuestApk, AssetAction::AutoInstall);
    expectOk("android quest ignores phone APK and debris", quest,
             releaseOf(listed(kQuestEvil, sizeof kQuestEvil / sizeof kQuestEvil[0], {kQuestApk})),
             kQuestApk, AssetAction::AutoInstall);
    expectNoMatch("android quest only phone APK", quest,
                  releaseOf({"VipleStream-Android-2.0.400-android-arm.apk"}));
    expectNoMatch("android quest only evil", quest,
                  releaseOf(std::vector<const char*>(kQuestEvil, kQuestEvil + sizeof kQuestEvil / sizeof kQuestEvil[0])));

    // Quest 更新下載檔的啟動清理（Updater::cleanupStaleDownloads 的判斷）
    {
        const QString cur = QStringLiteral("2.1.13");
        const qint64 day = 24 * 60 * 60;
        beginCase("quest stale download: version parse");
        CHECK(versionFromQuestApkName("VipleStream-Quest-2.1.14-android-arm64.apk") == "2.1.14");
        CHECK(versionFromQuestApkName("VipleStream-Android-2.1.14-android-arm.apk").isEmpty());
        CHECK(versionFromQuestApkName("VipleStream-Quest--android-arm64.apk").isEmpty());
        beginCase("quest stale download: decisions");
        CHECK(!shouldDeleteStaleDownload("VipleStream-Quest-2.1.14-android-arm64.apk", 60, cur));
        CHECK(shouldDeleteStaleDownload("VipleStream-Quest-2.1.14-android-arm64.apk", day + 1, cur));
        CHECK(!shouldDeleteStaleDownload("VipleStream-Quest-2.1.14-android-arm64.apk", day, cur));
        CHECK(shouldDeleteStaleDownload("VipleStream-Quest-2.1.13-android-arm64.apk", 60, cur));
        CHECK(shouldDeleteStaleDownload("VipleStream-Quest-2.1.12-android-arm64.apk", 60, cur));
        CHECK(!shouldDeleteStaleDownload("VipleStream-Quest-2.2.0-android-arm64.apk", 60, cur));
        CHECK(!shouldDeleteStaleDownload("unknown.bin", 60, cur));
        CHECK(shouldDeleteStaleDownload("unknown.bin", day + 1, cur));
    }

    // §UPDATE-SUMS：API 不能用時由 release 附的 SHA256SUMS 組出 release JSON，再走同一套選檔規則
    {
        const QString h1(64, QLatin1Char('a'));
        const QString h2(64, QLatin1Char('b'));
        const QByteArray sums = (h1 + QStringLiteral("  VipleStream-Client-2.1.30-windows-x64.zip\r\n")
                               + h2 + QStringLiteral(" *VipleStream-Client-2.1.30-linux-x64.AppImage\n")
                               + QStringLiteral("garbage line\n")
                               + h1 + QStringLiteral("  ../evil.zip\n")
                               + h2 + QStringLiteral("  VipleStream-Client-2.1.30-debug.zip\n")).toLatin1();
        beginCase("sums: names and urls");
        CHECK(sha256SumsName(QStringLiteral("2.1.30")) == "VipleStream-2.1.30-SHA256SUMS.txt");
        CHECK(releaseDownloadUrl(QStringLiteral("2.1.30"), QStringLiteral("a.zip"))
              == "https://github.com/finaltwinsen/VipleStream/releases/download/v2.1.30/a.zip");
        beginCase("sums: parse");
        const QJsonObject rel = releaseFromSha256Sums(QStringLiteral("2.1.30"), sums);
        CHECK(rel.value(QLatin1String("tag_name")).toString() == "v2.1.30");
        CHECK(rel.value(QLatin1String("assets")).toArray().size() == 3);
        beginCase("sums: windows plan");
        const ReleasePlan wp = planRelease(rel, win, QStringLiteral("2.1.16"));
        CHECK(wp.result == PlanResult::Ok);
        CHECK(wp.assetName == "VipleStream-Client-2.1.30-windows-x64.zip");
        CHECK(wp.assetSha256 == h1);
        CHECK(wp.assetUrl == "https://github.com/finaltwinsen/VipleStream/releases/download/v2.1.30/VipleStream-Client-2.1.30-windows-x64.zip");
        CHECK(wp.action == AssetAction::AutoInstall);
        beginCase("sums: appimage plan");
        const ReleasePlan ap = planRelease(rel, app, QStringLiteral("2.1.16"));
        CHECK(ap.result == PlanResult::Ok);
        CHECK(ap.assetSha256 == h2);
        beginCase("sums: rejects");
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1"), sums).isEmpty());
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1.30/../x"), sums).isEmpty());
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1.30"), QByteArray("nothing here\n")).isEmpty());
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1.30"), (h1 + QStringLiteral("  VipleStream-A.zip\n") + h2
                                     + QStringLiteral("  VipleStream-A.zip\n")).toLatin1()).isEmpty());
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1.30"), QByteArray(70 * 1024, 'x')).isEmpty());
        // 大寫十六進位不收（GitHub 的 digest 與 sha256sum 都是小寫）
        CHECK(releaseFromSha256Sums(QStringLiteral("2.1.30"), (QString(64, QLatin1Char('A'))
                                     + QStringLiteral("  VipleStream-A.zip\n")).toLatin1()).isEmpty());
    }

    // §UPDATE-PROBE：Linux AppImage 更新前試跑的判斷（updater.cpp 的 shell helper 回傳碼＋輸出）
    {
        QString ver;
        beginCase("probe: version line parsing");
        CHECK(parseAppImageVersionOutput(QStringLiteral("noise\nVipleStream 2.1.204\n"), &ver));
        CHECK(ver == "2.1.204");
        CHECK(parseAppImageVersionOutput(QStringLiteral("VipleStream 2.1.204\r\n"), &ver));
        CHECK(ver == "2.1.204");
        CHECK(!parseAppImageVersionOutput(QStringLiteral("VipleStream abc\n"), &ver));
        CHECK(ver.isEmpty());
        CHECK(!parseAppImageVersionOutput(QStringLiteral("Other 2.1.204\n"), &ver));
        CHECK(!parseAppImageVersionOutput(QString(), &ver));

        beginCase("probe: detail line priority");
        {
            const QString out = QStringLiteral(
                "Redirecting log output to /tmp/x.log\n"
                "some noise\n"
                "/tmp/VipleStream: /lib/x86_64-linux-gnu/libc.so.6: version 'GLIBC_2.43' not found\n");
            const QString d = extractAppImageProbeDetail(out);
            CHECK(d.contains("GLIBC_2.43"));
            CHECK(d.contains("not found"));
        }
        CHECK(extractAppImageProbeDetail(QStringLiteral("/app: error while loading shared libraries: libfoo.so: cannot open shared object file"))
              .contains("error while loading shared libraries"));
        CHECK(extractAppImageProbeDetail(QStringLiteral("viplestream-update-probe: timed out after 20s"))
              .contains("timed out"));
        CHECK(extractAppImageProbeDetail(QStringLiteral("Redirecting log output to /tmp/x.log\n"))
              .isEmpty());

        beginCase("probe: success");
        {
            const AppImageProbeVerdict v = classifyAppImageProbe(
                0, false, QStringLiteral("Redirecting log output to /tmp/x.log\nVipleStream 2.1.204\n"),
                QStringLiteral("2.1.204"));
            CHECK(v.outcome == AppImageProbeOutcome::Ok);
            CHECK(v.reportedVersion == "2.1.204");
            CHECK(!v.rememberAsUnrunnable);
            CHECK(toString(v.outcome) == QLatin1String("ok"));
        }

        beginCase("probe: libraries too old");
        {
            const QString out = QStringLiteral(
                "/tmp/VipleStream: /lib/x86_64-linux-gnu/libc.so.6: version 'GLIBC_2.43' not found (required by /tmp/VipleStream)\n");
            const AppImageProbeVerdict v = classifyAppImageProbe(20, false, out, QStringLiteral("2.1.204"));
            CHECK(v.outcome == AppImageProbeOutcome::LibrariesTooOld);
            CHECK(v.detail.contains("GLIBC_2.43"));
            CHECK(v.rememberAsUnrunnable);
            CHECK(toString(v.outcome) == QLatin1String("libraries-too-old"));
            // helper 回一般失敗碼，但輸出明確是 GLIBC 也是程式庫太舊
            const AppImageProbeVerdict v2 = classifyAppImageProbe(24, false, out, QStringLiteral("2.1.204"));
            CHECK(v2.outcome == AppImageProbeOutcome::LibrariesTooOld);
            const AppImageProbeVerdict v3 = classifyAppImageProbe(
                24, false, QStringLiteral("GLIBCXX_3.4.33 not found"), QStringLiteral("2.1.204"));
            CHECK(v3.outcome == AppImageProbeOutcome::LibrariesTooOld);
        }

        beginCase("probe: version mismatch");
        {
            const QString out = QStringLiteral("VipleStream 2.1.203\n");
            const AppImageProbeVerdict v = classifyAppImageProbe(21, false, out, QStringLiteral("2.1.204"));
            CHECK(v.outcome == AppImageProbeOutcome::VersionMismatch);
            CHECK(v.reportedVersion == "2.1.203");
            CHECK(v.detail.contains("2.1.203"));
            CHECK(!v.rememberAsUnrunnable);
            const AppImageProbeVerdict v2 = classifyAppImageProbe(0, false, out, QStringLiteral("2.1.204"));
            CHECK(v2.outcome == AppImageProbeOutcome::VersionMismatch);
            const AppImageProbeVerdict v3 = classifyAppImageProbe(0, false, QStringLiteral("no version here\n"),
                                                                  QStringLiteral("2.1.204"));
            CHECK(v3.outcome == AppImageProbeOutcome::VersionMismatch);
        }

        beginCase("probe: timeout and others");
        {
            const AppImageProbeVerdict t = classifyAppImageProbe(22, false, QString(), QStringLiteral("2.1.204"));
            CHECK(t.outcome == AppImageProbeOutcome::Timeout);
            const AppImageProbeVerdict t2 = classifyAppImageProbe(0, true, QStringLiteral("VipleStream 2.1.204\n"),
                                                                  QStringLiteral("2.1.204"));
            CHECK(t2.outcome == AppImageProbeOutcome::Timeout);
            const AppImageProbeVerdict n = classifyAppImageProbe(
                23, false, QStringLiteral("viplestream-update-probe: not executable: /tmp/x\n"),
                QStringLiteral("2.1.204"));
            CHECK(n.outcome == AppImageProbeOutcome::NotExecutable);
            CHECK(n.rememberAsUnrunnable);
            const AppImageProbeVerdict f = classifyAppImageProbe(
                24, false, QStringLiteral("some crash\n"), QStringLiteral("2.1.204"));
            CHECK(f.outcome == AppImageProbeOutcome::Failed);
            CHECK(!f.rememberAsUnrunnable);
        }

        beginCase("probe: auto install skips only the remembered version");
        CHECK(allowAutoInstallForVersion(QString(), QStringLiteral("2.1.204")));
        CHECK(!allowAutoInstallForVersion(QStringLiteral("2.1.204"), QStringLiteral("2.1.204")));
        CHECK(!allowAutoInstallForVersion(QStringLiteral("v2.1.204"), QStringLiteral("2.1.204")));
        CHECK(!allowAutoInstallForVersion(QStringLiteral("2.1.204"), QStringLiteral("V2.1.204")));
        CHECK(allowAutoInstallForVersion(QStringLiteral("2.1.204"), QStringLiteral("2.1.205")));
        CHECK(allowAutoInstallForVersion(QStringLiteral("2.1.204"), QString()));
        CHECK(!allowAutoInstallForVersion(QStringLiteral("2.1.204"), QStringLiteral("2.1.204.0")));
        CHECK(allowAutoInstallForVersion(QStringLiteral("2.1.204"), QStringLiteral("2.1.204.1")));

        beginCase("probe: another update cannot start while probing");
        CHECK(!updateBusy(false, false));
        CHECK(updateBusy(true, false));
        CHECK(updateBusy(false, true));
        CHECK(updateBusy(true, true));
    }

    std::printf("update asset rules: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    std::fflush(stdout);
    std::quick_exit(g_Failures == 0 ? 0 : 1);
}
