package org.cocos2dx.lib;

import android.app.Activity;

public class Cocos2dxHelper {
    private static Activity sActivity;
    public static void setActivity(Activity act) { sActivity = act; }
    public static Activity getActivity() { return sActivity; }
    public static String getCocos2dxWritablePath() {
        return sActivity != null ? sActivity.getFilesDir().getAbsolutePath() : "";
    }
    public static void runOnGLThread(Runnable r) {
        // No-op in headless ForgeBridgeServer (native filters live in libapp.so)
    }
}
