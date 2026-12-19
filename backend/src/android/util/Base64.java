package android.util;

import java.nio.charset.StandardCharsets;

public final class Base64 {
    public static final int DEFAULT = 0;
    public static final int NO_PADDING = 1;
    public static final int NO_WRAP = 2;
    public static final int CRLF = 4;
    public static final int URL_SAFE = 8;

    public static byte[] decode(String str, int flags) {
        if (str == null) return new byte[0];
        String s = str.replaceAll("\\s+", "");
        if ((flags & URL_SAFE) != 0) return java.util.Base64.getUrlDecoder().decode(s);
        return java.util.Base64.getDecoder().decode(s);
    }
    public static byte[] decode(byte[] input, int flags) {
        return decode(new String(input, StandardCharsets.UTF_8), flags);
    }
    public static String encodeToString(byte[] input, int flags) {
        java.util.Base64.Encoder enc = (flags & URL_SAFE) != 0
            ? java.util.Base64.getUrlEncoder()
            : java.util.Base64.getEncoder();
        if ((flags & NO_PADDING) != 0) enc = enc.withoutPadding();
        return enc.encodeToString(input);
    }
    public static byte[] encode(byte[] input, int flags) {
        return encodeToString(input, flags).getBytes(StandardCharsets.UTF_8);
    }
}
