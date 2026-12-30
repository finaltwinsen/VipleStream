// §CLIENT-CURSOR：moonlight-common-c 的 src/ClientCursor.h（0x5516／0x5517 解析）
// 與 app/streaming/input/clientcursor.h（形狀重組、模式決定、縮放）的單元測試。
//   bash moonlight-qt/tests/client_cursor/run.sh
#include "ClientCursor.h"
#include "../../app/streaming/input/clientcursor.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

using ClientCursor::Action;
using ClientCursor::Controller;
using ClientCursor::Mode;
using ClientCursor::ShapeStore;

// 一張 4x2 的形狀圖案（BGRA），每段資料帶編號方便比對內容有沒有錯位。
static std::vector<uint8_t> patternBgra(int base)
{
    std::vector<uint8_t> v(4 * 2 * 4);
    for (size_t i = 0; i < v.size(); i++) {
        v[i] = (uint8_t)(base + (int)i);
    }
    return v;
}

static VipleCcShapeChunk makeChunk(uint16_t id, uint16_t w, uint16_t h, uint16_t hx, uint16_t hy,
                                   uint32_t offset, const uint8_t* data, uint16_t len)
{
    VipleCcShapeChunk c{};
    c.shapeId = id;
    c.width = w;
    c.height = h;
    c.hotX = hx;
    c.hotY = hy;
    c.offset = offset;
    c.length = len;
    c.data = data;
    return c;
}

// 把整張圖案切成每段 chunkBytes 送進 store（模擬主機依序送段落）。
static void feedShape(ShapeStore& store, uint16_t id, uint16_t w, uint16_t h, uint16_t hx, uint16_t hy,
                      const std::vector<uint8_t>& bgra, uint16_t chunkBytes)
{
    for (uint32_t off = 0; off < bgra.size(); off += chunkBytes) {
        const uint16_t len = (uint16_t)((bgra.size() - off) < chunkBytes ? (bgra.size() - off) : chunkBytes);
        store.addChunk(makeChunk(id, w, h, hx, hy, off, bgra.data() + off, len));
    }
}

static void testParse()
{
    // 狀態訊息：版面與長度驗證
    uint8_t stateBuf[VIPLE_CC_STATE_SIZE];
    memset(stateBuf, 0, sizeof(stateBuf));
    stateBuf[0] = VIPLE_CC_WIRE_VERSION;
    stateBuf[1] = VIPLE_CC_KIND_STATE;
    stateBuf[2] = VIPLE_CC_STATE_FREE;
    vipleCcPutU16(stateBuf + 4, 7);
    vipleCcPutU16(stateBuf + 6, 0x8000);
    vipleCcPutU16(stateBuf + 8, 1234);
    vipleCcPutU16(stateBuf + 10, 1920);
    vipleCcPutU16(stateBuf + 12, 1080);

    VipleCcState st{};
    CHECK(vipleCcParseState(stateBuf, VIPLE_CC_STATE_SIZE, &st));
    CHECK(st.state == VIPLE_CC_STATE_FREE && st.shapeId == 7 && st.x == 0x8000 && st.y == 1234);
    CHECK(st.displayWidth == 1920 && st.displayHeight == 1080);
    CHECK(!vipleCcParseState(stateBuf, VIPLE_CC_STATE_SIZE - 1, &st));  // 長度不符（短一字）
    uint8_t bad = stateBuf[0];
    stateBuf[0] = 9;  // 版本不對
    CHECK(!vipleCcParseState(stateBuf, VIPLE_CC_STATE_SIZE, &st));
    stateBuf[0] = bad;
    stateBuf[1] = VIPLE_CC_KIND_SHAPE;  // 種類不對
    CHECK(!vipleCcParseState(stateBuf, VIPLE_CC_STATE_SIZE, &st));
    stateBuf[1] = VIPLE_CC_KIND_STATE;
    uint8_t longBuf[VIPLE_CC_STATE_SIZE + 4];  // 比版本 1 長（尾巴加欄位）照樣收
    memcpy(longBuf, stateBuf, VIPLE_CC_STATE_SIZE);
    memset(longBuf + VIPLE_CC_STATE_SIZE, 0xEE, 4);
    CHECK(vipleCcParseState(longBuf, (int)sizeof(longBuf), &st));

    // 形狀段：版面、熱點範圍、宣稱長度與實際封包長度都要對得上
    uint8_t shapeBuf[VIPLE_CC_SHAPE_HEADER_SIZE + 12];
    memset(shapeBuf, 0, sizeof(shapeBuf));
    shapeBuf[0] = VIPLE_CC_WIRE_VERSION;
    shapeBuf[1] = VIPLE_CC_KIND_SHAPE;
    vipleCcPutU16(shapeBuf + 4, 42);
    vipleCcPutU16(shapeBuf + 6, 4);
    vipleCcPutU16(shapeBuf + 8, 2);
    vipleCcPutU16(shapeBuf + 10, 1);
    vipleCcPutU16(shapeBuf + 12, 1);
    vipleCcPutU16(shapeBuf + 14, 0);   // offset 低位
    vipleCcPutU16(shapeBuf + 16, 0);   // offset 高位
    vipleCcPutU16(shapeBuf + 18, 12);  // 這段長度
    for (int i = 0; i < 12; i++) {
        shapeBuf[VIPLE_CC_SHAPE_HEADER_SIZE + i] = (uint8_t)i;
    }
    VipleCcShapeChunk ch{};
    CHECK(vipleCcParseShape(shapeBuf, (int)sizeof(shapeBuf), &ch));
    CHECK(ch.shapeId == 42 && ch.width == 4 && ch.height == 2 && ch.data[0] == 0);
    CHECK(!vipleCcParseShape(shapeBuf, (int)sizeof(shapeBuf) - 1, &ch));  // 封包比宣稱短
    CHECK(!vipleCcParseShape(shapeBuf, VIPLE_CC_SHAPE_HEADER_SIZE - 1, &ch));  // 檔頭不齊
    vipleCcPutU16(shapeBuf + 10, 4);  // 熱點 x 等於寬（越界）
    CHECK(!vipleCcParseShape(shapeBuf, (int)sizeof(shapeBuf), &ch));
    vipleCcPutU16(shapeBuf + 10, 1);
    vipleCcPutU16(shapeBuf + 6, VIPLE_CC_MAX_DIM + 1);  // 超過最大尺寸
    CHECK(!vipleCcParseShape(shapeBuf, (int)sizeof(shapeBuf), &ch));
    vipleCcPutU16(shapeBuf + 6, 4);
    vipleCcPutU16(shapeBuf + 18, VIPLE_CC_SHAPE_CHUNK_MAX + 1);  // 一段超過上限
    CHECK(!vipleCcParseShape(shapeBuf, (int)sizeof(shapeBuf), &ch));

    // 0x5517 編碼
    uint8_t drawBuf[VIPLE_CC_C2S_SIZE + 1];
    memset(drawBuf, 0xEE, sizeof(drawBuf));
    vipleCcEncodeDraw(true, drawBuf);
    CHECK(drawBuf[0] == 1 && drawBuf[1] == 1 && drawBuf[2] == 0 && drawBuf[3] == 0);
    CHECK(drawBuf[VIPLE_CC_C2S_SIZE] == 0xEE);  // 不寫超過版面
    vipleCcEncodeDraw(false, drawBuf);
    CHECK(drawBuf[1] == 0);
}

static void testShapeAssembly()
{
    ShapeStore store;
    const std::vector<uint8_t> bgra = patternBgra(0x10);  // 32 bytes，段落 12/12/8

    // 正常依序送完
    feedShape(store, 1, 4, 2, 1, 1, bgra, 12);
    CHECK(store.hasComplete(1));
    CHECK(store.peek(1) != nullptr && store.peek(1)->bgra == bgra);
    CHECK(store.peek(1)->hotX == 1 && store.peek(1)->hotY == 1);

    // 段落重複：chunk0 送兩次不可以錯位或多湊
    ShapeStore dup;
    dup.addChunk(makeChunk(2, 4, 2, 0, 0, 0, bgra.data(), 12));
    dup.addChunk(makeChunk(2, 4, 2, 0, 0, 0, bgra.data(), 12));  // 重複同一段
    CHECK(!dup.hasComplete(2));
    dup.addChunk(makeChunk(2, 4, 2, 0, 0, 12, bgra.data() + 12, 12));
    dup.addChunk(makeChunk(2, 4, 2, 0, 0, 24, bgra.data() + 24, 8));
    CHECK(dup.hasComplete(2));
    CHECK(dup.peek(2)->bgra == bgra);

    // 跳號：缺中間一段時後段進不來，補齊後才完成且內容正確
    ShapeStore gap;
    gap.addChunk(makeChunk(3, 4, 2, 0, 0, 0, bgra.data(), 12));
    gap.addChunk(makeChunk(3, 4, 2, 0, 0, 24, bgra.data() + 24, 8));  // 跳過 12..23
    CHECK(!gap.hasComplete(3));
    gap.addChunk(makeChunk(3, 4, 2, 0, 0, 12, bgra.data() + 12, 12));
    CHECK(!gap.hasComplete(3));
    gap.addChunk(makeChunk(3, 4, 2, 0, 0, 24, bgra.data() + 24, 8));
    CHECK(gap.hasComplete(3));
    CHECK(gap.peek(3)->bgra == bgra);

    // 長度不符：同一編號中途換尺寸，半成品作廢，重新送完整張才算數
    ShapeStore badLen;
    badLen.addChunk(makeChunk(4, 4, 2, 0, 0, 0, bgra.data(), 12));
    const std::vector<uint8_t> other = patternBgra(0x80);
    badLen.addChunk(makeChunk(4, 2, 2, 0, 0, 12, other.data() + 12, 4));  // 尺寸變了（2x2）
    CHECK(!badLen.hasComplete(4));
    feedShape(badLen, 4, 4, 2, 0, 0, bgra, 16);
    CHECK(badLen.hasComplete(4));
    CHECK(badLen.peek(4)->bgra == bgra);

    // 編號換了：上一張的半成品丟掉；新的一張完整收到才算完成
    ShapeStore sw;
    sw.addChunk(makeChunk(5, 4, 2, 0, 0, 0, bgra.data(), 12));  // 5 只送一段
    sw.addChunk(makeChunk(6, 4, 2, 0, 0, 0, other.data(), 12));  // 換編號 6
    sw.addChunk(makeChunk(6, 4, 2, 0, 0, 12, other.data() + 12, 12));
    sw.addChunk(makeChunk(6, 4, 2, 0, 0, 24, other.data() + 24, 8));
    CHECK(sw.hasComplete(6) && !sw.hasComplete(5));
    CHECK(sw.peek(6)->bgra == other);

    // 超出全長的段落直接拒絕（parse 已擋一層，純邏輯層再擋一次）
    ShapeStore over;
    CHECK(!over.addChunk(makeChunk(7, 4, 2, 0, 0, 24, bgra.data() + 24, 16)));  // 24+16 > 32
    CHECK(!over.hasComplete(7));
}

static void testShapeCacheLru()
{
    ShapeStore store;
    const std::vector<uint8_t> bgra = patternBgra(0x20);
    for (uint16_t id = 1; id <= 16; id++) {
        feedShape(store, id, 4, 2, 0, 0, bgra, 32);
    }
    CHECK(store.cachedCount() == VIPLE_CC_CACHE);
    CHECK(store.find(1) != nullptr);  // 引用 1 號 → 1 變成最近用過
    feedShape(store, 17, 4, 2, 0, 0, bgra, 32);
    CHECK(store.cachedCount() == VIPLE_CC_CACHE);
    CHECK(store.hasComplete(1));    // 被用過的留下
    CHECK(!store.hasComplete(2));   // 最久沒用的被淘汰
    CHECK(store.hasComplete(17));

    // 被淘汰的編號整張重送（編號不變）可以再進來
    feedShape(store, 2, 4, 2, 0, 0, bgra, 32);
    CHECK(store.hasComplete(2));
}

static VipleCcState makeState(uint8_t state, uint16_t shapeId)
{
    VipleCcState s{};
    s.state = state;
    s.shapeId = shapeId;
    s.x = 32768;
    s.y = 16384;
    s.displayWidth = 1920;
    s.displayHeight = 1080;
    return s;
}

static void completeShape(Controller& c, uint16_t id)
{
    const std::vector<uint8_t> bgra = patternBgra(0x30);
    for (uint32_t off = 0; off < bgra.size(); off += 16) {
        const uint16_t len = (uint16_t)((bgra.size() - off) < 16 ? (bgra.size() - off) : 16);
        c.onShapeChunk(makeChunk(id, 4, 2, 1, 1, off, bgra.data() + off, len));
    }
}

// 預設情境：已協商、使用者相對模式、已擷取、已聚焦、形狀 1 號湊齊。
static Controller readyController(bool userAbsolute = false)
{
    Controller c;
    c.setEnabled(true);
    c.setUserAbsolute(userAbsolute);
    c.setCaptured(true);
    c.setFocused(true);
    completeShape(c, 1);
    return c;
}

static void testModeBasic()
{
    Controller c = readyController();
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(c.isLocal());
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);  // 同狀態再來不重複切
    CHECK(c.onState(makeState(VIPLE_CC_STATE_HIDDEN, 1)) == Action::SwitchToRelative);
    CHECK(c.mode() == Mode::Relative);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_CAPTURED, 1)) == Action::None);  // 已在相對，不重複切
    CHECK(c.onState(makeState(VIPLE_CC_STATE_UNKNOWN, 1)) == Action::None);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 0)) == Action::None);  // 還沒有形狀編號
}

static void testModeStateBeforeShape()
{
    // 狀態先到、形狀還沒齊：不切；形狀湊齊的那一段到了才切
    Controller c;
    c.setEnabled(true);
    c.setCaptured(true);
    c.setFocused(true);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 9)) == Action::None);
    CHECK(!c.isLocal());
    const std::vector<uint8_t> bgra = patternBgra(0x40);
    CHECK(c.onShapeChunk(makeChunk(9, 4, 2, 0, 0, 0, bgra.data(), 16)) == Action::None);
    CHECK(c.onShapeChunk(makeChunk(9, 4, 2, 0, 0, 16, bgra.data() + 16, 16)) == Action::SwitchToLocal);
    CHECK(c.isLocal());
}

static void testModeButtonHeld()
{
    // 按著右鍵時主機藏游標又放出來：按著期間不切到本機指標，放開才切
    Controller c = readyController();
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(c.setButtonHeld(true) == Action::None);  // 已經在用本機指標時按下按鍵不切回相對
    CHECK(c.onState(makeState(VIPLE_CC_STATE_HIDDEN, 1)) == Action::SwitchToRelative);  // 藏起來馬上切
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);  // 放出來但按鍵還按著：等
    CHECK(!c.isLocal());
    CHECK(c.setButtonHeld(false) == Action::SwitchToLocal);  // 放開才切過去
}

static void testModeCaptureAndFocus()
{
    // 沒擷取時不切，擷取了再依現況切
    Controller c;
    c.setEnabled(true);
    c.setFocused(true);
    completeShape(c, 1);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);  // captured 還是 false
    CHECK(c.setCaptured(true) == Action::SwitchToLocal);
    CHECK(c.setCaptured(false) == Action::SwitchToRelative);

    // 失去焦點期間主機狀態改變：失焦時不切，焦點回來才用最新狀態切
    Controller f = readyController();
    CHECK(f.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(f.setFocused(false) == Action::SwitchToRelative);  // 失焦馬上回相對
    CHECK(f.onState(makeState(VIPLE_CC_STATE_HIDDEN, 1)) == Action::None);
    CHECK(f.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);  // 期間放出來也不切
    CHECK(!f.isLocal());
    CHECK(f.setFocused(true) == Action::SwitchToLocal);  // 焦點回來，用最新的 FREE 狀態切
}

static void testModeUserOverride()
{
    // 使用者切過模式之後這一場不再自動切
    Controller c = readyController();
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(c.disableAutomation());  // 呼叫端據此做還原（送 draw(false) 等）
    CHECK(!c.isLocal());
    CHECK(c.onState(makeState(VIPLE_CC_STATE_HIDDEN, 1)) == Action::None);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);  // 不再自動切過去
    CHECK(!c.isLocal());
    CHECK(c.setButtonHeld(true) == Action::None);
    CHECK(c.setButtonHeld(false) == Action::None);

    // 還沒切過去（在相對）時使用者切的方法式也不啟動自動切換
    Controller r = readyController();
    CHECK(!r.disableAutomation());  // 本來就在相對，沒有需要還原的
    CHECK(r.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::None);
    CHECK(!r.isLocal());
}

static void testModeUserAbsolute()
{
    // 使用者本來就開遠端桌面（絕對）模式：只換圖案不碰模式，
    // 所以按著按鍵時換本機指標圖案不被擋；主機藏起游標時圖案退回（不碰模式）。
    Controller c = readyController(true);
    CHECK(c.setButtonHeld(true) == Action::None);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_HIDDEN, 1)) == Action::SwitchToRelative);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
}

static void testModeShapeChangeWhileLocal()
{
    // 本機指標顯示中換形狀：只回 UpdateShape，不切模式
    Controller c = readyController();
    completeShape(c, 2);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 1)) == Action::SwitchToLocal);
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 2)) == Action::UpdateShape);
    CHECK(c.isLocal());
    CHECK(c.currentShape() != nullptr && c.currentShape()->shapeId == 2);
    // 換到還沒湊齊的形狀：回相對（主機影像照畫），湊齊的那一段到了再切過去
    CHECK(c.onState(makeState(VIPLE_CC_STATE_FREE, 3)) == Action::SwitchToRelative);
    {
        const std::vector<uint8_t> bgra = patternBgra(0x50);
        CHECK(c.onShapeChunk(makeChunk(3, 4, 2, 0, 0, 0, bgra.data(), 16)) == Action::None);
        CHECK(c.onShapeChunk(makeChunk(3, 4, 2, 0, 0, 16, bgra.data() + 16, 16)) == Action::SwitchToLocal);
    }
    CHECK(c.isLocal());
}

static void testScaling()
{
    // 0.5 倍：1920x1080 主機 → 960x540 影像區，32x32 熱點 (10,6) → 16x16 (5,3)
    ClientCursor::ScaledShape s = ClientCursor::scaledSize(32, 32, 10, 6, 960, 540, 1920, 1080);
    CHECK(s.scaled && s.width == 16 && s.height == 16 && s.hotX == 5 && s.hotY == 3);

    // 1.05 倍：±10% 內不縮，圖案與熱點原樣
    s = ClientCursor::scaledSize(32, 32, 10, 6, 2016, 1134, 1920, 1080);
    CHECK(!s.scaled && s.width == 32 && s.height == 32 && s.hotX == 10 && s.hotY == 6);

    // 3 倍：1280x720 主機 → 3840x2160 影像區，32x48 熱點 (10,20) → 96x144 (30,60)
    s = ClientCursor::scaledSize(32, 48, 10, 20, 3840, 2160, 1280, 720);
    CHECK(s.scaled && s.width == 96 && s.height == 144 && s.hotX == 30 && s.hotY == 60);

    // 夾住：放很大也最多 256（熱點跟著夾回圖案內）
    s = ClientCursor::scaledSize(128, 128, 100, 100, 3840, 2160, 1280, 720);
    CHECK(s.scaled && s.width == 256 && s.height == 256 && s.hotX == 255 && s.hotY == 255);

    // 縮很小也至少 8
    s = ClientCursor::scaledSize(32, 32, 16, 16, 192, 108, 1920, 1080);
    CHECK(s.scaled && s.width == 8 && s.height == 8);

    // 寬高取小的比例：寬給 2 倍、高給 1 倍時用 1 倍（影像區較扁的情況不溢出）
    s = ClientCursor::scaledSize(32, 32, 10, 6, 3840, 1080, 1920, 1080);
    CHECK(!s.scaled && s.width == 32 && s.hotX == 10);

    // 主機尺寸未知（0）照原圖
    s = ClientCursor::scaledSize(32, 32, 10, 6, 960, 540, 0, 0);
    CHECK(!s.scaled && s.width == 32 && s.hotX == 10);

    // 比例 0.9 邊界：正好 0.9 還是不縮（±10% 含邊界）
    s = ClientCursor::scaledSize(32, 32, 10, 6, 1728, 972, 1920, 1080);
    CHECK(!s.scaled);
}

static void testFractionToRegion()
{
    int x = -1, y = -1;
    ClientCursor::fractionToRegion(0, 0, 100, 50, 800, 600, x, y);
    CHECK(x == 100 && y == 50);
    ClientCursor::fractionToRegion(65535, 65535, 100, 50, 800, 600, x, y);
    CHECK(x == 900 && y == 650);
    ClientCursor::fractionToRegion(32768, 0, 100, 50, 800, 600, x, y);
    CHECK(x == 100 + 32768 * 800 / 65535 && y == 50);
}

static void testResample()
{
    // 左半不透明白、右半全透明但顏色是紅的：縮放後邊界只能是半透明的白，不可滲出紅色
    ClientCursor::Shape s;
    s.width = 32;
    s.height = 32;
    s.bgra.resize(32 * 32 * 4);
    for (int i = 0; i < 32 * 32; i++) {
        const bool left = i % 32 < 16;
        s.bgra[i * 4 + 0] = s.bgra[i * 4 + 1] = left ? 255 : 0;
        s.bgra[i * 4 + 2] = 255;
        s.bgra[i * 4 + 3] = left ? 255 : 0;
    }
    CHECK(ClientCursor::resample(s, 32, 32) == s.bgra);
    CHECK(ClientCursor::resample(s, 0, 8).empty());
    for (int size : {15, 16, 48, 96}) {
        const auto out = ClientCursor::resample(s, size, size);
        CHECK(out.size() == (size_t)size * size * 4);
        bool white = true;
        for (size_t i = 0; i < out.size(); i += 4) {
            white &= out[i + 3] == 0 || (out[i] == 255 && out[i + 1] == 255 && out[i + 2] == 255);
        }
        CHECK(white);
        CHECK(out[3] == 255 && out[((size_t)size - 1) * 4 + 3] == 0);
    }
    // 一像素寬的直線縮成一半：每一列都還看得到，不會時有時無
    for (int i = 0; i < 32 * 32; i++) {
        s.bgra[i * 4 + 0] = s.bgra[i * 4 + 1] = s.bgra[i * 4 + 2] = 255;
        s.bgra[i * 4 + 3] = i % 32 == 7 ? 255 : 0;
    }
    const auto line = ClientCursor::resample(s, 16, 16);
    bool everyRow = true;
    for (int y = 0; y < 16; y++) {
        int alpha = 0;
        for (int x = 0; x < 16; x++) {
            alpha += line[(y * 16 + x) * 4 + 3];
        }
        everyRow &= alpha > 100 && alpha < 160;
    }
    CHECK(everyRow);
}

int main(void)
{
    testParse();
    testShapeAssembly();
    testShapeCacheLru();
    testModeBasic();
    testModeStateBeforeShape();
    testModeButtonHeld();
    testModeCaptureAndFocus();
    testModeUserOverride();
    testModeUserAbsolute();
    testModeShapeChangeWhileLocal();
    testScaling();
    testFractionToRegion();
    testResample();
    printf("client_cursor: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
