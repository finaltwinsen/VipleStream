/**
 * @file src/crypto.cpp
 * @brief Definitions for cryptography functions.
 */
// standard includes
#include <cstring>

// lib includes
#include <openssl/crypto.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

// local includes
#include "crypto.h"
#include "logging.h"  // §REVIEW-1213 U086#5

#include <stdexcept>

using namespace std::literals;

namespace crypto {
  using asn1_string_t = util::safe_ptr<ASN1_STRING, ASN1_STRING_free>;

  cert_chain_t::cert_chain_t():
      _certs {},
      _cert_ctx {X509_STORE_CTX_new()} {
  }

  void cert_chain_t::add(x509_t &&cert) {
    if (!cert) {
      return;  // 讀不懂的憑證不加入（verify 也不會拿它比對）
    }
    x509_store_t x509_store {X509_STORE_new()};

    X509_STORE_add_cert(x509_store.get(), cert.get());
    _certs.emplace_back(std::make_pair(std::move(cert), std::move(x509_store)));
  }

  void cert_chain_t::clear() {
    _certs.clear();
  }

  static int openssl_verify_cb(int ok, X509_STORE_CTX *ctx) {
    int err_code = X509_STORE_CTX_get_error(ctx);

    switch (err_code) {
      // Expired or not-yet-valid certificates are fine. Sometimes Moonlight is running on embedded devices
      // that don't have accurate clocks (or haven't yet synchronized by the time Moonlight first runs).
      // This behavior also matches what GeForce Experience does.
      // §CERT-EXACT（上游 888a6bb0）：只容許時間相關的錯誤；其他錯誤一律照 OpenSSL 的判定。
      case X509_V_ERR_CERT_NOT_YET_VALID:
      case X509_V_ERR_CERT_HAS_EXPIRED:
        return 1;

      default:
        return ok;
    }
  }

  /**
   * @brief Verify the certificate chain.
   * When certificates from two or more instances of Moonlight have been added to x509_store_t,
   * only one of them will be verified by X509_verify_cert, resulting in only a single instance of
   * Moonlight to be able to use Sunshine
   *
   * To circumvent this, x509_store_t instance will be created for each instance of the certificates.
   *
   * §CERT-EXACT（上游 888a6bb0、4d768847）：連進來的憑證必須和某一張已加入的憑證完全相同（same_certificate）才算通過。
   * 只對那張相同憑證自己的 store 跑 X509_verify_cert（保留過期／尚未生效的寬容），
   * 不相同的 store 直接跳過，所以結果與加入的順序無關。
   * @param cert The certificate to verify.
   * @return nullptr if the certificate is valid, otherwise an error string.
   */
  const char *cert_chain_t::verify(x509_t::element_type *cert) {
    static constexpr char not_paired[] = "Client certificate is not a paired certificate";
    if (!cert) {
      return not_paired;
    }

    int err_code = 0;
    for (auto &[trusted_cert, x509_store] : _certs) {
      if (!same_certificate(trusted_cert.get(), cert)) {
        continue;
      }

      auto fg = util::fail_guard([this]() {
        X509_STORE_CTX_cleanup(_cert_ctx.get());
      });

      X509_STORE_CTX_init(_cert_ctx.get(), x509_store.get(), cert, nullptr);
      X509_STORE_CTX_set_verify_cb(_cert_ctx.get(), openssl_verify_cb);

      // We don't care to validate the entire chain for the purposes of client auth.
      // Some versions of clients forked from Moonlight Embedded produce client certs
      // that OpenSSL doesn't detect as self-signed due to some X509v3 extensions.
      X509_STORE_CTX_set_flags(_cert_ctx.get(), X509_V_FLAG_PARTIAL_CHAIN);

      auto err = X509_verify_cert(_cert_ctx.get());

      if (err == 1) {
        return nullptr;
      }

      err_code = X509_STORE_CTX_get_error(_cert_ctx.get());
    }

    return err_code == 0 ? not_paired : X509_verify_cert_error_string(err_code);
  }

  bool same_certificate(const x509_t::element_type *a, const x509_t::element_type *b) {
    if (!a || !b || X509_cmp(a, b) != 0) {
      return false;
    }

    // X509_cmp 比的是整份 DER 的雜湊與 TBS 的編碼；再比一次完整的 DER，確保兩張是同一份位元組
    unsigned char *der_a = nullptr;
    unsigned char *der_b = nullptr;
    const int len_a = i2d_X509(a, &der_a);
    const int len_b = i2d_X509(b, &der_b);
    const bool same = len_a > 0 && len_a == len_b && std::memcmp(der_a, der_b, (std::size_t) len_a) == 0;
    OPENSSL_free(der_a);
    OPENSSL_free(der_b);
    return same;
  }

  namespace cipher {

    static int init_decrypt_gcm(cipher_ctx_t &ctx, aes_t *key, aes_t *iv, bool padding) {
      ctx.reset(EVP_CIPHER_CTX_new());

      if (!ctx) {
        return -1;
      }

      if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1) {
        return -1;
      }

      if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, (int) iv->size(), nullptr) != 1) {
        return -1;
      }

      if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key->data(), iv->data()) != 1) {
        return -1;
      }
      EVP_CIPHER_CTX_set_padding(ctx.get(), padding);

      return 0;
    }

    static int init_encrypt_gcm(cipher_ctx_t &ctx, aes_t *key, aes_t *iv, bool padding) {
      ctx.reset(EVP_CIPHER_CTX_new());
      // §REVIEW-1213 U086#5：比照 init_decrypt_gcm，配置失敗不可拿空指標去初始化
      if (!ctx) {
        return -1;
      }

      // Gen 7 servers use 128-bit AES ECB
      if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_gcm(), nullptr, nullptr, nullptr) != 1) {
        return -1;
      }

      if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, (int) iv->size(), nullptr) != 1) {
        return -1;
      }

      if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key->data(), iv->data()) != 1) {
        return -1;
      }
      EVP_CIPHER_CTX_set_padding(ctx.get(), padding);

      return 0;
    }

    static int init_encrypt_cbc(cipher_ctx_t &ctx, aes_t *key, aes_t *iv, bool padding) {
      ctx.reset(EVP_CIPHER_CTX_new());
      // §REVIEW-1213 U086#5
      if (!ctx) {
        return -1;
      }

      // Gen 7 servers use 128-bit AES ECB
      if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_128_cbc(), nullptr, key->data(), iv->data()) != 1) {
        return -1;
      }

      EVP_CIPHER_CTX_set_padding(ctx.get(), padding);

      return 0;
    }

    int gcm_t::decrypt(const std::string_view &tagged_cipher, std::vector<std::uint8_t> &plaintext, aes_t *iv) {
      if (!decrypt_ctx && init_decrypt_gcm(decrypt_ctx, &key, iv, padding)) {
        return -1;
      }

      // §REVIEW-1204 U086#1：比標籤還短的密文，下面的 substr 會丟例外；控制執行緒沒有接，整個行程結束
      if (tagged_cipher.size() < tag_size) {
        return -1;
      }

      // Calling with cipher == nullptr results in a parameter change
      // without requiring a reallocation of the internal cipher ctx.
      if (EVP_DecryptInit_ex(decrypt_ctx.get(), nullptr, nullptr, nullptr, iv->data()) != 1) {
        // §S11 (review batch 2)：原本誤寫 return false（int 函式中等於
        // return 0 = 成功碼），DecryptInit 失敗會被當解密成功、以空
        // plaintext 繼續處理。與同函式其他失敗路徑一致改回 -1。
        return -1;
      }

      auto cipher = tagged_cipher.substr(tag_size);
      auto tag = tagged_cipher.substr(0, tag_size);

      plaintext.resize(round_to_pkcs7_padded(cipher.size()));

      int final_outlen;
      int update_outlen;

      if (EVP_DecryptUpdate(decrypt_ctx.get(), plaintext.data(), &update_outlen, (const std::uint8_t *) cipher.data(), (int) cipher.size()) != 1) {
        return -1;
      }

      if (EVP_CIPHER_CTX_ctrl(decrypt_ctx.get(), EVP_CTRL_GCM_SET_TAG, (int) tag.size(), const_cast<char *>(tag.data())) != 1) {
        return -1;
      }

      if (EVP_DecryptFinal_ex(decrypt_ctx.get(), plaintext.data() + update_outlen, &final_outlen) != 1) {
        return -1;
      }

      plaintext.resize(update_outlen + final_outlen);
      return 0;
    }

    /**
     * This function encrypts the given plaintext using the AES key in GCM mode. The initialization vector (IV) is also provided.
     * The function handles the creation and initialization of the encryption context, and manages the encryption process.
     * The resulting ciphertext and the GCM tag are written into the tagged_cipher buffer.
     */
    int gcm_t::encrypt(const std::string_view &plaintext, std::uint8_t *tag, std::uint8_t *ciphertext, aes_t *iv) {
      if (!encrypt_ctx && init_encrypt_gcm(encrypt_ctx, &key, iv, padding)) {
        return -1;
      }

      // Calling with cipher == nullptr results in a parameter change
      // without requiring a reallocation of the internal cipher ctx.
      if (EVP_EncryptInit_ex(encrypt_ctx.get(), nullptr, nullptr, nullptr, iv->data()) != 1) {
        return -1;
      }

      int final_outlen;
      int update_outlen;

      // Encrypt into the caller's buffer
      if (EVP_EncryptUpdate(encrypt_ctx.get(), ciphertext, &update_outlen, (const std::uint8_t *) plaintext.data(), (int) plaintext.size()) != 1) {
        return -1;
      }

      // GCM encryption won't ever fill ciphertext here but we have to call it anyway
      if (EVP_EncryptFinal_ex(encrypt_ctx.get(), ciphertext + update_outlen, &final_outlen) != 1) {
        return -1;
      }

      if (EVP_CIPHER_CTX_ctrl(encrypt_ctx.get(), EVP_CTRL_GCM_GET_TAG, tag_size, tag) != 1) {
        return -1;
      }

      return update_outlen + final_outlen;
    }

    int gcm_t::encrypt(const std::string_view &plaintext, std::uint8_t *tagged_cipher, aes_t *iv) {
      // This overload handles the common case of [GCM tag][cipher text] buffer layout
      return encrypt(plaintext, tagged_cipher, tagged_cipher + tag_size, iv);
    }

    int ecb_t::decrypt(const std::string_view &cipher, std::vector<std::uint8_t> &plaintext) {
      auto fg = util::fail_guard([this]() {
        EVP_CIPHER_CTX_reset(decrypt_ctx.get());
      });

      // Gen 7 servers use 128-bit AES ECB
      if (EVP_DecryptInit_ex(decrypt_ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr) != 1) {
        return -1;
      }

      EVP_CIPHER_CTX_set_padding(decrypt_ctx.get(), padding);
      plaintext.resize(round_to_pkcs7_padded(cipher.size()));

      int final_outlen;
      int update_outlen;

      if (EVP_DecryptUpdate(decrypt_ctx.get(), plaintext.data(), &update_outlen, (const std::uint8_t *) cipher.data(), (int) cipher.size()) != 1) {
        return -1;
      }

      if (EVP_DecryptFinal_ex(decrypt_ctx.get(), plaintext.data() + update_outlen, &final_outlen) != 1) {
        return -1;
      }

      plaintext.resize(update_outlen + final_outlen);
      return 0;
    }

    int ecb_t::encrypt(const std::string_view &plaintext, std::vector<std::uint8_t> &cipher) {
      auto fg = util::fail_guard([this]() {
        EVP_CIPHER_CTX_reset(encrypt_ctx.get());
      });

      // Gen 7 servers use 128-bit AES ECB
      if (EVP_EncryptInit_ex(encrypt_ctx.get(), EVP_aes_128_ecb(), nullptr, key.data(), nullptr) != 1) {
        return -1;
      }

      EVP_CIPHER_CTX_set_padding(encrypt_ctx.get(), padding);
      // §REVIEW-1215 R002：padding 開著時 EncryptFinal 最多再寫一個 block（長度是 16 的倍數時整塊都是填補）
      cipher.resize(round_to_pkcs7_padded(plaintext.size()) + 16);

      int final_outlen;
      int update_outlen;

      // Encrypt into the caller's buffer
      if (EVP_EncryptUpdate(encrypt_ctx.get(), cipher.data(), &update_outlen, (const std::uint8_t *) plaintext.data(), (int) plaintext.size()) != 1) {
        return -1;
      }

      if (EVP_EncryptFinal_ex(encrypt_ctx.get(), cipher.data() + update_outlen, &final_outlen) != 1) {
        return -1;
      }

      cipher.resize(update_outlen + final_outlen);
      return 0;
    }

    /**
     * This function encrypts the given plaintext using the AES key in CBC mode. The initialization vector (IV) is also provided.
     * The function handles the creation and initialization of the encryption context, and manages the encryption process.
     * The resulting ciphertext is written into the cipher buffer.
     */
    int cbc_t::encrypt(const std::string_view &plaintext, std::uint8_t *cipher, aes_t *iv) {
      if (!encrypt_ctx && init_encrypt_cbc(encrypt_ctx, &key, iv, padding)) {
        return -1;
      }

      // Calling with cipher == nullptr results in a parameter change
      // without requiring a reallocation of the internal cipher ctx.
      if (EVP_EncryptInit_ex(encrypt_ctx.get(), nullptr, nullptr, nullptr, iv->data()) != 1) {
        return -1;  // §REVIEW-1103：原本 return false＝0，會被當成「成功、長度 0」
      }

      int final_outlen;
      int update_outlen;

      // Encrypt into the caller's buffer
      if (EVP_EncryptUpdate(encrypt_ctx.get(), cipher, &update_outlen, (const std::uint8_t *) plaintext.data(), (int) plaintext.size()) != 1) {
        return -1;
      }

      if (EVP_EncryptFinal_ex(encrypt_ctx.get(), cipher + update_outlen, &final_outlen) != 1) {
        return -1;
      }

      return update_outlen + final_outlen;
    }

    ecb_t::ecb_t(const aes_t &key, bool padding):
        cipher_t {EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_new(), key, padding} {
    }

    cbc_t::cbc_t(const aes_t &key, bool padding):
        cipher_t {nullptr, nullptr, key, padding} {
    }

    gcm_t::gcm_t(const crypto::aes_t &key, bool padding):
        cipher_t {nullptr, nullptr, key, padding} {
    }

  }  // namespace cipher

  aes_t gen_aes_key(const std::array<uint8_t, 16> &salt, const std::string_view &pin) {
    aes_t key(16);

    std::string salt_pin;
    salt_pin.reserve(salt.size() + pin.size());

    salt_pin.insert(std::end(salt_pin), std::begin(salt), std::end(salt));
    salt_pin.insert(std::end(salt_pin), std::begin(pin), std::end(pin));

    auto hsh = hash(salt_pin);

    std::copy(std::begin(hsh), std::begin(hsh) + key.size(), std::begin(key));

    // VipleStream: §S.13 scrub the plaintext PIN || salt buffer and the
    // intermediate SHA-256 digest before they leave the stack frame. std::string
    // / std::array destructors don't zero memory, so a core dump or process
    // scrape would otherwise still recover the pairing PIN and key material.
    OPENSSL_cleanse(salt_pin.data(), salt_pin.size());
    OPENSSL_cleanse(hsh.data(), hsh.size());

    return key;
  }

  sha256_t hash(const std::string_view &plaintext) {
    // §REVIEW-1213 U086#5：以前沒初始化、也不看回傳值，EVP_Digest 失敗時回傳未初始化的堆疊（配對回應會把它送出去）。
    // 現在先清零；失敗時記錯誤並回傳全零（配對的雜湊比對與 Web UI 密碼比對都會因此失敗，不會誤過）。
    sha256_t hsh {};
    if (EVP_Digest(plaintext.data(), plaintext.size(), hsh.data(), nullptr, EVP_sha256(), nullptr) != 1) {
      hsh.fill(0);
      BOOST_LOG(error) << "crypto::hash: EVP_Digest failed"sv;
    }
    return hsh;
  }

  x509_t x509(const std::string_view &x) {
    bio_t io {BIO_new(BIO_s_mem())};

    BIO_write(io.get(), x.data(), (int) x.size());

    x509_t p;
    PEM_read_bio_X509(io.get(), &p, nullptr, nullptr);

    return p;
  }

  pkey_t pkey(const std::string_view &k) {
    bio_t io {BIO_new(BIO_s_mem())};

    BIO_write(io.get(), k.data(), (int) k.size());

    pkey_t p = nullptr;
    PEM_read_bio_PrivateKey(io.get(), &p, nullptr, nullptr);

    return p;
  }

  std::string pem(x509_t &x509) {
    bio_t bio {BIO_new(BIO_s_mem())};

    PEM_write_bio_X509(bio.get(), x509.get());
    BUF_MEM *mem_ptr;
    BIO_get_mem_ptr(bio.get(), &mem_ptr);

    return {mem_ptr->data, mem_ptr->length};
  }

  std::string pem(pkey_t &pkey) {
    bio_t bio {BIO_new(BIO_s_mem())};

    PEM_write_bio_PrivateKey(bio.get(), pkey.get(), nullptr, nullptr, 0, nullptr, nullptr);
    BUF_MEM *mem_ptr;
    BIO_get_mem_ptr(bio.get(), &mem_ptr);

    return {mem_ptr->data, mem_ptr->length};
  }

  std::string_view signature(const x509_t &x) {
    // X509_ALGOR *_ = nullptr;

    const ASN1_BIT_STRING *asn1 = nullptr;
    X509_get0_signature(&asn1, nullptr, x.get());
    if (asn1 == nullptr) {
      return {};
    }
    // OpenSSL 3.0 起 ASN1_STRING 是不透明型別，不能再讀 data／length。
    return {(const char *) ASN1_STRING_get0_data(asn1), (std::size_t) ASN1_STRING_length(asn1)};
  }

  std::string rand(std::size_t bytes) {
    std::string r;
    r.resize(bytes);

    // §REVIEW-1213 U086#5：失敗時以前回傳全零（呼叫端分不出來，配對的 secret／challenge 變成可預測）。
    // 現在清掉並回傳空字串，讓呼叫端看得到失敗。
    if (RAND_bytes((uint8_t *) r.data(), (int) r.size()) != 1) {
      OPENSSL_cleanse(r.data(), r.size());
      BOOST_LOG(error) << "crypto::rand: RAND_bytes failed"sv;
      return {};
    }

    return r;
  }

  std::vector<uint8_t> sign(const pkey_t &pkey, const std::string_view &data, const EVP_MD *md) {
    md_ctx_t ctx {EVP_MD_CTX_create()};

    if (EVP_DigestSignInit(ctx.get(), nullptr, md, nullptr, (EVP_PKEY *) pkey.get()) != 1) {
      return {};
    }

    if (EVP_DigestSignUpdate(ctx.get(), data.data(), data.size()) != 1) {
      return {};
    }

    std::size_t slen;
    if (EVP_DigestSignFinal(ctx.get(), nullptr, &slen) != 1) {
      return {};
    }

    std::vector<uint8_t> digest(slen);
    if (EVP_DigestSignFinal(ctx.get(), digest.data(), &slen) != 1) {
      return {};
    }

    return digest;
  }

  creds_t gen_creds(const std::string_view &cn, std::uint32_t key_bits) {
    x509_t x509 {X509_new()};
    pkey_ctx_t ctx {EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr)};
    pkey_t pkey;

    EVP_PKEY_keygen_init(ctx.get());
    EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), key_bits);
    EVP_PKEY_keygen(ctx.get(), &pkey);

    X509_set_version(x509.get(), 2);

    // Generate a real serial number to avoid SEC_ERROR_REUSED_ISSUER_AND_SERIAL with Firefox
    bignum_t serial {BN_new()};
    BN_rand(serial.get(), 159, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY);  // 159 bits to fit in 20 bytes in DER format
    BN_set_negative(serial.get(), 0);  // Serial numbers must be positive
    BN_to_ASN1_INTEGER(serial.get(), X509_get_serialNumber(x509.get()));

    constexpr auto year = 60 * 60 * 24 * 365;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    X509_gmtime_adj(X509_get_notBefore(x509.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(x509.get()), 20 * year);
#else
    asn1_string_t not_before {ASN1_STRING_dup(X509_get0_notBefore(x509.get()))};
    asn1_string_t not_after {ASN1_STRING_dup(X509_get0_notAfter(x509.get()))};

    X509_gmtime_adj(not_before.get(), 0);
    X509_gmtime_adj(not_after.get(), 20 * year);

    X509_set1_notBefore(x509.get(), not_before.get());
    X509_set1_notAfter(x509.get(), not_after.get());
#endif

    X509_set_pubkey(x509.get(), pkey.get());

    // OpenSSL 4 的 X509_get_subject_name 回傳 const。複製一份再寫回去。
    X509_NAME *name = X509_NAME_dup(X509_get_subject_name(x509.get()));
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const std::uint8_t *) cn.data(), (int) cn.size(), -1, 0);
    X509_set_subject_name(x509.get(), name);
    X509_set_issuer_name(x509.get(), name);
    X509_NAME_free(name);
    X509_sign(x509.get(), pkey.get(), EVP_sha256());

    return {pem(x509), pem(pkey)};
  }

  std::vector<uint8_t> sign256(const pkey_t &pkey, const std::string_view &data) {
    return sign(pkey, data, EVP_sha256());
  }

  bool verify(const x509_t &x509, const std::string_view &data, const std::string_view &signature, const EVP_MD *md) {
    auto pkey = X509_get0_pubkey(x509.get());

    md_ctx_t ctx {EVP_MD_CTX_create()};

    if (EVP_DigestVerifyInit(ctx.get(), nullptr, md, nullptr, pkey) != 1) {
      return false;
    }

    if (EVP_DigestVerifyUpdate(ctx.get(), data.data(), data.size()) != 1) {
      return false;
    }

    if (EVP_DigestVerifyFinal(ctx.get(), (const uint8_t *) signature.data(), signature.size()) != 1) {
      return false;
    }

    return true;
  }

  bool verify256(const x509_t &x509, const std::string_view &data, const std::string_view &signature) {
    return verify(x509, data, signature, EVP_sha256());
  }

  void md_ctx_destroy(EVP_MD_CTX *ctx) {
    EVP_MD_CTX_destroy(ctx);
  }

  std::string rand_alphabet(std::size_t bytes, const std::string_view &alphabet) {
    // VipleStream: §S.12 reject-sample to avoid modulo bias. Mapping a uniform
    // [0,255] byte through `% alphabet.length()` skews probability toward the
    // first (256 % len) entries — e.g. with a 62-char alphabet the first 4
    // chars are 1.55× more likely than the rest, reducing key/PIN entropy.
    // Discard bytes that fall in the partial bucket and resample instead.
    std::string r;
    r.reserve(bytes);
    const std::size_t alpha_len = alphabet.length();
    const unsigned int limit = 256u - (256u % static_cast<unsigned int>(alpha_len));
    int empty_rounds = 0;
    while (r.size() < bytes) {
      auto tmp = rand(bytes - r.size());
      // §REVIEW-1213 U086#5：rand 失敗回空字串。權杖／salt 不可退回可預測的值，連續失敗就丟例外（fail closed）
      if (tmp.empty()) {
        if (++empty_rounds >= 8) {
          throw std::runtime_error("crypto::rand_alphabet: RAND_bytes failed");
        }
        continue;
      }
      for (char c : tmp) {
        auto v = static_cast<unsigned char>(c);
        if (v < limit) {
          r.push_back(alphabet[v % alpha_len]);
          if (r.size() == bytes) {
            break;
          }
        }
      }
    }
    return r;
  }

}  // namespace crypto
