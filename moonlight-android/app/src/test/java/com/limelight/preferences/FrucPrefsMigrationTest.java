package com.limelight.preferences;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import android.content.SharedPreferences;

import org.junit.Test;

import java.util.HashMap;
import java.util.Map;
import java.util.Set;

public class FrucPrefsMigrationTest {
    private static final String ENABLE = "checkbox_enable_fruc";
    private static final String ASSIST = "checkbox_fruc_server_assist";
    private static final String TRIPLE = "checkbox_fruc_server_triple";

    private final Map<String, Object> stored = new HashMap<>();
    private int writes;

    private void migrate() {
        PreferenceConfiguration.migrateFrucPrefs(new MapPreferences());
    }

    @Test
    public void tripleStaysOnlyIfItWasInUse() {
        stored.put(ASSIST, true);
        stored.put(TRIPLE, true);
        migrate();
        assertEquals(true, stored.get(TRIPLE));

        stored.clear();
        stored.put(ASSIST, false);
        stored.put(TRIPLE, true);
        migrate();
        assertEquals(false, stored.get(TRIPLE));

        // 從沒動過「主機協力」的人（預設關）也一樣
        stored.clear();
        stored.put(TRIPLE, true);
        migrate();
        assertEquals(false, stored.get(TRIPLE));
    }

    @Test
    public void multipathIsTurnedOnOnlyOnce() {
        stored.put("checkbox_enable_mpquic", false);
        PreferenceConfiguration.migrateMpQuicDefault(new MapPreferences());
        assertEquals(true, stored.get("checkbox_enable_mpquic"));

        // 轉換之後自己關掉的，照存的值
        stored.put("checkbox_enable_mpquic", false);
        PreferenceConfiguration.migrateMpQuicDefault(new MapPreferences());
        assertEquals(false, stored.get("checkbox_enable_mpquic"));
    }

    @Test
    public void removedSettingsAreCleared() {
        stored.put(ENABLE, true);
        stored.put(ASSIST, false);
        stored.put("list_fruc_quality", "0");
        stored.put("checkbox_fruc_backend_vulkan", true);
        migrate();
        assertEquals("interpolation itself is left as it was", true, stored.get(ENABLE));
        assertFalse(stored.containsKey(ASSIST));
        assertNull(stored.get("list_fruc_quality"));
        assertNull(stored.get("checkbox_fruc_backend_vulkan"));
    }

    @Test
    public void runsOnlyOnce() {
        migrate();
        assertEquals(1, writes);
        stored.put(TRIPLE, true);
        migrate();
        assertEquals(1, writes);
        assertTrue((Boolean) stored.get(TRIPLE));
    }

    @Test
    public void touchModeTakesOverTheTrackpadSwitch() {
        stored.put("checkbox_touchscreen_trackpad", false);
        PreferenceConfiguration.migrateTouchMode(new MapPreferences(), true);
        assertEquals("turned off by hand: stays the mouse", "mouse", stored.get("list_touch_mode"));
        assertFalse(stored.containsKey("checkbox_touchscreen_trackpad"));

        stored.clear();
        stored.put("checkbox_touchscreen_trackpad", true);
        PreferenceConfiguration.migrateTouchMode(new MapPreferences(), false);
        assertEquals("trackpad", stored.get("list_touch_mode"));

        stored.clear();
        PreferenceConfiguration.migrateTouchMode(new MapPreferences(), true);
        assertEquals("new install on a wall panel", "touch", stored.get("list_touch_mode"));
    }

    private final class MapPreferences implements SharedPreferences {
        @SuppressWarnings("unchecked")
        private <T> T get(String key, T def) {
            return stored.containsKey(key) ? (T) stored.get(key) : def;
        }

        @Override public Map<String, ?> getAll() { return stored; }
        @Override public String getString(String key, String def) { return get(key, def); }
        @Override public Set<String> getStringSet(String key, Set<String> def) { return get(key, def); }
        @Override public int getInt(String key, int def) { return get(key, def); }
        @Override public long getLong(String key, long def) { return get(key, def); }
        @Override public float getFloat(String key, float def) { return get(key, def); }
        @Override public boolean getBoolean(String key, boolean def) { return get(key, def); }
        @Override public boolean contains(String key) { return stored.containsKey(key); }
        @Override public Editor edit() { return new MapEditor(); }
        @Override public void registerOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener l) { }
        @Override public void unregisterOnSharedPreferenceChangeListener(OnSharedPreferenceChangeListener l) { }
    }

    private final class MapEditor implements SharedPreferences.Editor {
        private final Map<String, Object> pending = new HashMap<>(stored);

        private SharedPreferences.Editor put(String key, Object value) {
            pending.put(key, value);
            return this;
        }

        @Override public SharedPreferences.Editor putString(String key, String v) { return put(key, v); }
        @Override public SharedPreferences.Editor putStringSet(String key, Set<String> v) { return put(key, v); }
        @Override public SharedPreferences.Editor putInt(String key, int v) { return put(key, v); }
        @Override public SharedPreferences.Editor putLong(String key, long v) { return put(key, v); }
        @Override public SharedPreferences.Editor putFloat(String key, float v) { return put(key, v); }
        @Override public SharedPreferences.Editor putBoolean(String key, boolean v) { return put(key, v); }

        @Override
        public SharedPreferences.Editor remove(String key) {
            pending.remove(key);
            return this;
        }

        @Override
        public SharedPreferences.Editor clear() {
            pending.clear();
            return this;
        }

        @Override
        public boolean commit() {
            writes++;
            stored.clear();
            stored.putAll(pending);
            return true;
        }

        @Override
        public void apply() {
            commit();
        }
    }
}
