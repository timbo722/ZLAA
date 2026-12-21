package io.github.zlaa;

import android.app.PendingIntent;
import android.content.ClipData;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.ResolveInfo;
import android.database.Cursor;
import android.media.AudioAttributes;
import android.net.Uri;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.util.Log;
import android.view.KeyEvent;

import org.json.JSONArray;
import org.json.JSONObject;
import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.Locale;
import java.util.UUID;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/**
 * ZLAAActivity - SDL's activity, plus what the start screen needs from Android to find the player's game files
 * where they are: a folder picker and "All files access" (the game's 6 GB are read in place, never copied); and
 * updates (GitHub's latest release: the check, and the download + install through Android's installer).
 * The C side (host/main.c) calls these static methods through JNI (Java's bridge to C) and keeps asking takePickedFolder().
 */
public class ZLAAActivity extends SDLActivity {
    private static final String TAG = "ZLAA";
    private static final int PICK_FOLDER = 0x4C41, EXPORT_SAVES = 0x4C42, IMPORT_SAVES = 0x4C43, ADD_MOD = 0x4C44;
    private static final String LATEST_RELEASE_API = "https://api.github.com/repos/timbo722/ZLAA/releases/latest";

    /** The folder chosen: a file path; "" when the picker was cancelled or the folder can't be read as a path;
     *  null while there is no answer (yet). */
    private static final AtomicReference<String> picked = new AtomicReference<>();

    /** May the app read files anywhere in shared storage? */
    public static boolean hasFilesAccess() {
        return Environment.isExternalStorageManager();
    }

    /** Opens Android's settings page where the player allows "All files access" for this app. */
    public static void requestFilesAccess() {
        mSingleton.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                      Uri.parse("package:" + mSingleton.getPackageName()));
                mSingleton.startActivity(i);
            } catch (Exception e) {
                mSingleton.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            }
        });
    }

    /** Opens the folder picker; the answer comes to takePickedFolder(). */
    public static void pickFolder() {
        picked.set(null);
        mSingleton.runOnUiThread(() -> {
            try {
                mSingleton.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK_FOLDER);
            } catch (Exception e) {
                Log.e(TAG, "no folder picker", e);
                picked.set("");
            }
        });
    }

    /** The picker's answer once (see picked), then null again. */
    public static String takePickedFolder() {
        String p = picked.getAndSet(null);
        return p;
    }

    /** Rumble on the device's own motor (the controller has none, e.g. the AYN Thor's built-in controls), as a game's
     *  vibration (USAGE_GAME: honoured with touch feedback off, unlike SDL's touch vibrations). amplitude 0 stops it. */
    public static boolean hasVibrator() {
        Vibrator v = (Vibrator) mSingleton.getSystemService(VIBRATOR_SERVICE);
        return v != null && v.hasVibrator();
    }

    public static void vibrate(float amplitude, int ms) {
        Vibrator v = (Vibrator) mSingleton.getSystemService(VIBRATOR_SERVICE);
        if (v == null) return;
        int a = Math.round(Math.max(0f, Math.min(1f, amplitude)) * 255);
        if (a <= 0 || ms <= 0) { v.cancel(); return; }
        AudioAttributes attrs = new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).build();
        v.vibrate(VibrationEffect.createOneShot(ms, v.hasAmplitudeControl() ? a : VibrationEffect.DEFAULT_AMPLITUDE), attrs);
    }

    /** The pause menu's Quit to Start Screen: the app starts again. RestartActivity, in a process of its own, ends this
     *  one (the native side also exits right after this) and opens ZLAAActivity anew. Called from the native thread:
     *  startActivity has handed the request to Android when it returns. */
    public static void restartApp() {
        Intent i = new Intent(mSingleton, RestartActivity.class);
        i.putExtra(RestartActivity.PID, android.os.Process.myPid());
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        mSingleton.startActivity(i);
    }

    /** Settings > About > Share Log: Android's share sheet with this session's log and the one before (LogProvider),
     *  for a bug report; the receiving app may read just those two files. */
    public static void shareLogs() {
        mSingleton.runOnUiThread(() -> {
            try {
                File dir = mSingleton.getExternalFilesDir(null);
                ArrayList<Uri> uris = new ArrayList<>();
                for (String f : LogProvider.FILES)
                    if (new File(dir, f).length() > 0) uris.add(LogProvider.uri(f));
                if (uris.isEmpty()) return;
                Intent send = new Intent(uris.size() == 1 ? Intent.ACTION_SEND : Intent.ACTION_SEND_MULTIPLE);
                send.setType("text/plain");
                if (uris.size() == 1) send.putExtra(Intent.EXTRA_STREAM, uris.get(0));
                else send.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
                send.putExtra(Intent.EXTRA_SUBJECT, "ZLAA log");
                ClipData clip = ClipData.newRawUri("", uris.get(0));   /* (the read permission covers every file in it) */
                for (int i = 1; i < uris.size(); i++) clip.addItem(new ClipData.Item(uris.get(i)));
                send.setClipData(clip);
                send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                mSingleton.startActivity(Intent.createChooser(send, "Share ZLAA's log"));
            } catch (Exception e) {
                Log.e(TAG, "share log", e);
            }
        });
    }

    /* ---- Export Saves / Import Saves (Settings > Interface): through Android's own dialogs, as emulators do: the
     * player chooses where the export goes (a .zip) and what to import (a .zip, or the save files themselves). The
     * native side (runtime/ui/ui.cpp) polls takeSavesResult(): null while waiting, "" cancelled, "ok\t<name>",
     * "error\t<message>". No "All files access" needed. ---- */
    private static final AtomicReference<String> savesResult = new AtomicReference<>();
    private static volatile String savesDir;

    /** Export: Android's save dialog, then the save files of dir into the chosen .zip */
    public static void exportSaves(String dir) {
        savesResult.set(null);
        savesDir = dir;
        mSingleton.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("application/zip");
                i.putExtra(Intent.EXTRA_TITLE, "ZLAA-saves-" + new SimpleDateFormat("yyyy-MM-dd", Locale.US).format(new Date()) + ".zip");
                mSingleton.startActivityForResult(i, EXPORT_SAVES);
            } catch (Exception e) {
                Log.e(TAG, "no save dialog", e);
                savesResult.set("error\tThis device has no save dialog.");
            }
        });
    }

    /** Import: Android's file picker (a .zip, or several files), unpacked / copied into dir (emptied first) */
    public static void importSaves(String dir) {
        savesResult.set(null);
        savesDir = dir;
        mSingleton.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                mSingleton.startActivityForResult(i, IMPORT_SAVES);
            } catch (Exception e) {
                Log.e(TAG, "no file picker", e);
                savesResult.set("error\tThis device has no file picker.");
            }
        });
    }

    public static String takeSavesResult() {
        String r = savesResult.getAndSet(null);
        return r;
    }

    static boolean isSaveFile(String name) {
        return name.matches("(savedata|screenshot)[0-9]+\\.bin");
    }

    private static String displayName(Uri uri) {
        try (Cursor c = mSingleton.getContentResolver().query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (Exception e) {
            Log.e(TAG, "name of " + uri, e);
        }
        String last = uri.getLastPathSegment();
        return last == null ? "" : last.substring(last.lastIndexOf('/') + 1);
    }

    private static void copy(InputStream in, OutputStream out) throws java.io.IOException {
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0;) out.write(buf, 0, n);
    }

    private static void writeExport(Uri uri) {
        try (OutputStream os = mSingleton.getContentResolver().openOutputStream(uri, "wt");
             ZipOutputStream zip = new ZipOutputStream(os)) {
            File[] files = new File(savesDir).listFiles();
            int n = 0;
            for (File f : files == null ? new File[0] : files) {
                if (!f.isFile() || !isSaveFile(f.getName())) continue;
                zip.putNextEntry(new ZipEntry(f.getName()));
                try (InputStream in = new FileInputStream(f)) { copy(in, zip); }
                zip.closeEntry();
                n++;
            }
            savesResult.set(n > 0 ? "ok\t" + displayName(uri) : "error\tNo saves to export.");
        } catch (Exception e) {
            Log.e(TAG, "export", e);
            savesResult.set("error\tCouldn't write the file: " + e.getMessage());
        }
    }

    /** The picked files into savesDir: a .zip's save files (from any folder in it), or the files themselves */
    private static void readImport(ArrayList<Uri> uris) {
        try {
            File dir = new File(savesDir);
            File[] old = dir.listFiles();
            for (File f : old == null ? new File[0] : old) f.delete();
            dir.mkdirs();
            int n = 0;
            for (Uri uri : uris) {
                String name = displayName(uri);
                try (InputStream in = mSingleton.getContentResolver().openInputStream(uri)) {
                    if (name.toLowerCase(Locale.US).endsWith(".zip")) {
                        ZipInputStream zip = new ZipInputStream(in);
                        for (ZipEntry e; (e = zip.getNextEntry()) != null;) {
                            String base = e.getName().substring(e.getName().lastIndexOf('/') + 1);
                            if (e.isDirectory() || !isSaveFile(base)) continue;
                            try (OutputStream out = new FileOutputStream(new File(dir, base))) { copy(zip, out); }
                            n++;
                        }
                    } else if (isSaveFile(name)) {
                        try (OutputStream out = new FileOutputStream(new File(dir, name))) { copy(in, out); }
                        n++;
                    }
                }
            }
            savesResult.set(n > 0 ? "ok\t" + (uris.size() == 1 ? displayName(uris.get(0)) : uris.size() + " files")
                                : "error\tNo save files there: choose a .zip from Export Saves, or the save files (savedata0.bin...).");
        } catch (Exception e) {
            Log.e(TAG, "import", e);
            savesResult.set("error\tCouldn't read it: " + e.getMessage());
        }
    }

    /* ---- Add Mod (Settings > Mods): a mod's .zip, .rar or .7z through Android's file picker, handed to the native
     * side open ("fd\t<fd>\t<name>"), which unpacks it (mod_archive.c), names it and checks it (ui.cpp).
     * takeModResult() as takeSavesResult(). ---- */
    private static final AtomicReference<String> modResult = new AtomicReference<>();

    private static volatile boolean pickingCheats;   /* (Add Cheats: a cheat file's .txt too) */

    public static void addCheats(String dir) {
        addMod(dir);
        pickingCheats = true;
    }

    public static void addMod(String dir) {
        pickingCheats = false;
        modResult.set(null);
        mSingleton.runOnUiThread(() -> {
            try {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                mSingleton.startActivityForResult(i, ADD_MOD);
            } catch (Exception e) {
                Log.e(TAG, "no file picker", e);
                modResult.set("error\tThis device has no file picker.");
            }
        });
    }

    public static String takeModResult() {
        String r = modResult.getAndSet(null);
        return r;
    }

    /** The picked archive, checked by its name and opened for the native side */
    private static void readMod(Uri uri) {
        String name = displayName(uri), low = name.toLowerCase(Locale.US);
        boolean txt = pickingCheats && low.endsWith(".txt");
        if (!txt && !low.endsWith(".zip") && !low.endsWith(".rar") && !low.endsWith(".7z")) {
            modResult.set(pickingCheats ? "error\tNot a .txt, .zip, .rar or .7z file."
                                        : "error\tThat isn't a .zip, .rar or .7z file.");
            return;
        }
        try {                                        /* (the file itself, open: ZLAA unpacks it, mod_archive.c) */
            ParcelFileDescriptor pfd = mSingleton.getContentResolver().openFileDescriptor(uri, "r");
            if (pfd == null) throw new java.io.IOException("it can't be opened");
            modResult.set("fd\t" + pfd.detachFd() + "\t" + name);
        } catch (Exception e) {
            Log.e(TAG, "add mod", e);
            modResult.set("error\tCouldn't open it: " + e.getMessage());
        }
    }

    /* ---- updates: GitHub's latest release (the start screen's badge), downloaded and installed in the app ---- */

    /** The newest release's tag ("v0.1.2"); "" when the check failed (offline...); null while there is no answer. */
    private static final AtomicReference<String> latestRelease = new AtomicReference<>();
    /** That release's ZLAA.apk: where to download it, its size, its SHA-256 (hex; null if GitHub didn't give one) */
    private static volatile String apkUrl, apkSha256;
    private static volatile long apkSize;

    /** The update in the app: UPDATE_* (the native side's UI_UPDATE_* are the same numbers), bytes, a message */
    static final int UPDATE_IDLE = 0, UPDATE_DOWNLOADING = 1, UPDATE_VERIFYING = 2, UPDATE_INSTALLING = 3,
                     UPDATE_FAILED = 4, UPDATE_PERMISSION = 5;
    private static volatile int updateState = UPDATE_IDLE;
    private static volatile long updateDone;
    private static volatile String updateMessage = "";
    private static volatile boolean updateCancel;
    private static final String INSTALL_RESULT = "io.github.zlaa.INSTALL_RESULT";
    // The installer's answer carries this secret (other apps can't read a PendingIntent): this activity is exported,
    // so any app could send an INSTALL_RESULT with an intent of its own for us to start
    private static final String INSTALL_TOKEN = "io.github.zlaa.INSTALL_TOKEN";
    private static volatile String installToken;

    /** Reads GitHub's latest release: its tag, and ZLAA.apk's address, size and SHA-256. Returns the tag. */
    private static String fetchLatest() throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(LATEST_RELEASE_API).openConnection();
        try {
            c.setConnectTimeout(5000);
            c.setReadTimeout(5000);
            c.setRequestProperty("Accept", "application/vnd.github+json");
            c.setRequestProperty("User-Agent", "ZLAA");
            if (c.getResponseCode() != 200) throw new Exception("GitHub answered " + c.getResponseCode());
            ByteArrayOutputStream body = new ByteArrayOutputStream();
            try (InputStream in = c.getInputStream()) {
                byte[] b = new byte[8192];
                for (int n; (n = in.read(b)) > 0;) body.write(b, 0, n);
            }
            JSONObject release = new JSONObject(body.toString("UTF-8"));
            JSONArray assets = release.optJSONArray("assets");
            for (int i = 0; assets != null && i < assets.length(); i++) {
                JSONObject a = assets.getJSONObject(i);
                if (!a.optString("name").equals("ZLAA.apk")) continue;
                apkUrl = a.optString("browser_download_url", null);
                apkSize = a.optLong("size", 0);
                String digest = a.optString("digest", "");
                apkSha256 = digest.startsWith("sha256:") ? digest.substring(7) : null;
            }
            return release.optString("tag_name", "");
        } finally {
            c.disconnect();
        }
    }

    /** Asks GitHub for the newest release, in the background (5 s at most); the answer comes to takeLatestRelease(). */
    public static void checkForUpdate() {
        latestRelease.set(null);
        new Thread(() -> {
            String tag = "";
            try {
                tag = fetchLatest();
            } catch (Exception e) {
                Log.i(TAG, "update check: " + e);
            }
            latestRelease.set(tag);
        }, "update check").start();
    }

    /** The update check's answer once (see latestRelease), then null again. */
    public static String takeLatestRelease() {
        String t = latestRelease.getAndSet(null);
        return t;
    }

    /** "state<TAB>bytes done<TAB>bytes in all<TAB>message" for the update window */
    public static String updateStatus() {
        return updateState + "\t" + updateDone + "\t" + apkSize + "\t" + updateMessage;
    }

    /** Download the latest release's APK and install it. Android must let this app install apps ("Install unknown
     *  apps"): the first time its settings page opens and the player chooses Update again after allowing it. */
    public static void startUpdate() {
        int s = updateState;
        if (s == UPDATE_DOWNLOADING || s == UPDATE_VERIFYING || s == UPDATE_INSTALLING) return;
        if (!mSingleton.getPackageManager().canRequestPackageInstalls()) {
            updateState = UPDATE_PERMISSION;
            updateMessage = "";
            mSingleton.runOnUiThread(() -> {
                try {
                    mSingleton.startActivity(new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                                        Uri.parse("package:" + mSingleton.getPackageName())));
                } catch (Exception e) {
                    Log.e(TAG, "no unknown-apps settings page", e);
                }
            });
            return;
        }
        updateCancel = false;
        updateDone = 0;
        updateMessage = "";
        updateState = UPDATE_DOWNLOADING;
        new Thread(ZLAAActivity::runUpdate, "update").start();
    }

    public static void cancelUpdate() {
        updateCancel = true;
    }

    private static void failUpdate(String message) {
        updateMessage = message;
        updateState = UPDATE_FAILED;
    }

    private static void runUpdate() {
        File apk = new File(mSingleton.getCacheDir(), "update.apk");
        try {
            if (apkUrl == null) fetchLatest();
            if (apkUrl == null) { failUpdate("The latest release has no ZLAA.apk."); return; }
            Log.i(TAG, "update: downloading " + apkUrl + " (" + apkSize + " bytes)");
            MessageDigest sha = MessageDigest.getInstance("SHA-256");
            HttpURLConnection c = (HttpURLConnection) new URL(apkUrl).openConnection();
            c.setConnectTimeout(10000);
            c.setReadTimeout(20000);
            c.setRequestProperty("User-Agent", "ZLAA");
            try (InputStream in = c.getInputStream(); FileOutputStream out = new FileOutputStream(apk)) {
                byte[] b = new byte[1 << 16];
                for (int n; (n = in.read(b)) > 0;) {
                    if (updateCancel) { updateState = UPDATE_IDLE; return; }
                    out.write(b, 0, n);
                    sha.update(b, 0, n);
                    updateDone += n;
                }
            } finally {
                c.disconnect();
            }
            updateState = UPDATE_VERIFYING;
            StringBuilder hex = new StringBuilder();
            for (byte x : sha.digest()) hex.append(String.format("%02x", x));
            if (apkSize > 0 && apk.length() != apkSize) { failUpdate("The download was incomplete."); return; }
            if (apkSha256 != null && !apkSha256.equalsIgnoreCase(hex.toString())) {
                failUpdate("The download was damaged (its checksum doesn't match)."); return;
            }
            Log.i(TAG, "update: downloaded " + apk.length() + " bytes, sha256 " + hex
                       + (apkSha256 != null ? " (matches GitHub's)" : " (GitHub gave none to compare)"));
            // Android's installer: the session takes the APK, then asks the player (STATUS_PENDING_USER_ACTION in
            // onNewIntent); on success Android stops this app and the new version starts fresh
            PackageInstaller installer = mSingleton.getPackageManager().getPackageInstaller();
            PackageInstaller.SessionParams params =
                new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            params.setAppPackageName(mSingleton.getPackageName());
            int id = installer.createSession(params);
            try (PackageInstaller.Session session = installer.openSession(id)) {
                try (OutputStream out = session.openWrite("ZLAA.apk", 0, apk.length());
                     FileInputStream in = new FileInputStream(apk)) {
                    byte[] b = new byte[1 << 16];
                    for (int n; (n = in.read(b)) > 0;) out.write(b, 0, n);
                    session.fsync(out);
                }
                installToken = UUID.randomUUID().toString();
                Intent result = new Intent(mSingleton, ZLAAActivity.class).setAction(INSTALL_RESULT)
                    .putExtra(INSTALL_TOKEN, installToken);
                PendingIntent pending = PendingIntent.getActivity(mSingleton, 1, result,
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
                updateState = UPDATE_INSTALLING;
                session.commit(pending.getIntentSender());
            }
        } catch (Exception e) {
            Log.e(TAG, "update failed", e);
            failUpdate("Couldn't download the update. Check the internet connection and try again.");
        } finally {
            apk.delete();
        }
    }

    /** Whether the intent opens a system app's screen (the package installer), nothing else */
    private boolean isSystemActivity(Intent intent) {
        ResolveInfo r = getPackageManager().resolveActivity(intent, 0);
        return r != null && r.activityInfo != null && r.activityInfo.applicationInfo != null
            && (r.activityInfo.applicationInfo.flags & ApplicationInfo.FLAG_SYSTEM) != 0;
    }

    /** The installer's answer: ask the player (Android's own "Update this app?"), or what went wrong */
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (intent == null || !INSTALL_RESULT.equals(intent.getAction())) return;
        String token = intent.getStringExtra(INSTALL_TOKEN);
        if (updateState != UPDATE_INSTALLING || installToken == null || !installToken.equals(token)) {
            Log.w(TAG, "update: an install result that isn't ours: ignored");
            return;
        }
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        Log.i(TAG, "update: installer status " + status + " " + intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE));
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null && isSystemActivity(confirm)) {        // (Android's own "Update this app?" screen)
                confirm.removeFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                    | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION | Intent.FLAG_GRANT_PREFIX_URI_PERMISSION);
                startActivity(confirm);
            } else {
                failUpdate("Android didn't install the update.");
            }
        } else if (status == PackageInstaller.STATUS_FAILURE_ABORTED) {
            updateMessage = "";
            updateState = UPDATE_IDLE;                      // (the player chose Cancel)
        } else if (status != PackageInstaller.STATUS_SUCCESS) {
            failUpdate("Android didn't install the update.");
        }
    }

    /** Android's Back key. SDL turns a controller's Back key into the controller's Back/Select button, which the
     *  game reads as its Minus button (so Back opened the game's own menu). Sent as the system Back key instead,
     *  it opens our pause menu during the game and goes back inside our menus (host/main.c menu_action). */
    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && !SDLActivity.mBrokenLibraries) {
            if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0)
                SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_BACK);
            else if (event.getAction() == KeyEvent.ACTION_UP)
                SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_BACK);
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == ADD_MOD) {
            if (resultCode != RESULT_OK || data == null || data.getData() == null) { modResult.set(""); return; }
            Uri uri = data.getData();
            new Thread(() -> readMod(uri)).start();
            return;
        }
        if (requestCode == EXPORT_SAVES || requestCode == IMPORT_SAVES) {   /* (the copying off the UI thread) */
            if (resultCode != RESULT_OK || data == null) { savesResult.set(""); return; }
            ArrayList<Uri> uris = new ArrayList<>();
            if (data.getClipData() != null)
                for (int i = 0; i < data.getClipData().getItemCount(); i++) uris.add(data.getClipData().getItemAt(i).getUri());
            else if (data.getData() != null) uris.add(data.getData());
            if (uris.isEmpty()) { savesResult.set(""); return; }
            if (requestCode == EXPORT_SAVES) new Thread(() -> writeExport(uris.get(0))).start();
            else new Thread(() -> readImport(uris)).start();
            return;
        }
        if (requestCode != PICK_FOLDER) {
            super.onActivityResult(requestCode, resultCode, data);
            return;
        }
        String path = "";
        if (resultCode == RESULT_OK && data != null && data.getData() != null) path = treeToPath(data.getData());
        picked.set(path);
    }

    /** A folder chosen in the picker ("content://...tree/primary%3ALADump%2F1.0.0") as a file path
     *  (/storage/emulated/0/LADump/1.0.0); a memory card's volume id (1234-ABCD) is /storage/1234-ABCD. */
    private static String treeToPath(Uri tree) {
        try {
            String id = DocumentsContract.getTreeDocumentId(tree);
            int colon = id.indexOf(':');
            if (colon < 0) return "";
            String volume = id.substring(0, colon), rel = id.substring(colon + 1);
            String root = volume.equals("primary") ? Environment.getExternalStorageDirectory().getPath()
                                                   : "/storage/" + volume;
            return rel.isEmpty() ? root : root + "/" + rel;
        } catch (Exception e) {
            Log.e(TAG, "folder " + tree + " has no path", e);
            return "";
        }
    }
}
