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
            // MUA3_* extras (adb shell am start ... --es MUA3_X value) become environment variables of the game.
            Bundle b = getIntent().getExtras();
            if (b != null)
                for (String k : b.keySet())
                    if (k.startsWith("MUA3_") && b.get(k) != null)
                        Os.setenv(k, String.valueOf(b.get(k)), true);
            // Test builds only: MUA3_OVER_LOCK shows the game above the lock screen, so an unattended test run goes
            // on after the phone has locked itself. The phone stays locked; only this window is shown.
            boolean test = (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0;
            if (test && b != null && b.get("MUA3_OVER_LOCK") != null) {
                setShowWhenLocked(true);
                setTurnScreenOn(true);
            }
        } catch (Exception e) {
            android.util.Log.e("MUA3", "environment: " + e);
        }
        super.onCreate(state);
    }
}
