package io.github.zlaa;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;

/**
 * LogProvider - hands the app's logs to the app the player shares them with (Settings > About > Share Log):
 * content://io.github.zlaa.logs/<name>, read-only, only the files named in FILES, and only to an app the share
 * granted it to (no other app can ask for it). Android's own FileProvider is in AndroidX, a library this app doesn't use.
 */
public class LogProvider extends ContentProvider {
    static final String AUTHORITY = "io.github.zlaa.logs";
    /** the files: this session's log, the one before (where a crash is, after the app was started again) */
    static final String[] FILES = { "log.txt", "log.prev.txt" };
    /** their names for the receiving app */
    static final String[] NAMES = { "zlaa-log.txt", "zlaa-log-previous.txt" };

    static Uri uri(String file) { return Uri.parse("content://" + AUTHORITY + "/" + file); }

    private File file(Uri uri) throws FileNotFoundException {
        String name = uri.getLastPathSegment();
        for (String f : FILES)
            if (f.equals(name)) return new File(getContext().getExternalFilesDir(null), f);
        throw new FileNotFoundException(String.valueOf(uri));
    }

    private static String shownName(String file) {
        for (int i = 0; i < FILES.length; i++) if (FILES[i].equals(file)) return NAMES[i];
        return file;
    }

    @Override public boolean onCreate() { return true; }

    @Override public String getType(Uri uri) { return "text/plain"; }

    @Override public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException("read only");
        return ParcelFileDescriptor.open(file(uri), ParcelFileDescriptor.MODE_READ_ONLY);
    }

    /** what receiving apps ask first: the file's name and size */
    @Override public Cursor query(Uri uri, String[] projection, String selection, String[] args, String order) {
        File f;
        try { f = file(uri); } catch (FileNotFoundException e) { return null; }
        if (projection == null) projection = new String[] { OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE };
        MatrixCursor c = new MatrixCursor(projection, 1);
        Object[] row = new Object[projection.length];
        for (int i = 0; i < projection.length; i++) {
            if (OpenableColumns.DISPLAY_NAME.equals(projection[i])) row[i] = shownName(f.getName());
            else if (OpenableColumns.SIZE.equals(projection[i])) row[i] = f.length();
        }
        c.addRow(row);
        return c;
    }

    @Override public Uri insert(Uri uri, ContentValues values) { return null; }
    @Override public int delete(Uri uri, String selection, String[] args) { return 0; }
    @Override public int update(Uri uri, ContentValues values, String selection, String[] args) { return 0; }
}
