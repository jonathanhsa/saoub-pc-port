package android.app;

import android.content.Context;
import java.io.File;

public class Activity extends Context {
    private final Application app;
    public Activity(File dataRoot, File apkFile) throws Exception {
        super(dataRoot, apkFile);
        this.app = new Application(dataRoot, apkFile);
    }
    public Application getApplication() { return app; }
    public void runOnUiThread(Runnable r) { if (r != null) r.run(); }
}
