package com.limelight.nvstream.http;

import java.security.cert.Certificate;
import java.security.cert.CertificateException;
import java.security.cert.X509Certificate;
import java.util.function.Supplier;

import javax.net.ssl.X509TrustManager;

/**
 * 連主機的 HTTPS 用的憑證驗證，順序和桌面一樣（規則見 PinnedCert）：先比對釘選憑證；不符再交給系統的 CA
 * （配對之後換成 CA 憑證的主機；主機名稱由 HostnameVerifier 看），還是不過就是憑證不符。
 */
final class PinnedTrustManager implements X509TrustManager {
    private final X509TrustManager systemTrust;
    private final Supplier<X509Certificate> pinned;

    // 主機用同一把金鑰重發的新憑證。交握還沒完成時只先記著，請求成功後由 NvHTTP 取走、換掉釘選的那一張。
    // 不能從 response.handshake() 拿：OkHttp 會依 getAcceptedIssuers() 重組憑證鏈，這裡回空陣列時清單是空的
    private volatile X509Certificate reissued;

    PinnedTrustManager(X509TrustManager systemTrust, Supplier<X509Certificate> pinned) {
        this.systemTrust = systemTrust;
        this.pinned = pinned;
    }

    @Override
    public X509Certificate[] getAcceptedIssuers() {
        return new X509Certificate[0];
    }

    @Override
    public void checkClientTrusted(X509Certificate[] certs, String authType) {
        throw new IllegalStateException("Should never be called");
    }

    @Override
    public void checkServerTrusted(X509Certificate[] certs, String authType) throws CertificateException {
        X509Certificate expected = pinned.get();
        reissued = null;
        if (certs != null && isPinned(certs)) {
            if (!certs[0].equals(expected)) {
                reissued = certs[0];
            }
            return;
        }
        systemTrust.checkServerTrusted(certs, authType);
    }

    /** 對端是不是釘選的那一台。釘選憑證相符時不看主機名稱。 */
    boolean isPinned(Certificate[] chain) {
        return chain.length == 1 && PinnedCert.matches(pinned.get(), chain[0]);
    }

    /** 取走這次交握看到的新憑證；沒有換過時回 null。 */
    X509Certificate takeReissued() {
        X509Certificate renewed = reissued;
        reissued = null;
        return renewed;
    }
}
