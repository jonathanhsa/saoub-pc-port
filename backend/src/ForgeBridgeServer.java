import android.app.Activity;
import com.sun.net.httpserver.*;
import java.io.*;
import java.net.*;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.Executors;
import net.wrightflyer.toybox.OfflineConnection;
import org.cocos2dx.lib.Cocos2dxHelper;

public class ForgeBridgeServer {
    private static final Object API_LOCK = new Object();
    public static void main(String[] args) throws Exception {
        Thread.setDefaultUncaughtExceptionHandler((th, ex) -> {
            System.err.println("[bridge-uncaught " + th.getName() + "] " + ex);
            ex.printStackTrace(System.err);
        });
        int port = Integer.parseInt(System.getProperty("forge.port", "28080"));
        File dataRoot = new File(System.getProperty("forge.dataRoot",
            "C:\\Users\\CRUX1AL\\Project\\SAOUB PORT\\build\\fs\\data\\user\\0\\com.bandainamcoent.saoubf"));
        File apkFile = new File(System.getProperty("forge.apk",
            "C:\\Users\\CRUX1AL\\Downloads\\Apps\\SAOUB-FORGE-1.9.62.apk"));
        File contentsDir = new File(dataRoot, "files\\contents");
        sBridgeLog = new File(dataRoot, "files\\forge-logs\\bridge.log");

        Activity act = new Activity(dataRoot, apkFile);
        Cocos2dxHelper.setActivity(act);

        // Install FORGE content overlays & 811 scout banner fallback PNGs when APK changed
        try {
            File stamp = new File(contentsDir, ".forge_overlay_stamp");
            String sig = apkFile.getName() + ":" + apkFile.length() + ":" + apkFile.lastModified();
            String prev = stamp.isFile() ? java.nio.file.Files.readString(stamp.toPath()).trim() : "";
            if (!sig.equals(prev)) {
                net.wrightflyer.toybox.OfflineContent.install(act);
                if (stamp.getParentFile() != null) stamp.getParentFile().mkdirs();
                java.nio.file.Files.writeString(stamp.toPath(), sig);
                System.out.println("[forge-bridge] OfflineContent.install() complete!");
            }
            File filesDir = new File(dataRoot, "files");
            File bannerStamp = new File(contentsDir, ".forge-banner-fallback-v1");
            if (!bannerStamp.isFile()) {
                Class<?> assetsIface = Class.forName("net.wrightflyer.toybox.OfflineLanguages$Assets");
                Object assetsProxy = java.lang.reflect.Proxy.newProxyInstance(
                    assetsIface.getClassLoader(),
                    new Class<?>[] { assetsIface },
                    (proxy, m, margs) -> {
                        if ("open".equals(m.getName()) && margs != null && margs.length == 1) {
                            return act.getAssets().open((String) margs[0]);
                        }
                        return null;
                    }
                );
                net.wrightflyer.toybox.OfflineBannerFallback.class
                    .getMethod("install", File.class, assetsIface)
                    .invoke(null, filesDir, assetsProxy);
                System.out.println("[forge-bridge] OfflineBannerFallback.install() complete!");
            }
        } catch (Throwable t) {
            System.err.println("[forge-bridge] WARN: OfflineContent/BannerFallback install failed: " + t);
            t.printStackTrace(System.err);
            appendBridgeLog("[forge-bridge] WARN: OfflineContent/BannerFallback install failed: " + t);
        }

        // Initialize FORGE save slot manager and mark active save slot as loaded
        try {
            var mSlots = net.wrightflyer.toybox.OfflineBackend.class.getDeclaredMethod("slots", android.content.Context.class);
            mSlots.setAccessible(true);
            Object slotsObj = mSlots.invoke(null, act);
            slotsObj.getClass().getMethod("loaded").invoke(slotsObj);
            System.out.println("[forge-bridge] OfflineSlots initialized & loaded!");
        } catch (Throwable t) {
            System.err.println("[forge-bridge] WARN: OfflineSlots init failed: " + t);
            t.printStackTrace(System.err);
        }

        if (args.length > 0 && "--test".equals(args[0])) {
            System.out.println("[test] calling OfflineBackend.respond(/api/user/pull)...");
            try {
                byte[] res = net.wrightflyer.toybox.OfflineBackend.respond(act, "/api/user/pull", "{}".getBytes(), "op-test-1");
                System.out.println("[test] /api/user/pull len=" + (res == null ? -1 : res.length));
                if (res != null) System.out.println("[test] body=" + new String(res, 0, Math.min(300, res.length)));
                byte[] res2 = net.wrightflyer.toybox.OfflineBackend.respond(act, "/api/login", "{}".getBytes(), "op-test-2");
                System.out.println("[test] /api/login len=" + (res2 == null ? -1 : res2.length));
                if (res2 != null) System.out.println("[test] body2=" + new String(res2, 0, Math.min(300, res2.length)));
            } catch (Throwable t) {
                t.printStackTrace(System.out);
            }
            return;
        }

        HttpServer server = HttpServer.create(new InetSocketAddress("127.0.0.1", port), 64);
        server.setExecutor(Executors.newCachedThreadPool());

        server.createContext("/", ex -> {
            String method = ex.getRequestMethod();
            String rawPath = ex.getRequestURI().getPath();
            String query = ex.getRequestURI().getRawQuery();
            String fullPath = (query != null && !query.isEmpty()) ? (rawPath + "?" + query) : rawPath;
            try {
                // 1. Direct local asset/manifest serving for libcurl (/asset/... or /manifest/... or /hashed/...)
                if (rawPath.equals("/forge/shop/catalog")) {
                    String cat = net.wrightflyer.toybox.OfflineBackend.shopCatalog(act);
                    byte[] data = (cat != null ? cat : "[]").getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/shop/balance")) {
                    String bal = net.wrightflyer.toybox.OfflineBackend.balance();
                    byte[] data = (bal != null ? bal : "{\"free\":0,\"charge\":0,\"total\":0}").getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/shop/catalog-tsv")) {
                    String cat = net.wrightflyer.toybox.OfflineBackend.shopCatalog(act);
                    StringBuilder sb = new StringBuilder();
                    try {
                        org.json.JSONObject root = new org.json.JSONObject(cat);
                        org.json.JSONArray arr = root.getJSONObject("entry").getJSONArray("products");
                        for (int i = 0; i < arr.length(); i++) {
                            org.json.JSONObject o = arr.getJSONObject(i);
                            sb.append(cleanTsv(o.optString("product_id"))).append('\t')
                              .append(cleanTsv(o.optString("name"))).append('\t')
                              .append(cleanTsv(o.optString("description"))).append('\t')
                              .append(cleanTsv(o.optString("formatted_price"))).append('\t')
                              .append(o.optDouble("price", 0.0)).append('\t')
                              .append(o.optLong("total_gem", 0)).append('\t')
                              .append(o.optLong("free_gem", 0)).append('\t')
                              .append(o.optLong("charge_gem", 0)).append('\t')
                              .append(o.optLong("bonus_gem", 0)).append('\t')
                              .append(o.optInt("product_type", 0)).append('\t')
                              .append(o.optInt("limited_count", 0)).append('\t')
                              .append(o.optInt("priority", i + 1)).append('\t')
                              .append(cleanTsv(o.optString("currency_code", "FORGE"))).append('\t')
                              .append(o.optInt("consumable", 1)).append('\n');
                        }
                    } catch (Throwable ignored) {}
                    byte[] data = sb.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "text/plain; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/user-id")) {
                    String uid = "";
                    synchronized (API_LOCK) {
                        uid = readActiveUserId(dataRoot);
                    }
                    byte[] data = uid.getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "text/plain; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/shop/balance-tsv")) {
                    String bal = net.wrightflyer.toybox.OfflineBackend.balance();
                    long free = 0, charge = 0, total = 0;
                    try {
                        org.json.JSONObject e = new org.json.JSONObject(bal).getJSONObject("entry");
                        free = e.optLong("balance_free_gem", 0);
                        charge = e.optLong("balance_charge_gem", 0);
                        total = e.optLong("balance_total_gem", free + charge);
                    } catch (Throwable ignored) {}
                    byte[] data = (free + "\t" + charge + "\t" + total).getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "text/plain");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/shop/buy")) {
                    String pid = new String(ex.getRequestBody().readAllBytes(), java.nio.charset.StandardCharsets.UTF_8).trim();
                    boolean ok = net.wrightflyer.toybox.OfflineBackend.shopCommitted(act, pid);
                    System.out.println("[forge-shop] buy productId=" + pid + " -> " + ok);
                    byte[] data = (ok ? "{\"ok\":true}" : "{\"ok\":false}").getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/calendar")) {
                    org.json.JSONObject snap = net.wrightflyer.toybox.OfflineBackend.calendarSnapshot(act);
                    byte[] data = (snap != null ? snap.toString() : "{}").getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/calendar/move")) {
                    String bodyStr = new String(ex.getRequestBody().readAllBytes(), java.nio.charset.StandardCharsets.UTF_8).trim();
                    org.json.JSONObject req = new org.json.JSONObject(bodyStr);
                    String lane = req.optString("lane", "banner");
                    int week = req.optInt("week", 1);
                    org.json.JSONObject snap;
                    synchronized (API_LOCK) {
                        clearRestartLatch(act);
                        if ("both".equals(lane)) {
                            org.json.JSONObject c1 = new org.json.JSONObject();
                            c1.put("action", "moveContentWeek"); c1.put("lane", "banner"); c1.put("week", week);
                            runForgeIgnoringRestart(act, c1);
                            clearRestartLatch(act);
                            org.json.JSONObject c2 = new org.json.JSONObject();
                            c2.put("action", "moveContentWeek"); c2.put("lane", "event"); c2.put("week", week);
                            runForgeIgnoringRestart(act, c2);
                        } else {
                            org.json.JSONObject cmd = new org.json.JSONObject();
                            cmd.put("action", "moveContentWeek"); cmd.put("lane", lane); cmd.put("week", week);
                            runForgeIgnoringRestart(act, cmd);
                        }
                        clearRestartLatch(act);
                        snap = net.wrightflyer.toybox.OfflineBackend.calendarSnapshot(act);
                    }
                    System.out.println("[forge-calendar] moved " + lane + " -> week " + week);
                    byte[] data = (snap != null ? snap.toString() : "{}").getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/codes/presets")) {
                    byte[] data = loadCodePresetsJson(apkFile).getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.equals("/forge/codes/generate") || rawPath.equals("/forge/codes/redeem")) {
                    boolean doRedeem = rawPath.endsWith("/redeem");
                    String bodyStr = new String(ex.getRequestBody().readAllBytes(), java.nio.charset.StandardCharsets.UTF_8).trim();
                    org.json.JSONObject req = new org.json.JSONObject(bodyStr.isEmpty() ? "{}" : bodyStr);
                    String rawCode = req.optString("code", "").trim();
                    List<String> generated = new ArrayList<>();
                    if (!rawCode.isEmpty()) {
                        generated.add(rawCode);
                    } else {
                        int presetId = req.optInt("presetId", 7);
                        int count = Math.max(1, Math.min(20, req.optInt("count", 1)));
                        for (int i = 0; i < count; i++) {
                            int serial = nextCodeSerial();
                            generated.add(encodeForgeCode(presetId, 0, serial));
                        }
                    }
                    String joined = String.join("\n", generated);
                    org.json.JSONObject resp = new org.json.JSONObject();
                    resp.put("codes", new org.json.JSONArray(generated));
                    if (doRedeem) {
                        org.json.JSONObject result = net.wrightflyer.toybox.OfflineBackend.codeAction(act, joined);
                        resp.put("redeemResult", result != null ? result : new org.json.JSONObject());
                        resp.put("ok", true);
                        System.out.println("[forge-codes] redeemed " + generated.size() + " code(s)");
                    } else {
                        resp.put("ok", true);
                        System.out.println("[forge-codes] generated " + generated.size() + " code(s)");
                    }
                    byte[] data = resp.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8);
                    ex.getResponseHeaders().set("Content-Type", "application/json; charset=utf-8");
                    ex.sendResponseHeaders(200, data.length);
                    try (OutputStream os = ex.getResponseBody()) { os.write(data); }
                    return;
                }
                if (rawPath.endsWith("version_android_zip.manifestenc")) {
                    serveFile(ex, new File(contentsDir, "manifest\\version_android_zip.manifestenc"));
                    return;
                }
                if (rawPath.endsWith("project_android_zip.manifestenc")) {
                    serveFile(ex, new File(contentsDir, "manifest\\project_android_zip.manifestenc"));
                    return;
                }
                if (rawPath.endsWith("bundled_zip.manifestenc")) {
                    serveFile(ex, new File(contentsDir, "manifest\\bundled_zip.manifestenc"));
                    return;
                }
                int hIdx = rawPath.indexOf("/hashed/");
                if (hIdx >= 0) {
                    String rel = rawPath.substring(hIdx + 1).replace('/', File.separatorChar);
                    serveFile(ex, new File(contentsDir, rel));
                    return;
                }

                // 2. Forward all game API / maintenance / keyword requests to official FORGE OfflineConnection!
                byte[] reqBody = ex.getRequestBody().readAllBytes();
                URL targetUrl = new URL("https://api.saoab-ap.wfs.games" + fullPath);
                int code;
                byte[] respBody;
                String ct;
                String opId;
                synchronized (API_LOCK) {
                    if (rawPath.equals("/api/user/push") && reqBody.length > 0) {
                        String reqStr = new String(reqBody, java.nio.charset.StandardCharsets.UTF_8);
                        if (reqStr.contains("\"userId\":100000001")) {
                            String realUid = readActiveUserId(dataRoot);
                            if (!realUid.isEmpty() && !"100000001".equals(realUid)) {
                                reqStr = reqStr.replace("\"userId\":100000001", "\"userId\":" + realUid);
                                reqBody = reqStr.getBytes(java.nio.charset.StandardCharsets.UTF_8);
                                appendBridgeLog("[forge-bridge] sanitized legacy userId 100000001 -> " + realUid + " in /api/user/push");
                            }
                        }
                    }
                    HttpURLConnection conn = (HttpURLConnection) OfflineConnection.open(targetUrl);
                    if ("POST".equalsIgnoreCase(method) || reqBody.length > 0) {
                        conn.setDoOutput(true);
                        try (OutputStream os = conn.getOutputStream()) {
                            os.write(reqBody);
                        }
                    }
                    code = conn.getResponseCode();
                    InputStream is = (code >= 400 && conn.getErrorStream() != null)
                        ? conn.getErrorStream() : conn.getInputStream();
                    respBody = (is != null) ? is.readAllBytes() : new byte[0];
                    ct = conn.getContentType();
                    opId = conn.getHeaderField("X-Operation-Id");
                }
                if (ct == null || ct.isEmpty()) ct = "application/json";
                ex.getResponseHeaders().set("Content-Type", ct);
                if (opId != null) ex.getResponseHeaders().set("X-Operation-Id", opId);

                String line = "[forge-bridge] " + method + " " + rawPath + " -> " + code + " (" + respBody.length + " bytes)";
                System.out.println(line);
                if (code >= 400 || respBody.length <= 64) {
                    String preview = new String(respBody, java.nio.charset.StandardCharsets.UTF_8)
                        .replace('\r', ' ').replace('\n', ' ');
                    if (preview.length() > 200) preview = preview.substring(0, 200);
                    appendBridgeLog(line + " body=" + preview +
                        (rawPath.equals("/api/user/push") && reqBody.length <= 65536
                            ? " req=" + new String(reqBody, java.nio.charset.StandardCharsets.UTF_8)
                            : ""));
                }
                ex.sendResponseHeaders(code > 0 ? code : 200, respBody.length);
                try (OutputStream os = ex.getResponseBody()) {
                    os.write(respBody);
                }
            } catch (Throwable t) {
                System.err.println("[forge-bridge] ERROR on " + rawPath + ": " + t);
                t.printStackTrace(System.err);
                appendBridgeLog("[forge-bridge] ERROR on " + rawPath + ": " + t);
                byte[] err = ("{\"code\":500,\"error\":\"" + t.getClass().getSimpleName() + "\"}").getBytes();
                ex.getResponseHeaders().set("Content-Type", "application/json");
                ex.sendResponseHeaders(500, err.length);
                try (OutputStream os = ex.getResponseBody()) {
                    os.write(err);
                }
            }
        });

        server.start();
        System.out.println("=== FORGE Bridge Server listening on http://127.0.0.1:" + port + " ===");
        System.out.println("    DataRoot: " + dataRoot.getAbsolutePath());
        System.out.println("    APK:      " + apkFile.getAbsolutePath());
    }

    private static File sBridgeLog = null;

    private static void runForgeIgnoringRestart(Activity act, org.json.JSONObject cmd) throws Throwable {
        try {
            net.wrightflyer.toybox.OfflineBackend.forge(act, cmd);
        } catch (Throwable t) {
            if (t instanceof java.io.IOException && t.getMessage() != null && t.getMessage().contains("Restart the game")) {
                // In FORGE 2.0.26, moveContentWeek commits to save-v1.json and then freezes slots before view().
                clearRestartLatch(act);
            } else {
                throw t;
            }
        }
    }

    private static void clearRestartLatch(Activity act) {
        try {
            var f = Class.forName("net.wrightflyer.toybox.OfflineRestart").getDeclaredField("required");
            f.setAccessible(true);
            f.setBoolean(null, false);
        } catch (Throwable ignored) {}
        try {
            var mSlots = net.wrightflyer.toybox.OfflineBackend.class.getDeclaredMethod("slots", android.content.Context.class);
            mSlots.setAccessible(true);
            Object slotsObj = mSlots.invoke(null, act);
            try {
                var ff = slotsObj.getClass().getDeclaredField("frozen");
                ff.setAccessible(true);
                ff.setBoolean(slotsObj, false);
            } catch (Throwable ignored) {}
            try {
                var fl = slotsObj.getClass().getDeclaredField("loaded");
                fl.setAccessible(true);
                fl.setBoolean(slotsObj, true);
            } catch (Throwable ignored) {}
            slotsObj.getClass().getMethod("loaded").invoke(slotsObj);
        } catch (Throwable ignored) {}
    }

    private static String readActiveUserId(File dataRoot) {
        try {
            File slotsDir = new File(dataRoot, "files\\offline\\slots");
            File best = findNewestSaveJson(slotsDir, null);
            if (best == null || !best.isFile()) return "";
            String raw = java.nio.file.Files.readString(best.toPath(), java.nio.charset.StandardCharsets.UTF_8);
            org.json.JSONObject root = new org.json.JSONObject(raw);
            org.json.JSONArray info = root.getJSONObject("tables").getJSONArray("info");
            if (info.length() > 0) {
                long uid = info.getJSONObject(0).optLong("userId", 0L);
                if (uid > 0L) return Long.toString(uid);
            }
        } catch (Throwable ignored) {}
        return "";
    }

    private static File findNewestSaveJson(File dir, File best) {
        if (dir == null || !dir.isDirectory()) return best;
        File[] list = dir.listFiles();
        if (list == null) return best;
        for (File f : list) {
            if (f.isDirectory()) {
                best = findNewestSaveJson(f, best);
            } else if ("save-v1.json".equals(f.getName())) {
                if (best == null || f.lastModified() > best.lastModified()) best = f;
            }
        }
        return best;
    }

    private static synchronized void appendBridgeLog(String msg) {
        try {
            File f = (sBridgeLog != null) ? sBridgeLog : new File("build/bridge.log");
            File p = f.getParentFile();
            if (p != null) p.mkdirs();
            try (FileWriter fw = new FileWriter(f, true)) {
                fw.write(new Date() + " " + msg + "\n");
            }
        } catch (Throwable ignored) {}
    }

    private static String cleanTsv(String s) {
        if (s == null) return "";
        return s.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ');
    }

    private static final String CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    private static String sPresetsCache = null;
    private static int sCodeSerial = (int)((System.currentTimeMillis() / 1000L) & 0x007FFFFFL);

    private static synchronized int nextCodeSerial() {
        sCodeSerial = (sCodeSerial + 1) & 0x00FFFFFF;
        if (sCodeSerial == 0) sCodeSerial = 1;
        return sCodeSerial;
    }

    private static String loadCodePresetsJson(File apkFile) throws Exception {
        if (sPresetsCache != null) return sPresetsCache;
        try (java.util.zip.ZipFile zf = new java.util.zip.ZipFile(apkFile)) {
            java.util.zip.ZipEntry ze = zf.getEntry("assets/offline/code-presets.json");
            if (ze == null) return "{\"presets\":[]}";
            try (InputStream is = zf.getInputStream(ze)) {
                String raw = new String(is.readAllBytes(), java.nio.charset.StandardCharsets.UTF_8);
                org.json.JSONObject root = new org.json.JSONObject(raw);
                org.json.JSONArray src = root.optJSONArray("presets");
                org.json.JSONArray out = new org.json.JSONArray();
                if (src != null) {
                    for (int i = 0; i < src.length(); i++) {
                        org.json.JSONObject p = src.getJSONObject(i);
                        int pid = p.optInt("presetId", 0);
                        String lbl = p.optString("label", "");
                        if (pid <= 0 || pid == 102 || (pid >= 2960 && pid <= 2987) || lbl.endsWith(" Max LB)")) continue;
                        org.json.JSONArray rw = p.optJSONArray("rewards");
                        String cat = p.optString("category", "");
                        if (cat.isEmpty() && rw != null && rw.length() == 1) {
                            int t = rw.getJSONObject(0).optInt("type", 0);
                            if (t == 3) cat = "Diamond Cubes";
                            else if (t == 1001) cat = "Forge Points";
                            else if (t == 5) cat = "Characters";
                            else if (t == 1) cat = "Tickets & Items";
                        }
                        if (cat.isEmpty()) {
                            if (pid >= 2300 && pid < 2400) cat = "Songs";
                            else if (pid >= 2400 && pid < 2600) cat = "Materials";
                            else if (pid >= 2000 && pid < 2200) cat = "Value packs";
                            else cat = "Other";
                        }
                        int amt = (rw != null && rw.length() > 0) ? rw.getJSONObject(0).optInt("amount", 1) : 1;
                        int rid = (rw != null && rw.length() > 0) ? rw.getJSONObject(0).optInt("id", 0) : 0;
                        org.json.JSONObject item = new org.json.JSONObject();
                        item.put("id", pid);
                        item.put("label", lbl);
                        item.put("category", cat);
                        item.put("amount", amt);
                        item.put("rewardId", rid);
                        out.put(item);
                    }
                }
                sPresetsCache = new org.json.JSONObject().put("presets", out).toString();
                return sPresetsCache;
            }
        }
    }

    private static String encodeForgeCode(int presetId, int expiryDay, int serial) throws Exception {
        byte[] secret = hexToBytes("0dc5252dcf1eeb87d9a01b6328ac483e887b3c9a7882197b0307b07fdc21c3ae");
        long payload = ((long)(presetId & 0xFFF) << 40) | ((long)(expiryDay & 0xFFFF) << 24) | (long)(serial & 0xFFFFFF);
        byte[] pBytes = new byte[7];
        long tmp = payload;
        for (int i = 6; i >= 0; i--) { pBytes[i] = (byte)(tmp & 0xFF); tmp >>>= 8; }
        javax.crypto.Mac mac = javax.crypto.Mac.getInstance("HmacSHA256");
        mac.init(new javax.crypto.spec.SecretKeySpec(secret, "HmacSHA256"));
        byte[] sig = mac.doFinal(pBytes);
        java.math.BigInteger val = java.math.BigInteger.valueOf(payload).shiftLeft(48);
        for (int i = 0; i < 6; i++) {
            val = val.or(java.math.BigInteger.valueOf(sig[i] & 0xFFL).shiftLeft(8 * (5 - i)));
        }
        StringBuilder sb = new StringBuilder(20);
        for (int shift = 95; shift >= 0; shift -= 5) {
            int idx = val.shiftRight(shift).intValue() & 31;
            sb.append(CROCKFORD.charAt(idx));
        }
        return "FRG-" + sb.substring(0, 5) + "-" + sb.substring(5, 10) + "-" + sb.substring(10, 15) + "-" + sb.substring(15, 20);
    }

    private static byte[] hexToBytes(String hex) {
        byte[] out = new byte[hex.length() / 2];
        for (int i = 0; i < out.length; i++) {
            out[i] = (byte)Integer.parseInt(hex.substring(i * 2, i * 2 + 2), 16);
        }
        return out;
    }

    private static void serveFile(HttpExchange ex, File f) throws IOException {
        if (!f.exists() || !f.isFile()) {
            System.err.println("[forge-bridge] 404 asset: " + f.getAbsolutePath());
            ex.sendResponseHeaders(404, -1);
            return;
        }
        byte[] data = Files.readAllBytes(f.toPath());
        System.out.println("[forge-bridge] 200 asset: " + f.getName() + " (" + data.length + " bytes)");
        ex.getResponseHeaders().set("Content-Type", "application/octet-stream");
        ex.sendResponseHeaders(200, data.length);
        try (OutputStream os = ex.getResponseBody()) {
            os.write(data);
        }
    }
}
