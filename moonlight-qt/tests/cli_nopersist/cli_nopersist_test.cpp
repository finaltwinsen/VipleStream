// §CLI-NOPERSIST：clioverride.h 的單元測試（不連 Qt；app 裡用 QMap<QString, QVariant>，這裡用 std::map 走同一份樣板）
#include "settings/clioverride.h"

#include <cstdio>
#include <map>
#include <string>
#include <utility>

static int g_fail = 0;
#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_fail;                                                    \
        }                                                                \
    } while (0)

// 模擬 QMap 的迭代器：key()／value()，operator-> 指向「值」（不是 std::pair）。值本身是 std::pair 時
// ->first 也成立，用來確認 clioverride 選的是 key()／value()
template <class K, class V>
struct FakeQMap {
    std::map<K, V> m;
    template <class It>
    struct iter {
        It it;
        const K& key() const { return it->first; }
        auto& value() const { return it->second; }
        auto* operator->() const { return &it->second; }
        iter& operator++() { ++it; return *this; }
        bool operator==(const iter& o) const { return it == o.it; }
        bool operator!=(const iter& o) const { return it != o.it; }
    };
    using iterator = iter<typename std::map<K, V>::iterator>;
    using const_iterator = iter<typename std::map<K, V>::const_iterator>;
    iterator begin() { return {m.begin()}; }
    iterator end() { return {m.end()}; }
    const_iterator begin() const { return {m.cbegin()}; }
    const_iterator end() const { return {m.cend()}; }
    iterator find(const K& k) { return {m.find(k)}; }
    const_iterator find(const K& k) const { return {m.find(k)}; }
    V& operator[](const K& k) { return m[k]; }
};

using Map = std::map<std::string, int>;
using Pins = std::map<std::string, std::pair<int, int>>;

// 模擬 StreamingPreferences：settings＝記憶體裡的值；begin／end／save 和 streamingpreferences.cpp 的寫法相同
struct Prefs {
    Map settings;
    Map base;
    Pins pins;
    void begin()
    {
        base = settings;
        clioverride::applyPins(base, pins);
    }
    void end()
    {
        clioverride::recordPins(base, settings, pins);
        base.clear();
    }
    Map save() const
    {
        Map out = settings;
        clioverride::applyPins(out, pins);
        return out;
    }
};

int main()
{
    const Map stored = {{"enablempquic", 0}, {"videocfg", 0}, {"fps", 60}, {"vrwheel", 0}, {"tier", 0}};

    // 1. 沒有命令列：save() 寫出記憶體裡的值
    {
        Prefs p;
        p.settings = stored;
        CHECK(p.save() == stored);
    }

    // 2. stream --quic --video-codec AV1：場次用新值，save() 寫回原值
    {
        Prefs p;
        p.settings = stored;
        p.begin();
        p.settings["enablempquic"] = 1;
        p.settings["videocfg"] = 3;
        p.end();
        CHECK(p.pins.size() == 2);
        CHECK(p.settings["enablempquic"] == 1);  // 這一場用命令列的值
        CHECK(p.save() == stored);               // 設定檔不變

        // 串流中別的設定被程式改掉（例如補幀的 GPU 偵測結果）：照現值存
        p.settings["tier"] = 2;
        Map want = stored;
        want["tier"] = 2;
        CHECK(p.save() == want);
    }

    // 3. 命令列改的鍵在串流中被使用者另外改掉（快捷鍵切換方向盤模式）：照使用者這一刻的選擇存
    {
        Prefs p;
        p.settings = stored;
        p.begin();
        p.settings["vrwheel"] = 1;  // --vr-wheel
        p.end();
        CHECK(p.save().at("vrwheel") == 0);
        p.settings["vrwheel"] = 0;  // 使用者在串流中關掉（值剛好等於原值）
        CHECK(p.save().at("vrwheel") == 0);
        p.settings["vrwheel"] = 1;  // 又打開（等於命令列的值，無法分辨，照命令列處理＝寫回原值）
        CHECK(p.save().at("vrwheel") == 0);
    }

    // 4. 同一個行程解析兩次：原值保留第一次記的（設定檔裡的），命令列的值跟著第二次
    {
        Prefs p;
        p.settings = stored;
        p.begin();
        p.settings["fps"] = 120;
        p.end();
        p.begin();
        p.settings["fps"] = 144;
        p.end();
        CHECK(p.pins.at("fps").first == 144);
        CHECK(p.pins.at("fps").second == 60);
        CHECK(p.save() == stored);
    }

    // 5. 命令列帶的值剛好等於原值：不記 pin
    {
        Prefs p;
        p.settings = stored;
        p.begin();
        p.settings["fps"] = 60;
        p.end();
        CHECK(p.pins.empty());
    }

    // 6. 值是 std::pair 的 map（app 的 m_CliPins 就是這種）也選得到正確的鍵與值
    {
        std::map<std::string, std::pair<int, int>> base = {{"a", {1, 2}}};
        std::map<std::string, std::pair<int, int>> cur = {{"a", {3, 4}}};
        std::map<std::string, std::pair<std::pair<int, int>, std::pair<int, int>>> pins;
        clioverride::recordPins(base, cur, pins);
        CHECK(pins.size() == 1);
        CHECK(pins.at("a").first == std::make_pair(3, 4));
        CHECK(pins.at("a").second == std::make_pair(1, 2));
        CHECK(clioverride::applyPins(cur, pins) == 1);
        CHECK(cur.at("a") == std::make_pair(1, 2));
    }

    // 7. QMap 形狀的容器（app 實際用的）：鍵值表是 QMap<QString, QVariant>、pins 是 QMap<QString, std::pair<…>>
    {
        FakeQMap<std::string, int> base, cur;
        base["quic"] = 0;
        base["fps"] = 60;
        cur["quic"] = 1;
        cur["fps"] = 60;
        FakeQMap<std::string, std::pair<int, int>> pins;
        clioverride::recordPins(base, cur, pins);
        CHECK(pins.m.size() == 1);
        CHECK(pins.m.at("quic") == std::make_pair(1, 0));
        CHECK(clioverride::applyPins(cur, pins) == 1);
        CHECK(cur.m.at("quic") == 0);
        CHECK(cur.m.at("fps") == 60);
    }

    if (g_fail == 0) {
        std::printf("cli_nopersist_test: all passed\n");
    }
    return g_fail == 0 ? 0 : 1;
}
