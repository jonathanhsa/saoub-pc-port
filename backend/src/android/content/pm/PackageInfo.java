package android.content.pm;

public class PackageInfo {
    public String packageName = "com.bandainamcoent.saoubf";
    public String versionName = "1.9.62";
    public int versionCode = 119062;
    public long firstInstallTime = System.currentTimeMillis();
    public long lastUpdateTime = System.currentTimeMillis();
    public ApplicationInfo applicationInfo = new ApplicationInfo();
    public long getLongVersionCode() { return versionCode; }
}
