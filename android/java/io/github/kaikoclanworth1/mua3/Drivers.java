// MUA3 Native - custom graphics drivers: the packages a player added (a Turnip build for an Adreno chip, say), kept in
// the app's internal storage, and which one the game should load in place of the phone's own driver.
//
// A package is a .zip with a meta.json at its top that names the driver library ("libraryName"); it may hold more
// libraries the driver needs beside it (the format: libadrenotools, tools/ADPKG.md). Only meta.json and the .so files
// at the top of the package are taken out, and each must be a 64-bit ARM shared object. Nothing from a package is run
// by this app: the libraries are only handed to the Vulkan loader as the driver.
//
// A driver that does not start must not lock the player out: the game leaves a mark before it starts Vulkan on a
// custom driver and takes it away once frames are shown. A mark that is still there at the next start means the
// driver failed: the choice goes back to the phone's own driver (fellBack() says which one it was).

package io.github.kaikoclanworth1.mua3;

import android.content.Context;

import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

final class Drivers {
    static final long MAX_ZIP = 300L << 20, MAX_LIBRARY = 200L << 20, MAX_ALL = 400L << 20;
    private static final String LIBRARY_NAME = "[A-Za-z0-9._+-]{1,96}\\.so";
    private static final int MAX_META = 64 << 10;

    static final class Driver {
        String folder;      // its folder name under drivers/
        String name;        // as meta.json names it
        String detail;      // version, author, vendor: one line
        String description;
        String library;     // file name of the driver library
        int minApi;
    }

    static final class Problem extends Exception {
        Problem(String message) { super(message); }
    }

    private Drivers() {}

    // Internal storage: the loader refuses a driver that lies on shared storage, and no other app can change it here.
    static File root(Context c) { return new File(c.getFilesDir(), "drivers"); }

    private static File choiceFile(Context c) { return new File(root(c), "selected.txt"); }

    // The mark of a start on a custom driver, in the game's own folder (the game writes and removes it).
    static File startingMark(Context c) { return new File(c.getExternalFilesDir(null), "driver_starting.txt"); }

    private static File fellBackFile(Context c) { return new File(root(c), "fell_back.txt"); }

    static ArrayList<Driver> list(Context c) {
        ArrayList<Driver> out = new ArrayList<>();
        File[] dirs = root(c).listFiles();
        if (dirs == null)
            return out;
        java.util.Arrays.sort(dirs);
        for (File d : dirs) {
            if (!d.isDirectory() || d.getName().startsWith("."))
                continue;
            try {
                Driver v = parse(readAll(new FileInputStream(new File(d, "meta.json")), MAX_META));
                v.folder = d.getName();
                if (new File(d, v.library).isFile())
                    out.add(v);
            } catch (Exception e) {
                // (a folder that is not a driver: not listed)
            }
        }
        return out;
    }

    // The chosen driver, or null for the phone's own. A choice whose files are gone counts as none.
    static Driver selected(Context c) {
        String want = readText(choiceFile(c)).trim();
        if (want.isEmpty())
            return null;
        for (Driver d : list(c))
            if (d.folder.equals(want))
                return d;
        return null;
    }

    static void select(Context c, String folder) {
        root(c).mkdirs();
        forgetFellBack(c);
        if (folder == null)
            choiceFile(c).delete();
        else
            writeText(choiceFile(c), folder);
    }

    static boolean remove(Context c, String folder) {
        if (folder == null || !folder.matches("[A-Za-z0-9 ._-]{1,64}") || folder.startsWith("."))
            return false;
        Driver cur = selected(c);
        if (cur != null && cur.folder.equals(folder))
            select(c, null);
        File d = new File(root(c), folder);
        File[] files = d.listFiles();
        if (files != null)
            for (File f : files)
                f.delete();
        return d.delete() || !d.exists();
    }

    // Called before the game starts. A mark left by the last start: that driver failed, the phone's own is used again.
    // Returns the driver to load now (null: the phone's own).
    static Driver forStart(Context c) {
        File mark = startingMark(c);
        if (mark.exists()) {
            Driver failed = selected(c);
            mark.delete();
            if (failed != null) {
                select(c, null);
                writeText(fellBackFile(c), failed.name.isEmpty() ? failed.folder : failed.name);
            }
            return null;
        }
        return selected(c);
    }

    // The name of a driver that failed at the last start; null when there is none. Stays until forgotten (the next
    // PLAY, or a new choice of driver).
    static String fellBack(Context c) {
        String name = readText(fellBackFile(c)).trim();
        return name.isEmpty() ? null : name;
    }

    static void forgetFellBack(Context c) { fellBackFile(c).delete(); }

    // Adds the package in `zip` (a copy in the app's cache). Returns the driver's name.
    static String add(Context c, File zip, String fallbackName) throws Problem {
        if (zip.length() > MAX_ZIP)
            throw new Problem("The package is larger than 300 MB: that is not a driver package.");
        try (ZipFile z = new ZipFile(zip)) {
            ZipEntry metaEntry = null;
            for (Enumeration<? extends ZipEntry> e = z.entries(); e.hasMoreElements();) {
                ZipEntry en = e.nextElement();
                if (en.getName().equals("meta.json"))
                    metaEntry = en;
            }
            if (metaEntry == null)
                throw new Problem("This is not a driver package: it has no meta.json at its top.");
            if (metaEntry.getSize() > MAX_META)
                throw new Problem("The package's meta.json is too large.");
            byte[] meta = readAll(z.getInputStream(metaEntry), MAX_META);
            Driver d;
            try {
                d = parse(meta);
            } catch (Exception e) {
                throw new Problem("The package's meta.json could not be read (" + e.getMessage() + ").");
            }
            if (d.minApi > android.os.Build.VERSION.SDK_INT)
                throw new Problem("This driver needs a newer Android (API " + d.minApi + "; this phone has " + android.os.Build.VERSION.SDK_INT + ").");
            ZipEntry lib = z.getEntry(d.library);
            if (lib == null || lib.isDirectory())
                throw new Problem("The package does not contain the driver its meta.json names (" + d.library + ").");
            if (lib.getSize() > MAX_LIBRARY)
                throw new Problem("The driver library is larger than 200 MB.");
            String folder = safeName(d.name.isEmpty() ? fallbackName : d.name);
            File dir = new File(root(c), folder), tmp = new File(root(c), ".adding");
            root(c).mkdirs();
            clear(tmp);
            if (!tmp.mkdirs())
                throw new Problem("Could not make the driver's folder.");
            // The driver and the libraries beside it: plain names at the top of the package, each checked.
            long total = 0;
            for (Enumeration<? extends ZipEntry> e = z.entries(); e.hasMoreElements();) {
                ZipEntry en = e.nextElement();
                String name = en.getName();
                if (en.isDirectory() || !name.matches(LIBRARY_NAME) || name.startsWith("."))
                    continue;
                File out = new File(tmp, name);
                try (InputStream in = z.getInputStream(en); OutputStream o = new FileOutputStream(out)) {
                    byte[] buf = new byte[1 << 16];
                    long size = 0;
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        size += n;
                        total += n;
                        if (size > MAX_LIBRARY || total > MAX_ALL)
                            throw new Problem("The libraries in the package are too large to be a driver.");
                        o.write(buf, 0, n);
                    }
                }
                String why = notArm64Library(out);
                if (why != null) {
                    clear(tmp);
                    throw new Problem((name.equals(d.library) ? "The driver in the package" : name + " in the package") + " is not usable here: " + why + ".");
                }
                out.setReadOnly();
            }
            try (OutputStream out = new FileOutputStream(new File(tmp, "meta.json"))) {
                out.write(meta);
            }
            remove(c, folder); // (the same driver added again replaces the old copy)
            if (!tmp.renameTo(dir)) {
                clear(tmp);
                throw new Problem("Could not store the driver.");
            }
            return d.name.isEmpty() ? folder : d.name;
        } catch (Problem p) {
            throw p;
        } catch (java.util.zip.ZipException e) {
            throw new Problem("This file is not a .zip package.");
        } catch (Exception e) {
            clear(new File(root(c), ".adding"));
            throw new Problem("Could not read the package (" + e + ").");
        }
    }

    private static Driver parse(byte[] meta) throws Exception {
        JSONObject j = new JSONObject(new String(meta, "UTF-8"));
        Driver d = new Driver();
        d.library = j.optString("libraryName", "");
        // A plain file name: no folders, no "..", nothing but the driver library itself.
        if (!d.library.matches(LIBRARY_NAME) || d.library.startsWith("."))
            throw new Exception("no usable libraryName");
        d.name = clean(j.optString("name", ""), 60);
        d.description = clean(j.optString("description", ""), 300);
        d.minApi = j.optInt("minApi", 0);
        String version = clean(j.optString("driverVersion", ""), 60), author = clean(j.optString("author", ""), 60),
               vendor = clean(j.optString("vendor", ""), 40);
        StringBuilder s = new StringBuilder();
        for (String part : new String[] {version, author.isEmpty() ? "" : "by " + author, vendor})
            if (!part.isEmpty())
                s.append(s.length() > 0 ? ", " : "").append(part);
        d.detail = s.toString();
        return d;
    }

    // Null when the file is a 64-bit little-endian ARM shared object (an ELF header check), else what it is not.
    static String notArm64Library(File f) {
        byte[] h = new byte[20];
        try (FileInputStream in = new FileInputStream(f)) {
            if (in.read(h) != h.length)
                return "it is too short to be a library";
        } catch (Exception e) {
            return "it could not be read";
        }
        if (h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F')
            return "it is not a library file";
        if (h[4] != 2 || h[5] != 1)
            return "it is not a 64-bit library";
        int type = (h[16] & 0xFF) | (h[17] & 0xFF) << 8, machine = (h[18] & 0xFF) | (h[19] & 0xFF) << 8;
        if (machine != 183)
            return "it is not made for 64-bit ARM phones";
        if (type != 3)
            return "it is not a shared library";
        return null;
    }

    private static void clear(File dir) {
        File[] files = dir.listFiles();
        if (files != null)
            for (File f : files)
                f.delete();
        dir.delete();
    }

    private static String safeName(String s) {
        String n = s.replaceAll("[^A-Za-z0-9 ._-]", "_").trim();
        while (n.startsWith("."))
            n = n.substring(1);
        if (n.length() > 48)
            n = n.substring(0, 48).trim();
        return n.isEmpty() ? "driver" : n;
    }

    private static String clean(String s, int max) {
        String n = s.replaceAll("[\\p{Cntrl}]", " ").trim();
        return n.length() > max ? n.substring(0, max) + "..." : n;
    }

    private static byte[] readAll(InputStream in, int max) throws Exception {
        try (InputStream s = in) {
            java.io.ByteArrayOutputStream out = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = s.read(buf)) > 0) {
                if (out.size() + n > max)
                    throw new Exception("too large");
                out.write(buf, 0, n);
            }
            return out.toByteArray();
        }
    }

    private static String readText(File f) {
        try {
            return new String(readAll(new FileInputStream(f), 4096), "UTF-8");
        } catch (Exception e) {
            return "";
        }
    }

    private static void writeText(File f, String s) {
        try (OutputStream out = new FileOutputStream(f)) {
            out.write(s.getBytes("UTF-8"));
        } catch (Exception e) {
            // (the choice stays as it was)
        }
    }
}
