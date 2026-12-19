package android.net;

import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;

public class Uri {
    private final String s;
    private Uri(String s) { this.s = s; }
    public static Uri parse(String s) { return new Uri(s == null ? "" : s); }
    public static String encode(String s) {
        if (s == null) return "";
        return URLEncoder.encode(s, StandardCharsets.UTF_8).replace("+", "%20");
    }
    @Override public String toString() { return s; }
}
