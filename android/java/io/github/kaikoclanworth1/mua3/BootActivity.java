// MUA3 Native - the launcher: play, install the game from the player's own dump, check or remove the installed
// files. Plain views, no layout resources. The game's data lives in the app's own folder (Android/data/<app>/files/game),
// so nothing needs a storage permission; the dump and prod.keys are picked with Android's file chooser.
//
// Test aids (adb shell am start -n <app>/.BootActivity ...):
//   --ez play true                       straight into the game (other MUA3_* extras go on to it)
//   --es pick_folder MUA3Test   the file chooser opens in that folder of the shared storage
//   --es MUA3_OVER_LOCK 1                (test builds) the game shows above the lock screen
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

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Locale;

public class BootActivity extends Activity {
    private static final int BACK = Color.rgb(0x0B, 0x0D, 0x14), PANEL = Color.rgb(0x15, 0x19, 0x24), GOLD = Color.rgb(0xF2, 0xC2, 0x30),
                             TEXT = Color.rgb(0xE6, 0xE6, 0xE6), DIM = Color.rgb(0x8A, 0x90, 0xA0), RED = Color.rgb(0xE8, 0x60, 0x50);
    private static final int PICK_KEYS = 1, PICK_DUMPS = 2;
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
        Bundle extras = getIntent().getExtras();
        if (extras != null && extras.getBoolean("play", false) && hasGame()) {
            play();
            finish();
            return;
        }
        if (extras != null)
            pickFolder = extras.getString("pick_folder");
        buildFrame();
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
        } else {
            clearPicks();
            showHome();
        }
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
        left.addView(text("MUA3 NATIVE", 40, GOLD, heading));
        left.addView(text("Android test build " + versionName(), 14, DIM, body));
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

    private void play() {
        Intent game = new Intent(this, GameActivity.class);
        if (getIntent().getExtras() != null)
            game.putExtras(getIntent().getExtras());
        startActivity(game);
    }

    // ---------------------------------------------------------------- home

    private void showHome() {
        installing = false;
        home = true;
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        side.removeAllViews();
        final boolean have = hasGame();
        status.setText(have ? "The game is installed." : marker().exists() ? "The last install did not finish. Install the game again to play." : "The game is not installed yet.\nYou need your own dump of it (.nsp or .xci) and the prod.keys of your console, on this phone.");
        status.setTextColor(TEXT);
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
        (have ? playButton : side.getChildAt(1)).requestFocus();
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

    @Override
    public void onBackPressed() {
        if (installing)
            confirmCancel();
        else
            super.onBackPressed();
    }

    @Override
    protected void onResume() {
        super.onResume();
        // Back from the game: Play may have become possible, or the screen is still the home screen.
        if (side != null && home && !busy)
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
