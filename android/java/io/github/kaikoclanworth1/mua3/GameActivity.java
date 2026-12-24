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

    // Test option MUA3_SURFACE_FPS=<rate>: tells the system the rate the game shows frames at, on every new surface.
    // Without it the system guesses the rate from the frames that arrive and may change the screen's mode in play.
    private void tellFrameRate() {
        String v = Os.getenv("MUA3_SURFACE_FPS");
        if (v == null || android.os.Build.VERSION.SDK_INT < 30 || mSurface == null)
            return;
        final float fps;
        try {
            fps = Float.parseFloat(v);
        } catch (NumberFormatException e) {
            return;
        }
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
