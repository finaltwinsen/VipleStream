/**
 * @file tests/unit/test_vr_kind.cpp
 * @brief §VR-UNIFY：VrKind 判斷規則。不連網、不讀快取。
 */
#include "../tests_common.h"

#include <src/vr/vr_kind.h>

using vr::kind::cat54_e;
using vr::kind::facts_t;
using vr::kind::result_e;

TEST(VrKind, VrClassIsOnly) {
  facts_t facts;
  facts.vr_class = true;
  EXPECT_EQ(vr::kind::classify(facts), result_e::only);
  EXPECT_STREQ(vr::kind::name(result_e::only), "only");
}

TEST(VrKind, VrClassIgnoresStoreAndShortcut) {
  // SteamVR Home／VR Network Test 是 vr_class。就算事實裡帶了別的欄位，也不查商店、不降成 optional
  facts_t facts;
  facts.vr_class = true;
  facts.vr_manifest = true;
  facts.vr_shortcut = true;
  facts.cat54 = cat54_e::no;
  EXPECT_EQ(vr::kind::classify(facts), result_e::only);
}

TEST(VrKind, ShortcutOnlyIsOptional) {
  facts_t facts;
  facts.vr_shortcut = true;
  facts.cat54 = cat54_e::yes;  // shortcut 不查商店；這個欄位不該把結果變成 only
  EXPECT_EQ(vr::kind::classify(facts), result_e::optional);
}

TEST(VrKind, ManifestCategory54IsOnly) {
  facts_t facts;
  facts.vr_manifest = true;
  facts.cat54 = cat54_e::yes;
  EXPECT_EQ(vr::kind::classify(facts), result_e::only);
}

TEST(VrKind, ManifestWithout54IsOptional) {
  facts_t facts;
  facts.vr_manifest = true;
  facts.cat54 = cat54_e::no;
  EXPECT_EQ(vr::kind::classify(facts), result_e::optional);
}

TEST(VrKind, UnknownCategoryIsOptional) {
  facts_t facts;
  facts.vr_manifest = true;
  facts.cat54 = cat54_e::unknown;
  EXPECT_EQ(vr::kind::classify(facts), result_e::optional);
  EXPECT_STREQ(vr::kind::name(result_e::optional), "optional");
}

TEST(VrKind, ManifestWinsOverShortcut) {
  facts_t only;
  only.vr_manifest = true;
  only.vr_shortcut = true;
  only.cat54 = cat54_e::yes;
  EXPECT_EQ(vr::kind::classify(only), result_e::only);

  facts_t unknown;
  unknown.vr_manifest = true;
  unknown.vr_shortcut = true;
  unknown.cat54 = cat54_e::unknown;
  EXPECT_EQ(vr::kind::classify(unknown), result_e::optional);

  facts_t no;
  no.vr_manifest = true;
  no.vr_shortcut = true;
  no.cat54 = cat54_e::no;
  EXPECT_EQ(vr::kind::classify(no), result_e::optional);
}

TEST(VrKind, StoreVrOnlyWithoutManifestIsOnly) {
  // §VR-LIST-FRESH：剛裝好、還沒進 vrmanifest 的純 VR 遊戲。VR 網址是 rungameid，所以 vr_shortcut 也是 true
  facts_t facts;
  facts.vr_shortcut = true;
  facts.vr_store_only = true;
  EXPECT_EQ(vr::kind::classify(facts), result_e::only);

  // 進了 manifest 之後照 manifest 的規則走（這時呼叫端不會再設 vr_store_only；設了也不影響）
  facts_t listed;
  listed.vr_manifest = true;
  listed.vr_store_only = true;
  listed.cat54 = cat54_e::no;
  EXPECT_EQ(vr::kind::classify(listed), result_e::optional);
}

TEST(VrKind, NeitherIsFlat) {
  EXPECT_EQ(vr::kind::classify(facts_t {}), result_e::flat);
  EXPECT_STREQ(vr::kind::name(result_e::flat), "flat");
}
