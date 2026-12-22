/**
 * @file src/quic_session_registry.h
 * @brief §Q-SESSION-TOKEN（SV-R020）：QUIC 連線登記表的純邏輯（不依賴 picoquic）。
 *
 * 為什麼：原本 listener 的 _sessions 以來源 IP 當 key。同一個 NAT 後面兩台 client 會互相蓋掉，
 * 舊 client 用 IP 查也可能猜到別人的連線。改成：
 *   - 出示過 proven 證明的連線，以「證明對到的場次（owner）」登記，不同場次不會互蓋；
 *   - 沒有證明的舊 client 仍依 IP 查：同一 IP 有兩個以上沒有協商證明的串流場次時才不猜（回 ambiguous）；
 *     零或一個時選最後登記（最新）的候選，較舊的移出登記（舊 client 同一台重連要還能走 QUIC）。
 * 這個標頭只做決策與資料維護，方便單元測試直接 include；picoquic 與鎖留在 QuicListener。
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace quic_session_registry {

  enum class legacy_lookup_e {
    none,
    found,
    ambiguous,
  };

  /// §T55：舊 client 的 IP 查找決策（純函式）。只有同一 IP 有兩個以上「沒有協商證明」的串流場次時
  /// 才分不出來；零或一個時選最新登記的候選。
  inline legacy_lookup_e decide_legacy_lookup(std::size_t candidates, std::size_t unproven_sessions_on_ip) {
    if (candidates == 0) {
      return legacy_lookup_e::none;
    }
    if (unproven_sessions_on_ip >= 2) {
      return legacy_lookup_e::ambiguous;
    }
    return legacy_lookup_e::found;
  }

  /// §T55：統計同一 IP（正規化後）上沒有協商場次證明的串流場次數；有證明的場次走 getSessionFor，不算進這個數。
  /// session_info(s) 回傳 {是否同這個 IP, 這場是否協商了證明}。
  template <typename Range, typename Fn>
  inline std::size_t count_unproven_sessions_on_ip(const Range &sessions, Fn &&session_info) {
    std::size_t n = 0;
    for (const auto &s : sessions) {
      const auto info = session_info(s);
      if (info.first && !info.second) {
        n++;
      }
    }
    return n;
  }

  template <typename Session, typename Cnx, typename Owner>
  class registry_t {
  public:
    using session_t = Session;
    using legacy_lookup_e = quic_session_registry::legacy_lookup_e;

    struct entry_t {
      std::uint64_t id = 0;       // 這筆登記的識別（不拿來查找，只讓每條連線有自己的 id）
      Cnx cnx{};
      Session session{};
      bool proof_bound = false;   // true＝已出示相符證明，綁到 owner；false＝舊 client，只在同 IP 唯一時可用
      Owner owner{};
      std::string ip;             // 連線對端的正規化 IP（舊 client 查找用；路徑遷移時更新）
    };

    struct legacy_lookup_t {
      legacy_lookup_e kind = legacy_lookup_e::none;
      std::size_t candidates = 0;
      std::uint64_t id = 0;  // found 時被選中（最後登記）那筆的 id
      Session session{};

      bool found() const {
        return kind == legacy_lookup_e::found;
      }
    };

    std::size_t size() const {
      return entries_.size();
    }

    bool empty() const {
      return entries_.empty();
    }

    const std::vector<entry_t> &entries() const {
      return entries_;
    }

    /// 舊 client（或還沒送證明）的連線：照 IP 記一筆，不覆蓋同 IP 的其他候選。
    std::uint64_t add_legacy(Cnx cnx, const std::string &ip, const Session &session) {
      remove_cnx(cnx);
      entry_t e;
      e.id = nextId_++;
      e.cnx = cnx;
      e.session = session;
      e.proof_bound = false;
      e.ip = ip;
      entries_.push_back(std::move(e));
      return entries_.back().id;
    }

    /// 這個 IP 目前有幾條舊 client 候選（只算沒綁證明的）
    std::size_t count_legacy_ip(const std::string &ip) const {
      std::size_t n = 0;
      for (const auto &e : entries_) {
        if (!e.proof_bound && e.ip == ip) {
          n++;
        }
      }
      return n;
    }

    /// 驗證通過（或後來補上證明）的連線：改綁到 owner，回傳被同一 owner 的新連線取代的舊 session。
    /// 同一條 cnx 若先前以舊 client 身分登記過，先移除舊的那筆，不會留下兩筆指向同一連線。
    std::vector<Session> bind_proof(Cnx cnx, Owner owner, const std::string &ip, const Session &session) {
      std::vector<Session> replaced;
      entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                    [&](const entry_t &e) { return e.cnx == cnx; }),
                     entries_.end());
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->proof_bound && it->owner == owner) {
          replaced.push_back(it->session);
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      entry_t e;
      e.id = nextId_++;
      e.cnx = cnx;
      e.session = session;
      e.proof_bound = true;
      e.owner = owner;
      e.ip = ip;
      entries_.push_back(std::move(e));
      return replaced;
    }

    bool find_bound(Owner owner, Session &out) const {
      bool found = false;
      for (const auto &e : entries_) {
        if (e.proof_bound && e.owner == owner) {
          if (found) {
            return false;  // 不該發生；萬一有兩筆也不猜
          }
          out = e.session;
          found = true;
        }
      }
      return found;
    }

    bool find_by_cnx(Cnx cnx, Session &out) const {
      for (const auto &e : entries_) {
        if (e.cnx == cnx) {
          out = e.session;
          return true;
        }
      }
      return false;
    }

    /// §T55：舊 client 依 IP 查。候選 0 筆＝none；候選有但同 IP 有 2 個以上沒有協商證明的場次＝ambiguous；
    /// 其餘（0／1 個這種場次）＝found，選最後登記（id 最大）的那筆。不修改登記表。
    legacy_lookup_t lookup_legacy(const std::string &ip, std::size_t unproven_sessions_on_ip) const {
      legacy_lookup_t r;
      if (ip.empty()) {
        return r;
      }
      for (const auto &e : entries_) {
        if (!e.proof_bound && e.ip == ip) {
          r.candidates++;
          if (r.candidates == 1 || e.id > r.id) {
            r.id = e.id;
            r.session = e.session;
          }
        }
      }
      r.kind = decide_legacy_lookup(r.candidates, unproven_sessions_on_ip);
      if (r.kind != legacy_lookup_e::found) {
        r.session = Session {};
        r.id = 0;
      }
      return r;
    }

    /// §T55：選定最新那筆之後，把同 IP 較舊的舊 client 候選移出登記，回傳被移出的（呼叫端先清 _ready；
    /// _cnx 只能在 IO 執行緒清）。已綁證明的連線不在這裡動。
    std::vector<entry_t> evict_older_legacy(const std::string &ip, std::uint64_t keep_id) {
      std::vector<entry_t> removed;
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (!it->proof_bound && it->ip == ip && it->id != keep_id) {
          removed.push_back(std::move(*it));
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      return removed;
    }

    /// §T55：同 IP 最後登記的舊 client 候選（不修改登記表；給斷線後補通知用）
    bool latest_legacy(const std::string &ip, Session &out) const {
      bool found = false;
      std::uint64_t best_id = 0;
      for (const auto &e : entries_) {
        if (!e.proof_bound && e.ip == ip && (!found || e.id > best_id)) {
          out = e.session;
          best_id = e.id;
          found = true;
        }
      }
      return found;
    }

    /// 路徑遷移／換位址：更新舊 client 的 IP key（已綁證明的場次不靠 IP 查，key 不變）
    std::size_t update_ip(Cnx cnx, const std::string &ip) {
      std::size_t changed = 0;
      for (auto &e : entries_) {
        if (e.cnx == cnx && !e.proof_bound && e.ip != ip) {
          e.ip = ip;
          changed++;
        }
      }
      return changed;
    }

    std::vector<entry_t> remove_cnx(Cnx cnx) {
      std::vector<entry_t> removed;
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->cnx == cnx) {
          removed.push_back(std::move(*it));
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      return removed;
    }

    std::vector<entry_t> remove_session(const Session &session) {
      std::vector<entry_t> removed;
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->session == session) {
          removed.push_back(std::move(*it));
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      return removed;
    }

    /// 場次結束（dropSessionProof）：只移除綁在該 owner 的連線，不動同 IP 的舊 client 候選
    std::vector<entry_t> remove_proof_owner(Owner owner) {
      std::vector<entry_t> removed;
      for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->proof_bound && it->owner == owner) {
          removed.push_back(std::move(*it));
          it = entries_.erase(it);
        } else {
          ++it;
        }
      }
      return removed;
    }

    void clear() {
      entries_.clear();
    }

  private:
    std::vector<entry_t> entries_;
    std::uint64_t nextId_ = 1;
  };

}  // namespace quic_session_registry
