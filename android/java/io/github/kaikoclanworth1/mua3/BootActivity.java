// MUA3 Native - the app's entry until the launcher exists: starts the game when its files are in the app's
// files folder, and says where they go when they are not.

package io.github.kaikoclanworth1.mua3;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.os.Bundle;
import android.widget.TextView;

import java.io.File;

public class BootActivity extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        File folder = getExternalFilesDir(null);
        if (new File(folder, "game/exefs/main").exists()) {
            Intent game = new Intent(this, GameActivity.class);
            if (getIntent().getExtras() != null)
                game.putExtras(getIntent().getExtras());
            startActivity(game);
            finish();
            return;
        }
        TextView text = new TextView(this);
        text.setTextSize(16);
        text.setTextColor(Color.rgb(0xE0, 0xE0, 0xE0));
        text.setBackgroundColor(Color.rgb(0x10, 0x10, 0x14));
        text.setPadding(48, 48, 48, 48);
        text.setText("No game in " + folder + "/game\n(for now it is copied there from a PC with adb).");
        setContentView(text);
    }
}
