/**
 * @file src/quic_cert_pin.h
 * @brief §REVIEW-1213 H4：QUIC 憑證指紋（給 nvhttp 放進已配對的 /launch、/resume 回應）。
 *
 * host 的 QUIC 用另一張自簽 ECDSA 憑證（quic_cert_ec.pem，和 HTTPS 配對憑證不同），client 原本完全不驗。
 * 2.1.14 起 host 在已配對（HTTPS 雙向 TLS，或 relay 驗過簽章）的 /launch、/resume 回應裡帶
 * <VipleStreamQuicCertSha256>，client 在 QUIC 握手時比對葉憑證。這個標頭不帶 picoquic，nvhttp 可以直接 include。
 */
#pragma once

#ifdef VIPLE_MPQUIC
  #include <string>

namespace quic_server {
  /**
   * QUIC 憑證（葉憑證 DER）的 SHA-256，64 個小寫十六進位字元。憑證不存在就先產生（同 QuicListener::start）。
   * 讀不到或算不出來回空字串（呼叫端就不送這個元素，client 會當成舊 host）。
   * @param nvhttp_cert_path config::nvhttp.cert；QUIC 憑證放在同一個目錄。
   */
  std::string quic_cert_sha256_hex(const std::string &nvhttp_cert_path);
}  // namespace quic_server
#endif
