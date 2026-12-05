/**
 * @file src/tls_resume.h
 * @brief §TLS-RESUME：要求 client 憑證的 TLS server 必須設 session id context，client 才能重用 TLS session。
 *
 * OpenSSL 的規定（SSL_CTX_set_session_id_context 的文件）：server 開了 SSL_VERIFY_PEER、又允許 session 重用（預設就允許，
 * session id 與 session ticket 都算）時，一定要設 session id context；沒設的話，client 一帶舊 session 來，
 * 握手就以 SSL_R_SESSION_ID_CONTEXT_UNINITIALIZED 失敗，client 那邊看到的是 TLSV1_ALERT_INTERNAL_ERROR
 * （TLS 1.2、1.3 都一樣）。會自動重用 session 的 client（Android 的 OkHttp／Conscrypt、Python、curl）在
 * 短時間內連第二條連線時就會踩到，例如檔案傳輸一邊上傳、一邊輪詢進度。
 *
 * 重用的握手不會再跑 OpenSSL 的憑證驗證，但 peer 憑證存在 session 裡（session ticket 也包含），
 * SSL_get1_peer_certificate 照樣拿得到。所以「這張憑證是不是已配對、有沒有被停用」的檢查
 * 必須放在每一次握手完成之後、對 SSL_get1_peer_certificate 的結果做（nvhttp 的 verify 就是這樣），
 * 不可以放在 OpenSSL 的 verify callback 裡——那個 callback 在重用的握手上不會被呼叫。
 *
 * 只依賴 OpenSSL，方便單元測試（tests/unit/test_tls_resume.cpp）。
 */
#pragma once

#include <openssl/ssl.h>
#include <string_view>

namespace tls_resume {
  /**
   * @brief 幫要求 client 憑證的 server 設 session id context。
   * @param ctx server 的 SSL_CTX。
   * @param tag 這個端點的名稱；超過 SSL_MAX_SID_CTX_LENGTH（32）的部分會被截掉。同一個行程裡不同用途的 server 給不同的名稱。
   * @return 設定成功回 true；ctx 是空的、tag 是空的或 OpenSSL 拒絕時回 false。
   */
  inline bool set_session_id_context(SSL_CTX *ctx, std::string_view tag) {
    if (!ctx || tag.empty()) {
      return false;
    }
    const auto len = tag.size() < SSL_MAX_SID_CTX_LENGTH ? tag.size() : (std::size_t) SSL_MAX_SID_CTX_LENGTH;
    return SSL_CTX_set_session_id_context(ctx, reinterpret_cast<const unsigned char *>(tag.data()), (unsigned int) len) == 1;
  }

  /**
   * @brief 要求 client 憑證的 server 用這個：允許 session 重用，但只走 session ticket，server 端不留 session。
   *
   * 只設 session id context 的話，OpenSSL 會開始把 session 存進 server 端的快取（預設上限 20000 筆，沒設 context 時
   * 這種 server 反而一筆都不存）。每筆都帶著 client 送來的整串憑證（預設最大 100 KB），而且握手一完成就存、
   * 還沒輪到握手後的配對檢查——未配對的人用不帶 ticket 的 TLS 1.2 一直握手，就能讓 server 多吃上 GB 的記憶體。
   * 關掉 server 端快取之後，重用只剩 session ticket（狀態加密後放在 client 那邊，server 不佔記憶體）；
   * 現在的 client（OkHttp／Conscrypt、Qt、curl、Python）都支援 ticket，不支援的照舊走完整握手。
   *
   * @param ctx server 的 SSL_CTX。
   * @param tag 見 set_session_id_context。
   * @return session id context 設定成功回 true。回 false 時 server 端快取照樣關掉。
   */
  inline bool allow_ticket_resumption(SSL_CTX *ctx, std::string_view tag) {
    if (!ctx) {
      return false;
    }
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    return set_session_id_context(ctx, tag);
  }
}  // namespace tls_resume
