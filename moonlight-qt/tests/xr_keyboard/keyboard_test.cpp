// VipleStream 2.0 §KBD-CAPS／§KBD-NUMPAD（2026-12-06）：頭盔虛擬鍵盤（streaming/xr/xrkeyboard.*）的單元測試。
// 驗 Caps 的規則（只影響字母、和 Shift 互相抵銷、有 Ctrl／Alt／Win 時不作用、不送 VK_CAPITAL）、數字鍵盤頁送的
// VK、兩頁的排版（不重疊、不出界、切頁鍵與關閉鍵位置相同）、鍵面的大小寫與燈號。不連 OpenXR，不需要頭盔。
// 建置與執行：Windows 開發機跑同目錄的 keyboard_test.cmd（MSVC＋Qt 6）；別的平台——
//   g++ -std=c++17 -fPIC -I../../app $(pkg-config --cflags Qt6Gui) keyboard_test.cpp \
//       ../../app/streaming/xr/xrkeyboard.cpp $(pkg-config --libs Qt6Gui) -o keyboard_test
//   QT_QPA_PLATFORM=offscreen ./keyboard_test [輸出資料夾]
// 有給輸出資料夾時把六種狀態的鍵面存成 PNG（看版面用）。
#include "streaming/xr/xrkeyboard.h"

#include <QGuiApplication>
#include <QImage>
#include <QRect>

#include <cstdio>
#include <set>

using K = XrKeyboard::Kind;

static int g_Fail = 0;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (!(cond)) {                                                     \
            g_Fail++;                                                      \
            std::printf("FAIL %s:%d %s | ", __FILE__, __LINE__, #cond);    \
            std::printf(__VA_ARGS__);                                      \
            std::printf("\n");                                             \
        }                                                                  \
    } while (0)

// 兩張鍵面在某個鍵的範圍內是否完全相同（往內縮 2 像素，避開圓角邊緣的反鋸齒）
static bool sameRegion(const QImage& a, const QImage& b, const QRectF& rect)
{
    const QRect r = rect.toAlignedRect().adjusted(2, 2, -2, -2);
    for (int y = r.top(); y <= r.bottom(); y++) {
        for (int x = r.left(); x <= r.right(); x++) {
            if (a.pixel(x, y) != b.pixel(x, y)) {
                return false;
            }
        }
    }
    return true;
}

// 找第一個符合 vk 的一般鍵（指定頁）
static int findVk(const XrKeyboard& kb, int vk, int page)
{
    for (int i = 0; i < kb.keyCount(); i++) {
        if (kb.key(i).kind == K::Normal && kb.key(i).vk == vk && kb.key(i).page == page) {
            return i;
        }
    }
    return -1;
}

static int findLabel(const XrKeyboard& kb, const char* label, int page)
{
    for (int i = 0; i < kb.keyCount(); i++) {
        if (kb.key(i).page == page && kb.key(i).label == QString::fromUtf8(label)) {
            return i;
        }
    }
    return -1;
}

int main(int argc, char** argv)
{
    QGuiApplication app(argc, argv);
    const XrKeyboard kb;
    const uint8_t kShift = XrKeyboard::kModShift, kCtrl = XrKeyboard::kModCtrl, kAlt = XrKeyboard::kModAlt;
    const uint8_t kMeta = XrKeyboard::kModMeta, kCaps = XrKeyboard::kStateCaps, kPage = XrKeyboard::kStatePage;

    // ---- 排版：每個鍵都在貼圖內、同一頁的鍵不重疊、鍵的中心命中自己 ----
    const QRectF tex(0, 0, kb.width(), kb.height());
    int perPage[2] = {0, 0};
    for (int i = 0; i < kb.keyCount(); i++) {
        const XrKeyboard::Key& k = kb.key(i);
        CHECK(k.page == 0 || k.page == 1, "key %d page %d", i, k.page);
        perPage[k.page & 1]++;
        CHECK(tex.contains(k.rect), "key %d '%s' page %d outside the texture", i, qPrintable(k.label), k.page);
        CHECK(k.rect.width() > 20 && k.rect.height() > 20, "key %d '%s' too small", i, qPrintable(k.label));
        for (int j = i + 1; j < kb.keyCount(); j++) {
            const XrKeyboard::Key& o = kb.key(j);
            CHECK(o.page != k.page || !k.rect.intersects(o.rect), "page %d: '%s' overlaps '%s'", k.page,
                  qPrintable(k.label), qPrintable(o.label));
        }
        float cu = 0, cv = 0, du = 0, dv = 0;
        kb.keyUv(i, &cu, &cv, &du, &dv);
        CHECK(kb.keyAt(cu, cv, k.page) == i, "key %d '%s': its centre hits %d", i, qPrintable(k.label),
              kb.keyAt(cu, cv, k.page));
        // 另一頁在同一點命中的只能是那一頁的鍵（或沒有鍵）
        const int other = kb.keyAt(cu, cv, 1 - k.page);
        CHECK(other < 0 || kb.key(other).page == 1 - k.page, "key %d: the other page returned a key of this page", i);
    }
    CHECK(perPage[0] > 60, "QWERTY page has %d keys", perPage[0]);
    CHECK(perPage[1] >= 25, "numpad page has %d keys", perPage[1]);
    CHECK(kb.keyAt(-0.1f, 0.5f, 0) == -1 && kb.keyAt(0.5f, 1.1f, 1) == -1, "points outside the texture hit a key");

    // ---- 每頁該有的功能鍵；切頁之後不必移動就能切回來、關得掉 ----
    CHECK(kb.findKind(K::Caps, 0) >= 0, "no Caps key on the QWERTY page");
    CHECK(kb.findKind(K::Caps, 1) < 0, "the numpad page has a Caps key (Caps does nothing to its keys)");
    for (K kind : {K::Page, K::Close, K::Ctrl, K::Win, K::Alt, K::Shift}) {
        const int a = kb.findKind(kind, 0), b = kb.findKind(kind, 1);
        CHECK(a >= 0 && b >= 0, "kind %d missing on a page (%d, %d)", static_cast<int>(kind), a, b);
        if (a >= 0 && b >= 0) {
            CHECK(kb.key(a).rect == kb.key(b).rect, "kind %d sits at a different place on the two pages",
                  static_cast<int>(kind));
        }
    }
    if (kb.findKind(K::Page, 0) >= 0 && kb.findKind(K::Page, 1) >= 0) {
        CHECK(kb.key(kb.findKind(K::Page, 0)).label == QStringLiteral("123"), "page key label on page 0");
        CHECK(kb.key(kb.findKind(K::Page, 1)).label == QStringLiteral("ABC"), "page key label on page 1");
    }
    CHECK(kb.findKind(K::Ime, 0) >= 0, "no IME key");

    // ---- 鎖定鍵：只在本地，不是修飾鍵、不送 VK ----
    CHECK(XrKeyboard::lockBit(K::Caps) == kCaps && XrKeyboard::lockBit(K::Page) == kPage, "lock bits");
    for (K kind : {K::Normal, K::Shift, K::Ctrl, K::Alt, K::Win, K::Ime, K::Close}) {
        CHECK(XrKeyboard::lockBit(kind) == 0, "kind %d has a lock bit", static_cast<int>(kind));
    }
    CHECK(XrKeyboard::modBit(K::Caps) == 0 && XrKeyboard::modBit(K::Page) == 0, "a lock key counts as a modifier");
    CHECK(XrKeyboard::modVk(K::Caps) == 0 && XrKeyboard::modVk(K::Page) == 0, "a lock key sends a VK");
    for (int i = 0; i < kb.keyCount(); i++) {
        CHECK(kb.key(i).vk != 0x14, "key %d sends VK_CAPITAL (the host would stay in caps lock)", i);
        if (kb.key(i).kind == K::Caps || kb.key(i).kind == K::Page) {
            CHECK(kb.key(i).vk == 0, "lock key %d carries vk 0x%02X", i, kb.key(i).vk);
        }
    }
    CHECK(XrKeyboard::pageOf(0) == 0 && XrKeyboard::pageOf(kPage) == 1 && XrKeyboard::pageOf(kCaps | kShift) == 0,
          "pageOf");
    CHECK((kCaps | kPage | 0x0F) < XrKeyboard::kStateCount, "state byte does not fit the texture cache");

    // ---- Caps 的規則（§KBD-CAPS）----
    const int keyA = findVk(kb, 'A', 0), key1 = findVk(kb, '1', 0), keySemi = findVk(kb, 0xBA, 0);
    const int keyEnter = findVk(kb, 0x0D, 0), keySpace = findVk(kb, 0x20, 0);
    CHECK(keyA >= 0 && key1 >= 0 && keySemi >= 0 && keyEnter >= 0 && keySpace >= 0, "basic keys missing");
    if (keyA >= 0 && key1 >= 0 && keySemi >= 0 && keyEnter >= 0 && keySpace >= 0) {
        const XrKeyboard::Key& a = kb.key(keyA);
        CHECK(XrKeyboard::effectiveMods(a, 0, 0) == 0, "a");
        CHECK(XrKeyboard::effectiveMods(a, kShift, 0) == kShift, "Shift+a");
        CHECK(XrKeyboard::effectiveMods(a, 0, kCaps) == kShift, "Caps: a must be sent with Shift");
        CHECK(XrKeyboard::effectiveMods(a, kShift, kCaps) == 0, "Caps+Shift: a must be lower case");
        CHECK(XrKeyboard::effectiveMods(a, kCtrl, kCaps) == kCtrl, "Caps+Ctrl+a became Ctrl+Shift+a");
        CHECK(XrKeyboard::effectiveMods(a, kAlt, kCaps) == kAlt, "Caps+Alt+a");
        CHECK(XrKeyboard::effectiveMods(a, kMeta, kCaps) == kMeta, "Caps+Win+a");
        CHECK(XrKeyboard::effectiveMods(a, kCtrl | kShift, kCaps) == (kCtrl | kShift), "Caps+Ctrl+Shift+a");
        // 頁面位元不影響修飾鍵；鎖定位元不會漏進送出的修飾鍵
        CHECK(XrKeyboard::effectiveMods(a, 0, kPage) == 0, "page bit changed the modifiers");
        CHECK(XrKeyboard::effectiveMods(a, static_cast<uint8_t>(kShift | kCaps | kPage), 0) == kShift,
              "lock bits leaked into the modifiers sent to the host");
        // 每個字母都一樣
        for (int vk = 'A'; vk <= 'Z'; vk++) {
            const int idx = findVk(kb, vk, 0);
            CHECK(idx >= 0, "letter %c missing", vk);
            if (idx >= 0) {
                CHECK(XrKeyboard::effectiveMods(kb.key(idx), 0, kCaps) == kShift, "Caps: %c", vk);
            }
        }
        // 數字、符號、Enter、空白只看 Shift
        for (int idx : {key1, keySemi, keyEnter, keySpace}) {
            const XrKeyboard::Key& k = kb.key(idx);
            CHECK(XrKeyboard::effectiveMods(k, 0, kCaps) == 0, "Caps changed '%s'", qPrintable(k.label));
            CHECK(XrKeyboard::effectiveMods(k, kShift, kCaps) == kShift, "Caps+Shift changed '%s'", qPrintable(k.label));
        }
    }
    // 數字鍵盤頁的鍵不受 Caps 影響
    for (int i = 0; i < kb.keyCount(); i++) {
        if (kb.key(i).page == 1 && kb.key(i).kind == K::Normal) {
            CHECK(XrKeyboard::effectiveMods(kb.key(i), 0, kCaps | kPage) == 0, "numpad '%s' with Caps",
                  qPrintable(kb.key(i).label));
        }
    }

    // ---- 數字鍵盤頁送的 VK（§KBD-NUMPAD）----
    std::set<int> numVks;
    for (int d = 0; d <= 9; d++) {
        const char label[2] = {static_cast<char>('0' + d), 0};
        const int idx = findLabel(kb, label, 1);
        CHECK(idx >= 0, "numpad digit %d missing", d);
        if (idx >= 0) {
            CHECK(kb.key(idx).vk == 0x60 + d, "numpad %d sends 0x%02X, expected VK_NUMPAD%d", d, kb.key(idx).vk, d);
            numVks.insert(kb.key(idx).vk);
        }
    }
    CHECK(numVks.size() == 10, "numpad digits share a VK");
    const struct {
        const char* label;
        int vk;
    } ops[] = {{"/", 0x6F}, {"*", 0x6A}, {"-", 0x6D}, {"+", 0x6B}, {".", 0x6E}, {"NumLk", 0x90}, {"Enter", 0x0D},
               {"Bksp", 0x08}, {"Esc", 0x1B}, {"Tab", 0x09}, {"Del", 0x2E}};
    for (const auto& op : ops) {
        const int idx = findLabel(kb, op.label, 1);
        CHECK(idx >= 0, "numpad '%s' missing", op.label);
        if (idx >= 0) {
            CHECK(kb.key(idx).vk == op.vk, "numpad '%s' sends 0x%02X, expected 0x%02X", op.label, kb.key(idx).vk, op.vk);
        }
    }

    // ---- 字元 → 按鍵（dev 自測用的那條路）----
    int idx = -1;
    bool needShift = true;
    CHECK(kb.keyForChar(QLatin1Char('a'), &idx, &needShift, 0) && idx == keyA && !needShift, "keyForChar a");
    CHECK(kb.keyForChar(QLatin1Char('A'), &idx, &needShift, 0) && idx == keyA && needShift, "keyForChar A");
    CHECK(kb.keyForChar(QLatin1Char('!'), &idx, &needShift, 0) && idx == key1 && needShift, "keyForChar !");
    CHECK(kb.keyForChar(QLatin1Char(' '), &idx, &needShift, 0) && idx == keySpace && !needShift, "keyForChar space");
    CHECK(kb.keyForChar(QLatin1Char('7'), &idx, &needShift, 1) && kb.key(idx).vk == 0x67 && !needShift,
          "keyForChar 7 on the numpad page");
    CHECK(!kb.keyForChar(QLatin1Char('a'), &idx, &needShift, 1), "the numpad page has letters");

    // ---- 鍵面：大小、Caps 燈號、字母大小寫跟著實際會打出來的字、切頁 ----
    const QImage base = kb.render(0), shift = kb.render(kShift), caps = kb.render(kCaps);
    const QImage capsShift = kb.render(kCaps | kShift), page = kb.render(kPage), pageCaps = kb.render(kPage | kCaps);
    for (const QImage* img : {&base, &shift, &caps, &capsShift, &page, &pageCaps}) {
        CHECK(img->width() == kb.width() && img->height() == kb.height(), "render size %dx%d", img->width(),
              img->height());
        CHECK(img->format() == QImage::Format_RGBA8888, "render format %d", static_cast<int>(img->format()));
    }
    const int keyCaps = kb.findKind(K::Caps, 0), keyPage0 = kb.findKind(K::Page, 0), keyShift = kb.findKind(K::Shift, 0);
    if (keyCaps >= 0 && keyPage0 >= 0 && keyShift >= 0 && keyA >= 0 && key1 >= 0) {
        const QRectF rCaps = kb.key(keyCaps).rect, rA = kb.key(keyA).rect, r1 = kb.key(key1).rect;
        const QRectF rShift = kb.key(keyShift).rect, rPage = kb.key(keyPage0).rect;
        CHECK(!sameRegion(base, caps, rCaps), "the Caps key looks the same while Caps is on");
        CHECK(sameRegion(base, shift, rCaps), "the Caps key lights up for Shift");
        CHECK(sameRegion(base, caps, rShift), "the Shift key lights up for Caps");
        CHECK(!sameRegion(base, caps, rA), "Caps: the letter keys still show lower case");
        CHECK(sameRegion(shift, caps, rA), "Caps and Shift show a different 'A'");
        CHECK(sameRegion(base, capsShift, rA), "Caps+Shift: the letter keys must show lower case again");
        CHECK(sameRegion(base, caps, r1), "Caps changed how the digit keys look");
        CHECK(!sameRegion(base, shift, r1), "Shift does not change how the digit keys look");
        CHECK(!sameRegion(base, page, rPage), "the page key looks the same on the numpad page");
        CHECK(!sameRegion(base, page, rA), "the numpad page still shows the letter keys");
        CHECK(sameRegion(page, pageCaps, tex.adjusted(2, 2, -2, -2)), "Caps changes the numpad page");
    }

    if (argc >= 2) {
        const QString dir = QString::fromLocal8Bit(argv[1]);
        const struct {
            const char* name;
            const QImage* img;
        } shots[] = {{"kb_base", &base}, {"kb_shift", &shift}, {"kb_caps", &caps}, {"kb_caps_shift", &capsShift},
                     {"kb_numpad", &page}, {"kb_numpad_caps", &pageCaps}};
        for (const auto& s : shots) {
            const QString path = dir + QLatin1Char('/') + QLatin1String(s.name) + QStringLiteral(".png");
            CHECK(s.img->save(path), "cannot write %s", qPrintable(path));
        }
    }

    std::printf("xr_keyboard: %d keys (%d + %d), %d failure(s)\n", kb.keyCount(), perPage[0], perPage[1], g_Fail);
    return g_Fail == 0 ? 0 : 1;
}
