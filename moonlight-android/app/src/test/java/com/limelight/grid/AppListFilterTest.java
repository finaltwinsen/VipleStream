package com.limelight.grid;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.fail;

import org.junit.Test;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayList;
import java.util.List;

/**
 * 直接讀 docs/specs/app_filter_cases.tsv 跑完三個平台共用的 84 筆規則資料。
 * 從目前工作目錄往上找 docs/specs，所以在 repo 根目錄或子目錄執行都找得到。
 */
public class AppListFilterTest {
    private static final long NOW = 1800000000L;

    private static Path findCasesFile() {
        Path dir = Paths.get("").toAbsolutePath();
        while (dir != null) {
            Path candidate = dir.resolve("docs").resolve("specs").resolve("app_filter_cases.tsv");
            if (Files.isRegularFile(candidate)) {
                return candidate;
            }
            dir = dir.getParent();
        }
        throw new IllegalStateException("找不到 docs/specs/app_filter_cases.tsv");
    }

    private static String field(String value) {
        return "<e>".equals(value) ? "" : value;
    }

    @Test
    public void readsAllCasesFromSpecTsv() throws Exception {
        List<String> lines = Files.readAllLines(findCasesFile(), StandardCharsets.UTF_8);
        int normCases = 0;
        int matchCases = 0;
        int matchaCases = 0;
        int tabCases = 0;
        int tabsCases = 0;

        for (String raw : lines) {
            if (raw.isEmpty() || raw.startsWith("#")) {
                continue;
            }
            String[] columns = raw.split("\t", -1);
            String kind = columns[0];
            switch (kind) {
                case "norm": {
                    String input = field(columns[1]);
                    String expected = field(columns[2]);
                    assertEquals("norm " + input, expected, AppListFilter.normalize(input));
                    normCases++;
                    break;
                }
                case "match": {
                    String query = field(columns[1]);
                    String name = field(columns[2]);
                    boolean expected = "1".equals(columns[3]);
                    assertEquals("match " + query + " / " + name,
                            expected, AppListFilter.matchesSearch(query, name));
                    matchCases++;
                    break;
                }
                case "matcha": {
                    String query = field(columns[1]);
                    String name = field(columns[2]);
                    List<String> aliases = new ArrayList<>();
                    String aliasField = field(columns[3]);
                    if (!aliasField.isEmpty()) {
                        for (String alias : aliasField.split(";", -1)) {
                            aliases.add(alias);
                        }
                    }
                    boolean expected = "1".equals(columns[4]);
                    assertEquals("matcha " + query + " / " + name + " / " + aliasField,
                            expected, AppListFilter.matchesSearch(query, name, aliases));
                    matchaCases++;
                    break;
                }
                case "tab": {
                    AppListFilter.Tab tab = AppListFilter.Tab.fromKey(columns[1]);
                    boolean isVr = "1".equals(columns[2]);
                    String vrKind = field(columns[3]);
                    String source = field(columns[4]);
                    long lastPlayed = "-".equals(columns[5])
                            ? 0L : NOW - Long.parseLong(columns[5]);
                    long playtime = Long.parseLong(columns[6]);
                    boolean expected = "1".equals(columns[7]);
                    boolean actual = AppListFilter.matchesTab(
                            tab, AppListFilter.kindOf(isVr, vrKind), source,
                            lastPlayed, playtime, NOW, false);
                    assertEquals("tab " + columns[1] + " vr=" + columns[2]
                            + " kind=" + columns[3] + " source=" + columns[4]
                            + " ago=" + columns[5] + " playtime=" + columns[6],
                            expected, actual);
                    tabCases++;
                    break;
                }
                case "tabs": {
                    boolean canVr = "1".equals(columns[1]);
                    List<AppListFilter.Item> items = new ArrayList<>();
                    if (!columns[2].isEmpty()) {
                        for (String spec : columns[2].split(";", -1)) {
                            String[] fields = spec.split(",", -1);
                            boolean isVr = "1".equals(fields[0]);
                            String vrKind = fields[1];
                            String source = fields[2];
                            long lastPlayed = "-".equals(fields[3])
                                    ? 0L : NOW - Long.parseLong(fields[3]);
                            long playtime = Long.parseLong(fields[4]);
                            items.add(new AppListFilter.Item("app" + items.size(),
                                    isVr, vrKind, source, lastPlayed, playtime,
                                    false, false));
                        }
                    }
                    List<String> expected = new ArrayList<>();
                    if (!columns[3].isEmpty()) {
                        for (String key : columns[3].split(",", -1)) {
                            expected.add(key);
                        }
                    }
                    List<String> actual = new ArrayList<>();
                    for (AppListFilter.Tab tab : AppListFilter.visibleTabs(items, canVr, NOW)) {
                        actual.add(tab.key);
                    }
                    assertEquals("tabs " + columns[2], expected, actual);
                    tabsCases++;
                    break;
                }
                default:
                    fail("不認得的測試資料型別: " + raw);
            }
        }

        assertEquals(18, normCases);
        assertEquals(17, matchCases);
        assertEquals(12, matchaCases);
        assertEquals(25, tabCases);
        assertEquals(12, tabsCases);
        assertEquals(84, normCases + matchCases + matchaCases + tabCases + tabsCases);
    }

    /** 繁簡對照同步：normalize(每個繁體字) 必須等於 docs/specs/app_filter_t2s.tsv 的簡體字 */
    @Test
    public void t2sTableStaysInSyncWithGeneratedCode() throws Exception {
        Path t2sFile = findCasesFile().resolveSibling("app_filter_t2s.tsv");
        List<String> lines = Files.readAllLines(t2sFile, StandardCharsets.UTF_8);
        int rows = 0;
        int mismatches = 0;
        String firstMismatch = "";
        for (String raw : lines) {
            if (raw.isEmpty() || raw.startsWith("#")) {
                continue;
            }
            String[] columns = raw.split("\t", -1);
            rows++;
            if (columns.length != 2 || !columns[1].equals(AppListFilter.normalize(columns[0]))) {
                mismatches++;
                if (firstMismatch.isEmpty()) {
                    firstMismatch = raw;
                }
            }
        }
        assertEquals("t2s rows (first mismatch: " + firstMismatch + ")", 1896, rows);
        assertEquals("t2s mismatches (first: " + firstMismatch + ")", 0, mismatches);
    }
}
