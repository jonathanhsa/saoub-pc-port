package android.content;

import org.json.*;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;

public class FileSharedPreferences implements SharedPreferences {
    private final File file;
    private final Map<String, Object> map = new LinkedHashMap<>();

    public FileSharedPreferences(File file) {
        this.file = file;
        load();
    }

    private synchronized void load() {
        if (!file.exists()) return;
        try {
            String txt = Files.readString(file.toPath(), StandardCharsets.UTF_8);
            JSONObject obj = new JSONObject(txt);
            for (String k : obj.keySet()) {
                Object v = obj.get(k);
                if (v == JSONObject.NULL) continue;
                if (v instanceof JSONArray arr) {
                    Set<String> s = new LinkedHashSet<>();
                    for (int i = 0; i < arr.length(); i++) s.add(arr.optString(i));
                    map.put(k, s);
                } else {
                    map.put(k, v);
                }
            }
        } catch (Exception ignored) {}
    }

    private synchronized void save() {
        try {
            File p = file.getParentFile();
            if (p != null) p.mkdirs();
            JSONObject obj = new JSONObject();
            for (var e : map.entrySet()) {
                if (e.getValue() instanceof Set<?> s) {
                    obj.put(e.getKey(), new JSONArray(s));
                } else {
                    obj.put(e.getKey(), e.getValue());
                }
            }
            Files.writeString(file.toPath(), obj.toString(2), StandardCharsets.UTF_8);
        } catch (Exception ignored) {}
    }

    @Override public synchronized Map<String, ?> getAll() { return new LinkedHashMap<>(map); }
    @Override public synchronized String getString(String k, String d) { Object v = map.get(k); return v instanceof String s ? s : d; }
    @SuppressWarnings("unchecked")
    @Override public synchronized Set<String> getStringSet(String k, Set<String> d) { Object v = map.get(k); return v instanceof Set<?> s ? new LinkedHashSet<>((Set<String>)s) : d; }
    @Override public synchronized int getInt(String k, int d) { Object v = map.get(k); return v instanceof Number n ? n.intValue() : d; }
    @Override public synchronized long getLong(String k, long d) { Object v = map.get(k); return v instanceof Number n ? n.longValue() : d; }
    @Override public synchronized float getFloat(String k, float d) { Object v = map.get(k); return v instanceof Number n ? n.floatValue() : d; }
    @Override public synchronized boolean getBoolean(String k, boolean d) { Object v = map.get(k); return v instanceof Boolean b ? b : d; }
    @Override public synchronized boolean contains(String k) { return map.containsKey(k); }

    @Override
    public Editor edit() {
        return new Editor() {
            private final Map<String, Object> pending = new LinkedHashMap<>();
            private final Set<String> removed = new HashSet<>();
            private boolean cleared = false;

            @Override public Editor putString(String k, String v) { if (v == null) removed.add(k); else pending.put(k, v); return this; }
            @Override public Editor putStringSet(String k, Set<String> v) { if (v == null) removed.add(k); else pending.put(k, new LinkedHashSet<>(v)); return this; }
            @Override public Editor putInt(String k, int v) { pending.put(k, v); return this; }
            @Override public Editor putLong(String k, long v) { pending.put(k, v); return this; }
            @Override public Editor putFloat(String k, float v) { pending.put(k, v); return this; }
            @Override public Editor putBoolean(String k, boolean v) { pending.put(k, v); return this; }
            @Override public Editor remove(String k) { removed.add(k); pending.remove(k); return this; }
            @Override public Editor clear() { cleared = true; pending.clear(); removed.clear(); return this; }
            @Override public boolean commit() {
                synchronized (FileSharedPreferences.this) {
                    if (cleared) map.clear();
                    for (String k : removed) map.remove(k);
                    map.putAll(pending);
                    save();
                }
                return true;
            }
            @Override public void apply() { commit(); }
        };
    }
}
