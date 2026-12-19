package android.app;

import android.content.Context;
import java.io.File;

public class Activity extends Context {
    public Activity(File dataRoot, File apkFile) throws Exception {
        super(dataRoot, apkFile);
    }
    public void runOnUiThread(Runnable r) { if (r != null) r.run(); }
}
