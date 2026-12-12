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
                    AssetAction action, bool canonical)
{
    beginCase(caseName);
    bool gotCanonical = !canonical;
    QString reason;
    const AssetAction got = classifyAsset(QString::fromLatin1(name), platform,
                                          QStringLiteral("2.0.400"), &reason, &gotCanonical);
    CHECK(got == action);
    CHECK(gotCanonical == canonical);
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

    expectClassify("classify windows canonical", kWinNew, win, AssetAction::AutoInstall, true);
    expectClassify("classify windows legacy", kWinOld, win, AssetAction::AutoInstall, false);
    expectClassify("classify appimage", kAppImage, app, AssetAction::AutoInstall, false);
    expectClassify("classify deb", kDebName, deb, AssetAction::AutoInstall, false);
    expectClassify("classify arm64 canonical run", kRunNew, arm, AssetAction::NotifyOnly, true);
    expectClassify("classify arm64 legacy run", kRunOld, arm, AssetAction::NotifyOnly, false);
    expectClassify("classify arm64 flatpak", kFlatpak, arm, AssetAction::NotifyOnly, false);
    expectClassify("classify android quest apk", kQuestApk, quest, AssetAction::AutoInstall, false);

    for (const char* name : kWinEvil) {
        expectClassify("classify windows rejects extra segment", name, win, AssetAction::Skip, false);
    }
    for (const char* name : kAppEvil) {
        expectClassify("classify appimage rejects extra segment", name, app, AssetAction::Skip, false);
    }
    for (const char* name : kDebEvil) {
        expectClassify("classify deb rejects extra segment", name, deb, AssetAction::Skip, false);
    }
    for (const char* name : kRunEvil) {
        expectClassify("classify arm64 rejects extra segment", name, arm, AssetAction::Skip, false);
    }
    for (const char* name : kQuestEvil) {
        expectClassify("classify android rejects other APKs", name, quest, AssetAction::Skip, false);
    }

    beginCase("install mode android arm64 installs");
    CHECK(installMode(quest) == InstallMode::AutoInstall);
    beginCase("install mode android other arch unsupported");
    CHECK(installMode(makePlatform(Os::Android, QStringLiteral("x86_64"),
                                   QStringLiteral("x86_64"), Packaging::Plain))
          == InstallMode::Unsupported);

    beginCase("classify version mismatch clears canonical");
    {
        bool canonical = true;
        QString reason;
        const AssetAction got = classifyAsset(QString::fromLatin1(kWinNew), win,
                                              QStringLiteral("2.0.401"), &reason, &canonical);
        CHECK(got == AssetAction::Skip);
        CHECK(canonical == false);
        CHECK(reason.contains(QLatin1String("version")));
    }

    expectClassify("appimage platform skips deb", kDebName, app, AssetAction::Skip, false);
    expectClassify("deb platform skips appimage", kAppImage, deb, AssetAction::Skip, false);
    expectClassify("windows skips run", kRunNew, win, AssetAction::Skip, false);
    expectClassify("arm64 skips windows zip", kWinNew, arm, AssetAction::Skip, false);

    expectOk("windows only old", win, releaseOf({kWinOld}), kWinOld, AssetAction::AutoInstall);
    expectOk("windows only new", win, releaseOf({kWinNew}), kWinNew, AssetAction::AutoInstall);
    expectOk("windows both, new then old", win, releaseOf({kWinNew, kWinOld}),
             kWinNew, AssetAction::AutoInstall);
    expectOk("windows both, old then new", win, releaseOf({kWinOld, kWinNew}),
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
    expectOk("windows wrong-version canonical falls through to old", win,
             releaseOf({"VipleStream-Client-2.0.399-windows-x64.zip", kWinOld}),
             kWinOld, AssetAction::AutoInstall);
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

    expectOk("arm64 only old run", arm, releaseOf({kRunOld, kFlatpak}), kRunOld, AssetAction::NotifyOnly);
    expectOk("arm64 only new run", arm, releaseOf({kFlatpak, kRunNew}), kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 both runs, new then old", arm, releaseOf({kRunNew, kRunOld, kFlatpak}),
             kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 both runs, old then new", arm, releaseOf({kFlatpak, kRunOld, kRunNew}),
             kRunNew, AssetAction::NotifyOnly);
    expectOk("arm64 run beats flatpak", arm, releaseOf({kFlatpak, kRunOld}), kRunOld, AssetAction::NotifyOnly);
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

    std::printf("update asset rules: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    std::fflush(stdout);
    std::quick_exit(g_Failures == 0 ? 0 : 1);
}
