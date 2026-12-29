package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import com.limelight.grid.AppListFilter;

import org.junit.Assume;
import org.junit.Test;
import org.xmlpull.v1.XmlPullParserFactory;

import java.io.StringReader;
import java.util.Arrays;
import java.util.LinkedList;

/**
 * /applist 的 <AliasName> 解析（NvHTTP.getAppListByReader）：樣本 XML 唯讀字串，不連線。
 * 用 javac 直接跑時 classpath 最前面是 kxml2（真的 XmlPullParser 實作，見 grid/run.sh）；
 * gradle 單元測試的 android.jar 是 stub、建不出 parser，這種環境下本測試會被 Assume 跳過，
 * 不會誤判成通過——真的驗證以 javac＋kxml2 的執行結果為準。
 */
public class AppListAliasParseTest {
    private static final String SAMPLE =
            "<root status_code=\"200\" status_message=\"OK\">"
            + "<App><AppTitle>Portal 2</AppTitle><ID>620</ID><IsHdrSupported>0</IsHdrSupported></App>"
            + "<App><AppTitle>The Witcher 3: Wild Hunt</AppTitle><ID>292030</ID>"
            + "<AliasName lang=\"schinese\">巫师3：狂猎 — 重制版</AliasName>"
            + "<AliasName lang=\"tchinese\">巫師3：狂獵 — 重製版</AliasName>"
            + "<AliasName lang=\"english\"></AliasName>"
            + "</App></root>";

    private static void assumeRealParserAvailable() throws Exception {
        try {
            XmlPullParserFactory.newInstance();
        } catch (RuntimeException | org.xmlpull.v1.XmlPullParserException e) {
            String message = e.getMessage();
            Assume.assumeTrue("android.jar stub 沒有真的 XmlPullParser 實作（改用 javac＋kxml2 跑）",
                    message == null || !message.contains("Stub"));
            throw e;
        }
    }

    @Test
    public void parsesAliasNamesInOrderAndSkipsEmpty() throws Exception {
        assumeRealParserAvailable();
        LinkedList<NvApp> apps = NvHTTP.getAppListByReader(new StringReader(SAMPLE));
        assertEquals(2, apps.size());
        assertTrue("沒有 AliasName 的 app 別名是空的", apps.get(0).getAliases().isEmpty());
        assertEquals(Arrays.asList("巫师3：狂猎 — 重制版", "巫師3：狂獵 — 重製版"),
                apps.get(1).getAliases());
    }

    @Test
    public void parsedAliasesFeedTheSearchFilter() throws Exception {
        assumeRealParserAvailable();
        LinkedList<NvApp> apps = NvHTTP.getAppListByReader(new StringReader(SAMPLE));
        NvApp witcher = apps.get(1);
        // 簡體查詢命中繁體別名（正規化兩邊同轉簡體）、繁體查詢命中簡體別名
        assertTrue(AppListFilter.matchesSearch("巫师", witcher.getAppName(), witcher.getAliases()));
        assertTrue(AppListFilter.matchesSearch("巫師", witcher.getAppName(), witcher.getAliases()));
        // 跨欄位不湊：一個詞只在名稱、另一個詞只在別名 → 不命中
        assertTrue(!AppListFilter.matchesSearch("wild 巫师", witcher.getAppName(), witcher.getAliases()));
    }

    @Test
    public void xmlWithoutAliasesStaysEmpty() throws Exception {
        assumeRealParserAvailable();
        String xml = "<root status_code=\"200\" status_message=\"OK\">"
                + "<App><AppTitle>Portal 2</AppTitle><ID>620</ID></App></root>";
        LinkedList<NvApp> apps = NvHTTP.getAppListByReader(new StringReader(xml));
        assertEquals(1, apps.size());
        assertTrue(apps.get(0).getAliases().isEmpty());
    }

    @Test
    public void aliasesAreCappedAt32PerApp() throws Exception {
        assumeRealParserAvailable();
        StringBuilder xml = new StringBuilder(
                "<root status_code=\"200\" status_message=\"OK\">"
                + "<App><AppTitle>X</AppTitle><ID>1</ID>");
        for (int i = 0; i < 40; i++) {
            xml.append("<AliasName lang=\"english\">a").append(i).append("</AliasName>");
        }
        xml.append("</App></root>");
        LinkedList<NvApp> apps = NvHTTP.getAppListByReader(new StringReader(xml.toString()));
        assertEquals(1, apps.size());
        assertEquals(32, apps.get(0).getAliases().size());
        assertEquals("a31", apps.get(0).getAliases().get(31));
    }
}
