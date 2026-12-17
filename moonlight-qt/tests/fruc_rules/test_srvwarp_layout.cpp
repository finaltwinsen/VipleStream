// §FRUC-VIDEO-RECT／§FLAT-FRUC-SRV-AUTO 單元測試（srvwarp_layout.h）：
//   影片在補幀貼圖上的範圍（對照逐像素的光柵化規則）、向量網格對齊影片、信心不足時重複哪一張（顯示順序不可倒退）。
#include "check.h"
#include "srvwarp_layout.h"

#include <cmath>
#include <vector>

using namespace SrvWarp;

namespace {

// 跟 D3D11VARenderer::bindVideoVertexBuffer 同一套算法（StreamUtils::scaleSourceToDestinationSurface ＋ NDC 換算）
struct Ndc {
    float x, y, w, h;
    int dstX, dstY, dstW, dstH;
};

Ndc letterbox(int srcW, int srcH, int winW, int winH)
{
    int dstX = 0, dstY = 0, dstW = winW, dstH = winH;
    const int fitH = (int)std::ceil((float)winW * (float)srcH / (float)srcW);
    const int fitW = (int)std::ceil((float)winH * (float)srcW / (float)srcH);
    if (fitH > winH) {
        dstX += (winW - fitW) / 2;
        dstW = fitW;
    }
    else {
        dstY += (winH - fitH) / 2;
        dstH = fitH;
    }
    Ndc n;
    n.x = (float)dstX / ((float)winW / 2.0f) - 1.0f;
    n.y = (float)dstY / ((float)winH / 2.0f) - 1.0f;
    n.w = (float)dstW / ((float)winW / 2.0f);
    n.h = (float)dstH / ((float)winH / 2.0f);
    n.dstX = dstX;
    n.dstY = dstY;
    n.dstW = dstW;
    n.dstH = dstH;
    return n;
}

bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

void testNoBars()
{
    const Ndc n = letterbox(1920, 1080, 2560, 1440);
    const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, 1920, 1080);
    CHECK(near(r.left, 0, 0.01f) && near(r.top, 0, 0.01f) && near(r.right, 1920, 0.01f) && near(r.bottom, 1080, 0.01f));
    const Bounds b = sampleBounds(r, 1920, 1080);
    // 跟原本「整張貼圖、sampler CLAMP」相同：夾在第一個與最後一個像素的中心
    CHECK(b.minX == 0.5f && b.minY == 0.5f && b.maxX == 1919.5f && b.maxY == 1079.5f);
    CHECK(!hasBars(b, 1920, 1080));  // shader 走原本的路徑，內顯不多花時間
    const Scale s = fieldScale(r, 1920, 1080);
    CHECK(near(s.x, 1.0f, 1e-4f) && near(s.y, 1.0f, 1e-4f));
}

// 16:10 螢幕播 16:9：上下黑邊
void testSixteenTen()
{
    const Ndc n = letterbox(1920, 1080, 2560, 1600);
    const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, 1920, 1080);
    CHECK(near(r.left, 0, 0.01f) && near(r.right, 1920, 0.01f));
    CHECK(near(r.top, 54, 0.01f) && near(r.bottom, 1026, 0.01f));  // 1080 × 80/1600＝54
    const Bounds b = sampleBounds(r, 1920, 1080);
    CHECK(b.minY == 54.5f && b.maxY == 1025.5f && b.minX == 0.5f && b.maxX == 1919.5f);
    CHECK(hasBars(b, 1920, 1080));
    const Scale s = fieldScale(r, 1920, 1080);
    CHECK(near(s.x, 1.0f, 1e-4f));
    CHECK(near(s.y, 0.9f, 1e-4f));  // 舊版用 1.0，網格又從貼圖最上面起算，越往邊緣錯得越多
}

// 窄高的視窗：左右沒有、上下很寬；寬扁的視窗：左右黑邊
void testOddWindows()
{
    {
        const Ndc n = letterbox(1920, 1080, 800, 1200);
        const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, 800, 1080);
        CHECK(near(r.width(), 800, 0.01f));
        CHECK(near(r.height(), 450.0f * 1080.0f / 1200.0f, 0.5f));
    }
    {
        const Ndc n = letterbox(1920, 1080, 2560, 1080);
        const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, 1920, 1080);
        CHECK(near(r.left, 240, 0.01f) && near(r.right, 1680, 0.01f));
        CHECK(near(r.top, 0, 0.01f) && near(r.bottom, 1080, 0.01f));
        const Scale s = fieldScale(r, 1920, 1080);
        CHECK(near(s.x, 0.75f, 1e-4f) && near(s.y, 1.0f, 1e-4f));
    }
}

// 各種視窗、貼圖大小：取樣範圍不會比實際畫到的像素大，最多差一排（邊緣剛好壓在像素中心時）
void testBoundsMatchRasterizer()
{
    const int windows[][2] = {{1280, 800}, {2560, 1600}, {1920, 1200}, {1367, 901}, {2560, 1080}, {1000, 1001},
                              {3840, 2160}, {3440, 1440}, {801, 1203}, {640, 481}, {2880, 1801}};
    const int sources[][2] = {{1920, 1080}, {1280, 720}, {2560, 1440}, {1920, 1200}, {3840, 2160}};
    int tested = 0;
    for (auto& win : windows) {
        for (auto& src : sources) {
            const int texW = src[0] < win[0] ? src[0] : win[0];
            const int texH = src[1] < win[1] ? src[1] : win[1];
            const Ndc n = letterbox(src[0], src[1], win[0], win[1]);
            const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, texW, texH);
            const Bounds b = sampleBounds(r, texW, texH);
            // 視窗上的整數範圍換到貼圖（y 往下；頂點緩衝的 dstY 是從下緣算起）
            const double top = (double)(win[1] - n.dstY - n.dstH) * texH / win[1];
            const double bottom = (double)(win[1] - n.dstY) * texH / win[1];
            const double left = (double)n.dstX * texW / win[0];
            const double right = (double)(n.dstX + n.dstW) * texW / win[0];
            int firstRow = -1, lastRow = -1, firstCol = -1, lastCol = -1;
            for (int y = 0; y < texH; ++y) {
                if (y + 0.5 >= top && y + 0.5 < bottom) {
                    if (firstRow < 0) firstRow = y;
                    lastRow = y;
                }
            }
            for (int x = 0; x < texW; ++x) {
                if (x + 0.5 >= left && x + 0.5 < right) {
                    if (firstCol < 0) firstCol = x;
                    lastCol = x;
                }
            }
            CHECK(b.minY >= firstRow + 0.5f && b.minY <= firstRow + 1.5f);
            CHECK(b.maxY <= lastRow + 0.5f && b.maxY >= lastRow - 0.5f);
            CHECK(b.minX >= firstCol + 0.5f && b.minX <= firstCol + 1.5f);
            CHECK(b.maxX <= lastCol + 0.5f && b.maxX >= lastCol - 0.5f);
            tested++;
        }
    }
    CHECK(tested == 55);
}

// 網格對齊：擷取畫面上的任一點，換到補幀貼圖後，用 shader 的公式算出來的格座標要跟在擷取畫面上算的一樣；
// 位移換算後也要指到擷取畫面位移後的同一點。舊做法（整張貼圖、原點在左上角）一起算，確認它真的錯。
void testGridAlignment()
{
    const int srcW = 2560, srcH = 1440, cell = 16;
    const int texW = 1920, texH = 1080;
    const Ndc n = letterbox(1920, 1080, 1920, 1300);
    const Rect r = videoRectFromNdc(n.x, n.y, n.w, n.h, texW, texH);
    const Scale s = fieldScale(r, srcW, srcH);
    float worstNew = 0, worstOld = 0, worstMove = 0;
    for (int sy = 8; sy < srcH; sy += 37) {
        for (int sx = 8; sx < srcW; sx += 41) {
            const float px = r.left + (float)sx * s.x;
            const float py = r.top + (float)sy * s.y;
            const float want = (float)sy / cell - 0.5f;
            const float got = (py - r.top) / (cell * s.y) - 0.5f;
            worstNew = std::fmax(worstNew, std::fabs(got - want));
            const float gotX = (px - r.left) / (cell * s.x) - 0.5f;
            worstNew = std::fmax(worstNew, std::fabs(gotX - ((float)sx / cell - 0.5f)));
            const float old = py / (cell * (float)texH / srcH) - 0.5f;
            worstOld = std::fmax(worstOld, std::fabs(old - want));
            // 往右下移動 (24, -12) 個擷取像素
            const float mx = px + 24.0f * s.x, my = py - 12.0f * s.y;
            worstMove = std::fmax(worstMove, std::fabs(mx - (r.left + (float)(sx + 24) * s.x)));
            worstMove = std::fmax(worstMove, std::fabs(my - (r.top + (float)(sy - 12) * s.y)));
        }
    }
    CHECK(worstNew < 0.01f);
    CHECK(worstMove < 0.01f);
    CHECK(worstOld > 5.0f);  // 舊做法在上下緣差 5 格以上（80 個擷取像素）
}

void testDegenerate()
{
    const Rect r = videoRectFromNdc(0, 0, 0, 0, 640, 360);
    CHECK(r.left == 0 && r.top == 0 && r.right == 640 && r.bottom == 360);
    const Rect nan = videoRectFromNdc(NAN, -1, 2, 2, 640, 360);
    CHECK(nan.left == 0 && nan.right == 640);
    CHECK(fieldScale(r, 0, 0).x == 1.0f);
}

// 信心不足時的顯示順序：每個來源幀顯示兩張，兩種模式都不可以倒退
void testRepeatNeverGoesBack()
{
    CHECK(repeatMode(false) == kModeRepeatPrevious);
    CHECK(repeatMode(true) == kModeRepeatCurrent);
    for (int extrap = 0; extrap < 2; ++extrap) {
        auto shown = [&](uint32_t mode) {
            std::vector<int> seq;
            for (int frame = 1; frame <= 6; ++frame) {
                const int interp = mode == kModeRepeatPrevious ? frame - 1 : frame;
                if (extrap) {
                    seq.push_back(frame);
                    seq.push_back(interp);
                }
                else {
                    seq.push_back(interp);
                    seq.push_back(frame);
                }
            }
            return seq;
        };
        auto goesBack = [](const std::vector<int>& seq) {
            for (size_t i = 1; i < seq.size(); ++i) {
                if (seq[i] < seq[i - 1]) {
                    return true;
                }
            }
            return false;
        };
        CHECK(!goesBack(shown(repeatMode(extrap != 0))));
        if (extrap) {
            CHECK(goesBack(shown(kModeRepeatPrevious)));  // 修正前：1,0,2,1,3,2…
        }
    }
}

} // namespace

int main()
{
    testNoBars();
    testSixteenTen();
    testOddWindows();
    testBoundsMatchRasterizer();
    testGridAlignment();
    testDegenerate();
    testRepeatNeverGoesBack();
    return report("srvwarp_layout");
}
