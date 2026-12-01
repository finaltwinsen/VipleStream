#include "qrcodegen.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace {

// ISO/IEC 18004 版本 1～20（ECC Level L）容量表：
// totalCodewords、ecCodewordsPerBlock、group1Blocks、group1Data、group2Blocks、group2Data
struct VersionSpec {
    int totalCodewords;
    int ecPerBlock;
    int g1Blocks;
    int g1Data;
    int g2Blocks;
    int g2Data;
};

constexpr VersionSpec kSpecs[21] = {
    {0, 0, 0, 0, 0, 0},           // unused (0)
    {26, 7, 1, 19, 0, 0},         // V1
    {44, 10, 1, 34, 0, 0},        // V2
    {70, 15, 1, 55, 0, 0},        // V3
    {100, 20, 1, 80, 0, 0},       // V4
    {134, 26, 1, 108, 0, 0},      // V5
    {172, 18, 2, 68, 0, 0},       // V6
    {196, 20, 2, 78, 0, 0},       // V7
    {242, 24, 2, 97, 0, 0},       // V8
    {292, 30, 2, 116, 0, 0},      // V9
    {346, 18, 2, 68, 2, 69},      // V10
    {404, 20, 4, 81, 0, 0},       // V11
    {466, 24, 2, 92, 2, 93},      // V12
    {532, 26, 4, 107, 0, 0},      // V13
    {581, 30, 3, 115, 1, 116},    // V14
    {655, 22, 5, 87, 1, 88},      // V15
    {733, 24, 5, 98, 1, 99},      // V16
    {815, 28, 1, 107, 5, 108},    // V17
    {901, 30, 5, 120, 1, 121},    // V18
    {991, 28, 3, 113, 4, 114},    // V19
    {1085, 28, 3, 107, 5, 108},   // V20
};

int dataCapacityCodewords(int version)
{
    const auto& s = kSpecs[version];
    return s.g1Blocks * s.g1Data + s.g2Blocks * s.g2Data;
}

int chooseVersion(int byteCount)
{
    for (int v = 1; v <= 20; ++v) {
        const int countBits = (v <= 9) ? 8 : 16;
        const int headerBits = 4 + countBits;
        const int capBits = dataCapacityCodewords(v) * 8;
        if (headerBits + byteCount * 8 <= capBits) {
            return v;
        }
    }
    return -1;
}

uint8_t gfMul(uint8_t x, uint8_t y)
{
    int r = 0;
    for (int i = 7; i >= 0; --i) {
        r = (r << 1) ^ ((r >> 7) * 0x11D);
        r ^= ((y >> i) & 1) * x;
    }
    return static_cast<uint8_t>(r);
}

std::vector<uint8_t> rsDivisor(int degree)
{
    std::vector<uint8_t> result(static_cast<size_t>(degree), 0);
    result[static_cast<size_t>(degree - 1)] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            result[static_cast<size_t>(j)] = gfMul(result[static_cast<size_t>(j)], root);
            if (j + 1 < degree) {
                result[static_cast<size_t>(j)] ^= result[static_cast<size_t>(j + 1)];
            }
        }
        root = gfMul(root, 0x02);
    }
    return result;
}

std::vector<uint8_t> rsRemainder(const uint8_t* data, int dataLen, const std::vector<uint8_t>& divisor)
{
    const int degree = static_cast<int>(divisor.size());
    std::vector<uint8_t> result(static_cast<size_t>(degree), 0);
    for (int i = 0; i < dataLen; ++i) {
        const uint8_t factor = data[i] ^ result[0];
        std::memmove(result.data(), result.data() + 1, static_cast<size_t>(degree - 1));
        result[static_cast<size_t>(degree - 1)] = 0;
        for (int j = 0; j < degree; ++j) {
            result[static_cast<size_t>(j)] ^= gfMul(divisor[static_cast<size_t>(j)], factor);
        }
    }
    return result;
}

class BitBuffer
{
public:
    void appendBits(uint32_t val, int len)
    {
        for (int i = len - 1; i >= 0; --i) {
            if (m_BitLen % 8 == 0) {
                m_Bytes.push_back(0);
            }
            if ((val >> i) & 1u) {
                m_Bytes.back() |= static_cast<uint8_t>(1u << (7 - (m_BitLen % 8)));
            }
            ++m_BitLen;
        }
    }

    int bitLength() const { return m_BitLen; }
    std::vector<uint8_t>& bytes() { return m_Bytes; }

private:
    std::vector<uint8_t> m_Bytes;
    int m_BitLen = 0;
};

struct QrGrid {
    int size = 0;
    std::vector<uint8_t> modules;
    std::vector<uint8_t> isFunction;

    explicit QrGrid(int sz)
        : size(sz)
        , modules(static_cast<size_t>(sz * sz), 0)
        , isFunction(static_cast<size_t>(sz * sz), 0)
    {
    }

    void setFunctionModule(int x, int y, bool dark)
    {
        if (x < 0 || y < 0 || x >= size || y >= size) {
            return;
        }
        const size_t idx = static_cast<size_t>(y * size + x);
        modules[idx] = dark ? 1 : 0;
        isFunction[idx] = 1;
    }

    bool module(int x, int y) const
    {
        return modules[static_cast<size_t>(y * size + x)] != 0;
    }

    void drawFinderPattern(int cx, int cy)
    {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                const int dist = std::max(std::abs(dx), std::abs(dy));
                const bool dark = (dist != 2 && dist != 4);
                setFunctionModule(cx + dx, cy + dy, dark);
            }
        }
    }

    void drawAlignmentPattern(int cx, int cy)
    {
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                setFunctionModule(cx + dx, cy + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
            }
        }
    }

    void drawFunctionPatterns(int version)
    {
        // Timing patterns
        for (int i = 0; i < size; ++i) {
            setFunctionModule(6, i, (i % 2) == 0);
            setFunctionModule(i, 6, (i % 2) == 0);
        }

        // Finder patterns
        drawFinderPattern(3, 3);
        drawFinderPattern(size - 4, 3);
        drawFinderPattern(3, size - 4);

        // Alignment patterns
        std::vector<int> alignPos;
        if (version > 1) {
            const int numAlign = version / 7 + 2;
            const int step = (version == 32) ? 26 : ((version * 4 + numAlign * 2 + 1) / (numAlign * 2 - 2)) * 2;
            alignPos.push_back(6);
            for (int pos = size - 7; static_cast<int>(alignPos.size()) < numAlign; pos -= step) {
                alignPos.insert(alignPos.begin() + 1, pos);
            }
        }
        const int n = static_cast<int>(alignPos.size());
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                if ((i == 0 && j == 0) || (i == 0 && j == n - 1) || (i == n - 1 && j == 0)) {
                    continue;
                }
                drawAlignmentPattern(alignPos[static_cast<size_t>(i)], alignPos[static_cast<size_t>(j)]);
            }
        }

        // Reserve format bits & dark module
        for (int i = 0; i <= 8; ++i) {
            if (i != 6) {
                setFunctionModule(8, i, false);
                setFunctionModule(i, 8, false);
            }
        }
        for (int i = size - 8; i < size; ++i) {
            setFunctionModule(8, i, false);
            setFunctionModule(i, 8, false);
        }
        setFunctionModule(8, size - 8, true);

        // Version information (version >= 7)
        if (version >= 7) {
            int rem = version;
            for (int i = 0; i < 12; ++i) {
                rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
            }
            const uint32_t bits = static_cast<uint32_t>(version << 12) | static_cast<uint32_t>(rem);
            for (int i = 0; i < 18; ++i) {
                const bool dark = ((bits >> i) & 1u) != 0;
                const int a = size - 11 + (i % 3);
                const int b = i / 3;
                setFunctionModule(a, b, dark);
                setFunctionModule(b, a, dark);
            }
        }
    }

    void drawFormatBits(int mask)
    {
        // ECC Level L = 01
        const int data = (1 << 3) | mask;
        int rem = data;
        for (int i = 0; i < 10; ++i) {
            rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        }
        const int bits = ((data << 10) | rem) ^ 0x5412;

        for (int i = 0; i <= 5; ++i) {
            setFunctionModule(8, i, ((bits >> i) & 1) != 0);
        }
        setFunctionModule(8, 7, ((bits >> 6) & 1) != 0);
        setFunctionModule(8, 8, ((bits >> 7) & 1) != 0);
        setFunctionModule(7, 8, ((bits >> 8) & 1) != 0);
        for (int i = 9; i < 15; ++i) {
            setFunctionModule(14 - i, 8, ((bits >> i) & 1) != 0);
        }

        for (int i = 0; i < 8; ++i) {
            setFunctionModule(size - 1 - i, 8, ((bits >> i) & 1) != 0);
        }
        for (int i = 8; i < 15; ++i) {
            setFunctionModule(8, size - 15 + i, ((bits >> i) & 1) != 0);
        }
        setFunctionModule(8, size - 8, true);
    }

    void drawCodewords(const std::vector<uint8_t>& allCodewords)
    {
        size_t bitIdx = 0;
        const size_t totalBits = allCodewords.size() * 8;
        for (int right = size - 1; right >= 1; right -= 2) {
            if (right == 6) {
                right = 5;
            }
            for (int vert = 0; vert < size; ++vert) {
                for (int j = 0; j < 2; ++j) {
                    const int x = right - j;
                    const bool upward = (((right + 1) & 2) == 0);
                    const int y = upward ? (size - 1 - vert) : vert;
                    const size_t cellIdx = static_cast<size_t>(y * size + x);
                    if (!isFunction[cellIdx] && bitIdx < totalBits) {
                        const bool dark = ((allCodewords[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1u) != 0;
                        modules[cellIdx] = dark ? 1 : 0;
                        ++bitIdx;
                    }
                }
            }
        }
    }

    void applyMask(int mask)
    {
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                const size_t idx = static_cast<size_t>(y * size + x);
                if (isFunction[idx]) {
                    continue;
                }
                bool invert = false;
                switch (mask) {
                case 0: invert = ((x + y) % 2) == 0; break;
                case 1: invert = (y % 2) == 0; break;
                case 2: invert = (x % 3) == 0; break;
                case 3: invert = ((x + y) % 3) == 0; break;
                case 4: invert = ((x / 3 + y / 2) % 2) == 0; break;
                case 5: invert = ((x * y) % 2 + (x * y) % 3) == 0; break;
                case 6: invert = (((x * y) % 2 + (x * y) % 3) % 2) == 0; break;
                case 7: invert = (((x + y) % 2 + (x * y) % 3) % 2) == 0; break;
                default: break;
                }
                modules[idx] ^= (invert ? 1 : 0);
            }
        }
    }

    int finderPenaltyCountPatterns(const std::array<int, 7>& runHistory) const
    {
        const int n = runHistory[1];
        const bool core = n > 0 && runHistory[2] == n && runHistory[3] == n * 3 && runHistory[4] == n && runHistory[5] == n;
        return (core && runHistory[0] >= n * 4 && runHistory[6] >= n ? 1 : 0)
               + (core && runHistory[6] >= n * 4 && runHistory[0] >= n ? 1 : 0);
    }

    int finderPenaltyTerminateAndCount(bool currentRunColor, int currentRunLength, std::array<int, 7>& runHistory) const
    {
        if (currentRunColor) {
            for (int i = 6; i >= 1; --i) {
                runHistory[static_cast<size_t>(i)] = runHistory[static_cast<size_t>(i - 1)];
            }
            runHistory[0] = currentRunLength;
            currentRunLength = 0;
        }
        currentRunLength += size;
        for (int i = 6; i >= 1; --i) {
            runHistory[static_cast<size_t>(i)] = runHistory[static_cast<size_t>(i - 1)];
        }
        runHistory[0] = currentRunLength;
        return finderPenaltyCountPatterns(runHistory);
    }

    int penaltyScore() const
    {
        int result = 0;

        // Rule 1 & 3 (rows)
        for (int y = 0; y < size; ++y) {
            bool runColor = false;
            int runX = 0;
            std::array<int, 7> runHistory {};
            for (int x = 0; x < size; ++x) {
                const bool m = module(x, y);
                if (m == runColor) {
                    ++runX;
                    if (runX == 5) {
                        result += 3;
                    }
                    else if (runX > 5) {
                        ++result;
                    }
                }
                else {
                    for (int i = 6; i >= 1; --i) {
                        runHistory[static_cast<size_t>(i)] = runHistory[static_cast<size_t>(i - 1)];
                    }
                    runHistory[0] = runX;
                    if (!runColor) {
                        result += finderPenaltyCountPatterns(runHistory) * 40;
                    }
                    runColor = m;
                    runX = 1;
                }
            }
            result += finderPenaltyTerminateAndCount(runColor, runX, runHistory) * 40;
        }

        // Rule 1 & 3 (cols)
        for (int x = 0; x < size; ++x) {
            bool runColor = false;
            int runY = 0;
            std::array<int, 7> runHistory {};
            for (int y = 0; y < size; ++y) {
                const bool m = module(x, y);
                if (m == runColor) {
                    ++runY;
                    if (runY == 5) {
                        result += 3;
                    }
                    else if (runY > 5) {
                        ++result;
                    }
                }
                else {
                    for (int i = 6; i >= 1; --i) {
                        runHistory[static_cast<size_t>(i)] = runHistory[static_cast<size_t>(i - 1)];
                    }
                    runHistory[0] = runY;
                    if (!runColor) {
                        result += finderPenaltyCountPatterns(runHistory) * 40;
                    }
                    runColor = m;
                    runY = 1;
                }
            }
            result += finderPenaltyTerminateAndCount(runColor, runY, runHistory) * 40;
        }

        // Rule 2 (2x2 blocks)
        for (int y = 0; y < size - 1; ++y) {
            for (int x = 0; x < size - 1; ++x) {
                const bool c = module(x, y);
                if (c == module(x + 1, y) && c == module(x, y + 1) && c == module(x + 1, y + 1)) {
                    result += 3;
                }
            }
        }

        // Rule 4 (dark proportion)
        int dark = 0;
        for (uint8_t m : modules) {
            if (m) {
                ++dark;
            }
        }
        const int total = size * size;
        const int k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
        result += std::max(0, k) * 10;
        return result;
    }
};

} // namespace

QrCodeGen::Matrix QrCodeGen::encodeText(const QString& text)
{
    return encodeBytes(text.toUtf8());
}

QrCodeGen::Matrix QrCodeGen::encodeBytes(const QByteArray& data)
{
    Matrix out;
    const int version = chooseVersion(data.size());
    if (version < 1) {
        return out;
    }

    const auto& spec = kSpecs[version];
    const int dataCapBytes = dataCapacityCodewords(version);
    const int dataCapBits = dataCapBytes * 8;

    BitBuffer bb;
    // Byte mode indicator: 0100
    bb.appendBits(0x4u, 4);
    bb.appendBits(static_cast<uint32_t>(data.size()), version <= 9 ? 8 : 16);
    for (int i = 0; i < data.size(); ++i) {
        bb.appendBits(static_cast<uint8_t>(data.at(i)), 8);
    }

    // Terminator (up to 4 zero bits)
    const int terminatorBits = std::min(4, dataCapBits - bb.bitLength());
    if (terminatorBits > 0) {
        bb.appendBits(0, terminatorBits);
    }
    // Byte alignment
    const int remBits = (8 - (bb.bitLength() % 8)) % 8;
    if (remBits > 0) {
        bb.appendBits(0, remBits);
    }
    // Pad codewords 0xEC, 0x11
    std::vector<uint8_t>& dataBytes = bb.bytes();
    for (int pad = 0; static_cast<int>(dataBytes.size()) < dataCapBytes; ++pad) {
        dataBytes.push_back((pad % 2 == 0) ? 0xECu : 0x11u);
    }

    // Split into blocks & compute Reed-Solomon EC codewords
    const int totalBlocks = spec.g1Blocks + spec.g2Blocks;
    std::vector<std::vector<uint8_t>> dataBlocks(static_cast<size_t>(totalBlocks));
    std::vector<std::vector<uint8_t>> ecBlocks(static_cast<size_t>(totalBlocks));
    const std::vector<uint8_t> divisor = rsDivisor(spec.ecPerBlock);

    int offset = 0;
    for (int i = 0; i < totalBlocks; ++i) {
        const int blockLen = (i < spec.g1Blocks) ? spec.g1Data : spec.g2Data;
        dataBlocks[static_cast<size_t>(i)].assign(dataBytes.begin() + offset, dataBytes.begin() + offset + blockLen);
        ecBlocks[static_cast<size_t>(i)] = rsRemainder(dataBlocks[static_cast<size_t>(i)].data(), blockLen, divisor);
        offset += blockLen;
    }

    // Interleave data and EC codewords
    std::vector<uint8_t> finalCodewords;
    finalCodewords.reserve(static_cast<size_t>(spec.totalCodewords));
    const int maxDataLen = std::max(spec.g1Data, spec.g2Data);
    for (int col = 0; col < maxDataLen; ++col) {
        for (int b = 0; b < totalBlocks; ++b) {
            if (col < static_cast<int>(dataBlocks[static_cast<size_t>(b)].size())) {
                finalCodewords.push_back(dataBlocks[static_cast<size_t>(b)][static_cast<size_t>(col)]);
            }
        }
    }
    for (int col = 0; col < spec.ecPerBlock; ++col) {
        for (int b = 0; b < totalBlocks; ++b) {
            finalCodewords.push_back(ecBlocks[static_cast<size_t>(b)][static_cast<size_t>(col)]);
        }
    }

    const int sz = version * 4 + 17;
    QrGrid grid(sz);
    grid.drawFunctionPatterns(version);
    grid.drawCodewords(finalCodewords);

    int bestMask = 0;
    int bestPenalty = 0x7FFFFFFF;
    for (int mask = 0; mask < 8; ++mask) {
        grid.applyMask(mask);
        grid.drawFormatBits(mask);
        const int pen = grid.penaltyScore();
        if (pen < bestPenalty) {
            bestPenalty = pen;
            bestMask = mask;
        }
        grid.applyMask(mask);  // unapply
    }
    grid.applyMask(bestMask);
    grid.drawFormatBits(bestMask);

    out.size = sz;
    out.modules = std::move(grid.modules);
    return out;
}

QImage QrCodeGen::toImage(const QString& text, int scale, int quietZone)
{
    const Matrix m = encodeText(text);
    if (m.size <= 0 || scale <= 0) {
        return QImage();
    }
    const int fullModules = m.size + quietZone * 2;
    const int px = fullModules * scale;
    QImage img(px, px, QImage::Format_RGB32);
    img.fill(0xFFFFFFFFu);

    for (int y = 0; y < m.size; ++y) {
        for (int x = 0; x < m.size; ++x) {
            if (!m.get(x, y)) {
                continue;
            }
            const int x0 = (x + quietZone) * scale;
            const int y0 = (y + quietZone) * scale;
            for (int dy = 0; dy < scale; ++dy) {
                QRgb* row = reinterpret_cast<QRgb*>(img.scanLine(y0 + dy));
                for (int dx = 0; dx < scale; ++dx) {
                    row[x0 + dx] = 0xFF000000u;
                }
            }
        }
    }
    return img;
}
