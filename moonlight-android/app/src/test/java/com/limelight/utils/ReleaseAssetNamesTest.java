package com.limelight.utils;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;

/**
 * Android 發行檔名選檔。沒有接上 JUnit（這個模組的 gradle 還沒有 testImplementation），
 * 所以用 main 直接跑：javac 這支與 ReleaseAssetNames.java 後 java 這支。
 * 舊名、正規名、兩者都有、多餘字尾被拒。
 */
public class ReleaseAssetNamesTest {
    private static int checks;
    private static int failures;

    public static void main(String[] args) {
        final String ver = "2.0.400";
        final String canonical = "VipleStream-Android-2.0.400-android-arm.apk";
        final String legacy = "VipleStream-Android-2.0.400.apk";
        final List<String> evil = Arrays.asList(
                "VipleStream-Android-2.0.400-android-arm-evil.apk",
                "VipleStream-Android-2.0.400-debug.apk",
                "VipleStream-Android-2.0.400-evil.apk",
                "VipleStream-Android-2.0.400.apk.bak",
                "VipleStream-Android-2.0.400-android-arm.APK",
                "viplestream-android-2.0.400-android-arm.apk",
                "VipleStream-Android-2.0.399-android-arm.apk",
                "VipleStream-Android-2.0.399.apk",
                "XVipleStream-Android-2.0.400-android-arm.apk",
                "VipleStream-Android-2.0.400-android-arm.apk.exe"
        );

        check("names", canonical.equals(ReleaseAssetNames.canonicalApk(ver)));
        check("legacy name", legacy.equals(ReleaseAssetNames.legacyApk(ver)));
        check("only old", legacy.equals(ReleaseAssetNames.chooseApk(ver, Collections.singletonList(legacy))));
        check("only canonical", canonical.equals(ReleaseAssetNames.chooseApk(ver, Collections.singletonList(canonical))));
        check("both canonical first", canonical.equals(ReleaseAssetNames.chooseApk(ver, Arrays.asList(canonical, legacy))));
        check("both old first", canonical.equals(ReleaseAssetNames.chooseApk(ver, Arrays.asList(legacy, canonical))));
        check("evil rejected", ReleaseAssetNames.chooseApk(ver, evil) == null);
        check("empty", ReleaseAssetNames.chooseApk(ver, Collections.<String>emptyList()) == null);
        check("null list", ReleaseAssetNames.chooseApk(ver, null) == null);

        List<String> evilThenBoth = new java.util.ArrayList<>(evil);
        evilThenBoth.add(legacy);
        evilThenBoth.add(canonical);
        check("evil then both", canonical.equals(ReleaseAssetNames.chooseApk(ver, evilThenBoth)));

        List<String> evilThenOld = new java.util.ArrayList<>(evil);
        evilThenOld.add(legacy);
        check("evil then old", legacy.equals(ReleaseAssetNames.chooseApk(ver, evilThenOld)));

        if (failures != 0) {
            System.out.println("FAIL " + failures + "/" + checks);
            System.exit(1);
        }
        System.out.println("PASS " + checks);
    }

    private static void check(String name, boolean ok) {
        checks++;
        if (!ok) {
            failures++;
            System.out.println("FAIL " + name);
        }
    }
}
