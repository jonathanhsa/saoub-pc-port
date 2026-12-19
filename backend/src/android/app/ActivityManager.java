package android.app;

public class ActivityManager {
    public static class MemoryInfo {
        public long availMem = 4L * 1024 * 1024 * 1024;
        public long totalMem = 16L * 1024 * 1024 * 1024;
        public boolean lowMemory = false;
        public long threshold = 256L * 1024 * 1024;
    }
    public void getMemoryInfo(MemoryInfo outInfo) {
        if (outInfo != null) {
            outInfo.availMem = 4L * 1024 * 1024 * 1024;
            outInfo.totalMem = 16L * 1024 * 1024 * 1024;
            outInfo.lowMemory = false;
        }
    }
}
