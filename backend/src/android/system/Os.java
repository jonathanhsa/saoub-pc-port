package android.system;

public final class Os {
    public static long sysconf(int name) {
        if (name == OsConstants._SC_PAGESIZE) return 4096L;
        if (name == OsConstants._SC_CLK_TCK) return 100L;
        return Runtime.getRuntime().availableProcessors();
    }
}
