/**
 * @file tests/unit/test_quic_session_registry.cpp
 * @brief §Q-SESSION-TOKEN（SV-R020）：QUIC 連線登記表的純邏輯（quic_session_registry.h）。
 *
 * 驗證：同一個 NAT IP 的兩條已驗證連線各綁各的場次、舊 client 依場次數決定猜不猜
 * （一條連線重連時選最新並移掉舊候選；兩個以上未協商證明的場次才不猜；場次結束後恢復；
 * 有證明的場次不算進這個數）、斷線後登記移除、路徑遷移更新舊 client 的 IP key。
 */
#include "../tests_common.h"

#include <src/quic_session_registry.h>

#include <string>
#include <utility>
#include <vector>

namespace {
  using registry_t = quic_session_registry::registry_t<int, int, int>;
  using lookup_e = registry_t::legacy_lookup_e;
  const std::string kIp = "192.0.2.10";
  const std::string kOtherIp = "192.0.2.20";
}  // namespace

TEST(QuicSessionRegistry, SameIpTwoProofConnectionsEachBindTheirOwnSession) {
  registry_t r;
  // 兩台 client 在同一個 NAT IP 後面，各自驗過自己的場次證明
  r.bind_proof(11, 101, kIp, 501);
  r.bind_proof(12, 102, kIp, 502);

  EXPECT_EQ(r.size(), 2u);
  int s = 0;
  EXPECT_TRUE(r.find_bound(101, s));
  EXPECT_EQ(s, 501);
  EXPECT_TRUE(r.find_bound(102, s));
  EXPECT_EQ(s, 502);
  // 已綁證明的連線不參與 IP 查找，不會互蓋或猜錯
  EXPECT_EQ(r.lookup_legacy(kIp, 0).kind, lookup_e::none);

  int byCnx = 0;
  EXPECT_TRUE(r.find_by_cnx(11, byCnx));
  EXPECT_EQ(byCnx, 501);
  EXPECT_TRUE(r.find_by_cnx(12, byCnx));
  EXPECT_EQ(byCnx, 502);
}

TEST(QuicSessionRegistry, LegacySingleCandidateFoundByIp) {
  registry_t r;
  r.add_legacy(21, kIp, 601);

  const auto got = r.lookup_legacy(kIp, 0);
  EXPECT_EQ(got.kind, lookup_e::found);
  EXPECT_EQ(got.candidates, 1u);
  EXPECT_EQ(got.session, 601);
  EXPECT_EQ(r.lookup_legacy(kOtherIp, 0).kind, lookup_e::none);
}

TEST(QuicSessionRegistry, LegacyReconnectTwoConnectionsOneSessionPicksNewest) {
  registry_t r;
  r.add_legacy(21, kIp, 601);  // 舊連線（等閒置逾時）
  r.add_legacy(22, kIp, 602);  // 同一台舊 client 重連的新連線
  EXPECT_EQ(r.count_legacy_ip(kIp), 2u);
  EXPECT_EQ(r.size(), 2u);

  // 沒有或只有一個未協商證明的場次：選最後登記的新連線，舊候選移出登記
  EXPECT_EQ(r.lookup_legacy(kIp, 0).session, 602);
  const auto got = r.lookup_legacy(kIp, 1);
  EXPECT_EQ(got.kind, lookup_e::found);
  EXPECT_EQ(got.candidates, 2u);
  EXPECT_EQ(got.session, 602);
  const auto evicted = r.evict_older_legacy(kIp, got.id);
  ASSERT_EQ(evicted.size(), 1u);
  EXPECT_EQ(evicted[0].session, 601);
  EXPECT_EQ(r.size(), 1u);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).session, 602);
}

TEST(QuicSessionRegistry, LegacyTwoConnectionsTwoUnprovenSessionsDoNotGuess) {
  registry_t r;
  r.add_legacy(21, kIp, 601);
  r.add_legacy(22, kIp, 602);

  // 同 IP 有兩個沒有協商證明的場次：分不出哪條連線屬於哪一場，不猜
  const auto ambiguous = r.lookup_legacy(kIp, 2);
  EXPECT_EQ(ambiguous.kind, lookup_e::ambiguous);
  EXPECT_EQ(ambiguous.candidates, 2u);
  EXPECT_EQ(r.size(), 2u);  // 不猜時也不移掉任何候選

  // 其中一個場次結束後只剩一個未證明的場次：恢復，選最新的
  const auto recovered = r.lookup_legacy(kIp, 1);
  EXPECT_EQ(recovered.kind, lookup_e::found);
  EXPECT_EQ(recovered.session, 602);
  const auto evicted = r.evict_older_legacy(kIp, recovered.id);
  ASSERT_EQ(evicted.size(), 1u);
  EXPECT_EQ(evicted[0].session, 601);
  EXPECT_EQ(r.size(), 1u);
}

TEST(QuicSessionRegistry, ProofSessionNotCountedAsUnproven) {
  struct session_on_ip_t {
    std::string ip;
    bool requires_proof;
  };
  const std::vector<session_on_ip_t> sessions = {
    {kIp, true},       // 已協商證明：不算進這個數
    {kIp, false},      // 未協商證明
    {kOtherIp, false}, // 不同 IP
  };
  const auto unproven = quic_session_registry::count_unproven_sessions_on_ip(sessions, [&](const session_on_ip_t &s) {
    return std::pair<bool, bool> {s.ip == kIp, s.requires_proof};
  });
  EXPECT_EQ(unproven, 1u);

  registry_t r;
  r.bind_proof(11, 101, kIp, 501);  // 同 IP 的證明連線不參與舊 client 查找
  r.add_legacy(21, kIp, 601);
  r.add_legacy(22, kIp, 602);
  const auto got = r.lookup_legacy(kIp, unproven);
  EXPECT_EQ(got.kind, lookup_e::found);
  EXPECT_EQ(got.session, 602);
  EXPECT_EQ(got.candidates, 2u);  // 只算兩條舊 client 候選，證明的連線不算
}

TEST(QuicSessionRegistry, DisconnectRemovesRegistration) {
  registry_t r;
  r.bind_proof(11, 101, kIp, 501);
  r.add_legacy(21, kIp, 601);

  const auto removed = r.remove_cnx(11);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0].session, 501);
  int s = 0;
  EXPECT_FALSE(r.find_bound(101, s));
  EXPECT_FALSE(r.find_by_cnx(11, s));
  // 移除舊 client 候選不影響其他登記
  EXPECT_EQ(r.lookup_legacy(kIp, 1).kind, lookup_e::found);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).session, 601);
}

TEST(QuicSessionRegistry, NewConnectionForSameSessionReplacesOld) {
  registry_t r;
  r.bind_proof(11, 101, kIp, 501);
  const auto replaced = r.bind_proof(12, 101, kIp, 502);
  ASSERT_EQ(replaced.size(), 1u);
  EXPECT_EQ(replaced[0], 501);
  EXPECT_EQ(r.size(), 1u);
  int s = 0;
  EXPECT_TRUE(r.find_bound(101, s));
  EXPECT_EQ(s, 502);
  EXPECT_FALSE(r.find_by_cnx(11, s));
}

TEST(QuicSessionRegistry, LateProofMovesLegacyConnectionToSessionKey) {
  registry_t r;
  r.add_legacy(11, kIp, 501);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).kind, lookup_e::found);

  r.bind_proof(11, 101, kIp, 501);  // verified-late
  EXPECT_EQ(r.size(), 1u);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).kind, lookup_e::none);
  int s = 0;
  EXPECT_TRUE(r.find_bound(101, s));
  EXPECT_EQ(s, 501);
}

TEST(QuicSessionRegistry, PathMigrationUpdatesLegacyIpKeyOnly) {
  registry_t r;
  r.add_legacy(21, kIp, 601);
  r.bind_proof(11, 101, kIp, 501);

  EXPECT_EQ(r.update_ip(21, kOtherIp), 1u);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).kind, lookup_e::none);
  EXPECT_EQ(r.lookup_legacy(kOtherIp, 1).kind, lookup_e::found);
  EXPECT_EQ(r.lookup_legacy(kOtherIp, 1).session, 601);

  // 已綁證明的連線按場次查，換位址不影響 key
  EXPECT_EQ(r.update_ip(11, kOtherIp), 0u);
  int s = 0;
  EXPECT_TRUE(r.find_bound(101, s));
  EXPECT_EQ(s, 501);
}

TEST(QuicSessionRegistry, DropProofOwnerLeavesLegacyCandidatesAlone) {
  registry_t r;
  r.bind_proof(11, 101, kIp, 501);
  r.bind_proof(12, 102, kIp, 502);
  r.add_legacy(21, kIp, 601);

  const auto removed = r.remove_proof_owner(101);
  ASSERT_EQ(removed.size(), 1u);
  EXPECT_EQ(removed[0].session, 501);
  int s = 0;
  EXPECT_FALSE(r.find_bound(101, s));
  EXPECT_TRUE(r.find_bound(102, s));
  EXPECT_EQ(s, 502);
  // 同 IP 的舊 client 不受影響（只有一條候選，照舊查得到）
  EXPECT_EQ(r.lookup_legacy(kIp, 1).kind, lookup_e::found);
  EXPECT_EQ(r.lookup_legacy(kIp, 1).session, 601);
}
