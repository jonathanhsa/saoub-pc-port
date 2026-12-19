package android.util;

import java.io.*;
import java.nio.file.*;

public class AtomicFile {
    private final File base;
    private final File tmp;

    public AtomicFile(File baseName) {
        this.base = baseName;
        this.tmp = new File(baseName.getPath() + ".new");
    }

    public File getBaseFile() { return base; }
    public void delete() { base.delete(); tmp.delete(); }

    public FileOutputStream startWrite() throws IOException {
        File p = base.getParentFile();
        if (p != null) p.mkdirs();
        return new FileOutputStream(tmp);
    }

    public void finishWrite(FileOutputStream str) {
        if (str != null) {
            try { str.getFD().sync(); } catch (Exception ignored) {}
            try { str.close(); } catch (Exception ignored) {}
            try { Files.move(tmp.toPath(), base.toPath(), StandardCopyOption.REPLACE_EXISTING); }
            catch (Exception e) { tmp.renameTo(base); }
        }
    }

    public void failWrite(FileOutputStream str) {
        if (str != null) {
            try { str.close(); } catch (Exception ignored) {}
            tmp.delete();
        }
    }

    public FileInputStream openRead() throws FileNotFoundException {
        return new FileInputStream(base);
    }

    public byte[] readFully() throws IOException {
        return Files.readAllBytes(base.toPath());
    }
}
