// Windows client 自動更新的套用邏輯測試（app/backend/updateapply_win.h，§UPDATE-SELF）。
//
// header 只用 Win32 與標準函式庫，這支測試不連 Qt。建置與執行見同目錄的 run_tests.ps1。
//
// 同一支 exe 有幾種身分（照命令列與自己的檔名決定）：
//   沒有參數                       跑全部測試
//   --apply-update …／--apply-update-cleanup …   和產品的 WinMain 一樣分流到 runFromCommandLine()
//   --sleep <ms>                   什麼都不做、睡一下就結束（當「還沒關的舊程式」）
//   --fake-app <zip> <sha256> <ms> [admin]  扮演按下更新的程式：啟動套用行程，過 <ms> 毫秒才結束；
//                                  帶 admin 時告訴套用行程「你是提權的」（重開要經 explorer）
//   檔名是 VipleStream.exe 且沒有參數   扮演被重新開起來的程式：把旁邊的 marker.txt 抄到 relaunched.txt
// 最後一種讓整條流程（等待 → 換檔 → 清理 → 重開）可以用真的行程跑一遍，而不會開出真的 client。
//
// 選用參數（run_tests.ps1 會帶）：
//   --fixture <zip> <dir>   .NET 壓出來的 zip 與它的來源資料夾：解出來要逐檔相同
//   --real-zip <zip>        真的 client 安裝包：套用到空目錄與舊版目錄，每一筆 CRC 都要對
//   --explorer              連「經 explorer 啟動」也測（會請桌面的 explorer 開一個馬上結束的行程）

#include "../../app/backend/updateapply_win.h"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "inflate_vectors.inc"

using namespace UpdateApplyWin;

namespace {

int g_Checks = 0;
int g_Failures = 0;
const char* g_Case = "";

void check(bool ok, const char* expr, int line)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        std::printf("FAIL %s (line %d): %s\n", g_Case, line, expr);
        std::fflush(stdout);
    }
}

#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

void beginCase(const char* name)
{
    g_Case = name;
    std::printf("case %s\n", name);
    std::fflush(stdout);
}

typedef std::vector<uint8_t> Bytes;

Bytes bytesOf(const std::string& s)
{
    return Bytes(s.begin(), s.end());
}

bool writeFile(const std::wstring& path, const Bytes& data)
{
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    const bool ok = data.empty() || (WriteFile(h, data.data(), DWORD(data.size()), &done, nullptr) && done == data.size());
    CloseHandle(h);
    return ok;
}

bool readFile(const std::wstring& path, Bytes* out)
{
    out->clear();
    const HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    out->resize(size_t(sz.QuadPart));
    size_t done = 0;
    bool ok = true;
    while (done < out->size()) {
        DWORD got = 0;
        const DWORD want = DWORD((out->size() - done) > (1u << 24) ? (1u << 24) : (out->size() - done));
        if (!ReadFile(h, out->data() + done, want, &got, nullptr) || got == 0) {
            ok = false;
            break;
        }
        done += got;
    }
    CloseHandle(h);
    return ok;
}

std::string textOf(const std::wstring& path)
{
    Bytes b;
    if (!readFile(path, &b)) return "<missing>";
    return std::string(b.begin(), b.end());
}

// 目錄內容快照：相對路徑 → 「大小:crc32」。更新失敗後拿來確認每個檔都和之前一樣。
void snapshot(const std::wstring& root, const std::wstring& rel, std::map<std::wstring, std::string>* out)
{
    WIN32_FIND_DATAW fd;
    const std::wstring dir = rel.empty() ? root : joinPath(root, rel);
    const HANDLE h = FindFirstFileW(joinPath(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        if (name == kLogName) continue;  // 更新紀錄每次都會長
        const std::wstring childRel = rel.empty() ? name : rel + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            (*out)[childRel] = "<dir>";
            snapshot(root, childRel, out);
        }
        else {
            Bytes b;
            readFile(joinPath(root, childRel), &b);
            (*out)[childRel] = std::to_string(b.size()) + ":" + std::to_string(crc32Update(0, b.data(), b.size()));
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

std::map<std::wstring, std::string> snapshot(const std::wstring& root)
{
    std::map<std::wstring, std::string> m;
    snapshot(root, std::wstring(), &m);
    return m;
}

bool hasLeftovers(const std::wstring& dir)
{
    for (const auto& kv : snapshot(dir)) {
        if (kv.first.compare(0, wcslen(kStagePrefix), kStagePrefix) == 0) return true;
        if (kv.first.compare(0, wcslen(kBackupPrefix), kBackupPrefix) == 0) return true;
    }
    return false;
}

// ── 只會「不壓縮」的 zip 產生器。欄位可以故意寫錯，用來測各種拒絕條件。

struct TestEntry {
    std::string name;
    Bytes data;
    uint16_t flags = 0;
    uint16_t method = 0;
    bool badCrc = false;
    Bytes rawData;        // method 8 時放 raw deflate
    uint32_t rawSize = 0; // method 8 時的原始大小
    uint32_t rawCrc = 0;
};

void put16(Bytes* b, uint16_t v)
{
    b->push_back(uint8_t(v & 0xFF));
    b->push_back(uint8_t(v >> 8));
}

void put32(Bytes* b, uint32_t v)
{
    put16(b, uint16_t(v & 0xFFFF));
    put16(b, uint16_t(v >> 16));
}

Bytes makeZip(const std::vector<TestEntry>& entries, bool zip64Marker = false)
{
    Bytes out, cd;
    for (const TestEntry& e : entries) {
        const bool deflated = e.method == 8;
        const Bytes& payload = deflated ? e.rawData : e.data;
        uint32_t crc = deflated ? e.rawCrc : crc32Update(0, e.data.data(), e.data.size());
        if (e.badCrc) crc ^= 0x5A5A5A5Au;
        const uint32_t usize = deflated ? e.rawSize : uint32_t(e.data.size());
        const uint32_t offset = uint32_t(out.size());
        put32(&out, 0x04034b50u);
        put16(&out, 20);
        put16(&out, e.flags);
        put16(&out, e.method);
        put16(&out, 0);
        put16(&out, 0x5a21);
        put32(&out, crc);
        put32(&out, uint32_t(payload.size()));
        put32(&out, usize);
        put16(&out, uint16_t(e.name.size()));
        put16(&out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), payload.begin(), payload.end());

        put32(&cd, 0x02014b50u);
        put16(&cd, 20);
        put16(&cd, 20);
        put16(&cd, e.flags);
        put16(&cd, e.method);
        put16(&cd, 0);
        put16(&cd, 0x5a21);
        put32(&cd, crc);
        put32(&cd, uint32_t(payload.size()));
        put32(&cd, usize);
        put16(&cd, uint16_t(e.name.size()));
        put16(&cd, 0);
        put16(&cd, 0);
        put16(&cd, 0);
        put16(&cd, 0);
        put32(&cd, 0);
        put32(&cd, offset);
        cd.insert(cd.end(), e.name.begin(), e.name.end());
    }
    const uint32_t cdOffset = uint32_t(out.size());
    out.insert(out.end(), cd.begin(), cd.end());
    put32(&out, 0x06054b50u);
    put16(&out, 0);
    put16(&out, 0);
    put16(&out, zip64Marker ? uint16_t(0xFFFF) : uint16_t(entries.size()));
    put16(&out, zip64Marker ? uint16_t(0xFFFF) : uint16_t(entries.size()));
    put32(&out, uint32_t(cd.size()));
    put32(&out, cdOffset);
    put16(&out, 0);
    return out;
}

TestEntry file(const std::string& name, const std::string& text)
{
    TestEntry e;
    e.name = name;
    e.data = bytesOf(text);
    return e;
}

TestEntry dirEntry(const std::string& name)
{
    TestEntry e;
    e.name = name;
    return e;
}

std::string shaOf(const std::wstring& path)
{
    std::string hex;
    sha256File(path, &hex);
    return hex;
}

struct CollectSink : ByteSink {
    Bytes data;
    size_t limit = SIZE_MAX;
    bool write(const uint8_t* p, size_t len) override
    {
        if (data.size() + len > limit) return false;
        data.insert(data.end(), p, p + len);
        return true;
    }
};

// 啟動自己（或複本）並回傳行程控制代碼
HANDLE spawn(const std::wstring& exe, const std::wstring& args, DWORD* pidOut = nullptr)
{
    std::wstring cmd = quoteArg(exe) + L" " + args;
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return nullptr;
    }
    CloseHandle(pi.hThread);
    if (pidOut) *pidOut = pi.dwProcessId;
    return pi.hProcess;
}

bool waitForFile(const std::wstring& path, DWORD timeoutMs)
{
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeoutMs) {
        if (fileExists(path)) return true;
        Sleep(100);
    }
    return fileExists(path);
}

bool waitUntilNoLeftovers(const std::wstring& dir, DWORD timeoutMs)
{
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < timeoutMs) {
        if (!hasLeftovers(dir)) return true;
        Sleep(200);
    }
    return !hasLeftovers(dir);
}

std::wstring g_Work;   // 這次測試的暫存根目錄
std::wstring g_Self;   // 這支測試程式

std::wstring freshDir(const wchar_t* name)
{
    const std::wstring d = joinPath(g_Work, name);
    removeTree(d);
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

// 一個「已安裝的舊版」：幾個檔＋一個子資料夾
void makeOldInstall(const std::wstring& dir)
{
    writeFile(joinPath(dir, L"marker.txt"), bytesOf("old"));
    writeFile(joinPath(dir, L"a.dll"), bytesOf("old a"));
    writeFile(joinPath(dir, L"keep.cfg"), bytesOf("user data that the package does not ship"));
    CreateDirectoryW(joinPath(dir, L"qml").c_str(), nullptr);
    writeFile(joinPath(dir, L"qml\\main.qml"), bytesOf("old qml"));
}

std::vector<TestEntry> newPackage()
{
    std::vector<TestEntry> z;
    z.push_back(file("a.dll", "new a"));
    z.push_back(file("marker.txt", "new"));
    z.push_back(dirEntry("qml/"));
    z.push_back(file("qml/main.qml", "new qml"));
    z.push_back(dirEntry("plugins/"));
    z.push_back(file("plugins/added.dll", "brand new file"));
    z.push_back(file("zz_last.dat", "last one"));
    return z;
}

// ───────────────────────── 測試 ─────────────────────────

void testInflate()
{
    beginCase("inflate: dynamic, fixed, stored blocks and far matches");
    struct V {
        const unsigned char* data;
        size_t len;
        unsigned size;
        unsigned crc;
    };
    const V vectors[] = {
        {kDynamic, sizeof(kDynamic), kDynamicSize, kDynamicCrc},
        {kFixed, sizeof(kFixed), kFixedSize, kFixedCrc},
        {kStored, sizeof(kStored), kStoredSize, kStoredCrc},
        {kFar, sizeof(kFar), kFarSize, kFarCrc},
    };
    for (const V& v : vectors) {
        CollectSink sink;
        Inflater inflater(v.data, v.len, &sink);
        CHECK(inflater.run() == 0);
        CHECK(sink.data.size() == v.size);
        CHECK(crc32Update(0, sink.data.data(), sink.data.size()) == v.crc);
    }

    beginCase("inflate: truncated and corrupted input is an error, never a crash");
    for (size_t cut = 0; cut < sizeof(kDynamic); cut += 7) {
        CollectSink sink;
        Inflater inflater(kDynamic, cut, &sink);
        CHECK(inflater.run() != 0);
    }
    int accepted = 0;
    for (size_t i = 0; i < sizeof(kDynamic); i++) {
        Bytes bad(kDynamic, kDynamic + sizeof(kDynamic));
        bad[i] ^= 0x55;
        CollectSink sink;
        sink.limit = 1 << 20;
        Inflater inflater(bad.data(), bad.size(), &sink);
        if (inflater.run() == 0 && sink.data.size() == kDynamicSize
                && crc32Update(0, sink.data.data(), sink.data.size()) == kDynamicCrc) {
            accepted++;
        }
    }
    CHECK(accepted == 0);  // 改過的資料不可能還得到原本的內容

    beginCase("inflate: a distance before the start of the output is rejected");
    {
        // 固定區塊：長度 3、距離 1，但前面還沒有任何輸出
        const unsigned char bad[] = {0x03 | 0x00, 0x02, 0x00};  // BFINAL=1, BTYPE=01, 符號 257, 距離碼 0
        CollectSink sink;
        Inflater inflater(bad, sizeof(bad), &sink);
        CHECK(inflater.run() != 0);
    }

    beginCase("inflate: output larger than the sink allows stops");
    {
        CollectSink sink;
        sink.limit = 100;
        Inflater inflater(kDynamic, sizeof(kDynamic), &sink);
        CHECK(inflater.run() != 0);
    }
}

void testHashes()
{
    beginCase("sha256 and crc32 known answers");
    const std::wstring p = joinPath(g_Work, L"abc.txt");
    writeFile(p, bytesOf("abc"));
    CHECK(shaOf(p) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    writeFile(p, Bytes());
    CHECK(shaOf(p) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const Bytes digits = bytesOf("123456789");
    CHECK(crc32Update(0, digits.data(), digits.size()) == 0xCBF43926u);
    CHECK(sameHex("ABCDEF01", "abcdef01"));
    CHECK(!sameHex("abcdef01", "abcdef02"));
    CHECK(!sameHex("abc", "abcd"));
    std::string hex;
    CHECK(!sha256File(joinPath(g_Work, L"does-not-exist"), &hex));
}

void testQuoting()
{
    beginCase("command line: quoting survives CommandLineToArgvW");
    const std::wstring samples[] = {
        L"plain", L"", L"with space", L"C:\\Program Files\\VipleStream\\x.zip", L"trailing\\",
        L"trailing space\\", L"quote\"inside", L"back\\\"slash quote", L"\\\\server\\share\\a b\\",
        L"\x66F4\x65B0\x6C92\x6709\x5B89\x88DD", L"a\\\\b", L"\"", L"it's 100% $env:TEMP `x`",
    };
    std::wstring cmd = L"prog.exe";
    for (const std::wstring& s : samples) cmd += L" " + quoteArg(s);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
    CHECK(argv != nullptr);
    CHECK(argc == int(sizeof(samples) / sizeof(samples[0])) + 1);
    for (int i = 1; argv && i < argc; i++) {
        CHECK(samples[i - 1] == argv[i]);
    }
    if (argv) LocalFree(argv);

    beginCase("command line: apply parameters round trip");
    ApplyArgs in;
    in.appPid = 4242;
    in.zipPath = L"C:\\Users\\some one\\AppData\\Local\\Temp\\viplestream-update-Ab12\\VipleStream-Client-9.9.9-windows-x64.zip";
    in.sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789ABCDEF";
    in.version = L"9.9.9";
    in.dropAdmin = true;
    in.timeoutMessage = L"\x66F4\x65B0 \"not\" installed\\";
    const std::wstring full = L"\"C:\\x y\\VipleStream.exe\" " + buildApplyParameters(in);
    argv = CommandLineToArgvW(full.c_str(), &argc);
    std::vector<std::wstring> args;
    for (int i = 0; argv && i < argc; i++) args.push_back(argv[i]);
    if (argv) LocalFree(argv);
    CHECK(isUpdateCommandLine(args));
    ApplyArgs out;
    CHECK(parseApplyArgs(args, &out));
    CHECK(out.appPid == in.appPid);
    CHECK(out.zipPath == in.zipPath);
    CHECK(out.sha256 == in.sha256);
    CHECK(out.version == in.version);
    CHECK(out.dropAdmin == in.dropAdmin);
    CHECK(out.timeoutMessage == in.timeoutMessage);

    beginCase("command line: incomplete or odd parameters are refused");
    ApplyArgs tmp;
    CHECK(!parseApplyArgs({L"x.exe"}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update"}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12"}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"0", L"--zip", L"a.zip", L"--sha256", std::wstring(64, L'a')}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12x", L"--zip", L"a.zip", L"--sha256", std::wstring(64, L'a')}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12", L"--zip", L"a.zip", L"--sha256", std::wstring(63, L'a')}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12", L"--zip", L"a.zip", L"--sha256", std::wstring(64, L'g')}, &tmp));
    CHECK(!parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12", L"--zip", L"a.zip", L"--sha256", std::wstring(64, L'a'), L"--install-dir", L"C:\\Windows"}, &tmp));
    CHECK(parseApplyArgs({L"x.exe", L"--apply-update", L"--pid", L"12", L"--zip", L"a.zip", L"--sha256", std::wstring(64, L'a')}, &tmp));
    CHECK(!isUpdateCommandLine({L"x.exe"}));
    CHECK(!isUpdateCommandLine({L"x.exe", L"stream", L"--apply-update"}));
    CHECK(isUpdateCommandLine({L"x.exe", L"--apply-update-cleanup", L"1"}));
}

void testEntryNames()
{
    beginCase("zip entry names: what is allowed and what is not");
    std::wstring rel;
    bool isDir = false;
    CHECK(sanitizeEntryName("VipleStream.exe", &rel, &isDir) && rel == L"VipleStream.exe" && !isDir);
    CHECK(sanitizeEntryName("qml/QtQuick/Controls/qmldir", &rel, &isDir) && rel == L"qml\\QtQuick\\Controls\\qmldir");
    CHECK(sanitizeEntryName("platforms/", &rel, &isDir) && rel == L"platforms" && isDir);
    CHECK(sanitizeEntryName("a\\b.dll", &rel, &isDir) && rel == L"a\\b.dll");
    CHECK(sanitizeEntryName("subdir-v1.0/sample.param", &rel, &isDir));
    CHECK(sanitizeEntryName("\xE6\x96\xB0.txt", &rel, &isDir) && rel == L"\x65B0.txt");
    const char* bad[] = {
        "", "/", "../evil.dll", "a/../../evil.dll", "..\\evil.dll", "a/..", "./a", "a//b",
        "/abs.dll", "\\abs.dll", "C:/Windows/x.dll", "C:x.dll", "a/b:stream", "\\\\server\\share\\x",
        "a/con", "NUL", "nul.txt", "com1", "LPT9.dat", "a/b.", "a /b", "trail ", "a\tb", "a*b", "a?b",
        "a<b", "a|b", "a\"b", "\xFF\xFE.dll", "..", ".",
    };
    for (const char* name : bad) {
        const bool ok = sanitizeEntryName(name, &rel, &isDir);
        if (ok) std::printf("  accepted: [%s]\n", name);
        CHECK(!ok);
    }
    // 名稱中間有 NUL（C 字串比對會看不到後半）
    CHECK(!sanitizeEntryName(std::string("a.dll\0/../x", 11), &rel, &isDir));
}

void testApplyBasic()
{
    beginCase("apply: replaces files, adds new ones, keeps files the package does not ship");
    const std::wstring dir = freshDir(L"basic");
    makeOldInstall(dir);
    const std::wstring zip = joinPath(g_Work, L"basic.zip");
    writeFile(zip, makeZip(newPackage()));
    std::string detail;
    Log log(dir);
    const ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 111, &log, &detail);
    CHECK(r == ApplyResult::Ok);
    CHECK(textOf(joinPath(dir, L"marker.txt")) == "new");
    CHECK(textOf(joinPath(dir, L"a.dll")) == "new a");
    CHECK(textOf(joinPath(dir, L"qml\\main.qml")) == "new qml");
    CHECK(textOf(joinPath(dir, L"plugins\\added.dll")) == "brand new file");
    CHECK(textOf(joinPath(dir, L"zz_last.dat")) == "last one");
    CHECK(textOf(joinPath(dir, L"keep.cfg")) == "user data that the package does not ship");
    // 舊檔在備份資料夾，暫存資料夾與 zip 副本已經收掉
    const WorkPaths w = workPaths(dir, 111);
    CHECK(textOf(joinPath(w.backup, L"marker.txt")) == "old");
    CHECK(textOf(joinPath(w.backup, L"qml\\main.qml")) == "old qml");
    CHECK(!fileExists(w.stage));
    CHECK(!fileExists(w.zipCopy));
    CHECK(fileExists(zip));  // 原本的下載檔由 runApply 刪，不是 applyUpdate
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
    CHECK(!hasLeftovers(dir));

    beginCase("apply: a package made of deflated entries");
    {
        const std::wstring d2 = freshDir(L"deflated");
        std::vector<TestEntry> z;
        TestEntry e;
        e.name = "text.txt";
        e.method = 8;
        e.rawData.assign(kDynamic, kDynamic + sizeof(kDynamic));
        e.rawSize = kDynamicSize;
        e.rawCrc = kDynamicCrc;
        z.push_back(e);
        e.name = "far.bin";
        e.rawData.assign(kFar, kFar + sizeof(kFar));
        e.rawSize = kFarSize;
        e.rawCrc = kFarCrc;
        z.push_back(e);
        const std::wstring zp = joinPath(g_Work, L"deflated.zip");
        writeFile(zp, makeZip(z));
        CHECK(applyUpdate(d2, zp, shaOf(zp), 5, nullptr, &detail) == ApplyResult::Ok);
        Bytes got;
        CHECK(readFile(joinPath(d2, L"far.bin"), &got) && got.size() == kFarSize
              && crc32Update(0, got.data(), got.size()) == kFarCrc);
        CHECK(readFile(joinPath(d2, L"text.txt"), &got) && got.size() == kDynamicSize);
    }
}

void expectRejected(const char* name, const std::vector<TestEntry>& entries, ApplyResult expected,
                    bool zip64 = false, bool wrongHash = false)
{
    beginCase(name);
    const std::wstring dir = freshDir(L"reject");
    makeOldInstall(dir);
    const std::wstring outside = joinPath(g_Work, L"evil.dll");
    DeleteFileW(outside.c_str());
    const auto before = snapshot(dir);
    const std::wstring zip = joinPath(g_Work, L"reject.zip");
    writeFile(zip, makeZip(entries, zip64));
    std::string sha = shaOf(zip);
    if (wrongHash) sha[0] = sha[0] == '0' ? '1' : '0';
    std::string detail;
    const ApplyResult r = applyUpdate(dir, zip, sha, 222, nullptr, &detail);
    if (r != expected) std::printf("  got %s (%s)\n", toString(r), detail.c_str());
    CHECK(r == expected);
    CHECK(snapshot(dir) == before);     // 安裝目錄一個位元組都沒變，也沒有留下暫存
    CHECK(!fileExists(outside));
}

void testApplyRejects()
{
    {
        std::vector<TestEntry> z = newPackage();
        expectRejected("apply: sha256 mismatch leaves the install untouched", z, ApplyResult::HashMismatch, false, true);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z.push_back(file("../evil.dll", "escaped"));
        expectRejected("apply: an entry that climbs out of the directory rejects the whole package", z, ApplyResult::BadZip);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z.push_back(file("plugins/../../evil.dll", "escaped"));
        expectRejected("apply: dot-dot in the middle of a path", z, ApplyResult::BadZip);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z.push_back(file("C:/evil.dll", "absolute"));
        expectRejected("apply: an absolute path", z, ApplyResult::BadZip);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z[1].flags = 1;
        expectRejected("apply: an encrypted entry", z, ApplyResult::BadZip);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z[0].method = 14;  // LZMA
        expectRejected("apply: an unsupported compression method", z, ApplyResult::BadZip);
    }
    {
        expectRejected("apply: zip64 markers", newPackage(), ApplyResult::BadZip, true);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z[3].badCrc = true;
        expectRejected("apply: a CRC error in one entry (found while staging, before any file is swapped)", z,
                       ApplyResult::ExtractFailed);
    }
    {
        std::vector<TestEntry> z = newPackage();
        z.push_back(file("A.DLL", "same name, different case"));
        expectRejected("apply: two entries that are the same file on Windows", z, ApplyResult::ExtractFailed);
    }
    {
        // deflate 資料宣告的大小比實際小：不可以寫超過
        std::vector<TestEntry> z = newPackage();
        TestEntry e;
        e.name = "bomb.bin";
        e.method = 8;
        e.rawData.assign(kFar, kFar + sizeof(kFar));
        e.rawSize = 100;
        e.rawCrc = kFarCrc;
        z.push_back(e);
        expectRejected("apply: an entry that inflates past its declared size", z, ApplyResult::ExtractFailed);
    }
    {
        beginCase("apply: garbage and truncated files");
        const std::wstring dir = freshDir(L"garbage");
        makeOldInstall(dir);
        const auto before = snapshot(dir);
        const std::wstring zip = joinPath(g_Work, L"garbage.zip");
        std::string detail;
        writeFile(zip, bytesOf("this is not a zip file at all, just some text that is long enough"));
        CHECK(applyUpdate(dir, zip, shaOf(zip), 1, nullptr, &detail) == ApplyResult::BadZip);
        Bytes good = makeZip(newPackage());
        for (size_t cut : {size_t(0), size_t(10), good.size() / 2, good.size() - 1}) {
            writeFile(zip, Bytes(good.begin(), good.begin() + cut));
            const ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 1, nullptr, &detail);
            CHECK(r == ApplyResult::BadZip || r == ApplyResult::ExtractFailed);
            CHECK(snapshot(dir) == before);
        }
        CHECK(applyUpdate(dir, joinPath(g_Work, L"missing.zip"), std::string(64, '0'), 1, nullptr, &detail)
              == ApplyResult::CopyFailed);
        CHECK(snapshot(dir) == before);
    }
}

void testRollback()
{
    beginCase("apply: a file that cannot be moved rolls everything back");
    const std::wstring dir = freshDir(L"rollback");
    makeOldInstall(dir);
    writeFile(joinPath(dir, L"zz_last.dat"), bytesOf("old last, held open by someone"));
    const auto before = snapshot(dir);
    const std::wstring zip = joinPath(g_Work, L"rollback.zip");
    writeFile(zip, makeZip(newPackage()));
    // 別的程式獨占開著最後一個檔（不給改名）：前面幾個已經換上新檔之後才會失敗
    const HANDLE held = CreateFileW(joinPath(dir, L"zz_last.dat").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(held != INVALID_HANDLE_VALUE);
    std::string detail;
    Log log(dir);
    const ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 333, &log, &detail);
    CloseHandle(held);
    if (r != ApplyResult::RolledBack) std::printf("  got %s (%s)\n", toString(r), detail.c_str());
    CHECK(r == ApplyResult::RolledBack);
    CHECK(detail.find("zz_last.dat") != std::string::npos);
    const auto after = snapshot(dir);
    if (after != before) {
        for (const auto& kv : after) {
            if (!before.count(kv.first) || before.at(kv.first) != kv.second) std::printf("  differs: %ls\n", kv.first.c_str());
        }
    }
    CHECK(after == before);  // 內容相同、沒有多出來的檔（plugins 資料夾是空的也不行）
    CHECK(textOf(joinPath(dir, L"marker.txt")) == "old");

    beginCase("apply: after the lock is gone the same package installs");
    CHECK(applyUpdate(dir, zip, shaOf(zip), 334, &log, &detail) == ApplyResult::Ok);
    CHECK(textOf(joinPath(dir, L"zz_last.dat")) == "last one");
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
}

// §REVIEW-1223 R9-L1：換檔中途被中斷的備份，要留到下一次更新裝成功
void testInterruptedBackup()
{
    beginCase("apply: files of an interrupted update are kept until the next one succeeds");
    const std::wstring dir = freshDir(L"interrupted");
    makeOldInstall(dir);
    const std::wstring dead = joinPath(dir, std::wstring(kBackupPrefix) + L"4242");
    const std::wstring finished = joinPath(dir, std::wstring(kBackupPrefix) + L"4243");
    CHECK(CreateDirectoryW(dead.c_str(), nullptr) && CreateDirectoryW(finished.c_str(), nullptr));
    writeFile(joinPath(dead, kIncompleteName), Bytes());
    writeFile(joinPath(dead, L"a.dll"), bytesOf("the only good copy"));
    writeFile(joinPath(finished, L"a.dll"), bytesOf("leftover of a finished update"));
    CHECK(cleanupLeftovers(dir, nullptr, true) == 0);
    CHECK(textOf(joinPath(dead, L"a.dll")) == "the only good copy");
    CHECK(!isDirectory(finished));

    const std::wstring zip = joinPath(g_Work, L"interrupted.zip");
    writeFile(zip, makeZip(newPackage()));
    std::string detail;
    CHECK(applyUpdate(dir, zip, shaOf(zip), 555, nullptr, &detail) == ApplyResult::Ok);
    CHECK(!fileExists(joinPath(workPaths(dir, 555).backup, kIncompleteName)));  // 做完的那一次沒有標記
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
    CHECK(!hasLeftovers(dir));
}

// 以前附過的檔案：換檔時不動（還可能要還原），成功後的清理行程才刪；使用者自己的檔案留著
void testRetiredFiles()
{
    beginCase("cleanup: files that are no longer shipped are removed");
    const std::wstring dir = freshDir(L"retired");
    makeOldInstall(dir);
    for (const wchar_t* name : kRetiredFiles) writeFile(joinPath(dir, name), bytesOf("old"));
    writeFile(joinPath(dir, L"qml\\NvOFFRUC.dll"), bytesOf("not ours"));
    const std::wstring zip = joinPath(g_Work, L"retired.zip");
    writeFile(zip, makeZip(newPackage()));
    std::string detail;
    CHECK(applyUpdate(dir, zip, shaOf(zip), 604, nullptr, &detail) == ApplyResult::Ok);
    for (const wchar_t* name : kRetiredFiles) CHECK(fileExists(joinPath(dir, name)));
    // PID 不存在＝套用行程已經結束
    CHECK(runCleanup({L"x", kCleanupFlag, L"4000000001"}, joinPath(dir, L"VipleStream.exe"), 1000) == 0);
    for (const wchar_t* name : kRetiredFiles) CHECK(!fileExists(joinPath(dir, name)));
    CHECK(fileExists(joinPath(dir, L"keep.cfg")));
    CHECK(fileExists(joinPath(dir, L"a.dll")));
    CHECK(fileExists(joinPath(dir, L"qml\\NvOFFRUC.dll")));
}

// §REVIEW-1223 R9-M2：更新後的檔案清單
void testFileList()
{
    beginCase("apply: files added by an update are recorded for the uninstaller");
    const auto utf16 = [](const std::wstring& s) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
        return Bytes(p, p + s.size() * sizeof(wchar_t));
    };
    const std::wstring dir = freshDir(L"filelist");
    const std::wstring list = joinPath(dir, kFileListName);
    makeOldInstall(dir);
    const std::wstring zip = joinPath(g_Work, L"filelist.zip");
    writeFile(zip, makeZip(newPackage()));
    std::string detail;
    // 不是安裝程式裝的：不產生清單
    CHECK(applyUpdate(dir, zip, shaOf(zip), 601, nullptr, &detail) == ApplyResult::Ok);
    CHECK(!fileExists(list));
    // 安裝程式裝的：原有的行（含新版沒有的檔、最後一行沒有換行）留著，新檔補上，已經有的不重複（不分大小寫）
    writeFile(joinPath(dir, kUninstallerName), bytesOf("x"));
    writeFile(list, utf16(L"only_in_old.dll\r\nA.DLL"));
    CHECK(applyUpdate(dir, zip, shaOf(zip), 602, nullptr, &detail) == ApplyResult::Ok);
    Bytes raw;
    CHECK(readFile(list, &raw) && raw.size() % sizeof(wchar_t) == 0);
    const std::wstring text(reinterpret_cast<const wchar_t*>(raw.data()), raw.size() / sizeof(wchar_t));
    CHECK(text.compare(0, 24, L"only_in_old.dll\r\nA.DLL\r\n") == 0);
    CHECK(text.find(L"\r\nplugins\\added.dll\r\n") != std::wstring::npos);
    CHECK(text.find(L"\r\na.dll\r\n") == std::wstring::npos);
    // 同一包再裝一次：清單不變
    CHECK(applyUpdate(dir, zip, shaOf(zip), 603, nullptr, &detail) == ApplyResult::Ok);
    Bytes again;
    CHECK(readFile(list, &again) && again == raw);
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
}

void testRunningImage()
{
    beginCase("apply: a running exe is moved aside and replaced");
    const std::wstring dir = freshDir(L"running");
    makeOldInstall(dir);
    const std::wstring exe = joinPath(dir, L"app.exe");
    CHECK(CopyFileW(g_Self.c_str(), exe.c_str(), FALSE));
    const HANDLE child = spawn(exe, L"--sleep 4000");
    CHECK(child != nullptr);
    Sleep(300);
    // 直接覆蓋會失敗（這就是為什麼要先改名）
    CHECK(!writeFile(exe, bytesOf("overwrite attempt")));

    std::vector<TestEntry> z = newPackage();
    z.push_back(file("app.exe", "pretend this is the new exe"));
    const std::wstring zip = joinPath(g_Work, L"running.zip");
    writeFile(zip, makeZip(z));
    std::string detail;
    const ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 444, nullptr, &detail);
    if (r != ApplyResult::Ok) std::printf("  got %s (%s)\n", toString(r), detail.c_str());
    CHECK(r == ApplyResult::Ok);
    CHECK(textOf(exe) == "pretend this is the new exe");
    CHECK(WaitForSingleObject(child, 0) == WAIT_TIMEOUT);  // 舊的那個行程還活著，沒被影響
    // 它還在跑的時候備份刪不乾淨；結束之後就可以
    CHECK(cleanupLeftovers(dir, nullptr) > 0);
    CHECK(textOf(exe) == "pretend this is the new exe");
    WaitForSingleObject(child, 10000);
    CloseHandle(child);
    Sleep(200);
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
    CHECK(!hasLeftovers(dir));
}

// 正式路徑等舊程式的上限是 90 秒（runFromCommandLine 傳 kWaitForAppMs；測試為了不等那麼久，另外傳短的 waitMs）。
// 改這個數字要連同 updater.cpp 的說明、Linux 的 helper（同樣 90 秒）、docs/TODO.md 一起看。
static_assert(kWaitForAppMs == 90u * 1000u, "the apply process waits up to 90 seconds for the old app");

void testWait()
{
    beginCase("wait: only a process that is known to be gone counts as gone");
    // OpenProcess 失敗：沒有這個 PID＝已經結束；沒有權限或其他錯誤＝當成還在（不更新）
    CHECK(processGone(false, ERROR_INVALID_PARAMETER, 0));
    CHECK(!processGone(false, ERROR_ACCESS_DENIED, 0));
    CHECK(!processGone(false, ERROR_NOT_ENOUGH_MEMORY, 0));
    CHECK(!processGone(false, ERROR_SUCCESS, 0));
    CHECK(!processGone(false, ERROR_ACCESS_DENIED, WAIT_OBJECT_0));  // 沒開成時不看等待結果
    // 開得起來：只有 WAIT_OBJECT_0 算結束
    CHECK(processGone(true, 0, WAIT_OBJECT_0));
    CHECK(!processGone(true, 0, WAIT_TIMEOUT));
    CHECK(!processGone(true, 0, WAIT_FAILED));
    CHECK(!processGone(true, 0, WAIT_ABANDONED));
    CHECK(!processGone(true, ERROR_INVALID_PARAMETER, WAIT_TIMEOUT));  // 開成時不看錯誤碼
    // System 行程（PID 4）一定在：一般權限開不了（拒絕存取）、提權時開得了但不會結束，兩種都要回報「還在」
    CHECK(!waitForProcessExit(4, 0));

    beginCase("wait: a process that is still running is reported as running");
    DWORD pid = 0;
    const HANDLE child = spawn(g_Self, L"--sleep 3000", &pid);
    CHECK(child != nullptr);
    DWORD t0 = GetTickCount();
    CHECK(!waitForProcessExit(pid, 500));
    const DWORD waited = GetTickCount() - t0;
    CHECK(waited >= 400 && waited < 2500);
    CHECK(waitForProcessExit(pid, 10000));
    CloseHandle(child);
    beginCase("wait: a process that is already gone");
    t0 = GetTickCount();
    CHECK(waitForProcessExit(pid, 5000));
    CHECK(GetTickCount() - t0 < 1000);

    beginCase("runApply: the old app does not exit in time -> nothing is touched, exit code 2");
    const std::wstring dir = freshDir(L"timeout");
    makeOldInstall(dir);
    const std::wstring exe = joinPath(dir, L"VipleStream.exe");
    CHECK(CopyFileW(g_Self.c_str(), exe.c_str(), FALSE));
    // 以前的更新留下來的暫存與備份：逾時的這一次連它們都不可以動（清理要等確定舊程式不在之後）
    const WorkPaths stale = workPaths(dir, 777);
    CreateDirectoryW(stale.stage.c_str(), nullptr);
    writeFile(joinPath(stale.stage, L"half.dll"), bytesOf("staged by an earlier run"));
    writeFile(stale.zipCopy, bytesOf("zip copy of an earlier run"));
    CreateDirectoryW(stale.backup.c_str(), nullptr);
    writeFile(joinPath(stale.backup, L"a.dll"), bytesOf("backup of an earlier run"));
    const auto before = snapshot(dir);
    CHECK(before.size() == 11);  // 舊版 5 項＋exe＋留下來的 5 項（兩個資料夾、三個檔）
    const std::wstring dl = freshDir(L"viplestream-update-T1");
    const std::wstring zip = joinPath(dl, L"pkg.zip");
    writeFile(zip, makeZip(newPackage()));
    const HANDLE app = spawn(g_Self, L"--sleep 4000", &pid);
    ApplyArgs args;
    args.appPid = pid;
    args.zipPath = zip;
    args.sha256 = shaOf(zip);
    args.version = L"9.9.9";
    args.timeoutMessage = L"not shown in tests";
    // exePath 指向 dir 裡的複本：runApply 只認「這支 exe 所在的目錄」。waitMs 縮短、不跳視窗。
    const int rc = runApply(args, exe, 1000, false);
    CHECK(rc == 2);
    CHECK(snapshot(dir) == before);
    CHECK(!fileExists(joinPath(dir, L"relaunched.txt")));  // 沒有重開（原本的還在跑）
    CHECK(!fileExists(zip));                               // 下載檔收掉
    CHECK(!fileExists(dl));
    CHECK(WaitForSingleObject(app, 0) == WAIT_TIMEOUT);
    // 這一次沒有建立自己的暫存、zip 副本、備份（名字帶套用行程的 PID）
    const WorkPaths mine = workPaths(dir, GetCurrentProcessId());
    CHECK(!fileExists(mine.stage) && !fileExists(mine.zipCopy) && !fileExists(mine.backup));
    CHECK(textOf(joinPath(stale.backup, L"a.dll")) == "backup of an earlier run");
    // 紀錄：只有「等待」與「逾時、沒有動」兩行，沒有走到清理與套用
    const std::string timeoutLog = textOf(joinPath(dir, kLogName));
    CHECK(timeoutLog.find("[VIPLE-UPDATE] apply: waiting for process " + std::to_string(pid)) != std::string::npos);
    CHECK(timeoutLog.find("did not exit in time; nothing was changed") != std::string::npos);
    CHECK(timeoutLog.find("apply: result") == std::string::npos);
    CHECK(timeoutLog.find("leftover") == std::string::npos);
    CHECK(timeoutLog.find("update applied") == std::string::npos);
    WaitForSingleObject(app, 10000);
    CloseHandle(app);
    CHECK(textOf(joinPath(dir, kLogName)).find("did not exit in time") != std::string::npos);

    beginCase("runApply: after a timed-out attempt the next attempt applies normally and clears the leftovers");
    // 舊程式已經結束。逾時那次沒有留下會擋住下一次的東西：重新下載後照常套用，以前留下來的暫存也清掉。
    // 這一次用真的行程跑（和 testWholeFlow 相同：假的程式 0.5 秒後結束，套用行程等到它結束才換檔）。
    CreateDirectoryW(dl.c_str(), nullptr);
    writeFile(zip, makeZip(newPackage()));
    std::wstring sha2;
    for (char c : shaOf(zip)) sha2.push_back(wchar_t(c));
    const HANDLE app2 = spawn(exe, L"--fake-app " + quoteArg(zip) + L" " + quoteArg(sha2) + L" 500");
    CHECK(app2 != nullptr);
    WaitForSingleObject(app2, 10000);
    CloseHandle(app2);
    CHECK(waitForFile(joinPath(dir, L"relaunched.txt"), 20000));  // 重開的是 dir 裡那支測試程式的複本，不開視窗
    Sleep(300);
    CHECK(textOf(joinPath(dir, L"relaunched.txt")) == "new");
    CHECK(textOf(joinPath(dir, L"a.dll")) == "new a");
    CHECK(textOf(joinPath(dir, L"marker.txt")) == "new");
    CHECK(textOf(joinPath(dir, L"keep.cfg")) == "user data that the package does not ship");
    CHECK(!fileExists(stale.stage) && !fileExists(stale.zipCopy) && !fileExists(stale.backup));
    CHECK(!fileExists(zip));
    CHECK(waitUntilNoLeftovers(dir, 20000));  // 清理行程把這一次的備份也刪掉
    CHECK(textOf(joinPath(dir, kLogName)).find("apply: result ok") != std::string::npos);
}

// 整條流程用真的行程跑：假的程式 → 套用行程（等它結束、換檔）→ 清理行程 → 重開的程式
void testWholeFlow(bool goodPackage, bool viaExplorer = false)
{
    beginCase(viaExplorer ? "whole flow: as above, restarting the app through explorer (the elevated path)"
              : goodPackage ? "whole flow: app exits, package applied, old files removed, new version started"
                            : "whole flow: bad package -> install restored and the old version started again");
    const std::wstring dir = freshDir(goodPackage ? L"flow_ok" : L"flow_bad");
    makeOldInstall(dir);
    const std::wstring exe = joinPath(dir, L"VipleStream.exe");
    CHECK(CopyFileW(g_Self.c_str(), exe.c_str(), FALSE));
    Bytes selfBytes;
    CHECK(readFile(g_Self, &selfBytes));
    const auto before = snapshot(dir);

    // 新版安裝包：exe 本身（內容相同，多一個位元組當作「新版」的記號）＋ marker.txt=new
    std::vector<TestEntry> z = newPackage();
    TestEntry newExe;
    newExe.name = "VipleStream.exe";
    newExe.data = selfBytes;
    newExe.data.push_back(0);
    z.push_back(newExe);
    if (!goodPackage) z[3].badCrc = true;
    const std::wstring dl = freshDir(goodPackage ? L"viplestream-update-F1" : L"viplestream-update-F2");
    const std::wstring zip = joinPath(dl, L"VipleStream-Client-9.9.9-windows-x64.zip");
    writeFile(zip, makeZip(z));

    // 第一次：故意給錯的雜湊。套用行程要拒絕、安裝目錄不變、把舊版開回來。
    const HANDLE app = spawn(exe, L"--fake-app " + quoteArg(zip) + L" " + quoteArg(std::wstring(64, L'0')) + L" 1500");
    CHECK(app != nullptr);
    WaitForSingleObject(app, 10000);
    CloseHandle(app);
    CHECK(waitForFile(joinPath(dir, L"relaunched.txt"), 15000));
    CHECK(textOf(joinPath(dir, L"relaunched.txt")) == "old");  // 雜湊不符：沒更新，舊版被開回來
    Sleep(500);
    DeleteFileW(joinPath(dir, L"relaunched.txt").c_str());
    CHECK(snapshot(dir) == before);

    CHECK(!fileExists(zip));  // 失敗也會把下載檔收掉

    // 第二次：正確的雜湊
    CreateDirectoryW(dl.c_str(), nullptr);
    writeFile(zip, makeZip(z));
    std::wstring sha;
    for (char c : shaOf(zip)) sha.push_back(wchar_t(c));
    const DWORD t0 = GetTickCount();
    const HANDLE app2 = spawn(exe, L"--fake-app " + quoteArg(zip) + L" " + quoteArg(sha) + L" 1500"
                                   + (viaExplorer ? L" admin" : L""));
    CHECK(app2 != nullptr);
    WaitForSingleObject(app2, 10000);
    CloseHandle(app2);
    CHECK(waitForFile(joinPath(dir, L"relaunched.txt"), 20000));
    const DWORD took = GetTickCount() - t0;
    CHECK(took >= 1400);  // 套用行程有等假的程式結束（它 1.5 秒後才走）
    Sleep(300);
    if (goodPackage) {
        CHECK(textOf(joinPath(dir, L"relaunched.txt")) == "new");  // 開起來的是新版（讀到新的 marker）
        CHECK(textOf(joinPath(dir, L"a.dll")) == "new a");
        Bytes nowExe;
        CHECK(readFile(exe, &nowExe) && nowExe.size() == selfBytes.size() + 1);
        CHECK(waitUntilNoLeftovers(dir, 20000));  // 清理行程把備份（含套用行程自己的 exe）刪掉了
        CHECK(textOf(joinPath(dir, kLogName)).find("old files removed") != std::string::npos);
        CHECK((textOf(joinPath(dir, kLogName)).find("app restarted through explorer") != std::string::npos) == viaExplorer);
    }
    else {
        CHECK(textOf(joinPath(dir, L"relaunched.txt")) == "old");
        DeleteFileW(joinPath(dir, L"relaunched.txt").c_str());
        CHECK(snapshot(dir) == before);
    }
    CHECK(!fileExists(zip));
    CHECK(!fileExists(dl));
    std::printf("  flow took %lu ms; log:\n%s", static_cast<unsigned long>(took), textOf(joinPath(dir, kLogName)).c_str());
}

void compareTrees(const std::wstring& expected, const std::wstring& actual)
{
    const auto want = snapshot(expected);
    const auto got = snapshot(actual);
    size_t files = 0;
    for (const auto& kv : want) {
        if (kv.second != "<dir>") files++;
        const auto it = got.find(kv.first);
        if (it == got.end() || it->second != kv.second) {
            std::printf("  differs or missing: %ls\n", kv.first.c_str());
            CHECK(false);
        }
    }
    CHECK(got.size() == want.size());
    std::printf("  %zu files compared\n", files);
}

void testFixture(const std::wstring& zip, const std::wstring& sourceDir)
{
    beginCase("fixture: a zip written by another implementation extracts to identical files");
    const std::wstring dir = freshDir(L"fixture");
    std::string detail;
    const ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 555, nullptr, &detail);
    if (r != ApplyResult::Ok) std::printf("  got %s (%s)\n", toString(r), detail.c_str());
    CHECK(r == ApplyResult::Ok);
    cleanupLeftovers(dir, nullptr);
    compareTrees(sourceDir, dir);
}

void testRealZip(const std::wstring& zip)
{
    beginCase("real package: applies to an empty directory (every entry CRC-checked)");
    const std::wstring dir = freshDir(L"real");
    std::string detail;
    DWORD t0 = GetTickCount();
    ApplyResult r = applyUpdate(dir, zip, shaOf(zip), 666, nullptr, &detail);
    std::printf("  %s, %lu ms, %s\n", toString(r), static_cast<unsigned long>(GetTickCount() - t0), detail.c_str());
    CHECK(r == ApplyResult::Ok);
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
    const auto first = snapshot(dir);
    CHECK(first.count(L"VipleStream.exe") == 1);
    CHECK(first.count(L"Qt6Core.dll") == 1);

    beginCase("real package: applies over an existing install and leaves the same files");
    t0 = GetTickCount();
    r = applyUpdate(dir, zip, shaOf(zip), 667, nullptr, &detail);
    std::printf("  %s, %lu ms\n", toString(r), static_cast<unsigned long>(GetTickCount() - t0));
    CHECK(r == ApplyResult::Ok);
    CHECK(cleanupLeftovers(dir, nullptr) == 0);
    CHECK(snapshot(dir) == first);
    // 留給 run_tests.ps1 拿去和 .NET 解出來的比
    std::printf("  extracted to %ls\n", dir.c_str());
}

void testExplorer()
{
    beginCase("explorer: the desktop shell starts the app for us");
    const std::wstring dir = freshDir(L"explorer");
    writeFile(joinPath(dir, L"marker.txt"), bytesOf("via explorer"));
    const std::wstring exe = joinPath(dir, L"VipleStream.exe");
    CHECK(CopyFileW(g_Self.c_str(), exe.c_str(), FALSE));
    const bool started = startViaExplorer(exe, dir);
    CHECK(started);
    CHECK(waitForFile(joinPath(dir, L"relaunched.txt"), 15000));
    Sleep(300);
    CHECK(textOf(joinPath(dir, L"relaunched.txt")) == "via explorer");
}

int runTests(const std::vector<std::wstring>& argv)
{
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    g_Work = std::wstring(temp) + L"viple-update-apply-test-" + std::to_wstring(GetCurrentProcessId());
    removeTree(g_Work);
    CreateDirectoryW(g_Work.c_str(), nullptr);
    g_Self = modulePath();

    std::wstring fixtureZip, fixtureDir, realZip;
    bool explorer = false, keep = false;
    for (size_t i = 1; i < argv.size(); i++) {
        if (argv[i] == L"--fixture" && i + 2 < argv.size()) {
            fixtureZip = argv[i + 1];
            fixtureDir = argv[i + 2];
            i += 2;
        }
        else if (argv[i] == L"--real-zip" && i + 1 < argv.size()) {
            realZip = argv[++i];
        }
        else if (argv[i] == L"--explorer") {
            explorer = true;
        }
        else if (argv[i] == L"--keep") {
            keep = true;
        }
        else {
            std::printf("unknown argument: %ls\n", argv[i].c_str());
            return 2;
        }
    }

    testInflate();
    testHashes();
    testQuoting();
    testEntryNames();
    testApplyBasic();
    testApplyRejects();
    testRollback();
    testInterruptedBackup();
    testFileList();
    testRetiredFiles();
    testRunningImage();
    testWait();
    testWholeFlow(true);
    testWholeFlow(false);
    if (!fixtureZip.empty()) testFixture(fixtureZip, fixtureDir);
    if (!realZip.empty()) testRealZip(realZip);
    if (explorer) {
        testExplorer();
        testWholeFlow(true, true);
    }

    if (!keep) removeTree(g_Work);
    std::printf("%d checks, %d failures\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}

}  // namespace

int main()
{
    const std::vector<std::wstring> argv = commandLineArgs();

    // 和產品的 WinMain 相同的分流
    if (isUpdateCommandLine(argv)) {
        return runFromCommandLine(argv);
    }
    if (argv.size() >= 3 && argv[1] == L"--sleep") {
        Sleep(DWORD(wcstoul(argv[2].c_str(), nullptr, 10)));
        return 0;
    }
    if (argv.size() >= 5 && argv[1] == L"--fake-app") {
        ApplyArgs a;
        a.appPid = GetCurrentProcessId();
        a.zipPath = argv[2];
        a.sha256 = narrow(argv[3]);
        a.version = L"9.9.9";
        a.timeoutMessage = L"not shown in tests";
        a.dropAdmin = argv.size() >= 6 && argv[5] == L"admin";
        const std::wstring self = modulePath();
        // 產品用 ShellExecuteEx 啟動（要能帶 UAC）；這裡不提權，直接 CreateProcess
        if (!startProcess(self, buildApplyParameters(a), parentPath(self))) return 9;
        Sleep(DWORD(wcstoul(argv[4].c_str(), nullptr, 10)));
        return 0;
    }
    const std::wstring self = modulePath();
    if (argv.size() == 1 && leafName(self) == L"VipleStream.exe") {
        const std::wstring dir = parentPath(self);
        Bytes marker;
        readFile(joinPath(dir, L"marker.txt"), &marker);
        writeFile(joinPath(dir, L"relaunched.txt"), marker);
        return 0;
    }
    return runTests(argv);
}
