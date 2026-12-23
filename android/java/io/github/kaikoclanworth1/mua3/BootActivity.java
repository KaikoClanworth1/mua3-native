// MUA3 Native - the first test activity (docs/android_plan.md, step 1): starts the game runtime on the game folder
// in the app's own files folder and shows the end of its log. No picture yet.

package io.github.kaikoclanworth1.mua3;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.WindowManager;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.RandomAccessFile;

public class BootActivity extends Activity {
    private static boolean started_;
    private TextView text_;
    private final Handler handler_ = new Handler(Looper.getMainLooper());
    private File folder_;

    // Starts the runtime in `folder` (it holds game/, and gets mua3.log, save/ ...). Returns at once.
    private static native void nativeStart(String folder, String[] extras);

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        text_ = new TextView(this);
        text_.setTypeface(Typeface.MONOSPACE);
        text_.setTextSize(9);
        text_.setTextColor(Color.rgb(0xE0, 0xE0, 0xE0));
        text_.setBackgroundColor(Color.rgb(0x10, 0x10, 0x14));
        text_.setPadding(24, 24, 24, 24);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(text_);
        setContentView(scroll);

        folder_ = getExternalFilesDir(null);
        if (!new File(folder_, "game/exefs/main").exists()) {
            text_.setText("No game in " + folder_ + "/game\n(for now it is copied there from a PC with adb).");
            return;
        }
        if (!started_) {
            started_ = true;
            // MUA3_* extras (adb shell am start --es MUA3_X value) become environment variables of the runtime.
            java.util.ArrayList<String> extras = new java.util.ArrayList<>();
            Bundle b = getIntent().getExtras();
            if (b != null)
                for (String k : b.keySet())
                    if (k.startsWith("MUA3_") && b.get(k) != null) {
                        extras.add(k);
                        extras.add(String.valueOf(b.get(k)));
                    }
            System.loadLibrary("main");
            nativeStart(folder_.getAbsolutePath(), extras.toArray(new String[0]));
        }
        handler_.post(this::refresh);
    }

    private void refresh() {
        try (RandomAccessFile f = new RandomAccessFile(new File(folder_, "mua3.log"), "r")) {
            long len = f.length(), from = Math.max(0, len - 6000);
            byte[] tail = new byte[(int) (len - from)];
            f.seek(from);
            f.readFully(tail);
            text_.setText(new String(tail, java.nio.charset.StandardCharsets.UTF_8));
        } catch (Exception e) {
            text_.setText("(no log yet)");
        }
        handler_.postDelayed(this::refresh, 1000);
    }

    @Override
    protected void onDestroy() {
        handler_.removeCallbacksAndMessages(null);
        super.onDestroy();
    }
}
