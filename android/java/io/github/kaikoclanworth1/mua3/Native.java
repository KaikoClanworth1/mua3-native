// MUA3 Native - the launcher's calls into the native library (src/android/install_jni.cpp).

package io.github.kaikoclanworth1.mua3;

final class Native {
    static {
        System.loadLibrary("c++_shared");
        System.loadLibrary("SDL3");
        System.loadLibrary("main");
    }

    static final int IDLE = 0, RUNNING = 1, DONE = 2, FAILED = 3, CANCELLED = 4;

    static native boolean startInstall(String[] files, String keys, String out);
    static native String installStatus();
    static native void cancelInstall();
    static native void clearInstall();
    static native String classify(String path);
    static native boolean isInstalled(String folder);
    static native String checkFiles(String folder);

    // Mods (src/android/mods_jni.cpp). `files` is the app's own folder; mods are in files/mods.
    // Whether this build can load a custom graphics driver (the loader library is part of it).
    static native boolean driverLoader();

    static native String modList(String files);
    static native boolean modSet(String files, String name, boolean on, int move);
    static native boolean modRemove(String files, String name);
    static native String modAdopt(String files, String stem);

    private Native() {}
}
