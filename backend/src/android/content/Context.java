package android.content;

import android.content.pm.*;
import android.content.res.AssetManager;
import java.io.File;
import java.util.*;

public class Context {
    private final File filesDir;
    private final File cacheDir;
    private final File prefsDir;
    private final AssetManager assets;
    private final PackageManager pm = new PackageManager();
    private final ApplicationInfo appInfo = new ApplicationInfo();
    private final Map<String, SharedPreferences> prefs = new HashMap<>();

    public Context(File dataRoot, File apkFile) throws Exception {
        this.filesDir = new File(dataRoot, "files");
        this.cacheDir = new File(dataRoot, "cache");
        this.prefsDir = new File(dataRoot, "shared_prefs");
        this.filesDir.mkdirs();
        this.cacheDir.mkdirs();
        this.prefsDir.mkdirs();
        this.assets = new AssetManager(apkFile);
        this.appInfo.dataDir = dataRoot.getAbsolutePath();
        this.appInfo.sourceDir = apkFile.getAbsolutePath();
    }

    public Context getApplicationContext() { return this; }
    public AssetManager getAssets() { return assets; }
    public File getFilesDir() { return filesDir; }
    public File getNoBackupFilesDir() {
        File f = new File(filesDir.getParentFile(), "no_backup");
        f.mkdirs();
        return f;
    }
    public File getCacheDir() { return cacheDir; }
    public File getCodeCacheDir() { return cacheDir; }
    public File getExternalCacheDir() { return cacheDir; }
    public File getDataDir() { return filesDir.getParentFile(); }
    public File getDir(String name, int mode) {
        File f = new File(filesDir.getParentFile(), "app_" + (name == null ? "default" : name));
        f.mkdirs();
        return f;
    }
    public File getExternalFilesDir(String type) {
        File f = (type == null || type.isEmpty()) ? filesDir : new File(filesDir, type);
        f.mkdirs();
        return f;
    }
    public File getDatabasePath(String name) {
        File d = new File(filesDir.getParentFile(), "databases");
        d.mkdirs();
        return new File(d, name);
    }
    public String getPackageName() { return "com.bandainamcoent.saoubf"; }
    public PackageManager getPackageManager() { return pm; }
    public ApplicationInfo getApplicationInfo() { return appInfo; }
    public static final String ACTIVITY_SERVICE = "activity";
    public Object getSystemService(String name) {
        if (ACTIVITY_SERVICE.equals(name)) return new android.app.ActivityManager();
        return null;
    }
    public ContentResolver getContentResolver() { return new ContentResolver(); }
    public synchronized SharedPreferences getSharedPreferences(String name, int mode) {
        return prefs.computeIfAbsent(name, n -> new FileSharedPreferences(new File(prefsDir, n + ".json")));
    }
}
