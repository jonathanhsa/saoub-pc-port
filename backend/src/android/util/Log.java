package android.util;

import java.nio.charset.StandardCharsets;

public final class Log {
    public static int v(String t, String m) { return 0; }
    public static int d(String t, String m) { return 0; }
    public static int i(String t, String m) { System.out.println("[I/" + t + "] " + m); return 0; }
    public static int w(String t, String m) { System.err.println("[W/" + t + "] " + m); return 0; }
    public static int w(String t, String m, Throwable tr) { System.err.println("[W/" + t + "] " + m + ": " + tr); return 0; }
    public static int w(String t, Throwable tr) { System.err.println("[W/" + t + "] " + tr); return 0; }
    public static int e(String t, String m) { System.err.println("[E/" + t + "] " + m); return 0; }
    public static int e(String t, String m, Throwable tr) { System.err.println("[E/" + t + "] " + m + ": " + tr); return 0; }
    public static String getStackTraceString(Throwable tr) { return tr == null ? "" : tr.toString(); }
}
