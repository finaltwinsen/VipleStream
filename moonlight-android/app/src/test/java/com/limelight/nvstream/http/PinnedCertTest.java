package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import org.bouncycastle.asn1.x500.X500Name;
import org.bouncycastle.cert.jcajce.JcaX509CertificateConverter;
import org.bouncycastle.cert.jcajce.JcaX509v3CertificateBuilder;
import org.bouncycastle.operator.jcajce.JcaContentSignerBuilder;
import org.junit.Test;

import java.io.IOException;
import java.math.BigInteger;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.cert.CertificateException;
import java.security.cert.X509Certificate;
import java.util.Date;
import java.util.concurrent.atomic.AtomicReference;

import javax.net.ssl.X509TrustManager;

import okhttp3.MediaType;
import okhttp3.ResponseBody;

/** 釘選憑證規則、明文回應的大小上限、「沒有配對」時只採用狀態。金鑰與憑證都在執行時產生。 */
public class PinnedCertTest {
    private static KeyPair newKey() throws Exception {
        KeyPairGenerator generator = KeyPairGenerator.getInstance("RSA");
        generator.initialize(2048);
        return generator.generateKeyPair();
    }

    private static X509Certificate cert(KeyPair key, String subject, String issuer, KeyPair signer, long serial) throws Exception {
        long now = System.currentTimeMillis();
        return new JcaX509CertificateConverter().getCertificate(new JcaX509v3CertificateBuilder(
                new X500Name("CN=" + issuer), BigInteger.valueOf(serial), new Date(now), new Date(now + 3600000L),
                new X500Name("CN=" + subject), key.getPublic())
                .build(new JcaContentSignerBuilder("SHA256withRSA").build(signer.getPrivate())));
    }

    @Test
    public void matchesOnlySameCertOrSameSelfSignedKey() throws Exception {
        KeyPair host = newKey();
        KeyPair other = newKey();
        X509Certificate pinned = cert(host, "host", "host", host, 1);
        X509Certificate renewed = cert(host, "host", "host", host, 2);
        X509Certificate stranger = cert(other, "host", "host", other, 1);
        X509Certificate caIssued = cert(host, "host", "ca", other, 4);
        X509Certificate wrongSigner = cert(host, "host", "host", other, 5);

        assertTrue(PinnedCert.matches(pinned, pinned));
        assertTrue(PinnedCert.matches(caIssued, caIssued));
        assertTrue(PinnedCert.matches(pinned, renewed));
        assertFalse(PinnedCert.matches(pinned, stranger));
        assertFalse(PinnedCert.matches(pinned, caIssued));
        assertFalse(PinnedCert.matches(caIssued, pinned));
        assertFalse(PinnedCert.matches(pinned, wrongSigner));
        assertFalse(PinnedCert.matches(null, pinned));
        assertFalse(PinnedCert.matches(pinned, null));

        assertTrue(PinnedCert.isSelfSigned(pinned));
        assertFalse(PinnedCert.isSelfSigned(caIssued));
        assertFalse(PinnedCert.isSelfSigned(wrongSigner));
        assertFalse(PinnedCert.isSelfSigned(null));
    }

    @Test
    public void pairingAcceptsAnotherIdentityOnlyWithoutSelfSignedPin() throws Exception {
        KeyPair host = newKey();
        KeyPair other = newKey();
        X509Certificate pinned = cert(host, "host", "host", host, 1);
        X509Certificate renewed = cert(host, "host", "host", host, 2);
        X509Certificate stranger = cert(other, "host", "host", other, 1);
        X509Certificate caIssued = cert(other, "host", "ca", host, 4);

        assertTrue(PinnedCert.acceptableForPairing(null, stranger));
        assertTrue(PinnedCert.acceptableForPairing(pinned, pinned));
        assertTrue(PinnedCert.acceptableForPairing(pinned, renewed));
        assertFalse(PinnedCert.acceptableForPairing(pinned, stranger));
        assertTrue(PinnedCert.acceptableForPairing(pinned, caIssued));
        assertTrue(PinnedCert.acceptableForPairing(caIssued, stranger));
    }

    /** 系統 CA 的替身：只認得一張憑證。 */
    private static X509TrustManager systemTrusting(final X509Certificate known) {
        return new X509TrustManager() {
            @Override
            public X509Certificate[] getAcceptedIssuers() {
                return new X509Certificate[0];
            }

            @Override
            public void checkClientTrusted(X509Certificate[] chain, String authType) {
            }

            @Override
            public void checkServerTrusted(X509Certificate[] chain, String authType) throws CertificateException {
                if (!chain[0].equals(known)) {
                    throw new CertificateException("unknown issuer");
                }
            }
        };
    }

    @Test
    public void pinnedCertificateFirstThenSystemTrust() throws Exception {
        KeyPair host = newKey();
        KeyPair other = newKey();
        X509Certificate pinned = cert(host, "host", "host", host, 1);
        X509Certificate renewed = cert(host, "host", "host", host, 2);
        X509Certificate stranger = cert(other, "host", "host", other, 1);
        X509Certificate caIssued = cert(other, "host", "ca", host, 4);
        AtomicReference<X509Certificate> pin = new AtomicReference<>(pinned);
        PinnedTrustManager trust = new PinnedTrustManager(systemTrusting(caIssued), pin::get);

        trust.checkServerTrusted(new X509Certificate[] {pinned}, "RSA");
        assertNull(trust.takeReissued());

        // 同一把金鑰重發：接受，而且記下新的那一張；取走一次就沒有了
        trust.checkServerTrusted(new X509Certificate[] {renewed}, "RSA");
        assertEquals(renewed, trust.takeReissued());
        assertNull(trust.takeReissued());
        assertTrue(trust.isPinned(new X509Certificate[] {renewed}));

        // 配對之後換成 CA 憑證的主機：系統認得就接受，但不算釘選的那一台（主機名稱照常要驗）
        trust.checkServerTrusted(new X509Certificate[] {caIssued, renewed}, "RSA");
        assertNull(trust.takeReissued());
        assertFalse(trust.isPinned(new X509Certificate[] {caIssued}));

        try {
            trust.checkServerTrusted(new X509Certificate[] {stranger}, "RSA");
            fail("expected a failure");
        } catch (CertificateException expected) {
        }
        assertNull(trust.takeReissued());
        assertFalse(trust.isPinned(new X509Certificate[] {stranger}));
    }

    @Test
    public void plaintextResponseIsLimited() throws Exception {
        String fits = new String(new char[1000]).replace('\0', 'a');
        assertEquals(fits, NvHTTP.readLimited(ResponseBody.create(fits, MediaType.get("text/xml")), 1000));
        try {
            NvHTTP.readLimited(ResponseBody.create(fits + "a", MediaType.get("text/xml")), 1000);
            fail("expected a failure");
        } catch (IOException expected) {
        }
    }

    @Test
    public void mismatchIsNotAPlain401() {
        assertTrue(NvHTTP.isCertMismatch(new HostHttpResponseException(401, NvHTTP.CERT_MISMATCH_MESSAGE)));
        assertFalse(NvHTTP.isCertMismatch(new HostHttpResponseException(401, "The client is not authorized")));
        assertFalse(NvHTTP.isCertMismatch(new HostHttpResponseException(401, null)));
    }

    @Test
    public void unpairedAnswerKeepsStoredFields() {
        ComputerDetails known = new ComputerDetails();
        known.uuid = "u";
        known.name = "kept";
        known.macAddress = "11:22:33:44:55:66";
        known.localAddress = new ComputerDetails.AddressTuple("192.0.2.1", 47989);
        known.pairState = PairingManager.PairState.PAIRED;
        ComputerDetails answer = new ComputerDetails();
        answer.uuid = "u";
        answer.name = "other";
        answer.macAddress = "aa:bb:cc:dd:ee:ff";
        answer.localAddress = new ComputerDetails.AddressTuple("192.0.2.9", 47989);
        answer.httpsPort = 47984;
        answer.pairState = PairingManager.PairState.NOT_PAIRED;

        ComputerDetails out = ComputerDetails.unpairedStateOnly(known, answer);
        assertEquals("kept", out.name);
        assertEquals("11:22:33:44:55:66", out.macAddress);
        assertEquals("192.0.2.1", out.localAddress.address);
        assertEquals(47984, out.httpsPort);
        assertEquals(PairingManager.PairState.NOT_PAIRED, out.pairState);
        assertEquals(ComputerDetails.State.ONLINE, out.state);

        answer.pairState = PairingManager.PairState.PAIRED;
        assertNull(ComputerDetails.unpairedStateOnly(known, answer));
    }

    @Test
    public void pollResultWithoutAppListKeepsTheList() {
        ComputerDetails known = new ComputerDetails();
        known.rawAppList = "<root/>";
        known.update(new ComputerDetails());
        assertEquals("<root/>", known.rawAppList);
    }

    @Test
    public void pinnedLeafIsAcceptedWithItsWholeChain() throws Exception {
        KeyPair host = newKey();
        KeyPair ca = newKey();
        X509Certificate root = cert(ca, "ca", "ca", ca, 1);
        X509Certificate leaf = cert(host, "host", "ca", ca, 2);
        X509Certificate renewed = cert(host, "host", "ca", ca, 3);
        PinnedTrustManager trust = new PinnedTrustManager(systemTrusting(root), () -> leaf);

        // 主機送整條 CA 鏈：葉憑證就是釘選的那一張，不看系統 CA 與主機名稱
        trust.checkServerTrusted(new X509Certificate[] {leaf, root}, "RSA");
        assertNull(trust.takeReissued());
        assertTrue(trust.isPinned(new X509Certificate[] {leaf, root}));

        // CA 換發的新憑證不套用「同一把金鑰」那一條；釘選的那張只出現在鏈的後面也不算
        assertFalse(trust.isPinned(new X509Certificate[] {renewed, root}));
        assertFalse(trust.isPinned(new X509Certificate[] {root, leaf}));
    }
}
