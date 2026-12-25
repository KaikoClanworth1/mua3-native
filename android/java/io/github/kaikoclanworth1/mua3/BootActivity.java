// MUA3 Native - the launcher: play, install the game from the player's own dump, check or remove the installed
// files. Plain views, no layout resources. The game's data lives in the app's own folder (Android/data/<app>/files/game),
// so nothing needs a storage permission; the dump and prod.keys are picked with Android's file chooser.
//
// Test aids (adb shell am start -n <app>/.BootActivity ...):
//   --ez play true                       straight into the game (other MUA3_* extras go on to it)
//   --es pick_folder MUA3Test   the file chooser opens in that folder of the shared storage
//   --es install_files a.nsp,b.nsp --es install_keys prod.keys [--es install_out folder]
//                                        install from files inside the app's folder

package io.github.kaikoclanworth1.mua3;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.res.ColorStateList;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.StatFs;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.system.Os;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

public class BootActivity extends Activity {
    private static final int BACK = Color.rgb(0x0B, 0x0D, 0x14), PANEL = Color.rgb(0x15, 0x19, 0x24), GOLD = Color.rgb(0xF2, 0xC2, 0x30),
                             TEXT = Color.rgb(0xE6, 0xE6, 0xE6), DIM = Color.rgb(0x8A, 0x90, 0xA0), RED = Color.rgb(0xE8, 0x60, 0x50);
    private static final int PICK_KEYS = 1, PICK_DUMPS = 2, PICK_MOD = 3, PICK_MOD_FOLDER = 4, PICK_DRIVER = 5;
    // Base game, update and DLC unpacked, with room to spare.
    private static final long NEEDED_BYTES = 19L << 30;

    private static final class Dump {
        String name, kind, flags, link;
        long size;
        ParcelFileDescriptor file; // (kept open while the install reads it; null for a test path)
    }

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final ArrayList<Dump> dumps = new ArrayList<>();
    private String keysPath; // the picked prod.keys, copied into the app's cache until the install ends
    private Typeface heading, body;
    private File gameDir, pickDir;
    private LinearLayout side;   // the right column: the current screen's buttons and text
    private TextView status;     // the left column's line about the game
    private boolean installing;  // this screen shows the running install
    private boolean busy;        // a check or a removal is running
    private boolean home;        // the home screen is showing
    private String pickFolder;   // a test extra: where the file chooser opens
    // The updater (Updater.java). updateState: 0 nothing known, 1 checking, 2 up to date, 3 a newer version, 4 downloading,
    // 5 handed to Android's installer, 6 failed.
    private static final int UP_NONE = 0, UP_CHECKING = 1, UP_CURRENT = 2, UP_AVAILABLE = 3, UP_DOWNLOADING = 4, UP_INSTALLING = 5, UP_FAILED = 6;
    private int updateState = UP_NONE, updatePercent;
    private Updater.Release updateRelease;
    private String updateError = "";
    private File updateTestApi;     // test builds: a saved answer in place of GitHub's
    private String updateTestCurrent; // test builds: in place of this build's version
    private Uri testDriver;           // test builds: a package to add at the start (extra driver_file)
    private int testVulkan;           // test builds: in place of the phone's Vulkan version (extra vulkan_version)
    private boolean updateTestDry;    // test builds: download and check, then stop before Android's installer

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        gameDir = new File(getExternalFilesDir(null), "game");
        pickDir = new File(getCacheDir(), "pick");
        try {
            heading = Typeface.createFromAsset(getAssets(), "fonts/Exo2-ExtraBoldItalic.ttf");
            body = Typeface.createFromAsset(getAssets(), "fonts/Exo2-Regular.ttf");
        } catch (Exception e) {
            heading = Typeface.DEFAULT_BOLD;
            body = Typeface.DEFAULT;
        }
        // Start options (the list at the top of this file) are for test builds: a released app ignores every one, so
        // nothing another app or a shortcut sends can steer it.
        Bundle extras = testBuild() ? getIntent().getExtras() : null;
        if (extras != null && extras.getBoolean("play", false) && hasGame()) {
            play();
            finish();
            return;
        }
        if (extras != null)
            pickFolder = extras.getString("pick_folder");
        if (extras != null) {
            // (test builds: a saved answer in the app's own folder, and another "installed" version to compare with)
            if (extras.getString("update_api") != null)
                updateTestApi = new File(extras.getString("update_api"));
            updateTestCurrent = extras.getString("update_current");
            updateTestDry = extras.getBoolean("update_dry", false);
            testVulkan = extras.getInt("vulkan_version", 0);
            // (test builds: a driver package in the app's own folder, added as if picked in the file chooser)
            if (extras.getString("driver_file") != null)
                testDriver = Uri.fromFile(new File(extras.getString("driver_file")));
        }
        buildFrame();
        if (android.os.Build.VERSION.SDK_INT >= 33)
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                                                                       new android.window.OnBackInvokedCallback() {
                                                                           @Override
                                                                           public void onBackInvoked() { handleBack(); }
                                                                       });
        if (Native.installStatus().startsWith(Native.RUNNING + "\t")) {
            showProgress(); // (the launcher was closed and opened again during an install)
        } else if (extras != null && extras.getString("install_files") != null) {
            clearPicks();
            for (String p : extras.getString("install_files").split(","))
                addDump(new File(p).getName(), p, new File(p).length(), null);
            keysPath = extras.getString("install_keys");
            if (extras.getString("install_out") != null) // (a test folder beside the real one)
                gameDir = new File(getExternalFilesDir(null), extras.getString("install_out"));
            startInstall();
        } else if (extras != null && extras.getString("mod_files") != null) {
            // (tests: zips or folders in the app's own folder, added the way picked ones are)
            clearPicks();
            ArrayList<String> names = new ArrayList<>();
            ArrayList<Source> zips = new ArrayList<>();
            for (final String path : extras.getString("mod_files").split(",")) {
                names.add(new File(path).getName());
                zips.add(new Source() {
                    @Override
                    public InputStream open() throws Exception { return new FileInputStream(path); }
                });
            }
            addMods(names, zips, null);
        } else if (testDriver != null) {
            clearPicks();
            takeDriver(testDriver);
        } else if (extras != null && extras.getBoolean("drivers", false)) {
            clearPicks();
            showDrivers(null, false);
        } else if (extras != null && extras.getBoolean("mods", false)) {
            clearPicks();
            showMods(null, false);
        } else {
            clearPicks();
            showHome();
        }
        checkUpdate(false);
        if (Updater.ACTION_INSTALL.equals(getIntent().getAction()))
            installAnswer(getIntent());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (Updater.ACTION_INSTALL.equals(intent.getAction()))
            installAnswer(intent);
    }

    // ---------------------------------------------------------------- the frame

    private int dp(float v) { return Math.round(v * getResources().getDisplayMetrics().density); }

    private TextView text(String s, float sp, int color, Typeface face) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(sp);
        t.setTextColor(color);
        t.setTypeface(face);
        return t;
    }

    private GradientDrawable shape(int fill, int stroke) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(fill);
        g.setCornerRadius(dp(26));
        g.setStroke(dp(2), stroke);
        return g;
    }

    private TextView button(String label, boolean main, View.OnClickListener action) {
        TextView b = text(label, main ? 22 : 17, main ? BACK : TEXT, heading);
        StateListDrawable look = new StateListDrawable();
        look.addState(new int[] {android.R.attr.state_pressed}, shape(Color.WHITE, Color.WHITE));
        look.addState(new int[] {android.R.attr.state_focused}, shape(main ? Color.WHITE : Color.rgb(0x33, 0x2C, 0x12), Color.WHITE));
        look.addState(new int[] {-android.R.attr.state_enabled}, shape(PANEL, Color.rgb(0x30, 0x34, 0x40)));
        look.addState(new int[] {}, shape(main ? GOLD : PANEL, GOLD));
        b.setBackground(look);
        b.setGravity(Gravity.CENTER);
        b.setPadding(dp(22), dp(main ? 14 : 11), dp(22), dp(main ? 14 : 11));
        b.setFocusable(true);
        b.setClickable(true);
        b.setOnClickListener(action);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, dp(6), 0, dp(6));
        b.setLayoutParams(lp);
        return b;
    }

    private void enable(TextView b, boolean on) {
        b.setEnabled(on);
        b.setFocusable(on);
        b.setAlpha(on ? 1.0f : 0.45f);
    }

    private void buildFrame() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.HORIZONTAL);
        root.setBackgroundColor(BACK);
        root.setPadding(dp(36), dp(24), dp(36), dp(24));

        LinearLayout left = new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);
        left.setGravity(Gravity.CENTER_VERTICAL);
        // The game's logo (docs/images/game-logo.png, the README's), at most its own size and a quarter of the
        // screen's height, so the cover screen's low page keeps everything in reach.
        try (java.io.InputStream in = getAssets().open("logo/game-logo.png")) {
            android.graphics.Bitmap logo = android.graphics.BitmapFactory.decodeStream(in);
            if (logo != null) {
                android.widget.ImageView image = new android.widget.ImageView(this);
                image.setImageBitmap(logo);
                image.setAdjustViewBounds(true);
                image.setScaleType(android.widget.ImageView.ScaleType.FIT_START);
                image.setMaxHeight(Math.min(logo.getHeight(), getResources().getDisplayMetrics().heightPixels / 4));
                image.setMaxWidth(logo.getWidth());
                image.setContentDescription("Marvel Ultimate Alliance 3: The Black Order");
                LinearLayout.LayoutParams il = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                il.setMargins(0, 0, 0, dp(10));
                left.addView(image, il);
            }
        } catch (java.io.IOException e) {
            // (a build without the logo: the page is as before)
        }
        left.addView(text("MUA3 NATIVE", 40, GOLD, heading));
        left.addView(text((testBuild() ? "Android test build " : "Android, early test version ") + versionName(), 14, DIM, body));
        View rule = new View(this);
        rule.setBackgroundColor(GOLD);
        LinearLayout.LayoutParams rl = new LinearLayout.LayoutParams(dp(120), dp(3));
        rl.setMargins(0, dp(16), 0, dp(16));
        left.addView(rule, rl);
        status = text("", 16, TEXT, body);
        left.addView(status);
        TextView note = text("A fan-made port. It runs your own copy of the game: nothing of the game comes with this app.", 12, DIM, body);
        LinearLayout.LayoutParams nl = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        nl.setMargins(0, dp(22), dp(24), 0);
        left.addView(note, nl);
        root.addView(left, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.0f));

        side = new LinearLayout(this);
        side.setOrientation(LinearLayout.VERTICAL);
        side.setGravity(Gravity.CENTER_VERTICAL);
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.addView(side, new ScrollView.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        GradientDrawable panel = new GradientDrawable();
        panel.setColor(PANEL);
        panel.setCornerRadius(dp(18));
        scroll.setBackground(panel);
        scroll.setPadding(dp(22), dp(14), dp(22), dp(14));
        root.addView(scroll, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.0f));
        setContentView(root);
    }

    private String versionName() {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception e) {
            return "";
        }
    }

    // An install that was stopped or failed leaves a marker: the folder may then hold a mix of old and new files.
    private File marker() { return new File(gameDir, ".installing"); }
    private boolean hasGame() { return new File(gameDir, "exefs/main").exists() && !marker().exists(); }

    private static String gb(long bytes) { return String.format(Locale.US, "%.1f GB", bytes / 1073741824.0); }

    private long freeBytes() {
        try {
            return new StatFs(getExternalFilesDir(null).getPath()).getAvailableBytes();
        } catch (Exception e) {
            return 0;
        }
    }

    private boolean testBuild() { return (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0; }

    private void play() {
        Intent game = new Intent(this, GameActivity.class);
        if (testBuild() && getIntent().getExtras() != null)
            game.putExtras(getIntent().getExtras());
        Drivers.forgetFellBack(this);
        new File(filesDir(), "start_problem.txt").delete();
        new File(filesDir(), "starting.txt").delete();
        startActivity(game);
    }

    // ---------------------------------------------------------------- a start that failed

    // The game says why it could not start (start_problem.txt: a headline, then what to do), or it ended while
    // starting without saying anything (starting.txt is still there and its process is gone). Shown once.
    private boolean showStartProblem() {
        File problem = new File(filesDir(), "start_problem.txt"), starting = new File(filesDir(), "starting.txt");
        String head, body;
        if (problem.exists()) {
            String[] lines = readText(problem, 4000).split("\n", 2);
            head = lines[0].trim();
            body = lines.length > 1 ? lines[1].trim() : "";
            problem.delete();
            starting.delete();
            if (head.isEmpty())
                return false;
        } else if (starting.exists() && !gameRunning()) {
            starting.delete();
            head = "The game stopped while it was starting.";
            String last = lastLogError();
            android.app.ActivityManager.MemoryInfo mem = new android.app.ActivityManager.MemoryInfo();
            ((android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE)).getMemoryInfo(mem);
            body = (last.isEmpty()
                    ? "It did not say why. Close other apps and try again: the system closes an app that needs more memory than is free"
                            + String.format(Locale.US, " (this phone has %.1f GB, %.1f GB free now).", mem.totalMem / 1e9, mem.availMem / 1e9)
                    : "The last error in its log: " + last)
                    + "\n\nIf it keeps happening, send us the log: Android/data/" + getPackageName() + "/files/mua3.log";
        } else {
            return false;
        }
        home = false;
        side.removeAllViews();
        status.setText(head);
        status.setTextColor(RED);
        side.addView(text(body, 14, TEXT, body()));
        TextView back = button("BACK", true, new View.OnClickListener() {
            @Override
            public void onClick(View v) { showHome(); }
        });
        side.addView(back);
        back.requestFocus();
        return true;
    }

    private Typeface body() { return body; }

    private boolean gameRunning() {
        try {
            for (android.app.ActivityManager.RunningAppProcessInfo p : ((android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE)).getRunningAppProcesses())
                if (p.processName != null && p.processName.endsWith(":game"))
                    return true;
        } catch (Exception e) {
            // (no list: take it as gone)
        }
        return false;
    }

    private static String readText(File f, int max) {
        try (FileInputStream in = new FileInputStream(f)) {
            long skip = f.length() - max;
            if (skip > 0)
                in.skip(skip);
            byte[] b = new byte[max];
            int n = 0, r;
            while (n < max && (r = in.read(b, n, max - n)) > 0)
                n += r;
            return new String(b, 0, n, "UTF-8");
        } catch (Exception e) {
            return "";
        }
    }

    // The newest error line of the game's log, without its time and thread.
    private String lastLogError() {
        String[] lines = readText(new File(filesDir(), "mua3.log"), 16000).split("\n");
        for (int i = lines.length - 1; i >= 0; i--) {
            int at = Math.max(lines[i].indexOf("[ERROR]"), lines[i].indexOf("[FATAL]"));
            if (at >= 0) {
                String s = lines[i].substring(at + 7).trim();
                int close = s.indexOf(']');
                if (s.startsWith("[") && close > 0)
                    s = s.substring(close + 1).trim();
                return s.length() > 300 ? s.substring(0, 300) + "..." : s;
            }
        }
        return "";
    }

    // The Vulkan version the phone's graphics driver offers, as the system lists it (0x403000 = 1.3), 0 = none listed.
    private int vulkanVersion() {
        try {
            for (android.content.pm.FeatureInfo f : getPackageManager().getSystemAvailableFeatures())
                if ("android.hardware.vulkan.version".equals(f.name))
                    return f.version;
        } catch (Exception e) {
            // (no list)
        }
        return 0;
    }

    // Before PLAY or an install of 17 GB: a phone whose driver is older than the game needs is told so.
    private void addVulkanNote() {
        int v = testVulkan != 0 ? testVulkan : vulkanVersion();
        if (v >= 0x403000)
            return;
        String has = v == 0 ? "does not list Vulkan" : "has Vulkan " + (v >> 22) + "." + ((v >> 12) & 0x3ff);
        side.addView(text("This phone's graphics driver " + has + ". The game needs Vulkan 1.3 and will most likely not start here yet. "
                + "We are working on support for older drivers." + (hasGame() ? "" : " You may want to wait before installing the game (about 17 GB)."), 13, RED, body));
    }

    // ---------------------------------------------------------------- home

    // Cool mode is a file in the app's own storage: there, on.
    static boolean coolMode(android.content.Context c) { return new File(c.getFilesDir(), "cool_mode").exists(); }

    private void setCoolMode(boolean on) {
        File f = new File(getFilesDir(), "cool_mode");
        try {
            if (on)
                f.createNewFile();
            else
                f.delete();
        } catch (java.io.IOException e) {
            android.util.Log.e("MUA3", "cool mode: " + e);
        }
    }

    private void showHome() {
        installing = false;
        home = true;
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        side.removeAllViews();
        final boolean have = hasGame();
        status.setText(have ? "The game is installed." : marker().exists() ? "The last install did not finish. Install the game again to play." : "The game is not installed yet.\nYou need your own dump of it (.nsp or .xci) and the prod.keys of your console, on this phone.");
        status.setTextColor(TEXT);
        addUpdateRow();
        addVulkanNote();
        TextView playButton = button("PLAY", true, new View.OnClickListener() {
            @Override
            public void onClick(View v) { play(); }
        });
        enable(playButton, have && !busy);
        side.addView(playButton);
        side.addView(button(have ? "INSTALL AGAIN / ADD UPDATE OR DLC" : "INSTALL THE GAME", !have, new View.OnClickListener() {
            @Override
            public void onClick(View v) { showInstall(); }
        }));
        side.addView(button("MODS", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { showMods(null, false); }
        }));
        // Cool mode: the game at 30 frames a second, for long sessions (docs/android_perf.md: at 60 the phone reaches
        // severe heat in 6-8 minutes of fighting and slows itself down). Off by default.
        final boolean cool = coolMode(this);
        side.addView(button(cool ? "COOL MODE (30 FPS): ON" : "COOL MODE (30 FPS): OFF", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                setCoolMode(!cool);
                showHome();
            }
        }));
        side.addView(text(cool ? "30 frames a second: the phone stays cooler in long sessions." : "The game runs at 60 frames a second. Turn this on if the phone gets hot in long sessions.", 13, TEXT, body));
        // (Custom drivers need the loader, which this version does not carry yet: the page is for test builds.)
        if (driversUsable())
            side.addView(button("GRAPHICS DRIVER", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { showDrivers(null, false); }
            }));
        String failedDriver = Drivers.fellBack(this);
        if (failedDriver != null)
            side.addView(text("The graphics driver \"" + failedDriver + "\" did not start. The phone's own driver is used again.", 13, RED, body), 0);
        if (have)
            side.addView(button("CHECK THE GAME FILES", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { checkFiles(); }
            }));
        if (have || marker().exists()) {
            side.addView(button("REMOVE THE GAME DATA", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { confirmRemove(); }
            }));
        }
        if (updateState != UP_AVAILABLE && updateState != UP_DOWNLOADING && updateState != UP_INSTALLING) {
            TextView check = button(updateState == UP_CHECKING ? "CHECKING FOR UPDATES..." : "CHECK FOR UPDATES", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { checkUpdate(true); }
            });
            enable(check, updateState != UP_CHECKING);
            side.addView(check);
            if (updateState == UP_CURRENT)
                side.addView(text("This is the newest version" + (updateRelease != null && updateRelease.url.isEmpty()
                        ? " for Android (" + updateRelease.version + " has no Android package)." : "."), 12, DIM, body));
            else if (updateState == UP_FAILED && updateRelease == null)
                side.addView(text("Could not check: " + updateError, 12, RED, body));
        }
        (have ? playButton : side.getChildAt(side.indexOfChild(playButton) + 1)).requestFocus();
    }

    // ---------------------------------------------------------------- updates

    private String currentVersion() { return updateTestCurrent != null ? updateTestCurrent : versionName(); }

    private void refreshHome() {
        if (side != null && home && !busy)
            showHome();
    }

    // The row at the top of the first page while there is a newer version: what it is, what is new, and UPDATE NOW.
    private void addUpdateRow() {
        if (updateRelease == null || updateRelease.url.isEmpty() || updateState == UP_NONE || updateState == UP_CHECKING || updateState == UP_CURRENT)
            return;
        final Updater.Release r = updateRelease;
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable box = new GradientDrawable();
        box.setColor(Color.rgb(0x10, 0x24, 0x1A));
        box.setCornerRadius(dp(14));
        box.setStroke(dp(1), updateState == UP_FAILED ? RED : Color.rgb(0x4C, 0xC0, 0x7A));
        row.setBackground(box);
        row.setPadding(dp(14), dp(10), dp(14), dp(8));
        String head = updateState == UP_DOWNLOADING ? "DOWNLOADING " + r.version + "  " + updatePercent + "%"
                    : updateState == UP_INSTALLING ? "INSTALLING " + r.version
                    : updateState == UP_FAILED ? "UPDATE FAILED" : "NEW VERSION " + r.version;
        row.addView(text(head, 17, updateState == UP_FAILED ? RED : Color.rgb(0x4C, 0xC0, 0x7A), heading));
        String sub = updateState == UP_FAILED ? updateError
                   : updateState == UP_INSTALLING ? "Android asks you to confirm the update."
                   : String.format(Locale.US, "Downloads it (%.0f MB) and installs it. Your game, saves, mods and settings stay.", r.size / 1048576.0);
        row.addView(text(sub, 12, DIM, body));
        if (updateState == UP_AVAILABLE && !r.notes.isEmpty()) {
            String notes = r.notes.length() > 900 ? r.notes.substring(0, 900) + "..." : r.notes;
            TextView n = text("What's new\n" + notes, 12, TEXT, body);
            n.setPadding(0, dp(6), 0, 0);
            row.addView(n);
        }
        if (updateState == UP_AVAILABLE || updateState == UP_FAILED) {
            LinearLayout strip = new LinearLayout(this);
            strip.setOrientation(LinearLayout.HORIZONTAL);
            strip.addView(small(updateState == UP_FAILED ? "TRY AGAIN" : "UPDATE NOW", true, new View.OnClickListener() {
                @Override
                public void onClick(View v) { startUpdate(); }
            }));
            row.addView(strip);
        }
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, dp(6), 0, dp(6));
        side.addView(row, lp);
    }

    // Asks for the newest release. `asked`: the player pressed the button (a failed check is then shown).
    private void checkUpdate(final boolean asked) {
        if (updateState == UP_CHECKING || updateState == UP_DOWNLOADING || updateState == UP_INSTALLING)
            return;
        if (!asked && updateState != UP_NONE)
            return;
        updateState = UP_CHECKING;
        updateRelease = null;
        if (asked)
            refreshHome();
        new Thread(new Runnable() {
            @Override
            public void run() {
                Updater.Release found = null;
                String why = "";
                try {
                    found = Updater.latest(updateTestApi);
                } catch (Exception e) {
                    why = e.getMessage() == null || e.getMessage().isEmpty() ? "no connection" : e.getMessage();
                    if (e instanceof java.io.IOException)
                        why = "no connection to GitHub";
                }
                final Updater.Release r = found;
                final String error = why;
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        updateRelease = r;
                        updateError = error;
                        if (r == null)
                            updateState = asked ? UP_FAILED : UP_NONE; // (a check nobody asked for fails silently)
                        else
                            updateState = !r.url.isEmpty() && Updater.newer(r.version, currentVersion()) ? UP_AVAILABLE : UP_CURRENT;
                        android.util.Log.i("MUA3", "update check: " + (r == null ? error : r.version + (r.url.isEmpty() ? " (no Android package)" : "")
                                + ", this is " + currentVersion() + ": " + (updateState == UP_AVAILABLE ? "update available" : "up to date")));
                        refreshHome();
                    }
                });
            }
        }).start();
    }

    private void updateFailed(String why) {
        updateError = why;
        updateState = UP_FAILED;
        android.util.Log.w("MUA3", "update: " + why);
        refreshHome();
    }

    // UPDATE NOW: Android must first allow this app to hand it an update; then download, check, and Android's installer.
    private void startUpdate() {
        if (updateRelease == null || updateRelease.url.isEmpty() || updateState == UP_DOWNLOADING || updateState == UP_INSTALLING)
            return;
        if (!updateTestDry && !getPackageManager().canRequestPackageInstalls()) {
            new AlertDialog.Builder(this)
                .setTitle("Allow updates from this app")
                .setMessage("Android installs an update that an app downloaded only when you have allowed that app to do so. The next screen is Android's "
                        + "own setting for MUA3 Native: turn on \"Allow from this source\", come back and press UPDATE NOW again. Android still asks you "
                        + "to confirm every update.")
                .setPositiveButton("Open the setting", (dlg, w) -> {
                    try {
                        startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES, Uri.parse("package:" + getPackageName())));
                    } catch (Exception e) {
                        updateFailed("This phone has no setting to allow updates from an app. Download the update from the releases page instead.");
                    }
                })
                .setNegativeButton("Not now", null)
                .show();
            return;
        }
        final Updater.Release r = updateRelease;
        updateState = UP_DOWNLOADING;
        updatePercent = 0;
        refreshHome();
        new Thread(new Runnable() {
            @Override
            public void run() {
                String problem = "";
                try {
                    File apk = Updater.download(r, new File(getCacheDir(), "update"), updateTestApi != null, new Updater.Progress() {
                        @Override
                        public void at(long done, long total) {
                            final int pc = (int) (done * 100 / Math.max(total, 1));
                            if (pc != updatePercent)
                                handler.post(new Runnable() {
                                    @Override
                                    public void run() {
                                        updatePercent = pc;
                                        refreshHome();
                                    }
                                });
                        }
                    });
                    problem = Updater.verify(BootActivity.this, apk);
                    if (problem.isEmpty() && updateTestDry) {
                        problem = "Test: the download passed every check; it was not handed to Android's installer.";
                    } else if (problem.isEmpty()) {
                        handler.post(new Runnable() {
                            @Override
                            public void run() {
                                updateState = UP_INSTALLING;
                                refreshHome();
                            }
                        });
                        Updater.install(BootActivity.this, apk, BootActivity.class);
                    } else {
                        apk.delete();
                    }
                } catch (Exception e) {
                    problem = "Could not download the update: " + (e instanceof java.io.IOException && !(e instanceof java.io.FileNotFoundException)
                            ? "the connection failed" : e.getMessage()) + ".";
                }
                final String said = problem;
                if (!said.isEmpty())
                    handler.post(new Runnable() {
                        @Override
                        public void run() { updateFailed(said); }
                    });
            }
        }).start();
    }

    // Android's installer answers: first with its own confirmation screen to show, then with the result. (After a
    // successful update this app has been replaced and started again; there is no answer to read then.)
    private void installAnswer(Intent intent) {
        int status = intent.getIntExtra(android.content.pm.PackageInstaller.EXTRA_STATUS, android.content.pm.PackageInstaller.STATUS_FAILURE);
        if (status == android.content.pm.PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            try {
                startActivity(confirm);
            } catch (Exception e) {
                updateFailed("Android's installer could not be opened.");
            }
            return;
        }
        if (status == android.content.pm.PackageInstaller.STATUS_SUCCESS)
            return;
        String detail = intent.getStringExtra(android.content.pm.PackageInstaller.EXTRA_STATUS_MESSAGE);
        updateFailed(status == android.content.pm.PackageInstaller.STATUS_FAILURE_ABORTED ? "The update was not installed (cancelled)."
                : "Android did not install the update" + (detail == null || detail.isEmpty() ? "." : ": " + detail));
    }

    private void checkFiles() {
        if (busy)
            return;
        busy = true;
        status.setText("Checking the game files...");
        status.setTextColor(TEXT);
        new Thread(new Runnable() {
            @Override
            public void run() {
                final String result = Native.checkFiles(gameDir.getPath());
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        busy = false;
                        showHome();
                        status.setText(result.isEmpty() ? "The game files are complete and correct." : result);
                        status.setTextColor(result.isEmpty() ? TEXT : RED);
                    }
                });
            }
        }).start();
    }

    private void confirmRemove() {
        new AlertDialog.Builder(this)
            .setTitle("Remove the game data?")
            .setMessage("This deletes the installed game from this phone (about 17 GB). Your saves are kept. To play again you install it from your dump again.")
            .setPositiveButton("Remove", (d, w) -> removeGame())
            .setNegativeButton("Keep", null)
            .show();
    }

    private void removeGame() {
        if (busy)
            return;
        busy = true;
        home = false;
        side.removeAllViews();
        status.setText("Removing the game data...");
        new Thread(new Runnable() {
            @Override
            public void run() {
                deleteTree(gameDir);
                new File(getExternalFilesDir(null), "romfs_index.bin").delete(); // (the game's index of those files)
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        busy = false;
                        showHome();
                    }
                });
            }
        }).start();
    }

    private static void deleteTree(File f) {
        File[] inside = f.listFiles();
        if (inside != null)
            for (File c : inside)
                deleteTree(c);
        f.delete();
    }

    // ---------------------------------------------------------------- mods

    private File filesDir() { return getExternalFilesDir(null); }

    private void showMods(String message, boolean bad) {
        installing = false;
        home = false;
        side.removeAllViews();
        status.setText(message != null ? message : "Mods made for the Switch version: files that replace or add game files, and code patches (.ips). "
                + "They are kept in this app's own folder and apply the next time the game starts.");
        status.setTextColor(bad ? RED : TEXT);
        TextView add = button("ADD A MOD (.ZIP)", true, new View.OnClickListener() {
            @Override
            public void onClick(View v) { pickMod(false); }
        });
        enable(add, !busy);
        side.addView(add);
        TextView addFolder = button("ADD A MOD FOLDER", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { pickMod(true); }
        });
        enable(addFolder, !busy);
        side.addView(addFolder);

        String[] lines = Native.modList(filesDir().getPath()).split("\n");
        int count = 0;
        for (final String line : lines) {
            final String[] f = (line + "\t\t\t").split("\t", -1);
            if (f[0].isEmpty())
                continue;
            count++;
            final String name = f[0];
            final boolean on = f[1].equals("1");
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.VERTICAL);
            GradientDrawable box = new GradientDrawable();
            box.setColor(Color.rgb(0x10, 0x13, 0x1C));
            box.setCornerRadius(dp(14));
            row.setBackground(box);
            row.setPadding(dp(14), dp(10), dp(14), dp(8));
            row.addView(text(name, 17, on ? GOLD : DIM, heading));
            if (!f[3].isEmpty())
                row.addView(text(f[3], 12, f[2].equals("1") ? DIM : RED, body));
            LinearLayout strip = new LinearLayout(this);
            strip.setOrientation(LinearLayout.HORIZONTAL);
            strip.addView(small(on ? "ON" : "OFF", on, new View.OnClickListener() {
                @Override
                public void onClick(View v) { setMod(name, !on, 0); }
            }));
            strip.addView(small("UP", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { setMod(name, on, -1); }
            }));
            strip.addView(small("DOWN", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { setMod(name, on, 1); }
            }));
            strip.addView(small("REMOVE", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) { confirmRemoveMod(name); }
            }));
            row.addView(strip);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.setMargins(0, dp(6), 0, dp(6));
            side.addView(row, lp);
        }
        if (count == 0)
            side.addView(text("No mods yet.", 14, DIM, body));
        else if (count > 1)
            side.addView(text("When two mods change the same file, the one lower in the list wins.", 12, DIM, body));
        side.addView(button("BACK", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { showHome(); }
        }));
        add.requestFocus();
    }

    private TextView small(String label, boolean lit, View.OnClickListener action) {
        TextView b = text(label, 13, lit ? BACK : TEXT, heading);
        StateListDrawable look = new StateListDrawable();
        look.addState(new int[] {android.R.attr.state_pressed}, shape(Color.WHITE, Color.WHITE));
        look.addState(new int[] {android.R.attr.state_focused}, shape(lit ? Color.WHITE : Color.rgb(0x33, 0x2C, 0x12), Color.WHITE));
        look.addState(new int[] {}, shape(lit ? GOLD : PANEL, lit ? GOLD : Color.rgb(0x50, 0x55, 0x66)));
        b.setBackground(look);
        b.setGravity(Gravity.CENTER);
        b.setPadding(dp(14), dp(7), dp(14), dp(7));
        b.setMinWidth(dp(64));
        b.setFocusable(true);
        b.setClickable(true);
        b.setOnClickListener(action);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, dp(8), dp(8), dp(2));
        b.setLayoutParams(lp);
        return b;
    }

    private void setMod(String name, boolean on, int move) {
        if (busy)
            return;
        boolean ok = Native.modSet(filesDir().getPath(), name, on, move);
        showMods(ok ? null : "Could not save the mod list.", !ok);
    }

    private void confirmRemoveMod(final String name) {
        if (busy)
            return;
        new AlertDialog.Builder(this)
            .setTitle("Remove " + name + "?")
            .setMessage("This deletes the mod from this phone. To use it again you add it again.")
            .setPositiveButton("Remove", (d, w) -> {
                boolean ok = Native.modRemove(filesDir().getPath(), name);
                showMods(ok ? "Removed " + name + "." : "Could not remove " + name + ".", !ok);
            })
            .setNegativeButton("Keep", null)
            .show();
    }

    // ---------------------------------------------------------------- graphics drivers

    private boolean driversUsable() { return Native.driverLoader() || testBuild(); }

    private void showDrivers(String message, boolean bad) {
        installing = false;
        home = false;
        side.removeAllViews();
        status.setText(message != null ? message : "The game can use another graphics driver than the phone's own, for this app only. Nothing on the phone is changed.");
        status.setTextColor(bad ? RED : TEXT);
        final Drivers.Driver chosen = Drivers.selected(this);
        side.addView(text("A custom driver is code from someone else that you chose to add. It runs inside this app. We did not make it and "
                + "cannot check it: only add drivers from a source you trust.", 12, DIM, body));
        if (!Native.driverLoader())
            side.addView(text("This version cannot load custom drivers yet: a driver chosen here is not used.", 12, RED, body));
        else if (android.os.Build.VERSION.SDK_INT >= 37)
            side.addView(text("On this Android version custom drivers may not work yet. If one does not start, the phone's own driver is used again.", 12, DIM, body));
        side.addView(driverRow("PHONE'S OWN DRIVER", "The driver that came with the phone. Recommended.", "", chosen == null, null));
        for (Drivers.Driver d : Drivers.list(this))
            side.addView(driverRow(d.name.isEmpty() ? d.folder : d.name, d.detail, d.description, chosen != null && chosen.folder.equals(d.folder), d.folder));
        TextView add = button("ADD A DRIVER (.ZIP)", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { pickDriver(); }
        });
        enable(add, !busy);
        side.addView(add);
        TextView back = button("BACK", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { showHome(); }
        });
        side.addView(back);
        back.requestFocus();
    }

    // One driver: its name, what it is, USE (lit on the chosen one) and, for an added one, REMOVE.
    private View driverRow(final String name, String detail, String description, final boolean chosen, final String folder) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable box = new GradientDrawable();
        box.setColor(Color.rgb(0x10, 0x13, 0x1C));
        box.setCornerRadius(dp(14));
        row.setBackground(box);
        row.setPadding(dp(14), dp(10), dp(14), dp(8));
        row.addView(text(name, 17, chosen ? GOLD : TEXT, heading));
        if (!detail.isEmpty())
            row.addView(text(detail, 12, DIM, body));
        if (!description.isEmpty())
            row.addView(text(description, 12, DIM, body));
        LinearLayout strip = new LinearLayout(this);
        strip.setOrientation(LinearLayout.HORIZONTAL);
        strip.addView(small(chosen ? "IN USE" : "USE", chosen, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                Drivers.select(BootActivity.this, folder);
                showDrivers(folder == null ? "The game uses the phone's own driver." : "The game uses " + name + " from its next start.", false);
            }
        }));
        if (folder != null)
            strip.addView(small("REMOVE", false, new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    new AlertDialog.Builder(BootActivity.this)
                        .setTitle("Remove " + name + "?")
                        .setMessage("This deletes the driver from this app. To use it again you add it again.")
                        .setPositiveButton("Remove", (d, w) -> {
                            boolean ok = Drivers.remove(BootActivity.this, folder);
                            showDrivers(ok ? "Removed " + name + "." : "Could not remove " + name + ".", !ok);
                        })
                        .setNegativeButton("Keep", null)
                        .show();
                }
            }));
        row.addView(strip);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(0, dp(6), 0, dp(6));
        row.setLayoutParams(lp);
        return row;
    }

    private void pickDriver() {
        if (busy)
            return;
        try {
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            pick.addCategory(Intent.CATEGORY_OPENABLE);
            pick.setType("*/*"); // (file managers name zips in several ways; the content is checked afterwards)
            startActivityForResult(pick, PICK_DRIVER);
        } catch (Exception e) {
            showDrivers("This phone has no file chooser to pick files with.", true);
        }
    }

    // Copies the picked package into the app's cache (it is read more than once), checks it and stores the driver.
    private void takeDriver(final Uri uri) {
        if (busy)
            return;
        busy = true;
        side.removeAllViews();
        status.setText("Checking the driver package...");
        status.setTextColor(TEXT);
        final String picked = nameOf(uri);
        new Thread(new Runnable() {
            @Override
            public void run() {
                File copy = new File(getCacheDir(), "driver_package.zip");
                String done = null, problem = null;
                try {
                    try (InputStream in = "file".equals(uri.getScheme()) ? new FileInputStream(uri.getPath()) : getContentResolver().openInputStream(uri);
                         OutputStream out = new FileOutputStream(copy)) {
                        byte[] buf = new byte[1 << 16];
                        long total = 0;
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            total += n;
                            if (total > Drivers.MAX_ZIP)
                                throw new Drivers.Problem("The file is larger than 300 MB: that is not a driver package.");
                            out.write(buf, 0, n);
                        }
                    }
                    done = Drivers.add(BootActivity.this, copy, modStem(picked, true));
                } catch (Drivers.Problem p) {
                    problem = p.getMessage();
                } catch (Exception e) {
                    android.util.Log.e("MUA3", "driver package: " + e);
                    problem = "Could not read " + picked + ".";
                }
                copy.delete();
                final String ok = done, bad = problem;
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        busy = false;
                        showDrivers(bad != null ? bad : "Added " + ok + ". Press USE on it to play with it.", bad != null);
                    }
                });
            }
        }).start();
    }

    private void pickMod(boolean folder) {
        if (busy)
            return;
        try {
            Intent pick;
            if (folder) {
                pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            } else {
                pick = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                pick.addCategory(Intent.CATEGORY_OPENABLE);
                pick.setType("*/*"); // (file managers name zips in several ways; the name is checked afterwards)
                pick.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            }
            startActivityForResult(pick, folder ? PICK_MOD_FOLDER : PICK_MOD);
        } catch (Exception e) {
            showMods("This phone has no file chooser to pick files with.", true);
        }
    }

    // The mod's name from the picked file's or folder's name, as the PC launcher makes it.
    private static String modStem(String name, boolean file) {
        String s = name.replaceAll("[/\\\\:*?\"<>|\\t\\n\\r]", "_");
        if (file && s.contains("."))
            s = s.substring(0, s.lastIndexOf('.'));
        s = s.replaceAll(" \\(\\d+\\)$", ""); // ("Nova (1).zip", a second download: still Nova)
        if (s.endsWith(" (Switch)"))
            s = s.substring(0, s.length() - 9);
        s = s.trim();
        while (s.startsWith("."))
            s = s.substring(1);
        return s.isEmpty() ? "Mod" : s;
    }

    private interface Source { InputStream open() throws Exception; }

    // Unpacks or copies each pick into files/.mod_install/<name> and hands it to the game's mod finder, off the UI thread.
    private void addMods(final ArrayList<String> names, final ArrayList<Source> zips, final Uri tree) {
        if (busy)
            return;
        busy = true;
        showMods("Adding...", false);
        new Thread(new Runnable() {
            @Override
            public void run() {
                final StringBuilder said = new StringBuilder();
                boolean bad = false;
                final File tmp = new File(filesDir(), ".mod_install");
                for (int i = 0; i < names.size(); i++) {
                    String name = names.get(i), lower = name.toLowerCase(Locale.US), result;
                    deleteTree(tmp);
                    try {
                        if (tree != null) {
                            File into = new File(tmp, modStem(name, false));
                            copyTree(tree, DocumentsContract.getTreeDocumentId(tree), into, new long[] {0});
                            result = Native.modAdopt(filesDir().getPath(), into.getName());
                        } else if (lower.endsWith(".7z") || lower.endsWith(".rar")) {
                            result = "error\t" + name + ": only .zip can be opened on the phone. Unpack it (a file manager can) and add the folder.";
                        } else if (lower.endsWith(".mua3char") || lower.endsWith(".mua3work")) {
                            result = "error\t" + name + " is a Character Creator project. Save the mod in the Character Creator, then add its zip.";
                        } else if (lower.endsWith(".nsp") || lower.endsWith(".xci")) {
                            result = "error\t" + name + " is a game dump: add DLC with INSTALL AGAIN / ADD UPDATE OR DLC.";
                        } else {
                            File into = new File(tmp, modStem(name, true));
                            try (InputStream in = zips.get(i).open()) {
                                unzip(in, into);
                            }
                            result = Native.modAdopt(filesDir().getPath(), into.getName());
                        }
                    } catch (Exception e) {
                        String why = e.getMessage();
                        result = "error\tCould not add " + name + (why == null || why.isEmpty() ? "." : ": " + why);
                    }
                    deleteTree(tmp);
                    String[] r = (result + "\t").split("\t", -1);
                    bad |= !r[0].equals("ok");
                    said.append(said.length() > 0 ? "\n" : "").append(r[1]);
                }
                final boolean failed = bad;
                handler.post(new Runnable() {
                    @Override
                    public void run() {
                        busy = false;
                        showMods(said.toString(), failed);
                    }
                });
            }
        }).start();
    }

    // A zip from anywhere: entries stay inside `into`, and it stops before the phone's storage runs low.
    private void unzip(InputStream in, File into) throws Exception {
        String root = into.getCanonicalPath() + File.separator;
        into.mkdirs();
        long room = freeBytes() - (1L << 30), written = 0;
        int entries = 0;
        byte[] buf = new byte[1 << 16];
        try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(in, 1 << 16))) {
            for (ZipEntry e; (e = zip.getNextEntry()) != null;) {
                if (++entries > 200000)
                    throw new Exception("too many files in it");
                File out = new File(into, e.getName().replace('\\', '/'));
                if (!out.getCanonicalPath().startsWith(root))
                    throw new Exception("it has a file path that leads outside the mod");
                if (e.isDirectory()) {
                    out.mkdirs();
                    continue;
                }
                out.getParentFile().mkdirs();
                try (OutputStream o = new FileOutputStream(out)) {
                    for (int n; (n = zip.read(buf)) > 0;) {
                        written += n;
                        if (written > room)
                            throw new Exception("not enough free storage");
                        o.write(buf, 0, n);
                    }
                }
            }
        }
        if (entries == 0)
            throw new Exception("it is not a zip file, or it is empty");
    }

    // A folder picked in the file chooser, copied through the chooser's own access (no storage permission).
    private void copyTree(Uri tree, String id, File into, long[] written) throws Exception {
        into.mkdirs();
        String root = into.getCanonicalPath() + File.separator;
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
        ArrayList<String[]> items = new ArrayList<>();
        try (Cursor c = getContentResolver().query(children, new String[] {DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE}, null, null, null)) {
            while (c != null && c.moveToNext())
                items.add(new String[] {c.getString(0), c.getString(1), c.getString(2)});
        }
        byte[] buf = new byte[1 << 16];
        for (String[] it : items) {
            if (it[1] == null)
                continue;
            File out = new File(into, it[1].replaceAll("[/\\\\]", "_"));
            if (!out.getCanonicalPath().startsWith(root))
                continue;
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(it[2])) {
                copyTree(tree, it[0], out, written);
                continue;
            }
            try (InputStream in = getContentResolver().openInputStream(DocumentsContract.buildDocumentUriUsingTree(tree, it[0]));
                 OutputStream o = new FileOutputStream(out)) {
                if (freeBytes() < (1L << 30))
                    throw new Exception("not enough free storage");
                for (int n; (n = in.read(buf)) > 0;) {
                    written[0] += n;
                    o.write(buf, 0, n);
                }
            }
        }
    }

    private void takeMods(int request, final ArrayList<Uri> uris) {
        ArrayList<String> names = new ArrayList<>();
        ArrayList<Source> zips = new ArrayList<>();
        if (request == PICK_MOD_FOLDER) {
            Uri tree = uris.get(0);
            String id = DocumentsContract.getTreeDocumentId(tree);
            String name = nameOf(DocumentsContract.buildDocumentUriUsingTree(tree, id));
            names.add(name);
            addMods(names, zips, tree);
            return;
        }
        for (final Uri uri : uris) {
            names.add(nameOf(uri));
            zips.add(new Source() {
                @Override
                public InputStream open() throws Exception { return getContentResolver().openInputStream(uri); }
            });
        }
        addMods(names, zips, null);
    }

    // ---------------------------------------------------------------- install: picking

    private void clearPicks() {
        for (Dump d : dumps)
            try {
                if (d.file != null)
                    d.file.close();
            } catch (Exception e) {
                // (closing a read-only descriptor)
            }
        dumps.clear();
        keysPath = null;
        deleteTree(pickDir); // (with the copy of prod.keys)
    }

    private void showInstall() {
        installing = false;
        home = false;
        side.removeAllViews();
        status.setText("Pick your files. They are read where they are; only the unpacked game is written, into this app's own folder.");
        status.setTextColor(TEXT);

        side.addView(text("1.  The keys of your console", 15, GOLD, heading));
        side.addView(button(keysPath == null ? "CHOOSE PROD.KEYS" : "PROD.KEYS CHOSEN  (change)", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { pick(PICK_KEYS); }
        }));
        side.addView(text("2.  Your dump: the base game, then the 4.0.1 update and any DLC", 15, GOLD, heading));
        boolean base = false, other = false;
        for (Dump d : dumps) {
            base |= d.flags.contains("b");
            other |= d.flags.contains("x");
            TextView line = text(d.name + "\n" + d.kind + (d.size > 0 ? ", " + gb(d.size) : ""), 13, d.flags.contains("x") ? RED : TEXT, body);
            line.setPadding(dp(8), dp(4), 0, dp(4));
            side.addView(line);
        }
        side.addView(button(dumps.isEmpty() ? "CHOOSE .NSP / .XCI FILES" : "ADD MORE FILES", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { pick(PICK_DUMPS); }
        }));

        final long free = freeBytes();
        final boolean room = free >= NEEDED_BYTES || hasGame(); // (an install over an installed game replaces its files)
        String hint;
        if (other)
            hint = "One of these files is another game.";
        else if (!dumps.isEmpty() && !base && !hasGame())
            hint = "The base game is missing from these files.";
        else if (!room)
            hint = "Not enough room: " + gb(free) + " free, the game needs about " + gb(NEEDED_BYTES) + ".";
        else
            hint = gb(free) + " free on this phone. The game takes about 17 GB.";
        side.addView(text(hint, 13, (other || !room) ? RED : DIM, body));

        TextView go = button("INSTALL", true, new View.OnClickListener() {
            @Override
            public void onClick(View v) { startInstall(); }
        });
        enable(go, keysPath != null && !dumps.isEmpty() && !other && room && (base || hasGame()));
        side.addView(go);
        side.addView(button("BACK", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                clearPicks();
                showHome();
            }
        }));
    }

    private void pick(int what) {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        if (what == PICK_DUMPS)
            i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        if (pickFolder != null) // (a test: the chooser opens in this folder of the shared storage)
            i.putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI, android.provider.DocumentsContract
                    .buildDocumentUri("com.android.externalstorage.documents", "primary:" + pickFolder));
        try {
            startActivityForResult(i, what);
        } catch (Exception e) {
            status.setText("This phone has no file chooser to pick files with.");
            status.setTextColor(RED);
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null)
            return;
        ArrayList<Uri> uris = new ArrayList<>();
        if (data.getClipData() != null)
            for (int i = 0; i < data.getClipData().getItemCount(); i++)
                uris.add(data.getClipData().getItemAt(i).getUri());
        else if (data.getData() != null)
            uris.add(data.getData());
        if (request == PICK_MOD || request == PICK_MOD_FOLDER) {
            if (!uris.isEmpty())
                takeMods(request, uris);
            return;
        }
        if (request == PICK_DRIVER) {
            if (!uris.isEmpty())
                takeDriver(uris.get(0));
            return;
        }
        String problem = null;
        for (Uri uri : uris) {
            try {
                if (request == PICK_KEYS)
                    takeKeys(uri);
                else
                    takeDump(uri);
            } catch (Exception e) {
                problem = "Could not read " + nameOf(uri) + ".";
            }
        }
        showInstall();
        if (problem != null) {
            status.setText(problem);
            status.setTextColor(RED);
        }
    }

    private String nameOf(Uri uri) {
        try (Cursor c = getContentResolver().query(uri, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst() && c.getString(0) != null)
                return c.getString(0);
        } catch (Exception e) {
            // (a provider without names)
        }
        String last = uri.getLastPathSegment();
        return last == null ? "file" : last;
    }

    // prod.keys is small: a copy in the app's cache, deleted when the install ends or the launcher closes.
    private void takeKeys(Uri uri) throws Exception {
        pickDir.mkdirs();
        File copy = new File(pickDir, "prod.keys");
        try (InputStream in = getContentResolver().openInputStream(uri); OutputStream out = new FileOutputStream(copy)) {
            byte[] buf = new byte[65536];
            long total = 0;
            for (int n; (n = in.read(buf)) > 0;) {
                total += n;
                if (total > (4 << 20))
                    throw new Exception("too large for a keys file");
                out.write(buf, 0, n);
            }
        }
        keysPath = copy.getPath();
    }

    // A dump is many gigabytes: it is read in place, through the descriptor the file chooser gives. The native side
    // wants a path with the file's name, so the descriptor gets one: a link to it in the app's cache.
    private void takeDump(Uri uri) throws Exception {
        ParcelFileDescriptor file = getContentResolver().openFileDescriptor(uri, "r");
        if (file == null)
            throw new Exception("no descriptor");
        String name = nameOf(uri).replaceAll("[/\\\\:*?\"<>|]", "_");
        for (Dump d : dumps)
            if (d.name.equals(name)) { // (picked twice)
                file.close();
                return;
            }
        pickDir.mkdirs();
        File link = new File(pickDir, name);
        link.delete();
        Os.symlink("/proc/self/fd/" + file.getFd(), link.getPath());
        addDump(name, link.getPath(), file.getStatSize(), file);
    }

    private void addDump(String name, String path, long size, ParcelFileDescriptor file) {
        Dump d = new Dump();
        d.name = name;
        d.link = path;
        d.size = size;
        d.file = file;
        String[] info = (Native.classify(path) + "\t\t").split("\t", -1);
        d.kind = info[0];
        d.flags = info[2];
        dumps.add(d);
    }

    // ---------------------------------------------------------------- install: running

    private void startInstall() {
        String[] files = new String[dumps.size()];
        for (int i = 0; i < files.length; i++)
            files[i] = dumps.get(i).link;
        Native.clearInstall();
        try {
            gameDir.mkdirs();
            marker().createNewFile();
        } catch (Exception e) {
            // (the install itself reports a folder it cannot write)
        }
        if (!Native.startInstall(files, keysPath == null ? "" : keysPath, gameDir.getPath())) {
            status.setText("An install is already running.");
        }
        showProgress();
    }

    private void showProgress() {
        installing = true;
        home = false;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        side.removeAllViews();
        status.setText("Installing. Keep this screen open: it takes several minutes.");
        status.setTextColor(TEXT);
        final TextView stage = text("Starting", 17, TEXT, heading);
        final TextView amount = text("", 14, DIM, body);
        final ProgressBar bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(1000);
        bar.setProgressTintList(ColorStateList.valueOf(GOLD));
        bar.setProgressBackgroundTintList(ColorStateList.valueOf(Color.rgb(0x40, 0x44, 0x50)));
        LinearLayout.LayoutParams bl = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(14));
        bl.setMargins(0, dp(12), 0, dp(8));
        side.addView(stage);
        side.addView(bar, bl);
        side.addView(amount);
        final TextView cancel = button("CANCEL", false, new View.OnClickListener() {
            @Override
            public void onClick(View v) { confirmCancel(); }
        });
        side.addView(cancel);
        handler.post(new Runnable() {
            @Override
            public void run() {
                if (!installing || isDestroyed())
                    return;
                String[] s = (Native.installStatus() + "\t\t\t\t").split("\t", -1);
                int state = Integer.parseInt(s[0]);
                long done = Long.parseLong(s[1]), total = Long.parseLong(s[2]);
                if (state == Native.RUNNING) {
                    stage.setText(s[3]);
                    bar.setProgress(total > 0 ? (int) (done * 1000 / total) : 0);
                    amount.setText(total > 0 ? gb(done) + " of " + gb(total) : "");
                    handler.postDelayed(this, 300);
                    return;
                }
                finished(state, s[4]);
            }
        });
    }

    private void confirmCancel() {
        new AlertDialog.Builder(this)
            .setTitle("Stop the install?")
            .setMessage("The game will not be playable until it is installed completely.")
            .setPositiveButton("Stop", (d, w) -> Native.cancelInstall())
            .setNegativeButton("Go on", null)
            .show();
    }

    private void finished(int state, String message) {
        Native.clearInstall();
        clearPicks();
        showHome();
        if (state == Native.DONE) {
            marker().delete();
            showHome();
            status.setText("The game is installed and its files are correct.");
        } else if (state == Native.CANCELLED) {
            status.setText("The install was stopped. The game is not complete: install it again to play.");
            status.setTextColor(RED);
        } else if (state == Native.FAILED) {
            status.setText(message.isEmpty() ? "The install failed." : message);
            status.setTextColor(RED);
        }
    }

    // Back: asks before stopping an install, returns from the install or mods page to the first page, and closes the
    // launcher there. (Android 13 and later hand Back to a registered callback; onBackPressed is no longer called
    // for an app built for Android 16.)
    private void handleBack() {
        if (installing)
            confirmCancel();
        else if (side != null && !home && !busy)
            showHome();
        else if (!busy)
            finish();
    }

    @Override
    public void onBackPressed() { handleBack(); }

    @Override
    protected void onResume() {
        super.onResume();
        // Back from the game: Play may have become possible, or the screen is still the home screen.
        if (side != null && home && !busy && !showStartProblem())
            showHome();
    }

    @Override
    protected void onDestroy() {
        installing = false;
        // (a running install goes on in the native side and still holds the picked files open; the links and the
        // copy of prod.keys are removed when the launcher next starts without one)
        super.onDestroy();
    }
}
