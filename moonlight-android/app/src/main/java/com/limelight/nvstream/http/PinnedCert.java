package com.limelight.nvstream.http;

import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.PublicKey;
import java.security.cert.Certificate;
import java.security.cert.X509Certificate;

/**
 * 釘選憑證的比對規則。桌面的對應在 moonlight-qt/app/backend/pinnedcert.h，改規則時兩邊一起改：
 * 憑證完全相同就接受；主機用同一把金鑰重發了自簽憑證也接受（呼叫端再把新憑證存回去）；其他一律不接受。
 * 參考上游 moonlight-android 8bc365ae（GPL-3.0）。
 */
public final class PinnedCert {
    private PinnedCert() {
    }

    /** 簽發者就是自己、而且簽章真的由憑證裡那把金鑰簽的。 */
    public static boolean isSelfSigned(X509Certificate cert) {
        if (cert == null || !cert.getSubjectX500Principal().equals(cert.getIssuerX500Principal())) {
            return false;
        }
        try {
            cert.verify(cert.getPublicKey());
            return true;
        } catch (GeneralSecurityException | RuntimeException e) {
            return false;
        }
    }

    public static boolean matches(X509Certificate pinned, Certificate peer) {
        if (pinned == null || !(peer instanceof X509Certificate)) {
            return false;
        }
        if (peer.equals(pinned)) {
            return true;
        }
        X509Certificate peerX509 = (X509Certificate) peer;
        try {
            PublicKey pinnedKey = pinned.getPublicKey();
            PublicKey peerKey = peerX509.getPublicKey();
            byte[] pinnedSpki = pinnedKey == null ? null : pinnedKey.getEncoded();
            byte[] peerSpki = peerKey == null ? null : peerKey.getEncoded();
            if (pinnedSpki == null || peerSpki == null || !MessageDigest.isEqual(pinnedSpki, peerSpki)) {
                return false;
            }
        } catch (RuntimeException e) {
            return false;  // 公鑰解不開就當不符
        }
        // 兩張都要是自簽：CA 簽發的憑證不套用這條
        return isSelfSigned(pinned) && isSelfSigned(peerX509);
    }
}
