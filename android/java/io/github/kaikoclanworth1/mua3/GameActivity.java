// MUA3 Native - the game's activity: SDL's activity with the game folder and test options handed to the native
// side as environment variables before it starts.

package io.github.kaikoclanworth1.mua3;

import android.os.Bundle;
import android.system.Os;

import org.libsdl.app.SDLActivity;

public class GameActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] {"c++_shared", "SDL3", "main"};
    }

    @Override
    protected void onCreate(Bundle state) {
        try {
            Os.setenv("MUA3_FOLDER", getExternalFilesDir(null).getAbsolutePath(), true);
            // A custom graphics driver the player chose (Drivers.java). After a start that failed on one, none.
            Drivers.Driver driver = Drivers.forStart(this);
            if (driver != null) {
                Os.setenv("MUA3_DRIVER_DIR", new java.io.File(Drivers.root(this), driver.folder).getAbsolutePath() + "/", true);
                Os.setenv("MUA3_DRIVER_LIB", driver.library, true);
                Os.setenv("MUA3_DRIVER_NAME", driver.name, true);
            }
            Os.setenv("MUA3_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir + "/", true);
            String exits = lastExits();
            if (exits != null)
                Os.setenv("MUA3_LAST_EXIT", exits, true);
            if (BootActivity.coolMode(this)) // (the launcher's cool mode: 30 frames a second)
                Os.setenv("MUA3_COOL", "1", true);
            // Test builds: MUA3_* extras (adb shell am start ... --es MUA3_X value) become environment variables of the
            // game. A released app takes none.
            boolean test = (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0;
            Bundle b = test ? getIntent().getExtras() : null;
            if (b != null)
                for (String k : b.keySet())
                    if (k.startsWith("MUA3_") && b.get(k) != null)
                        Os.setenv(k, String.valueOf(b.get(k)), true);
        } catch (Exception e) {
            android.util.Log.e("MUA3", "environment: " + e);
        }
        super.onCreate(state);
        tellFrameRate();
    }

    // How the last runs of the app ended, as Android recorded it (Android 11 and later), newest first: the game's log
    // says it at its top, so a log that just stops is explained by the next one. Memory in MB.
    private String lastExits() {
        if (android.os.Build.VERSION.SDK_INT < 30)
            return null;
        android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
        StringBuilder out = new StringBuilder();
        long now = System.currentTimeMillis();
        for (android.app.ApplicationExitInfo e : am.getHistoricalProcessExitReasons(null, 0, 3)) {
            String what;
            switch (e.getReason()) {
                case android.app.ApplicationExitInfo.REASON_EXIT_SELF: what = "the app ended itself"; break;
                case android.app.ApplicationExitInfo.REASON_SIGNALED: what = "killed by signal " + e.getStatus()
                        + (e.getStatus() == 9 ? " (usually the system, for memory)" : ""); break;
                case android.app.ApplicationExitInfo.REASON_LOW_MEMORY: what = "closed by the system: the phone was out of memory"; break;
                case android.app.ApplicationExitInfo.REASON_CRASH: what = "a crash in the app's Java part"; break;
                case android.app.ApplicationExitInfo.REASON_CRASH_NATIVE: what = "a crash in native code (signal " + e.getStatus() + ")"; break;
                case android.app.ApplicationExitInfo.REASON_ANR: what = "closed because it did not respond"; break;
                case android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: what = "closed by the system: too much use of the phone's resources"; break;
                case android.app.ApplicationExitInfo.REASON_USER_REQUESTED: what = "closed by the player"; break;
                case android.app.ApplicationExitInfo.REASON_USER_STOPPED: what = "stopped with the user's session"; break;
                case android.app.ApplicationExitInfo.REASON_DEPENDENCY_DIED: what = "something it depended on ended"; break;
                case android.app.ApplicationExitInfo.REASON_OTHER: what = "closed by the system"; break;
                default: what = "reason " + e.getReason(); break;
            }
            if (out.length() > 0)
                out.append(" || ");
            out.append(String.format(java.util.Locale.ROOT, "%d min ago: %s; %s, %d MB in RAM", (now - e.getTimestamp()) / 60000, what,
                    e.getImportance() <= android.app.ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND ? "on screen"
                            : "not on screen (importance " + e.getImportance() + ")",
                    e.getRss() / 1024));
            if (e.getDescription() != null)
                out.append(" (").append(e.getDescription().replace('\n', ' ')).append(")");
        }
        return out.length() > 0 ? out.toString() : "no record";
    }

    // Tells the system the rate the game shows frames at (60), on every new surface. Without it the system guesses the
    // rate from the frames that arrive. Measured on the Fold 7 (docs/android_perf.md): fewer late frames with it.
    // Test option MUA3_SURFACE_FPS=<rate>, 0 = say nothing.
    private void tellFrameRate() {
        String v = Os.getenv("MUA3_SURFACE_FPS");
        if (android.os.Build.VERSION.SDK_INT < 30 || mSurface == null)
            return;
        String cool = Os.getenv("MUA3_COOL");
        float rate = cool != null && !cool.equals("0") ? 30 : 60;
        try {
            if (v != null)
                rate = Float.parseFloat(v);
        } catch (NumberFormatException e) {
            // (the default)
        }
        if (rate <= 0)
            return;
        final float fps = rate;
        mSurface.getHolder().addCallback(new android.view.SurfaceHolder.Callback() {
            @Override
            public void surfaceCreated(android.view.SurfaceHolder h) {
                set(h);
            }

            @Override
            public void surfaceChanged(android.view.SurfaceHolder h, int format, int width, int height) {
                set(h);
            }

            @Override
            public void surfaceDestroyed(android.view.SurfaceHolder h) {}

            private void set(android.view.SurfaceHolder h) {
                try {
                    h.getSurface().setFrameRate(fps, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
                    android.util.Log.i("MUA3", "surface frame rate " + fps);
                } catch (Exception e) {
                    android.util.Log.e("MUA3", "surface frame rate: " + e);
                }
            }
        });
    }
}
