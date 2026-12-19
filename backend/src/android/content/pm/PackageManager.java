package android.content.pm;

public class PackageManager {
    public static class NameNotFoundException extends Exception {}
    private final PackageInfo info = new PackageInfo();
    public PackageInfo getPackageInfo(String pkg, int flags) throws NameNotFoundException { return info; }
}
