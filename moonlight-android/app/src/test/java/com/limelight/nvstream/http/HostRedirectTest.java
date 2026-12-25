package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.fail;

import com.limelight.nvstream.http.ComputerDetails.AddressTuple;

import org.junit.Test;

import java.io.IOException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.PrivateKey;
import java.security.cert.X509Certificate;
import java.util.concurrent.atomic.AtomicInteger;

import okhttp3.OkHttpClient;

/** §REVIEW-1224 S3-8：連主機的請求不跟隨轉址，3xx 是錯誤。兩個伺服器都只在 127.0.0.1。 */
public class HostRedirectTest {
    /** 收到任何請求都回同一份內容，並計次。 */
    private static final class FixedServer implements AutoCloseable {
        final ServerSocket socket = new ServerSocket(0, 8, InetAddress.getByName("127.0.0.1"));
        final AtomicInteger hits = new AtomicInteger();

        FixedServer(String response) throws IOException {
            Thread t = new Thread(() -> {
                while (!socket.isClosed()) {
                    try (Socket s = socket.accept()) {
                        StringBuilder head = new StringBuilder();
                        int c;
                        while (head.indexOf("\r\n\r\n") < 0 && (c = s.getInputStream().read()) >= 0) {
                            head.append((char) c);
                        }
                        hits.incrementAndGet();
                        s.getOutputStream().write(response.getBytes(StandardCharsets.US_ASCII));
                        s.getOutputStream().flush();
                    } catch (IOException ignored) {
                        // 測試結束時關掉
                    }
                }
            });
            t.setDaemon(true);
            t.start();
        }

        @Override
        public void close() throws IOException {
            socket.close();
        }
    }

    private static final LimelightCryptoProvider NO_IDENTITY = new LimelightCryptoProvider() {
        @Override
        public X509Certificate getClientCertificate() { return null; }
        @Override
        public PrivateKey getClientPrivateKey() { return null; }
        @Override
        public byte[] getPemEncodedClientCertificate() { return new byte[0]; }
        @Override
        public String encodeBase64String(byte[] data) { return ""; }
    };

    private static NvHTTP http(int port) throws IOException {
        return new NvHTTP(new AddressTuple("127.0.0.1", port), 0, "", null, NO_IDENTITY);
    }

    /** §OKHTTP5：開著的話，平行探測中斷還在連線的執行緒會讓 app 當掉（InterruptedException 不是 IOException）。 */
    @Test
    public void everyClientTriesOneAddressAtATime() throws Exception {
        NvHTTP http = http(1);
        int seen = 0;
        for (java.lang.reflect.Field f : NvHTTP.class.getDeclaredFields()) {
            if (f.getType() == OkHttpClient.class) {
                f.setAccessible(true);
                assertFalse(f.getName(), ((OkHttpClient) f.get(http)).fastFallback());
                seen++;
            }
        }
        assertEquals(5, seen);
    }

    @Test
    public void redirectIsAnErrorAndNotFollowed() throws Exception {
        try (FixedServer target = new FixedServer("HTTP/1.1 200 OK\r\nContent-Length: 7\r\nConnection: close\r\n\r\n<root/>")) {
            for (int status : new int[] {301, 302, 307}) {
                try (FixedServer host = new FixedServer("HTTP/1.1 " + status + " Moved\r\nLocation: http://127.0.0.1:"
                        + target.socket.getLocalPort() + "/elsewhere\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")) {
                    http(host.socket.getLocalPort()).getServerInfo(true);
                    fail("a redirect must not look like a normal response");
                } catch (HostHttpResponseException e) {
                    assertEquals(status, e.getErrorCode());
                }
            }
            assertEquals(0, target.hits.get());

            // 一般回應不受影響
            assertEquals("<root/>", http(target.socket.getLocalPort()).getServerInfo(true));
            assertEquals(1, target.hits.get());
        }
    }

    @Test
    public void sharedTransferClientInheritsTheRule() throws Exception {
        OkHttpClient client = http(1).getLongConnectClient();
        assertFalse(client.followRedirects());
        assertFalse(client.followSslRedirects());
        assertFalse(client.newBuilder().build().followRedirects());
    }
}
