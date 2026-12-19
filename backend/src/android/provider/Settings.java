package android.provider;

import android.content.ContentResolver;

public final class Settings {
    public static final class Secure {
        public static final String ANDROID_ID = "android_id";
        public static String getString(ContentResolver cr, String name) {
            return "saoub-pc-native-0001";
        }
    }
}
