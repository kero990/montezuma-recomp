package org.libsdl.app;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.Context;
import android.content.DialogInterface;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.provider.DocumentsContract;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.List;

/**
 * First-run game data import for the Montezuma port.
 *
 * The APK ships NO game files.  On first launch the native side calls
 * SDLActivity.requestGameImport(); we show a short explanation, let the user
 * pick the folder that contains TheTreasuresofMontezuma.exe (with Data/,
 * Music/ and bass.dll next to it) through the system document tree picker,
 * and copy it into the app's external files directory:
 *
 *     /sdcard/Android/data/org.montezuma.recomp/files/game/
 *
 * The copy is made in a background thread into "game.import" and renamed to
 * "game" only when complete, so an interrupted import never leaves a
 * half-populated directory behind.  Native code polls getState() from
 * mz_platform.c and looks for the EXE in <external files>/game (or one level
 * below, in case the user picked the parent folder).
 *
 * The same folder can also be filled by hand (adb push, or a file manager on
 * Android 10 and older); native checks it before prompting.
 */
public final class GameImporter {
    private static final String TAG = "montezuma";
    private static final int REQUEST_CODE = 0x4d5a; /* "MZ" */

    public static final int STATE_IDLE = 0;
    public static final int STATE_RUNNING = 1;
    public static final int STATE_DONE = 2;
    public static final int STATE_FAILED = 3;
    public static final int STATE_CANCELLED = 4;

    private static volatile int sState = STATE_IDLE;
    private static volatile String sPath = "";

    private GameImporter() {
    }

    /** Polled from native code (mz_platform.c) via SDLActivity.gameImportState(). */
    public static int getState() {
        return sState;
    }

    public static String getPath() {
        return sPath;
    }

    private static void toast(final Context ctx, final String msg) {
        if (ctx == null) return;
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                Toast.makeText(ctx.getApplicationContext(), msg, Toast.LENGTH_LONG).show();
            }
        });
    }

    /** May be called from any thread; the dialog itself runs on the UI thread. */
    public static void requestImport(final Activity activity) {
        if (activity == null) {
            sState = STATE_FAILED;
            return;
        }
        sState = STATE_IDLE;
        sPath = "";
        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    AlertDialog.Builder b = new AlertDialog.Builder(activity);
                    b.setTitle("导入游戏文件");
                    b.setMessage("首次运行需要导入原版游戏文件。\n\n"
                            + "请选择包含 TheTreasuresofMontezuma.exe 的文件夹"
                            + "（Data、Music、bass.dll 应与它同目录）。\n\n"
                            + "文件只会复制到本应用的私有目录。");
                    b.setPositiveButton("选择文件夹", new DialogInterface.OnClickListener() {
                        @Override
                        public void onClick(DialogInterface d, int w) {
                            try {
                                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                                i.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                                        | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
                                activity.startActivityForResult(i, REQUEST_CODE);
                            } catch (Exception e) {
                                Log.e(TAG, "cannot open folder picker", e);
                                sState = STATE_FAILED;
                                toast(activity, "无法打开文件夹选择器：" + e.getMessage());
                            }
                        }
                    });
                    b.setNegativeButton("退出", new DialogInterface.OnClickListener() {
                        @Override
                        public void onClick(DialogInterface d, int w) {
                            sState = STATE_CANCELLED;
                        }
                    });
                    b.setCancelable(false);
                    b.show();
                } catch (Exception e) {
                    Log.e(TAG, "cannot show import dialog", e);
                    sState = STATE_FAILED;
                }
            }
        });
    }

    /** Forwarded by SDLActivity.onActivityResult().  Returns true if handled. */
    public static boolean onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode != REQUEST_CODE) return false;
        final Context ctx = SDLActivity.getContext();
        if (resultCode != Activity.RESULT_OK || data == null || data.getData() == null) {
            toast(ctx, "未导入游戏文件，应用将退出");
            sState = STATE_CANCELLED;
            return true;
        }
        final Uri tree = data.getData();
        if (ctx == null) {
            sState = STATE_FAILED;
            return true;
        }
        sState = STATE_RUNNING;
        final Context app = ctx.getApplicationContext();
        toast(app, "正在导入游戏文件…");
        new Thread(new Runnable() {
            @Override
            public void run() {
                File tmp = null;
                try {
                    File base = app.getExternalFilesDir(null);
                    if (base == null) base = app.getFilesDir();
                    File dst = new File(base, "game");
                    tmp = new File(base, "game.import");
                    deleteTree(tmp);
                    if (!tmp.mkdirs() && !tmp.isDirectory()) {
                        throw new Exception("无法创建目录 " + tmp);
                    }
                    ContentResolver cr = app.getContentResolver();
                    copyTree(cr, tree, DocumentsContract.getTreeDocumentId(tree), tmp);
                    if (!containsExe(tmp)) {
                        throw new Exception("所选文件夹里没有 TheTreasuresofMontezuma.exe");
                    }
                    deleteTree(dst);
                    if (!tmp.renameTo(dst)) {
                        throw new Exception("无法移动到 " + dst);
                    }
                    sPath = dst.getAbsolutePath();
                    sState = STATE_DONE;
                    toast(app, "游戏文件导入完成");
                    Log.i(TAG, "game data imported to " + sPath);
                } catch (Exception e) {
                    Log.e(TAG, "game import failed", e);
                    if (tmp != null) deleteTree(tmp);
                    sState = STATE_FAILED;
                    toast(app, "导入失败：" + e.getMessage());
                }
            }
        }, "GameImporter").start();
        return true;
    }

    private static boolean containsExe(File dir) {
        if (new File(dir, "TheTreasuresofMontezuma.exe").isFile()) return true;
        File[] kids = dir.listFiles();
        if (kids != null) {
            for (File f : kids) {
                if (f.isDirectory()
                        && new File(f, "TheTreasuresofMontezuma.exe").isFile()) {
                    return true;
                }
            }
        }
        return false;
    }

    private static void copyTree(ContentResolver cr, Uri tree, String docId, File dst)
            throws Exception {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, docId);
        List<String[]> entries = new ArrayList<>();
        Cursor c = null;
        try {
            c = cr.query(children, new String[]{
                    DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                    DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_MIME_TYPE
            }, null, null, null);
            if (c == null) return;
            while (c.moveToNext()) {
                entries.add(new String[]{c.getString(0), c.getString(1), c.getString(2)});
            }
        } finally {
            if (c != null) c.close();
        }
        for (String[] e : entries) {
            String id = e[0], name = e[1], mime = e[2];
            if (id == null || name == null) continue;
            if (name.equals(".") || name.equals("..")) continue;
            if (name.indexOf('/') >= 0 || name.indexOf('\\') >= 0) continue;
            if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime)) {
                File sub = new File(dst, name);
                if (!sub.mkdirs() && !sub.isDirectory()) {
                    throw new Exception("无法创建目录 " + sub);
                }
                copyTree(cr, tree, id, sub);
            } else {
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, id);
                InputStream in = cr.openInputStream(doc);
                if (in == null) throw new Exception("无法读取 " + name);
                File outFile = new File(dst, name);
                OutputStream out = new FileOutputStream(outFile);
                try {
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        out.write(buf, 0, n);
                    }
                } finally {
                    try {
                        out.close();
                    } finally {
                        in.close();
                    }
                }
            }
        }
    }

    private static void deleteTree(File f) {
        if (f == null) return;
        File[] kids = f.listFiles();
        if (kids != null) {
            for (File k : kids) deleteTree(k);
        }
        f.delete();
    }
}
