package android.os;

public class Debug {
    public static long getNativeHeapAllocatedSize() { return 64L * 1024 * 1024; }
    public static long getNativeHeapSize() { return 256L * 1024 * 1024; }
    public static long getNativeHeapFreeSize() { return 192L * 1024 * 1024; }
    public static long getPss() { return 128L * 1024; }
    public static boolean isDebuggerConnected() { return false; }
}
