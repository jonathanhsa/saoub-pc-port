package android.content.res;

import java.io.*;
import java.util.*;
import java.util.zip.*;

public class AssetManager {
    private final ZipFile apk;

    public AssetManager(File apkFile) throws IOException {
        this.apk = new ZipFile(apkFile);
    }

    public InputStream open(String fileName) throws IOException {
        String norm = fileName.startsWith("/") ? fileName.substring(1) : fileName;
        ZipEntry e = apk.getEntry("assets/" + norm);
        if (e == null) throw new FileNotFoundException("APK asset not found: " + fileName);
        return apk.getInputStream(e);
    }

    public InputStream open(String fileName, int accessMode) throws IOException {
        return open(fileName);
    }

    public String[] list(String path) throws IOException {
        String prefix = "assets/" + (path == null || path.isEmpty() ? "" : (path.endsWith("/") ? path : path + "/"));
        Set<String> out = new LinkedHashSet<>();
        Enumeration<? extends ZipEntry> en = apk.entries();
        while (en.hasMoreElements()) {
            String n = en.nextElement().getName();
            if (n.startsWith(prefix) && n.length() > prefix.length()) {
                String rest = n.substring(prefix.length());
                int sl = rest.indexOf('/');
                out.add(sl >= 0 ? rest.substring(0, sl) : rest);
            }
        }
        return out.toArray(new String[0]);
    }
}
