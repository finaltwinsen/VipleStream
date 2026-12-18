package com.limelight.utils;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;

/**
 * Android 發行檔名選檔。沒有接上 JUnit（這個模組的 gradle 還沒有 testImplementation），
 * 所以用 main 直接跑：javac 這支與 ReleaseAssetNames.java 後 java 這支。
 * 只收現在的檔名；舊短檔名（§RELEASE-NAMES，2.1.28 起）與多餘字尾都被拒。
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
        check("only old", ReleaseAssetNames.chooseApk(ver, Collections.singletonList(legacy)) == null);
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
        check("evil then old", ReleaseAssetNames.chooseApk(ver, evilThenOld) == null);

        // §UPDATE-SUMS
        final String a = new String(new char[64]).replace('\0', 'a');
        final String bb = new String(new char[64]).replace('\0', 'b');
        check("sums name", "VipleStream-2.1.30-SHA256SUMS.txt".equals(ReleaseAssetNames.sha256SumsName("2.1.30")));
        final List<ReleaseAssetNames.SumEntry> sums = ReleaseAssetNames.parseSha256Sums(
                a + "  VipleStream-Android-2.1.30-android-arm.apk\r\n"
                + bb + " *VipleStream-Client-2.1.30-windows-x64.zip\n"
                + "garbage\n"
                + a + "  ../evil.apk\n"
                + a + "  VipleStream-x/../y.apk\n"
                + new String(new char[64]).replace('\0', 'A') + "  VipleStream-Upper.apk\n");
        check("sums parse count", sums.size() == 2);
        check("sums parse apk", sums.size() == 2 && sums.get(0).name.equals("VipleStream-Android-2.1.30-android-arm.apk")
                && sums.get(0).sha256.equals(a));
        check("sums parse star", sums.size() == 2 && sums.get(1).sha256.equals(bb));
        check("sums duplicate", ReleaseAssetNames.parseSha256Sums(
                a + "  VipleStream-A.apk\n" + bb + "  VipleStream-A.apk\n").isEmpty());
        check("sums null", ReleaseAssetNames.parseSha256Sums(null).isEmpty());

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
