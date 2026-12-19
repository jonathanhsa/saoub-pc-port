package android.os;

import java.io.File;

public class StatFs {
    private final File f;
    public StatFs(String path) { this.f = new File(path); }
    public long getAvailableBytes() { return f.getUsableSpace(); }
    public long getTotalBytes() { return f.getTotalSpace(); }
    public long getFreeBytes() { return f.getFreeSpace(); }
}
