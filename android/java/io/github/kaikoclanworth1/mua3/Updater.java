// MUA3 Native - the launcher's updater: asks GitHub for the port's newest release, downloads its Android package and
// hands it to Android's own installer, which asks the player to confirm. The same source and version rule as the PC
// launcher (src/setup/updater.cpp).
//
// What a release must hold for this to find it: a tag like v0.4.14 and one asset whose name ends in
// "-Android-arm64.apk", signed with the key this app is signed with.
//
// Checked before anything is installed: the address is https, the downloaded file has the size the release gives,
// it is this app's package, not older than the installed one, and signed with the same certificate. The request
// carries a client name and nothing about the phone or the player.

package io.github.kaikoclanworth1.mua3;

import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.Arrays;
import javax.net.ssl.HttpsURLConnection;
import org.json.JSONArray;
import org.json.JSONObject;

final class Updater {
    static final String API = "https://api.github.com/repos/KaikoClanworth1/mua3-native/releases/latest";
    static final String SUFFIX = "-Android-arm64.apk";
    static final String CLIENT = "MUA3Native-launcher";
    static final String ACTION_INSTALL = "io.github.kaikoclanworth1.mua3.INSTALL_RESULT";
    private static final long MAX_APK = 512L << 20;

    static final class Release {
        String version = ""; // "v0.4.14"
        String notes = "";   // what's new (the release's text)
        String name = "";    // the Android package's file name
        String url = "";
        long size;
    }

    interface Progress { void at(long done, long total); }

    private Updater() {}

    // Numbers of a version ("v0.4.14", "0.4.13-78-gabc"): the PC launcher's rule.
    private static ArrayList<Integer> numbers(String v) {
        ArrayList<Integer> n = new ArrayList<>();
        int i = 0;
        while (i < v.length() && (v.charAt(i) == 'v' || v.charAt(i) == 'V' || v.charAt(i) == ' '))
            i++;
        while (i < v.length() && Character.isDigit(v.charAt(i))) {
            long x = 0;
            while (i < v.length() && Character.isDigit(v.charAt(i)))
                x = Math.min(x * 10 + (v.charAt(i++) - '0'), 1000000);
            n.add((int) x);
            if (i < v.length() && v.charAt(i) == '.')
                i++;
            else
                break;
        }
        return n;
    }

    // True when version `a` is newer than `b`. False when either has no numbers.
    static boolean newer(String a, String b) {
        ArrayList<Integer> x = numbers(a), y = numbers(b);
        if (x.isEmpty() || y.isEmpty())
            return false;
        for (int i = 0; i < Math.max(x.size(), y.size()); i++) {
            int p = i < x.size() ? x.get(i) : 0, q = i < y.size() ? y.get(i) : 0;
            if (p != q)
                return p > q;
        }
        return false;
    }

    private static HttpURLConnection open(String address) throws Exception {
        if (!address.startsWith("https://"))
            throw new Exception("the address is not https");
        HttpsURLConnection c = (HttpsURLConnection) new URL(address).openConnection();
        c.setConnectTimeout(15000);
        c.setReadTimeout(20000);
        c.setInstanceFollowRedirects(true); // (https to https only: the platform never follows a redirect to http)
        c.setRequestProperty("User-Agent", CLIENT);
        return c;
    }

    private static String text(InputStream in, int limit) throws Exception {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[16384];
        for (int n; (n = in.read(buf)) > 0;) {
            out.write(buf, 0, n);
            if (out.size() > limit)
                throw new Exception("the answer is too long");
        }
        return out.toString("UTF-8");
    }

    // The newest release. `test`: a saved answer in a file (test builds), which may name a local package file.
    static Release latest(File test) throws Exception {
        String json;
        if (test != null) {
            try (InputStream in = new FileInputStream(test)) {
                json = text(in, 4 << 20);
            }
        } else {
            HttpURLConnection c = open(API);
            c.setRequestProperty("Accept", "application/vnd.github+json");
            try {
                int code = c.getResponseCode();
                if (code == 404)
                    throw new Exception("there is no release yet");
                if (code != 200)
                    throw new Exception("no answer from GitHub (" + code + ")");
                try (InputStream in = c.getInputStream()) {
                    json = text(in, 4 << 20);
                }
            } finally {
                c.disconnect();
            }
        }
        JSONObject o = new JSONObject(json);
        Release r = new Release();
        r.version = o.optString("tag_name", "");
        r.notes = o.optString("body", "").replace("\r", "").trim();
        JSONArray assets = o.optJSONArray("assets");
        for (int i = 0; assets != null && i < assets.length(); i++) {
            JSONObject a = assets.getJSONObject(i);
            String name = a.optString("name", "");
            if (name.endsWith(SUFFIX) && name.indexOf('/') < 0 && name.indexOf('\\') < 0) {
                r.name = name;
                r.url = a.optString("browser_download_url", "");
                r.size = a.optLong("size", 0);
                break;
            }
        }
        if (numbers(r.version).isEmpty())
            throw new Exception("GitHub's answer has no version");
        boolean local = test != null && r.url.startsWith("file:///");
        if (r.name.isEmpty())
            r.url = ""; // (a release without an Android package: nothing to update to)
        else if ((!r.url.startsWith("https://") && !local) || r.size <= 0 || r.size > MAX_APK)
            throw new Exception("the release's Android package has no usable address or size");
        return r;
    }

    // Downloads the release's package into `folder` (emptied first). The file's size must be the release's.
    static File download(Release r, File folder, boolean test, Progress progress) throws Exception {
        File[] old = folder.listFiles();
        if (old != null)
            for (File f : old)
                f.delete();
        folder.mkdirs();
        File out = new File(folder, "update.apk");
        HttpURLConnection c = null;
        InputStream in;
        if (test && r.url.startsWith("file:///")) {
            in = new FileInputStream(r.url.substring(7));
        } else {
            c = open(r.url);
            c.setRequestProperty("Accept", "application/octet-stream");
            int code = c.getResponseCode();
            if (code != 200) {
                c.disconnect();
                throw new Exception("the download did not start (" + code + ")");
            }
            if (!c.getURL().getProtocol().equals("https")) {
                c.disconnect();
                throw new Exception("the download left https");
            }
            in = c.getInputStream();
        }
        long done = 0;
        try (InputStream src = in; OutputStream dst = new FileOutputStream(out)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = src.read(buf)) > 0;) {
                done += n;
                if (done > r.size)
                    throw new Exception("the file is larger than the release says");
                dst.write(buf, 0, n);
                progress.at(done, r.size);
            }
        } finally {
            if (c != null)
                c.disconnect();
        }
        if (done != r.size) {
            out.delete();
            throw new Exception("the download is incomplete (" + done + " of " + r.size + " bytes)");
        }
        return out;
    }

    private static Signature[] signers(PackageInfo p) {
        if (p == null || p.signingInfo == null)
            return null;
        return p.signingInfo.hasMultipleSigners() ? p.signingInfo.getApkContentsSigners() : p.signingInfo.getSigningCertificateHistory();
    }

    // Empty when `apk` is an update of this app that Android will accept; else why not, for the player.
    static String verify(Context ctx, File apk) {
        try {
            PackageManager pm = ctx.getPackageManager();
            PackageInfo mine = pm.getPackageInfo(ctx.getPackageName(), PackageManager.GET_SIGNING_CERTIFICATES);
            PackageInfo theirs = pm.getPackageArchiveInfo(apk.getPath(), PackageManager.GET_SIGNING_CERTIFICATES);
            if (theirs == null)
                return "The downloaded file is not an Android app.";
            if (!ctx.getPackageName().equals(theirs.packageName))
                return "The downloaded file is another app (" + theirs.packageName + "), not MUA3 Native.";
            Signature[] a = signers(mine), b = signers(theirs);
            if (a == null || b == null || a.length == 0 || b.length == 0)
                return "The downloaded file's signature could not be read.";
            // (the newest certificate of each: the one the file is signed with now)
            if (!Arrays.equals(a[a.length - 1].toByteArray(), b[b.length - 1].toByteArray()))
                return "The downloaded file is not signed by MUA3 Native's key. It was not installed.";
            if (theirs.getLongVersionCode() < mine.getLongVersionCode())
                return "The downloaded file is an older version than the one installed.";
            return "";
        } catch (Exception e) {
            return "The downloaded file could not be checked.";
        }
    }

    // Hands `apk` to Android's installer. The answer comes to `target` as an intent with ACTION_INSTALL: first the
    // system's own "update this app?" screen to show, then the result.
    static void install(Context ctx, File apk, Class<?> target) throws Exception {
        PackageInstaller installer = ctx.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params = new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(ctx.getPackageName());
        params.setSize(apk.length());
        int id = installer.createSession(params);
        try (PackageInstaller.Session session = installer.openSession(id)) {
            try (InputStream in = new FileInputStream(apk); OutputStream out = session.openWrite("update.apk", 0, apk.length())) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0;)
                    out.write(buf, 0, n);
                session.fsync(out);
            }
            Intent back = new Intent(ctx, target).setAction(ACTION_INSTALL).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
            PendingIntent result = PendingIntent.getActivity(ctx, id, back, PendingIntent.FLAG_UPDATE_CURRENT | (android.os.Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0));
            session.commit(result.getIntentSender());
        }
    }
}
