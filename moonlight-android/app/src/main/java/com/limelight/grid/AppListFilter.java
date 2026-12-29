package com.limelight.grid;

import java.text.Normalizer;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * app 選單的過濾規則，純 Java 不碰 Android API，規則見 docs/specs/app_filter.md。
 * 桌面、Android、瀏覽器共用同一份測試資料 docs/specs/app_filter_cases.tsv。
 */
public final class AppListFilter {
    public static final long RECENT_WINDOW_SECONDS = 2592000L; // 30 天
    public static final int MIN_FILTER_ROW_APPS = 12;

    public enum Tab {
        ALL("all"),
        VR("vr"),
        FLAT("flat"),
        RECENT("recent"),
        NEW("new");

        public final String key;

        Tab(String key) {
            this.key = key;
        }

        public static Tab fromKey(String key) {
            if (key == null) {
                return null;
            }
            for (Tab tab : values()) {
                if (tab.key.equals(key)) {
                    return tab;
                }
            }
            return null;
        }
    }

    public enum Kind {
        ONLY,
        OPTIONAL,
        FLAT
    }

    /** 過濾用的一筆 app 資料，不改動 NvApp／AppObject。 */
    public static final class Item {
        public final String name;
        /** 各語言名稱（只供搜尋）；舊呼叫端沒給時是空的，照舊只比對名稱 */
        public final List<String> aliases;
        public final boolean isVr;
        public final String vrKind;
        public final String source;
        public final long lastPlayedSeconds;
        public final long playtimeMinutes;
        public final boolean running;
        public final boolean hidden;

        private SearchFields prepared;

        public Item(String name, boolean isVr, String vrKind, String source,
                    long lastPlayedSeconds, long playtimeMinutes,
                    boolean running, boolean hidden) {
            this(name, null, isVr, vrKind, source, lastPlayedSeconds, playtimeMinutes, running, hidden, null);
        }

        public Item(String name, List<String> aliases, boolean isVr, String vrKind, String source,
                    long lastPlayedSeconds, long playtimeMinutes,
                    boolean running, boolean hidden) {
            this(name, aliases, isVr, vrKind, source, lastPlayedSeconds, playtimeMinutes, running, hidden, null);
        }

        public Item(String name, List<String> aliases, boolean isVr, String vrKind, String source,
                    long lastPlayedSeconds, long playtimeMinutes,
                    boolean running, boolean hidden, SearchFields prepared) {
            this.name = name;
            this.aliases = copyAliases(aliases);
            this.isVr = isVr;
            this.vrKind = vrKind;
            this.source = source;
            this.lastPlayedSeconds = lastPlayedSeconds;
            this.playtimeMinutes = playtimeMinutes;
            this.running = running;
            this.hidden = hidden;
            this.prepared = prepared;
        }

        /** 正規化欄位：明確傳入的快取優先，沒有就這個 Item 第一次比對時算一次、之後沿用 */
        public SearchFields searchFields() {
            SearchFields fields = prepared;
            if (fields == null) {
                synchronized (this) {
                    fields = prepared;
                    if (fields == null) {
                        fields = SearchFields.of(name, aliases);
                        prepared = fields;
                    }
                }
            }
            return fields;
        }
    }

    private static List<String> copyAliases(List<String> aliases) {
        List<String> out = new ArrayList<>();
        if (aliases != null) {
            for (String alias : aliases) {
                out.add(alias == null ? "" : alias);
            }
        }
        return Collections.unmodifiableList(out);
    }

    /**
     * 一款 app 的名稱＋別名正規化結果（第一個是名稱），每個欄位都算了去空白版。
     * 由 AppGridAdapter 快取並跨輸入沿用：打字時不對每款遊戲重做正規化，
     * 名稱或別名變了（sameSource 為 false）才重算。
     */
    public static final class SearchFields {
        private final String name;
        private final List<String> aliases;
        private final List<String> normalizedFields;
        private final List<String> packedFields;

        private SearchFields(String name, List<String> aliases) {
            this.name = name == null ? "" : name;
            this.aliases = copyAliases(aliases);
            List<String> normalized = new ArrayList<>();
            List<String> packed = new ArrayList<>();
            String normalizedName = normalize(this.name);
            normalized.add(normalizedName);
            packed.add(packedOf(normalizedName));
            for (String alias : this.aliases) {
                String normalizedAlias = normalize(alias);
                normalized.add(normalizedAlias);
                packed.add(packedOf(normalizedAlias));
            }
            this.normalizedFields = Collections.unmodifiableList(normalized);
            this.packedFields = Collections.unmodifiableList(packed);
        }

        public static SearchFields of(String name, List<String> aliases) {
            return new SearchFields(name, aliases);
        }

        private static String packedOf(String normalized) {
            StringBuilder out = new StringBuilder(normalized.length());
            for (int i = 0; i < normalized.length(); i++) {
                char c = normalized.charAt(i);
                if (c != ' ') {
                    out.append(c);
                }
            }
            return out.toString();
        }

        /** 快取驗證用：來源名稱與別名跟存的一致才可以沿用這份正規化結果 */
        public boolean sameSource(String otherName, List<String> otherAliases) {
            String other = otherName == null ? "" : otherName;
            return name.equals(other) && aliases.equals(copyAliases(otherAliases));
        }

        /** normalizedQuery 已正規化；每個詞要在同一個欄位裡全部命中才算（跨欄位不湊） */
        public boolean matchesNormalizedQuery(String normalizedQuery) {
            if (normalizedQuery == null || normalizedQuery.isEmpty()) {
                return true;
            }
            String[] words = normalizedQuery.split(" ");
            for (int f = 0; f < normalizedFields.size(); f++) {
                boolean all = true;
                for (String word : words) {
                    if (word.isEmpty()) {
                        continue;
                    }
                    String haystack = word.length() <= 3 ? normalizedFields.get(f) : packedFields.get(f);
                    if (!haystack.contains(word)) {
                        all = false;
                        break;
                    }
                }
                if (all) {
                    return true;
                }
            }
            return false;
        }

        public boolean matches(String query) {
            return matchesNormalizedQuery(normalize(query));
        }
    }

    private AppListFilter() {
    }

    /**
     * 名稱與搜尋字共用的正規化。順序固定：先刪符號（避免 ™ 變成 tm），
     * 再 NFKD、去掉組合重音、繁體轉簡體、小寫、標點換空白、收斂空白。
     */
    public static String normalize(String input) {
        if (input == null || input.isEmpty()) {
            return "";
        }

        StringBuilder cleaned = new StringBuilder(input.length());
        for (int i = 0; i < input.length(); ) {
            int cp = input.codePointAt(i);
            i += Character.charCount(cp);
            if (isRemovedBeforeNfkd(cp)) {
                continue;
            }
            cleaned.appendCodePoint(cp);
        }

        String decomposed = Normalizer.normalize(cleaned.toString(), Normalizer.Form.NFKD);

        StringBuilder noMarks = new StringBuilder(decomposed.length());
        for (int i = 0; i < decomposed.length(); ) {
            int cp = decomposed.codePointAt(i);
            i += Character.charCount(cp);
            if (cp >= 0x0300 && cp <= 0x036F) {
                continue;
            }
            noMarks.appendCodePoint(cp);
        }

        // 繁體字換簡體（查詢與欄位同做；對照由 AppFilterT2s 提供，自動產生自 docs/specs/app_filter_t2s.tsv）
        StringBuilder converted = new StringBuilder(noMarks.length());
        for (int i = 0; i < noMarks.length(); ) {
            int cp = noMarks.codePointAt(i);
            i += Character.charCount(cp);
            converted.appendCodePoint(cp < 0x10000 ? AppFilterT2s.convert((char) cp) : cp);
        }

        String lower = converted.toString().toLowerCase(Locale.ROOT)
                .replace('\u03C2', '\u03C3');

        StringBuilder out = new StringBuilder(lower.length());
        boolean pendingSpace = false;
        for (int i = 0; i < lower.length(); ) {
            int cp = lower.codePointAt(i);
            i += Character.charCount(cp);
            if (isPunctuation(cp) || Character.isWhitespace(cp) || Character.isSpaceChar(cp)) {
                if (out.length() > 0) {
                    pendingSpace = true;
                }
            } else {
                if (pendingSpace) {
                    out.append(' ');
                    pendingSpace = false;
                }
                out.appendCodePoint(cp);
            }
        }
        return out.toString();
    }

    private static boolean isRemovedBeforeNfkd(int cp) {
        switch (cp) {
            case '\'':
            case '\u2019':
            case '\u2018':
            case '`':
            case '\u00B4':
            case '\u2122':
            case '\u00AE':
            case '\u00A9':
                return true;
            case '\uFEFF':
                return true;
            default:
                return cp >= 0x200B && cp <= 0x200D;
        }
    }

    private static boolean isPunctuation(int cp) {
        if (cp >= 0x21 && cp <= 0x2F) return true;
        if (cp >= 0x3A && cp <= 0x40) return true;
        if (cp >= 0x5B && cp <= 0x60) return true;
        if (cp >= 0x7B && cp <= 0x7E) return true;
        if (cp == 0x00A1 || cp == 0x00B7 || cp == 0x00BF) return true;
        if (cp >= 0x2010 && cp <= 0x2027) return true;
        if (cp >= 0x2030 && cp <= 0x205E) return true;
        if (cp >= 0x3001 && cp <= 0x3003) return true;
        if (cp >= 0x3008 && cp <= 0x3011) return true;
        if (cp >= 0x3014 && cp <= 0x301F) return true;
        return cp == 0x30FB;
    }

    /**
     * 搜尋字以空白切成詞，每個詞都要找得到，順序不拘。
     * 3 個字以下的詞（UTF-16 單位）在原名稱找，4 個字以上在去掉空白的名稱找。
     */
    public static boolean matchesSearch(String query, String name) {
        String normalizedQuery = normalize(query);
        if (normalizedQuery.isEmpty()) {
            return true;
        }
        String normalizedName = normalize(name);
        String packedName = normalizedName.replace(" ", "");
        String[] words = normalizedQuery.split(" ");
        for (String word : words) {
            if (word.isEmpty()) {
                continue;
            }
            String haystack = word.length() <= 3 ? normalizedName : packedName;
            if (!haystack.contains(word)) {
                return false;
            }
        }
        return true;
    }

    /** 多欄位版：名稱與每個個別名各自比對，全部詞要在同一個欄位命中。 */
    public static boolean matchesSearch(String query, String name, List<String> aliases) {
        return SearchFields.of(name, aliases).matches(query);
    }

    /** 有 VrKind 就照它；沒有時 IsVr=1 當 optional，其餘 flat。 */
    public static Kind kindOf(boolean isVr, String vrKind) {
        if ("only".equals(vrKind)) {
            return Kind.ONLY;
        }
        if ("optional".equals(vrKind)) {
            return Kind.OPTIONAL;
        }
        if ("flat".equals(vrKind)) {
            return Kind.FLAT;
        }
        return isVr ? Kind.OPTIONAL : Kind.FLAT;
    }

    public static boolean matchesTab(Tab tab, Kind kind, String source,
                                     long lastPlayedSeconds, long playtimeMinutes,
                                     long nowSeconds, boolean running) {
        if (tab == null || tab == Tab.ALL || running) {
            return true;
        }
        switch (tab) {
            case VR:
                return kind == Kind.ONLY || kind == Kind.OPTIONAL;
            case FLAT:
                return kind == Kind.FLAT || kind == Kind.OPTIONAL;
            case RECENT:
                if (lastPlayedSeconds <= 0) {
                    return false;
                }
                if (lastPlayedSeconds > nowSeconds) {
                    return true; // 比現在還晚也算
                }
                return nowSeconds - lastPlayedSeconds <= RECENT_WINDOW_SECONDS;
            case NEW:
                return source != null && !source.isEmpty()
                        && lastPlayedSeconds == 0 && playtimeMinutes == 0;
            case ALL:
            default:
                return true;
        }
    }

    /** 先套隱藏，再套分頁與搜尋（交集）。執行中的 app 每個分頁都看得到，但有搜尋字時仍要比對名稱。 */
    public static boolean matches(Item item, Tab tab, String query, long nowSeconds, boolean showHidden) {
        return matchesPrepared(item, tab, normalize(query), nowSeconds, showHidden);
    }

    /** 搜尋字已正規化（呼叫端每次輸入只算一次）；欄位正規化結果走 Item 的快取，不重做 */
    public static boolean matchesPrepared(Item item, Tab tab, String normalizedQuery, long nowSeconds, boolean showHidden) {
        if (item == null) {
            return false;
        }
        if (item.hidden && !showHidden) {
            return false;
        }
        Kind kind = kindOf(item.isVr, item.vrKind);
        if (!matchesTab(tab, kind, item.source, item.lastPlayedSeconds,
                item.playtimeMinutes, nowSeconds, item.running)) {
            return false;
        }
        return item.searchFields().matchesNormalizedQuery(normalizedQuery);
    }

    /**
     * 哪些分頁要出現：all 一定有；其他分頁符合數量要大於 0 且小於總數（只用沒被隱藏的項目算）。
     * vr／flat 另外要這台裝置能開 VR；recent／new 另外要至少一筆有遊玩資料。
     */
    public static List<Tab> visibleTabs(List<Item> items, boolean canVr, long nowSeconds) {
        List<Tab> result = new ArrayList<>();
        result.add(Tab.ALL);
        if (items == null || items.isEmpty()) {
            return result;
        }

        List<Item> visible = new ArrayList<>();
        for (Item item : items) {
            if (item != null && !item.hidden) {
                visible.add(item);
            }
        }
        int total = visible.size();
        if (total == 0) {
            return result;
        }

        boolean hasPlayData = false;
        for (Item item : visible) {
            if (item.lastPlayedSeconds > 0 || item.playtimeMinutes > 0) {
                hasPlayData = true;
                break;
            }
        }

        Tab[] extras = { Tab.VR, Tab.FLAT, Tab.RECENT, Tab.NEW };
        for (Tab tab : extras) {
            if (!canVr && (tab == Tab.VR || tab == Tab.FLAT)) {
                continue;
            }
            if (!hasPlayData && (tab == Tab.RECENT || tab == Tab.NEW)) {
                continue;
            }
            int count = 0;
            for (Item item : visible) {
                Kind kind = kindOf(item.isVr, item.vrKind);
                if (matchesTab(tab, kind, item.source, item.lastPlayedSeconds,
                        item.playtimeMinutes, nowSeconds, false)) {
                    count++;
                }
            }
            if (count > 0 && count < total) {
                result.add(tab);
            }
        }
        return result;
    }

    /** 分頁或搜尋字是否不是預設值（用來判斷空結果畫面）。 */
    public static boolean isActive(Tab tab, String query) {
        return (tab != null && tab != Tab.ALL) || !normalize(query).isEmpty();
    }
}
