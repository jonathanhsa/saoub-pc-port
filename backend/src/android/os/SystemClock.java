package android.os;

public final class SystemClock {
    private static final long START_NS = System.nanoTime();
    public static long elapsedRealtime() { return (System.nanoTime() - START_NS) / 1_000_000L; }
    public static long uptimeMillis() { return elapsedRealtime(); }
    public static void sleep(long ms) { try { Thread.sleep(ms); } catch (InterruptedException ignored) {} }
}
