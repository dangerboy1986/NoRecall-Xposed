package com.github.norecall;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.util.Log;

import java.io.File;

/**
 * 无 root 整合版启动器：由 AndroidManifest 中的 ContentProvider 在 Application
 * 创建之前触发，只加载 libnorecall.so 并轮询安装 native 补丁，不 hook 任何 Java 方法。
 */
public final class BootProvider extends ContentProvider {

    private static final String TAG = "NoRecall";
    private static final long INITIAL_DELAY_MS = 600L;
    private static final long POLL_INTERVAL_MS = 400L;
    private static final int MAX_RETRY = 75;
    private static volatile boolean started = false;

    @Override
    public boolean onCreate() {
        try {
            if (started) return true;
            started = true;
            Thread worker = new Thread(() -> {
                try {
                    Thread.sleep(INITIAL_DELAY_MS);
                    if (!loadNative()) {
                        Log.e(TAG, "cannot load libnorecall.so, abort");
                        return;
                    }
                    for (int i = 0; i < MAX_RETRY; i++) {
                        try {
                            int r = NativeBridge.tryPatch();
                            if (r == 0) {
                                Log.i(TAG, "PATCH OK: incoming recall disabled (integrated)");
                                return;
                            }
                            if (r == -9) {
                                Log.i(TAG, "disabled by /data/local/tmp/norecall_off");
                                return;
                            }
                            if (r == -8) {
                                Log.i(TAG, "diag mode, no memory write");
                                return;
                            }
                        } catch (Throwable t) {
                            Log.e(TAG, "tryPatch error: " + t);
                            return;
                        }
                        try {
                            Thread.sleep(POLL_INTERVAL_MS);
                        } catch (InterruptedException ignored) {
                            return;
                        }
                    }
                    Log.w(TAG, "patch not applied after " + MAX_RETRY + " retries");
                } catch (Throwable ignored) {
                }
            }, "norecall-safe");
            worker.setDaemon(true);
            worker.start();
        } catch (Throwable ignored) {
        }
        return true;
    }

    private boolean loadNative() {
        try {
            System.loadLibrary("norecall");
            Log.i(TAG, "libnorecall.so loaded via loadLibrary");
            return true;
        } catch (Throwable ignored) {
        }
        try {
            String dir = getContext().getApplicationInfo().nativeLibraryDir;
            File so = new File(dir, "libnorecall.so");
            System.load(so.getAbsolutePath());
            Log.i(TAG, "libnorecall.so loaded via " + so.getAbsolutePath());
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "load libnorecall.so failed: " + t);
            return false;
        }
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection,
                        String[] selectionArgs, String sortOrder) { return null; }

    @Override
    public String getType(Uri uri) { return null; }

    @Override
    public Uri insert(Uri uri, ContentValues values) { return null; }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) { return 0; }

    @Override
    public int update(Uri uri, ContentValues values, String selection,
                      String[] selectionArgs) { return 0; }
}
