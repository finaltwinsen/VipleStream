#pragma once

// §UPDATE-SELF（2026-12-05）：Windows client 的更新由程式自己套用，不再啟動 PowerShell。
//
// 原本的做法是用 -EncodedCommand 啟動 PowerShell 去覆蓋自己的安裝目錄再重開。未簽章的程式這樣做，
// 在防毒的機器學習模型眼中和木馬的行為一樣（已發佈的版本跑過一次更新後約一小時被移走）。
//
// 現在的流程（都在同一支 VipleStream.exe 裡）：
//   1. 介面下載好 zip、核對 sha256 之後，用「--apply-update …」再啟動自己一次（安裝目錄寫不進去時帶 UAC）。
//   2. 那個行程（下面叫套用行程）在 WinMain 一開始就分流到 runFromCommandLine()，不建立任何 Qt 物件：
//        等原本的行程結束（最多 90 秒，沒結束就不動安裝目錄、跳提示）
//        → 把 zip 複製進安裝目錄、對副本核對 sha256
//        → 檢查每一筆路徑後解到安裝目錄裡的暫存資料夾（自己解 zip，檢查 CRC）
//        → 逐檔：舊檔改名搬進備份資料夾、新檔搬到定位。執行中的 exe 與 DLL 不能覆蓋，但可以改名。
//        → 任何一步失敗就照相反順序搬回去，安裝目錄回到更新前的樣子
//        → 啟動新版（提權時經桌面的 explorer 啟動，新行程才不會是系統管理員）
//   3. 備份資料夾裡有套用行程自己的 exe 與 DLL，它活著時刪不掉。所以它另外用「--apply-update-cleanup」啟動
//      新版 exe，等自己結束後把備份刪掉。刪不掉的留到下一次更新開始時再清。
//
// 這個檔只用 Win32 與標準函式庫（沒有 Qt），所以可以單獨編成測試程式：moonlight-qt/tests/update_apply。

#if defined(_WIN32)

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <exdisp.h>
#include <servprov.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include <set>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#endif

namespace UpdateApplyWin {

// 舊程式最多等這麼久（自己收尾最多 30 秒，VR 收尾更久）。還沒結束就放棄這次更新。
constexpr DWORD kWaitForAppMs = 90 * 1000;
// 清理行程等套用行程結束的時間
constexpr DWORD kWaitForApplyMs = 30 * 1000;
// zip 的上限：安裝包解開約 130 MB、三百多個檔。超過這些就不是我們的檔案。
constexpr uint64_t kMaxTotalUncompressed = uint64_t(2) << 30;
constexpr uint64_t kMaxEntryCompressed = uint64_t(1) << 30;
constexpr size_t kMaxEntries = 20000;

constexpr const wchar_t* kStagePrefix = L".viple_update_";
constexpr const wchar_t* kBackupPrefix = L".viple_old_";
constexpr const wchar_t* kLogName = L"viple_update.log";
// 備份資料夾裡有這個檔＝那一次換檔沒有做完（§REVIEW-1223 R9-L1）
constexpr const wchar_t* kIncompleteName = L".viple_incomplete";
// 安裝程式裝了哪些檔案（§REVIEW-1223 R9-M2）。UTF-16LE、沒有 BOM，一行一個相對路徑；
// 格式與解除安裝的那一方在 Sunshine/src_assets/windows/installer/own-files.nsh。
constexpr const wchar_t* kFileListName = L"viple_files.txt";
// 以前的版本附過、現在不附也不會載入的檔案。更新只覆蓋與新增，不刪這些會一直留著（十幾 MB）。
// 只列我們自己附過的完整檔名；哪天又要附其中一個，要先從這裡拿掉。安裝程式那一份在 viplestream-client-setup.nsi。
constexpr const wchar_t* kRetiredFiles[] = {
    L"NvOFFRUC.dll",
    L"cudart64_110.dll",
    L"d3d11_motionest_balanced.fxc",
    L"d3d11_motionest_compute.fxc",
    L"d3d11_motionest_performance.fxc",
    L"d3d11_motionest_quality.fxc",
    L"d3d11_mv_median.fxc",
    L"d3d11_warp_balanced.fxc",
    L"d3d11_warp_compute.fxc",
    L"d3d11_warp_performance.fxc",
    L"d3d11_warp_quality.fxc",
    // 2.1.209 換 FFmpeg 9.1／libplacebo 387 之後的舊檔名與不再需要的相依檔，以及更早的補幀執行檔
    L"avcodec-62.dll",
    L"avutil-60.dll",
    L"swscale-9.dll",
    L"libplacebo-360.dll",
    L"libdav1d-7.dll",
    L"libiconv-2.dll",
    L"libva.dll",
    L"libva_win32.dll",
    L"libwinpthread-1.dll",
    L"zlib1.dll",
    L"icuuc.dll",
    L"ncnn.dll",
    L"onnxruntime.dll",
    L"vcomp140.dll",
};
constexpr const wchar_t* kUninstallerName = L"uninstall.exe";
constexpr const wchar_t* kApplyFlag = L"--apply-update";
constexpr const wchar_t* kCleanupFlag = L"--apply-update-cleanup";

// ───────────────────────── 字串與路徑 ─────────────────────────

inline std::wstring joinPath(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    const wchar_t last = a[a.size() - 1];
    if (last == L'\\' || last == L'/') return a + b;
    return a + L"\\" + b;
}

inline std::wstring parentPath(const std::wstring& p)
{
    const size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : p.substr(0, pos);
}

inline std::wstring leafName(const std::wstring& p)
{
    const size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? p : p.substr(pos + 1);
}

inline std::string narrow(const std::wstring& w)
{
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// 嚴格的 UTF-8 → UTF-16。不合法的位元組回傳 false。
inline bool widenUtf8(const std::string& s, std::wstring* out)
{
    out->clear();
    if (s.empty()) return true;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return false;
    out->resize(size_t(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), &(*out)[0], n) == n;
}

// 命令列的一個參數（CommandLineToArgvW 的規則：引號前的反斜線要加倍）
inline std::wstring quoteArg(const std::wstring& arg)
{
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            backslashes++;
            continue;
        }
        if (c == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
        }
        else {
            out.append(backslashes, L'\\');
        }
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

inline bool fileExists(const std::wstring& p)
{
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool isDirectory(const std::wstring& p)
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// 建立 dir 與它缺少的上層，最上只到 root（root 必須已存在）。
// created（可為 nullptr）：這次真的新建的資料夾，由外到內；還原時要倒著刪。
inline bool ensureDirUnder(const std::wstring& root, const std::wstring& dir,
                           std::vector<std::wstring>* created = nullptr)
{
    if (dir.size() <= root.size() || isDirectory(dir)) {
        return isDirectory(dir);
    }
    if (!ensureDirUnder(root, parentPath(dir), created)) {
        return false;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr)) {
        if (created) created->push_back(dir);
        return true;
    }
    return GetLastError() == ERROR_ALREADY_EXISTS && isDirectory(dir);
}

// 連同內容刪掉。遇到連結（junction／符號連結）只拿掉連結本身，不進去刪。
inline bool removeTree(const std::wstring& path)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    if (attr & FILE_ATTRIBUTE_READONLY) {
        SetFileAttributesW(path.c_str(), attr & ~DWORD(FILE_ATTRIBUTE_READONLY));
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        return DeleteFileW(path.c_str()) != 0;
    }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        return RemoveDirectoryW(path.c_str()) != 0;
    }
    bool ok = true;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW(joinPath(path, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            if (!removeTree(joinPath(path, fd.cFileName))) ok = false;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(path.c_str()) != 0 && ok;
}

// 掃毒程式常在新檔剛寫完時短暫開著它。遇到共用違規就等一下再試。
inline bool moveFileRetry(const std::wstring& from, const std::wstring& to, DWORD* lastError = nullptr)
{
    DWORD err = 0;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) {
            return true;
        }
        err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED && err != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(200);
    }
    if (lastError) *lastError = err;
    return false;
}

// ───────────────────────── 紀錄 ─────────────────────────

// 寫到安裝目錄裡（提權時那裡只有系統管理員能寫；不寫使用者目錄，避免提權的行程跟著別人放的連結寫檔）。
class Log
{
public:
    explicit Log(const std::wstring& installDir)
    {
        if (installDir.empty()) return;
        const std::wstring path = joinPath(installDir, kLogName);
        WIN32_FILE_ATTRIBUTE_DATA info;
        DWORD disposition = OPEN_ALWAYS;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)
                && (info.nFileSizeHigh != 0 || info.nFileSizeLow > 256 * 1024)) {
            disposition = CREATE_ALWAYS;  // 太大就重來，不讓它一直長
        }
        m_File = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, disposition,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~Log()
    {
        if (m_File != INVALID_HANDLE_VALUE) CloseHandle(m_File);
    }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;

    void line(const std::string& text)
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char head[64];
        std::snprintf(head, sizeof(head), "%04u-%02u-%02u %02u:%02u:%02u.%03u [VIPLE-UPDATE] ",
                      unsigned(t.wYear), unsigned(t.wMonth), unsigned(t.wDay), unsigned(t.wHour),
                      unsigned(t.wMinute), unsigned(t.wSecond), unsigned(t.wMilliseconds));
        const std::string out = std::string(head) + text + "\r\n";
        OutputDebugStringA(out.c_str());
        if (m_File != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(m_File, out.data(), DWORD(out.size()), &written, nullptr);
        }
    }

private:
    HANDLE m_File = INVALID_HANDLE_VALUE;
};

// ───────────────────────── SHA-256、CRC-32 ─────────────────────────

inline bool sha256File(const std::wstring& path, std::string* hexOut)
{
    hexOut->clear();
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    unsigned char digest[32];
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0
            && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        std::vector<unsigned char> buf(1 << 20);
        ok = true;
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr)) {
                ok = false;
                break;
            }
            if (got == 0) break;
            if (BCryptHashData(hash, buf.data(), got, 0) < 0) {
                ok = false;
                break;
            }
        }
        if (ok) ok = BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(f);
    if (ok) {
        static const char* digits = "0123456789abcdef";
        for (unsigned char b : digest) {
            hexOut->push_back(digits[b >> 4]);
            hexOut->push_back(digits[b & 15]);
        }
    }
    return ok;
}

inline bool sameHex(const std::string& a, const std::string& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'F') x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'F') y = char(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t* data, size_t len)
{
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// ───────────────────────── inflate（RFC 1951）─────────────────────────

// 輸出交給這個介面；回傳 false 就中止（寫檔失敗、超過宣告的大小）。
struct ByteSink {
    virtual ~ByteSink() {}
    virtual bool write(const uint8_t* data, size_t len) = 0;
};

class Inflater
{
public:
    Inflater(const uint8_t* in, size_t inLen, ByteSink* sink)
        : m_In(in), m_InLen(inLen), m_Sink(sink), m_Window(65536) {}

    // 0＝成功。負值＝資料有問題或輸出被中止。
    int run()
    {
        int last = 0;
        do {
            last = bits(1);
            const int type = bits(2);
            if (m_Bad) return -1;
            int err = 0;
            if (type == 0) err = stored();
            else if (type == 1) err = fixedBlock();
            else if (type == 2) err = dynamicBlock();
            else err = -2;
            if (err != 0) return err;
            if (m_Bad) return -1;
        } while (!last);
        return flush() ? 0 : -20;
    }

private:
    enum { kMaxBits = 15, kMaxLCodes = 286, kMaxDCodes = 30, kFixLCodes = 288 };

    struct Huffman {
        short count[kMaxBits + 1];
        short symbol[kFixLCodes];
    };

    int bits(int need)
    {
        uint32_t val = m_BitBuf;
        while (m_BitCnt < need) {
            if (m_InPos == m_InLen) {
                m_Bad = true;
                return 0;
            }
            val |= uint32_t(m_In[m_InPos++]) << m_BitCnt;
            m_BitCnt += 8;
        }
        m_BitBuf = val >> need;
        m_BitCnt -= need;
        return int(val & ((uint32_t(1) << need) - 1));
    }

    bool flush()
    {
        if (m_Pending == 0) return true;
        const size_t start = (m_WinPos - m_Pending) & 0xFFFF;
        const bool ok = m_Sink->write(m_Window.data() + start, m_Pending);
        m_Pending = 0;
        return ok;
    }

    bool put(uint8_t b)
    {
        m_Window[m_WinPos] = b;
        m_WinPos = (m_WinPos + 1) & 0xFFFF;
        m_Total++;
        // 每 32768 個位元組送出一次：送出的區段不會跨過緩衝區的尾端，往回 32768 的資料也還在
        if (++m_Pending == 32768) return flush();
        return true;
    }

    int decode(const Huffman& h)
    {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; len++) {
            code |= bits(1);
            if (m_Bad) return -1;
            const int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -10;
    }

    static int construct(Huffman* h, const short* length, int n)
    {
        for (int len = 0; len <= kMaxBits; len++) h->count[len] = 0;
        for (int sym = 0; sym < n; sym++) h->count[length[sym]]++;
        if (h->count[0] == n) return 0;
        int left = 1;
        for (int len = 1; len <= kMaxBits; len++) {
            left <<= 1;
            left -= h->count[len];
            if (left < 0) return left;
        }
        short offs[kMaxBits + 1];
        offs[1] = 0;
        for (int len = 1; len < kMaxBits; len++) offs[len + 1] = short(offs[len] + h->count[len]);
        for (int sym = 0; sym < n; sym++) {
            if (length[sym] != 0) h->symbol[offs[length[sym]]++] = short(sym);
        }
        return left;
    }

    int codes(const Huffman& lencode, const Huffman& distcode)
    {
        static const short lens[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                       35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static const short lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                       3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static const short dists[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                        8193, 12289, 16385, 24577};
        static const short dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                       7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            int symbol = decode(lencode);
            if (symbol < 0) return symbol;
            if (symbol < 256) {
                if (!put(uint8_t(symbol))) return -20;
                continue;
            }
            if (symbol == 256) return 0;
            symbol -= 257;
            if (symbol >= 29) return -10;
            int len = lens[symbol] + bits(lext[symbol]);
            symbol = decode(distcode);
            if (symbol < 0) return symbol;
            if (symbol >= 30) return -10;
            const uint32_t dist = uint32_t(dists[symbol]) + uint32_t(bits(dext[symbol]));
            if (m_Bad) return -1;
            if (uint64_t(dist) > m_Total) return -11;
            while (len--) {
                if (!put(m_Window[(m_WinPos - dist) & 0xFFFF])) return -20;
            }
        }
    }

    int stored()
    {
        m_BitBuf = 0;
        m_BitCnt = 0;
        if (m_InLen - m_InPos < 4) return -1;
        const unsigned len = unsigned(m_In[m_InPos]) | (unsigned(m_In[m_InPos + 1]) << 8);
        const unsigned nlen = unsigned(m_In[m_InPos + 2]) | (unsigned(m_In[m_InPos + 3]) << 8);
        m_InPos += 4;
        if (len != (~nlen & 0xFFFFu)) return -2;
        if (m_InLen - m_InPos < len) return -1;
        for (unsigned i = 0; i < len; i++) {
            if (!put(m_In[m_InPos++])) return -20;
        }
        return 0;
    }

    int fixedBlock()
    {
        Huffman lencode, distcode;
        short lengths[kFixLCodes];
        int symbol = 0;
        for (; symbol < 144; symbol++) lengths[symbol] = 8;
        for (; symbol < 256; symbol++) lengths[symbol] = 9;
        for (; symbol < 280; symbol++) lengths[symbol] = 7;
        for (; symbol < kFixLCodes; symbol++) lengths[symbol] = 8;
        construct(&lencode, lengths, kFixLCodes);
        for (symbol = 0; symbol < kMaxDCodes; symbol++) lengths[symbol] = 5;
        construct(&distcode, lengths, kMaxDCodes);
        return codes(lencode, distcode);
    }

    int dynamicBlock()
    {
        static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        short lengths[kMaxLCodes + kMaxDCodes];
        Huffman lencode, distcode;
        const int nlen = bits(5) + 257;
        const int ndist = bits(5) + 1;
        const int ncode = bits(4) + 4;
        if (m_Bad) return -1;
        if (nlen > kMaxLCodes || ndist > kMaxDCodes) return -3;
        int index = 0;
        for (; index < ncode; index++) lengths[order[index]] = short(bits(3));
        for (; index < 19; index++) lengths[order[index]] = 0;
        if (m_Bad) return -1;
        int err = construct(&lencode, lengths, 19);
        if (err != 0) return -4;
        index = 0;
        while (index < nlen + ndist) {
            int symbol = decode(lencode);
            if (symbol < 0) return symbol;
            if (symbol < 16) {
                lengths[index++] = short(symbol);
                continue;
            }
            short len = 0;
            if (symbol == 16) {
                if (index == 0) return -5;
                len = lengths[index - 1];
                symbol = 3 + bits(2);
            }
            else if (symbol == 17) {
                symbol = 3 + bits(3);
            }
            else {
                symbol = 11 + bits(7);
            }
            if (m_Bad) return -1;
            if (index + symbol > nlen + ndist) return -6;
            while (symbol--) lengths[index++] = len;
        }
        if (lengths[256] == 0) return -9;
        err = construct(&lencode, lengths, nlen);
        if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) return -7;
        err = construct(&distcode, lengths + nlen, ndist);
        if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) return -8;
        return codes(lencode, distcode);
    }

    const uint8_t* m_In;
    size_t m_InLen;
    size_t m_InPos = 0;
    uint32_t m_BitBuf = 0;
    int m_BitCnt = 0;
    bool m_Bad = false;
    ByteSink* m_Sink;
    std::vector<uint8_t> m_Window;
    uint32_t m_WinPos = 0;
    size_t m_Pending = 0;
    uint64_t m_Total = 0;
};

// ───────────────────────── zip ─────────────────────────

struct ZipEntry {
    std::wstring relPath;     // 反斜線分隔、已檢查過
    bool isDir = false;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint32_t compressedSize = 0;
    uint32_t size = 0;
    uint32_t localOffset = 0;
};

// zip 裡的名稱 → 安裝目錄底下的相對路徑。任何可能跑出目錄、或 Windows 會悄悄改寫的名稱都拒絕。
inline bool sanitizeEntryName(const std::string& rawName, std::wstring* relOut, bool* isDirOut)
{
    relOut->clear();
    *isDirOut = false;
    std::wstring name;
    if (rawName.empty() || !widenUtf8(rawName, &name)) return false;
    for (wchar_t& c : name) {
        if (c == L'\\') c = L'/';
    }
    if (name[0] == L'/') return false;
    if (name[name.size() - 1] == L'/') {
        *isDirOut = true;
        name.erase(name.size() - 1);
        if (name.empty()) return false;
    }
    std::wstring rel;
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find(L'/', start);
        if (end == std::wstring::npos) end = name.size();
        const std::wstring part = name.substr(start, end - start);
        if (part.empty() || part == L"." || part == L"..") return false;
        for (wchar_t c : part) {
            if (c < 32 || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
                return false;
            }
        }
        const wchar_t tail = part[part.size() - 1];
        if (tail == L' ' || tail == L'.') return false;  // Windows 會去掉結尾的空白與句點
        // 裝置名稱（CON、NUL、COM1…，含帶副檔名的）
        std::wstring stem = part.substr(0, part.find(L'.'));
        for (wchar_t& c : stem) c = wchar_t(towupper(c));
        static const wchar_t* reserved[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
        for (const wchar_t* r : reserved) {
            if (stem == r) return false;
        }
        if (stem.size() == 4 && (stem.compare(0, 3, L"COM") == 0 || stem.compare(0, 3, L"LPT") == 0)
                && stem[3] >= L'0' && stem[3] <= L'9') {
            return false;
        }
        if (!rel.empty()) rel.push_back(L'\\');
        rel += part;
        start = end + 1;
    }
    *relOut = rel;
    return !rel.empty();
}

class ZipReader
{
public:
    ~ZipReader()
    {
        if (m_File != INVALID_HANDLE_VALUE) CloseHandle(m_File);
    }

    const std::vector<ZipEntry>& entries() const { return m_Entries; }
    const std::string& error() const { return m_Error; }

    bool open(const std::wstring& path)
    {
        m_File = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_File == INVALID_HANDLE_VALUE) return fail("cannot open the zip");
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(m_File, &sz)) return fail("cannot read the zip size");
        m_Size = uint64_t(sz.QuadPart);
        if (m_Size < 22) return fail("the zip is too small");

        // 檔尾的目錄結束記錄（後面最多帶 65535 個位元組的註解）
        const uint64_t tailLen = m_Size < 65557 ? m_Size : 65557;
        std::vector<uint8_t> tail;
        if (!readAt(m_Size - tailLen, size_t(tailLen), &tail)) return fail("cannot read the end of the zip");
        size_t eocd = SIZE_MAX;
        for (size_t i = tail.size() - 22 + 1; i-- > 0;) {
            if (le32(&tail[i]) == 0x06054b50u && size_t(le16(&tail[i + 20])) + i + 22 == tail.size()) {
                eocd = i;
                break;
            }
        }
        if (eocd == SIZE_MAX) return fail("no end-of-directory record");
        const uint16_t diskNo = le16(&tail[eocd + 4]);
        const uint16_t cdDisk = le16(&tail[eocd + 6]);
        const uint16_t countHere = le16(&tail[eocd + 8]);
        const uint16_t count = le16(&tail[eocd + 10]);
        const uint32_t cdSize = le32(&tail[eocd + 12]);
        const uint32_t cdOffset = le32(&tail[eocd + 16]);
        if (diskNo != 0 || cdDisk != 0 || countHere != count) return fail("multi-disk zip");
        if (count == 0xFFFF || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu) return fail("zip64 is not supported");
        if (count > kMaxEntries) return fail("too many entries");
        if (uint64_t(cdOffset) + cdSize > m_Size) return fail("directory is outside the file");

        std::vector<uint8_t> cd;
        if (!readAt(cdOffset, cdSize, &cd)) return fail("cannot read the directory");
        size_t pos = 0;
        uint64_t total = 0;
        for (unsigned i = 0; i < count; i++) {
            if (cd.size() - pos < 46 || le32(&cd[pos]) != 0x02014b50u) return fail("bad directory entry");
            const uint16_t flags = le16(&cd[pos + 8]);
            ZipEntry e;
            e.method = le16(&cd[pos + 10]);
            e.crc = le32(&cd[pos + 16]);
            e.compressedSize = le32(&cd[pos + 20]);
            e.size = le32(&cd[pos + 24]);
            const size_t nameLen = le16(&cd[pos + 28]);
            const size_t extraLen = le16(&cd[pos + 30]);
            const size_t commentLen = le16(&cd[pos + 32]);
            e.localOffset = le32(&cd[pos + 42]);
            if (cd.size() - pos - 46 < nameLen + extraLen + commentLen) return fail("bad directory entry");
            const std::string rawName(reinterpret_cast<const char*>(&cd[pos + 46]), nameLen);
            pos += 46 + nameLen + extraLen + commentLen;

            if (flags & 0x0041) return fail("encrypted entry: " + rawName);
            if (e.compressedSize == 0xFFFFFFFFu || e.size == 0xFFFFFFFFu || e.localOffset == 0xFFFFFFFFu) {
                return fail("zip64 is not supported");
            }
            if (!sanitizeEntryName(rawName, &e.relPath, &e.isDir)) {
                return fail("entry name is not allowed: " + rawName);
            }
            if (e.isDir) {
                if (e.size != 0) return fail("directory entry with data: " + rawName);
            }
            else {
                if (e.method != 0 && e.method != 8) return fail("unsupported compression: " + rawName);
                if (e.method == 0 && e.compressedSize != e.size) return fail("bad stored size: " + rawName);
                if (e.compressedSize > kMaxEntryCompressed) return fail("entry too large: " + rawName);
            }
            total += e.size;
            if (total > kMaxTotalUncompressed) return fail("the zip expands to too much data");
            m_Entries.push_back(e);
        }
        return true;
    }

    // 把一筆檔案解到 dest（必須還不存在）。大小與 CRC 不符都算失敗。
    bool extractFile(const ZipEntry& e, const std::wstring& dest)
    {
        std::vector<uint8_t> local;
        if (!readAt(e.localOffset, 30, &local) || le32(&local[0]) != 0x04034b50u) {
            return fail("bad local header: " + narrow(e.relPath));
        }
        const uint64_t dataOffset = uint64_t(e.localOffset) + 30 + le16(&local[26]) + le16(&local[28]);
        if (dataOffset + e.compressedSize > m_Size) return fail("entry data is outside the file: " + narrow(e.relPath));
        std::vector<uint8_t> data;
        if (!readAt(dataOffset, e.compressedSize, &data)) return fail("cannot read entry data: " + narrow(e.relPath));

        const HANDLE out = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) {
            return fail("cannot create " + narrow(e.relPath) + " (error " + std::to_string(GetLastError()) + ")");
        }
        FileSink sink(out, e.size);
        bool ok = false;
        if (e.method == 0) {
            ok = sink.write(data.data(), data.size());
        }
        else {
            Inflater inflater(data.data(), data.size(), &sink);
            ok = inflater.run() == 0;
        }
        const bool flushed = CloseHandle(out) != 0;
        if (!ok || !flushed || sink.failed() || sink.written() != e.size || sink.crc() != e.crc) {
            DeleteFileW(dest.c_str());
            return fail(std::string(sink.failed() ? "cannot write " : "corrupt entry: ") + narrow(e.relPath));
        }
        return true;
    }

private:
    class FileSink : public ByteSink
    {
    public:
        FileSink(HANDLE h, uint64_t expected) : m_Handle(h), m_Expected(expected) {}
        bool write(const uint8_t* data, size_t len) override
        {
            if (m_Written + len > m_Expected) return false;  // 比宣告的大：不寫
            m_Crc = crc32Update(m_Crc, data, len);
            m_Written += len;
            while (len > 0) {
                const DWORD chunk = len > (1u << 30) ? (1u << 30) : DWORD(len);
                DWORD done = 0;
                if (!WriteFile(m_Handle, data, chunk, &done, nullptr) || done != chunk) {
                    m_Failed = true;
                    return false;
                }
                data += chunk;
                len -= chunk;
            }
            return true;
        }
        uint64_t written() const { return m_Written; }
        uint32_t crc() const { return m_Crc; }
        bool failed() const { return m_Failed; }

    private:
        HANDLE m_Handle;
        uint64_t m_Expected;
        uint64_t m_Written = 0;
        uint32_t m_Crc = 0;
        bool m_Failed = false;
    };

    static uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
    static uint32_t le32(const uint8_t* p)
    {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

    bool readAt(uint64_t offset, size_t len, std::vector<uint8_t>* out)
    {
        out->resize(len);
        LARGE_INTEGER li;
        li.QuadPart = LONGLONG(offset);
        if (!SetFilePointerEx(m_File, li, nullptr, FILE_BEGIN)) return false;
        size_t done = 0;
        while (done < len) {
            const DWORD chunk = (len - done) > (1u << 30) ? (1u << 30) : DWORD(len - done);
            DWORD got = 0;
            if (!ReadFile(m_File, out->data() + done, chunk, &got, nullptr) || got == 0) return false;
            done += got;
        }
        return true;
    }

    bool fail(const std::string& why)
    {
        m_Error = why;
        return false;
    }

    HANDLE m_File = INVALID_HANDLE_VALUE;
    uint64_t m_Size = 0;
    std::vector<ZipEntry> m_Entries;
    std::string m_Error;
};

// ───────────────────────── 套用更新 ─────────────────────────

enum class ApplyResult {
    Ok,
    CopyFailed,       // zip 複製不進安裝目錄
    HashMismatch,
    BadZip,           // 讀不懂、路徑不允許、不支援的格式
    ExtractFailed,    // 解壓失敗（磁碟滿、CRC 不符）
    RolledBack,       // 換檔中途失敗，已還原
    RollbackFailed,   // 換檔失敗而且還原不完整（安裝目錄可能新舊混雜）
};

inline const char* toString(ApplyResult r)
{
    switch (r) {
    case ApplyResult::Ok:             return "ok";
    case ApplyResult::CopyFailed:     return "copy-failed";
    case ApplyResult::HashMismatch:   return "hash-mismatch";
    case ApplyResult::BadZip:         return "bad-zip";
    case ApplyResult::ExtractFailed:  return "extract-failed";
    case ApplyResult::RolledBack:     return "rolled-back";
    default:                          return "rollback-failed";
    }
}

// 這一次更新在安裝目錄裡用到的三個名字（tag 用套用行程的 PID）
struct WorkPaths {
    std::wstring stage;    // 解壓暫存
    std::wstring zipCopy;  // zip 的副本
    std::wstring backup;   // 被換下來的舊檔
};

inline WorkPaths workPaths(const std::wstring& installDir, DWORD tag)
{
    WorkPaths w;
    const std::wstring t = std::to_wstring(tag);
    w.stage = joinPath(installDir, std::wstring(kStagePrefix) + t);
    w.zipCopy = w.stage + L".zip";
    w.backup = joinPath(installDir, std::wstring(kBackupPrefix) + t);
    return w;
}

// §REVIEW-1215 R048：不修——清理照舊以前綴刪、不加跨行程鎖。加鎖後取不到鎖（另一個行程占著、或提權行程建的鎖開不了）時，
// 套用行程會在 client 已經關掉之後放棄：不更新也不重開；兩個套用行程同時跑同一個安裝目錄的情形沒有實際出現過。
// 清掉以前留下的暫存與備份（上一次更新的清理行程沒刪完、或更新中途被關掉）。回傳還刪不掉的數量。
// §REVIEW-1223 R9-L1：keepIncomplete＝沒做完的那一次的備份先留著。換檔中途斷電時，被換下來的舊檔只剩備份裡那一份；
// 以前下一次更新一開始就刪掉它，這次又沒裝成功的話就沒有可以救的版本。裝成功之後（整包都是新的）才刪。
// 不自動搬回去：中斷之後使用者可能已經重新安裝過，備份又只含換到一半的那些檔，搬回去會變成新舊混雜。
inline int cleanupLeftovers(const std::wstring& installDir, Log* log, bool keepIncomplete = false)
{
    int remaining = 0;
    for (const wchar_t* prefix : {kStagePrefix, kBackupPrefix}) {
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileW(joinPath(installDir, std::wstring(prefix) + L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        std::vector<std::wstring> names;
        do {
            names.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        for (const std::wstring& name : names) {
            if (keepIncomplete && fileExists(joinPath(joinPath(installDir, name), kIncompleteName))) {
                if (log) log->line("keeping the files of an interrupted update until this one is done: " + narrow(name));
                continue;
            }
            if (!removeTree(joinPath(installDir, name))) {
                remaining++;
                if (log) log->line("leftover not removed yet: " + narrow(name));
            }
        }
    }
    return remaining;
}

// 刪掉 kRetiredFiles。只在更新成功之後由新版的清理行程呼叫：更早刪的話，還原成舊版時會少檔案。回傳還刪不掉的數量。
inline int removeRetiredFiles(const std::wstring& installDir, Log* log)
{
    int remaining = 0;
    for (const wchar_t* name : kRetiredFiles) {
        const std::wstring path = joinPath(installDir, name);
        if (!fileExists(path) || DeleteFileW(path.c_str())) continue;
        remaining++;
        if (log) log->line("retired file not removed yet: " + narrow(name));
    }
    return remaining;
}

// §REVIEW-1223 R9-M2：把這一版的檔案補進安裝程式的清單，解除安裝才認得更新後新增的檔案。只增不減：舊版才有的檔案更新時不會刪。
// 不是安裝程式裝的（沒有 uninstall.exe，例如自己解壓的 zip）不需要清單。寫不了只記錄，不影響更新。
inline bool mergeFileList(const std::wstring& installDir, const std::vector<ZipEntry>& entries)
{
    if (!fileExists(joinPath(installDir, kUninstallerName))) return true;
    const std::wstring listPath = joinPath(installDir, kFileListName);
    std::wstring text;
    const HANDLE in = CreateFileW(listPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (in != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size;
        bool ok = GetFileSizeEx(in, &size) && size.QuadPart <= 16 * 1024 * 1024;
        if (ok && size.QuadPart > 0) {
            text.resize(size_t(size.QuadPart) / sizeof(wchar_t));
            const DWORD want = DWORD(text.size() * sizeof(wchar_t));
            DWORD got = 0;
            ok = ReadFile(in, &text[0], want, &got, nullptr) && got == want;
        }
        CloseHandle(in);
        if (!ok) return false;
    }
    else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        return false;
    }

    const auto fold = [](std::wstring s) {
        for (wchar_t& c : s) c = wchar_t(towlower(c));
        return s;
    };
    std::set<std::wstring> known;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find_first_of(L"\r\n", at);
        if (end == std::wstring::npos) end = text.size();
        if (end > at) known.insert(fold(text.substr(at, end - at)));
        at = end + 1;
    }
    if (!text.empty() && text.back() != L'\n') text += L"\r\n";
    for (const ZipEntry& e : entries) {
        if (!e.isDir && known.insert(fold(e.relPath)).second) text += e.relPath + L"\r\n";
    }

    const std::wstring tmp = listPath + L".new";
    const HANDLE out = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    const DWORD bytes = DWORD(text.size() * sizeof(wchar_t));
    DWORD written = 0;
    const bool wrote = WriteFile(out, text.data(), bytes, &written, nullptr) && written == bytes;
    CloseHandle(out);
    if (!wrote || !MoveFileExW(tmp.c_str(), listPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// 把 zip 裝進 installDir。失敗時 installDir 的內容和呼叫前相同（RollbackFailed 例外）。
// 成功時舊檔留在備份資料夾（呼叫的行程自己的 exe 可能就在裡面），由 cleanupLeftovers 之後刪。
inline ApplyResult applyUpdate(const std::wstring& installDir, const std::wstring& zipPath,
                               const std::string& sha256Hex, DWORD tag, Log* log, std::string* detail)
{
    const WorkPaths w = workPaths(installDir, tag);
    const auto note = [&](const std::string& text) {
        if (detail) *detail = text;
        if (log) log->line(text);
    };
    const auto dropWork = [&]() {
        removeTree(w.stage);
        DeleteFileW(w.zipCopy.c_str());
    };

    removeTree(w.stage);
    removeTree(w.backup);
    DeleteFileW(w.zipCopy.c_str());

    // 先把 zip 複製進安裝目錄再驗、再解。提權時安裝目錄只有系統管理員能寫，
    // 驗完到解完之間沒有人能把檔案換掉（原本的 zip 在使用者的暫存目錄）。
    if (!CopyFileW(zipPath.c_str(), w.zipCopy.c_str(), FALSE)) {
        note("cannot copy the package into the install directory (error " + std::to_string(GetLastError()) + ")");
        return ApplyResult::CopyFailed;
    }
    std::string got;
    if (!sha256File(w.zipCopy, &got) || !sameHex(got, sha256Hex)) {
        note("sha256 mismatch: got " + got);
        dropWork();
        return ApplyResult::HashMismatch;
    }

    // 整包先解到暫存資料夾。全部解得開、CRC 都對，才開始動安裝目錄裡原有的檔。
    std::vector<ZipEntry> entries;
    ApplyResult staged = ApplyResult::Ok;
    {
        ZipReader zip;
        if (!zip.open(w.zipCopy)) {
            note("zip rejected: " + zip.error());
            staged = ApplyResult::BadZip;
        }
        else if (!CreateDirectoryW(w.stage.c_str(), nullptr)) {
            note("cannot create the staging directory (error " + std::to_string(GetLastError()) + ")");
            staged = ApplyResult::ExtractFailed;
        }
        else {
            entries = zip.entries();
            for (const ZipEntry& e : entries) {
                const std::wstring dest = joinPath(w.stage, e.relPath);
                const bool ok = e.isDir
                    ? ensureDirUnder(w.stage, dest)
                    : (ensureDirUnder(w.stage, parentPath(dest)) && zip.extractFile(e, dest));
                if (!ok) {
                    note("extract failed: " + (zip.error().empty() ? narrow(e.relPath) : zip.error()));
                    staged = ApplyResult::ExtractFailed;
                    break;
                }
            }
        }
    }  // zip 要先關掉，副本才刪得掉
    if (staged != ApplyResult::Ok) {
        dropWork();
        return staged;
    }

    // 換檔。每一筆記下做過什麼，失敗時照相反順序還原。
    struct Done {
        std::wstring rel;
        bool hadOld;
    };
    std::vector<Done> done;
    std::vector<std::wstring> createdDirs;  // 安裝目錄裡這次新建的資料夾
    std::string swapError;
    // §REVIEW-1215 R048：把舊檔搬回定位失敗時，這個 entry 還沒進 done，rollback 不會再處理它，
    // 要自己記下來並保留備份（否則下面 restored 還是 true，會把備份刪掉）。
    bool pendingRestoreFailed = false;
    const std::wstring incomplete = joinPath(w.backup, kIncompleteName);
    if (!CreateDirectoryW(w.backup.c_str(), nullptr)) {
        swapError = "cannot create the backup directory (error " + std::to_string(GetLastError()) + ")";
    }
    else {
        const HANDLE mark = CreateFileW(incomplete.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (mark == INVALID_HANDLE_VALUE) {
            swapError = "cannot write to the backup directory (error " + std::to_string(GetLastError()) + ")";
        }
        else {
            CloseHandle(mark);
        }
        if (swapError.empty() && !mergeFileList(installDir, entries) && log) {
            log->line("the list of installed files was not updated; uninstalling will leave newly added files");
        }
    }
    for (size_t i = 0; swapError.empty() && i < entries.size(); i++) {
        const ZipEntry& e = entries[i];
        const std::wstring dest = joinPath(installDir, e.relPath);
        if (e.isDir) {
            if (!ensureDirUnder(installDir, dest, &createdDirs)) swapError = "cannot create directory " + narrow(e.relPath);
            continue;
        }
        if (!ensureDirUnder(installDir, parentPath(dest), &createdDirs)) {
            swapError = "cannot create the directory for " + narrow(e.relPath);
            break;
        }
        const DWORD attr = GetFileAttributesW(dest.c_str());
        bool hadOld = false;
        DWORD err = 0;
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                swapError = "a directory is in the way of " + narrow(e.relPath);
                break;
            }
            const std::wstring saved = joinPath(w.backup, e.relPath);
            if (!ensureDirUnder(w.backup, parentPath(saved)) || !moveFileRetry(dest, saved, &err)) {
                swapError = "cannot move the old " + narrow(e.relPath) + " aside (error " + std::to_string(err) + ")";
                break;
            }
            hadOld = true;
        }
        if (!moveFileRetry(joinPath(w.stage, e.relPath), dest, &err)) {
            swapError = "cannot put the new " + narrow(e.relPath) + " in place (error " + std::to_string(err) + ")";
            if (hadOld) {
                // §REVIEW-1215 R048：還原這個 entry 的舊檔也要檢查結果，失敗時備份必須留著。
                DWORD restoreErr = 0;
                if (!moveFileRetry(joinPath(w.backup, e.relPath), dest, &restoreErr)) {
                    pendingRestoreFailed = true;
                    if (log) {
                        log->line("rollback: cannot restore " + narrow(e.relPath)
                                  + " (error " + std::to_string(restoreErr) + ")");
                    }
                }
            }
            break;
        }
        done.push_back(Done{e.relPath, hadOld});
    }

    if (!swapError.empty()) {
        bool restored = !pendingRestoreFailed;
        for (size_t i = done.size(); i-- > 0;) {
            const std::wstring dest = joinPath(installDir, done[i].rel);
            // 新檔搬回暫存資料夾（等一下整個刪掉）；刪不掉也搬不走就還原不了這一筆
            if (!moveFileRetry(dest, joinPath(w.stage, done[i].rel)) && !DeleteFileW(dest.c_str())) {
                restored = false;
                if (log) log->line("rollback: cannot remove the new " + narrow(done[i].rel));
                continue;
            }
            if (done[i].hadOld && !moveFileRetry(joinPath(w.backup, done[i].rel), dest)) {
                restored = false;
                if (log) log->line("rollback: cannot restore " + narrow(done[i].rel));
            }
        }
        // 這次新建的資料夾也拿掉（只刪空的；裡面如果有別人放的檔案就留著）
        for (size_t i = createdDirs.size(); i-- > 0;) {
            RemoveDirectoryW(createdDirs[i].c_str());
        }
        dropWork();
        if (restored) {
            removeTree(w.backup);
            note("update not applied, install directory restored: " + swapError);
            return ApplyResult::RolledBack;
        }
        // 備份留著：裡面是還沒放回去的舊檔
        note("update failed and the install directory could not be fully restored: " + swapError);
        return ApplyResult::RollbackFailed;
    }

    DeleteFileW(incomplete.c_str());
    dropWork();
    note("update applied: " + std::to_string(done.size()) + " files");
    return ApplyResult::Ok;
}

// ───────────────────────── 行程 ─────────────────────────

// 「舊程式是不是已經不在」的判斷，和行程操作分開，測試直接呼叫（moonlight-qt/tests/update_apply）。
//   opened=false：OpenProcess 失敗，openError 是當時的 GetLastError()。沒有這個 PID＝已經結束；
//                 其他錯誤（沒有權限等）當成還在，寧可不更新。
//   opened=true ：waitResult 是 WaitForSingleObject 的回傳值。只有 WAIT_OBJECT_0 算結束；
//                 逾時、等待失敗都當成還在（還在就不可以動安裝目錄）。
inline bool processGone(bool opened, DWORD openError, DWORD waitResult)
{
    if (!opened) {
        return openError == ERROR_INVALID_PARAMETER;
    }
    return waitResult == WAIT_OBJECT_0;
}

// true＝那個行程已經不在（或在時限內結束）。
inline bool waitForProcessExit(DWORD pid, DWORD timeoutMs)
{
    const HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) {
        return processGone(false, GetLastError(), 0);
    }
    const DWORD r = WaitForSingleObject(h, timeoutMs);
    CloseHandle(h);
    return processGone(true, 0, r);
}

inline bool startProcess(const std::wstring& exe, const std::wstring& args, const std::wstring& workDir)
{
    std::wstring cmd = quoteArg(exe);
    if (!args.empty()) cmd += L" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        workDir.empty() ? nullptr : workDir.c_str(), &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// 請桌面的 explorer 代為啟動。套用行程提權時，直接 CreateProcess 開出來的程式也會是系統管理員；
// explorer 是一般權限，由它啟動就不是。explorer 沒在跑（或 COM 失敗）回傳 false。
inline bool startViaExplorer(const std::wstring& exe, const std::wstring& workDir)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool ok = false;
    IShellWindows* windows = nullptr;
    IDispatch* desktop = nullptr;
    IServiceProvider* provider = nullptr;
    IShellBrowser* browser = nullptr;
    IShellView* view = nullptr;
    IDispatch* background = nullptr;
    VARIANT application;
    VariantInit(&application);

    // 桌面視窗 → 它的檢視 → 檢視的 Application 物件（活在 explorer 行程裡的 Shell.Application）→ ShellExecute。
    // 後兩步用名稱呼叫（IDispatch），不依賴 shldisp.h 裡會被 ShellExecute 巨集改名的宣告。
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_IShellWindows,
                                   reinterpret_cast<void**>(&windows))) && windows) {
        VARIANT loc;
        VariantInit(&loc);
        loc.vt = VT_I4;
        loc.lVal = CSIDL_DESKTOP;
        VARIANT empty;
        VariantInit(&empty);
        long hwnd = 0;
        DISPPARAMS noArgs{nullptr, nullptr, 0, 0};
        OLECHAR* appName = const_cast<OLECHAR*>(L"Application");
        OLECHAR* execName = const_cast<OLECHAR*>(L"ShellExecute");
        DISPID appId = 0, execId = 0;
        if (windows->FindWindowSW(&loc, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop) == S_OK && desktop
                && SUCCEEDED(desktop->QueryInterface(IID_IServiceProvider, reinterpret_cast<void**>(&provider)))
                && SUCCEEDED(provider->QueryService(SID_STopLevelBrowser, IID_IShellBrowser,
                                                    reinterpret_cast<void**>(&browser)))
                && SUCCEEDED(browser->QueryActiveShellView(&view))
                && SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_IDispatch,
                                                 reinterpret_cast<void**>(&background)))
                && SUCCEEDED(background->GetIDsOfNames(IID_NULL, &appName, 1, LOCALE_USER_DEFAULT, &appId))
                && SUCCEEDED(background->Invoke(appId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYGET,
                                                &noArgs, &application, nullptr, nullptr))
                && application.vt == VT_DISPATCH && application.pdispVal
                && SUCCEEDED(application.pdispVal->GetIDsOfNames(IID_NULL, &execName, 1, LOCALE_USER_DEFAULT,
                                                                 &execId))) {
            // 參數要倒著放：ShellExecute(File, Arguments, Directory, Operation, Show)
            VARIANT argv[5];
            for (VARIANT& v : argv) VariantInit(&v);
            argv[0].vt = VT_I4;
            argv[0].lVal = SW_SHOWNORMAL;
            argv[1].vt = VT_BSTR;
            argv[1].bstrVal = SysAllocString(L"open");
            argv[2].vt = VT_BSTR;
            argv[2].bstrVal = SysAllocString(workDir.c_str());
            argv[3].vt = VT_BSTR;
            argv[3].bstrVal = SysAllocString(L"");
            argv[4].vt = VT_BSTR;
            argv[4].bstrVal = SysAllocString(exe.c_str());
            DISPPARAMS params{argv, nullptr, 5, 0};
            ok = argv[4].bstrVal
                && SUCCEEDED(application.pdispVal->Invoke(execId, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD,
                                                          &params, nullptr, nullptr, nullptr));
            for (VARIANT& v : argv) VariantClear(&v);
        }
    }
    VariantClear(&application);
    if (background) background->Release();
    if (view) view->Release();
    if (browser) browser->Release();
    if (provider) provider->Release();
    if (desktop) desktop->Release();
    if (windows) windows->Release();
    if (SUCCEEDED(init)) CoUninitialize();
    return ok;
}

// 安裝包寫的「新增或移除程式」版號。只有用安裝包裝的才有這個機碼；沒有權限寫就算了。
inline bool setUninstallDisplayVersion(const std::wstring& version)
{
    if (version.empty() || version.size() > 32) return false;
    for (wchar_t c : version) {
        if (!((c >= L'0' && c <= L'9') || c == L'.')) return false;
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\VipleStreamClient",
                      0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return false;
    }
    const LSTATUS r = RegSetValueExW(key, L"DisplayVersion", 0, REG_SZ,
                                     reinterpret_cast<const BYTE*>(version.c_str()),
                                     DWORD((version.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

// ───────────────────────── 命令列 ─────────────────────────

struct ApplyArgs {
    DWORD appPid = 0;
    std::wstring zipPath;
    std::string sha256;
    std::wstring version;
    bool dropAdmin = false;       // 這個行程是提權啟動的：重開程式時要降回一般權限
    std::wstring timeoutMessage;  // 舊程式沒結束時的提示（介面語系，由啟動端傳入）
};

// 啟動端（Updater）用它組參數，套用行程用 parseApplyArgs 讀回來
inline std::wstring buildApplyParameters(const ApplyArgs& a)
{
    std::wstring sha;
    for (char c : a.sha256) sha.push_back(wchar_t(static_cast<unsigned char>(c)));
    return std::wstring(kApplyFlag)
        + L" --pid " + std::to_wstring(a.appPid)
        + L" --zip " + quoteArg(a.zipPath)
        + L" --sha256 " + quoteArg(sha)
        + L" --version " + quoteArg(a.version)
        + L" --drop-admin " + (a.dropAdmin ? L"1" : L"0")
        + L" --timeout-message " + quoteArg(a.timeoutMessage);
}

// argv[0] 是程式自己，argv[1] 必須是 --apply-update
inline bool parseApplyArgs(const std::vector<std::wstring>& argv, ApplyArgs* out)
{
    if (argv.size() < 2 || argv[1] != kApplyFlag) return false;
    bool havePid = false, haveZip = false, haveSha = false;
    for (size_t i = 2; i + 1 < argv.size(); i += 2) {
        const std::wstring& key = argv[i];
        const std::wstring& value = argv[i + 1];
        if (key == L"--pid") {
            wchar_t* end = nullptr;
            const unsigned long v = wcstoul(value.c_str(), &end, 10);
            if (value.empty() || *end != L'\0' || v == 0) return false;
            out->appPid = DWORD(v);
            havePid = true;
        }
        else if (key == L"--zip") {
            out->zipPath = value;
            haveZip = !value.empty();
        }
        else if (key == L"--sha256") {
            if (value.size() != 64) return false;
            out->sha256.clear();
            for (wchar_t c : value) {
                const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
                if (!hex) return false;
                out->sha256.push_back(char(c));
            }
            haveSha = true;
        }
        else if (key == L"--version") {
            out->version = value;
        }
        else if (key == L"--drop-admin") {
            out->dropAdmin = value == L"1";
        }
        else if (key == L"--timeout-message") {
            out->timeoutMessage = value;
        }
        else {
            return false;
        }
    }
    return havePid && haveZip && haveSha;
}

inline std::vector<std::wstring> commandLineArgs()
{
    std::vector<std::wstring> out;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 0; i < argc; i++) out.push_back(argv[i]);
        LocalFree(argv);
    }
    return out;
}

inline std::wstring modulePath()
{
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
    return n > 0 && n < buf.size() ? std::wstring(buf.data(), n) : std::wstring();
}

// §REVIEW-1215 R048：不修——套用行程照舊信任命令列給的 --zip（內容仍要對上 --sha256）。加「必須在本行程暫存目錄下」的驗證後，
// 用另一個管理員帳號提權、或 %TEMP% 是 8.3 短名時會驗不過，套用行程直接結束：client 已經關了、沒更新也不重開。
// 下載的 zip 與它的暫存資料夾（名字是我們取的才刪，而且只刪空的）
inline void dropDownload(const std::wstring& zipPath)
{
    DeleteFileW(zipPath.c_str());
    const std::wstring dir = parentPath(zipPath);
    if (leafName(dir).compare(0, 19, L"viplestream-update-") == 0) RemoveDirectoryW(dir.c_str());
}

// 回傳值：0＝已更新並重開；1＝沒更新（已還原、舊版重開）；2＝舊程式沒結束，沒有動；3＝參數錯誤
// waitMs、interactive 只有測試會改：正式路徑是 kWaitForAppMs、true。
// 要更新的永遠是這支 exe 所在的目錄，不從命令列收目錄。
inline int runApply(const ApplyArgs& args, const std::wstring& exePath, DWORD waitMs, bool interactive)
{
    const std::wstring installDir = parentPath(exePath);
    if (installDir.empty()) return 3;
    Log log(installDir);
    log.line("apply: waiting for process " + std::to_string(args.appPid) + ", target version " + narrow(args.version));

    if (!waitForProcessExit(args.appPid, waitMs)) {
        // 檔案還被用著時換檔會換到一半。放棄這一次，下次啟動會再通知。
        log.line("apply: the app did not exit in time; nothing was changed");
        if (interactive && !args.timeoutMessage.empty()) {
            MessageBoxW(nullptr, args.timeoutMessage.c_str(), L"VipleStream", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
        }
        dropDownload(args.zipPath);
        return 2;
    }

    cleanupLeftovers(installDir, &log, true);
    const DWORD self = GetCurrentProcessId();
    std::string detail;
    const ApplyResult result = applyUpdate(installDir, args.zipPath, args.sha256, self, &log, &detail);

    dropDownload(args.zipPath);

    if (result == ApplyResult::Ok) {
        if (!args.version.empty() && !setUninstallDisplayVersion(args.version)) {
            log.line("apply: DisplayVersion not updated (not installed by the setup program, or no permission)");
        }
        // 備份裡有這個行程自己的 exe 與 DLL，要等它結束才刪得掉：交給新版 exe
        if (!startProcess(exePath, std::wstring(kCleanupFlag) + L" " + std::to_wstring(self), installDir)) {
            log.line("apply: cleanup helper not started (error " + std::to_string(GetLastError()) + ")");
        }
    }

    const char* how = "app NOT restarted";
    if (args.dropAdmin && startViaExplorer(exePath, installDir)) {
        how = "app restarted through explorer";
    }
    else {
        if (args.dropAdmin) log.line("apply: explorer did not start the app; starting it directly");
        if (startProcess(exePath, std::wstring(), installDir)) how = "app restarted";
    }
    log.line(std::string("apply: result ") + toString(result) + ", " + how);
    return result == ApplyResult::Ok ? 0 : 1;
}

// --apply-update-cleanup <套用行程的 PID>
inline int runCleanup(const std::vector<std::wstring>& argv, const std::wstring& exePath, DWORD waitMs)
{
    const std::wstring installDir = parentPath(exePath);
    if (installDir.empty() || argv.size() < 3) return 3;
    wchar_t* end = nullptr;
    const unsigned long pid = wcstoul(argv[2].c_str(), &end, 10);
    if (*end != L'\0' || pid == 0) return 3;
    waitForProcessExit(DWORD(pid), waitMs);
    Log log(installDir);
    int remaining = 0;
    for (int attempt = 0; attempt < 10; attempt++) {
        Log* const report = attempt == 9 ? &log : nullptr;
        remaining = cleanupLeftovers(installDir, report) + removeRetiredFiles(installDir, report);
        if (remaining == 0) break;
        Sleep(500);
    }
    log.line("cleanup: " + std::string(remaining == 0 ? "old files removed" : "some old files are still in use"));
    return remaining == 0 ? 0 : 1;
}

// WinMain 一開始呼叫：這次啟動是不是更新用的兩種模式之一
inline bool isUpdateCommandLine(const std::vector<std::wstring>& argv)
{
    return argv.size() >= 2 && (argv[1] == kApplyFlag || argv[1] == kCleanupFlag);
}

inline int runFromCommandLine(const std::vector<std::wstring>& argv)
{
    const std::wstring exe = modulePath();
    if (exe.empty()) return 3;
    if (argv.size() >= 2 && argv[1] == kCleanupFlag) {
        return runCleanup(argv, exe, kWaitForApplyMs);
    }
    ApplyArgs args;
    if (!parseApplyArgs(argv, &args)) return 3;
    return runApply(args, exe, kWaitForAppMs, true);
}

}  // namespace UpdateApplyWin

#endif  // _WIN32
