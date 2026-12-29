package com.github.norecall;

import android.os.Process;
import android.util.Log;

import java.io.File;

import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface.PackageLoadedParam;

/**
 * libxposed Modern API (API 102) 入口。
 * 不 hook 任何 Java 方法，只启 daemon 后台线程，等目标 App 启动完成后
 * 加载自带 native so，对 libjmtoolkit.so 的撤回处理函数打补丁。
 * 所有异常都被吞掉，绝不向目标 App 传播。
 */
public class HookEntry extends XposedModule {

    private static final String TARGET = "com.xfrhtx.gzb";
    private static final String TAG = "NoRecall";

    /** 可选：设为 true 时同时阻止本机主动发起撤回（默认关闭） */
    private static final boolean BLOCK_OUTGOING = false;

    private static final long INITIAL_DELAY_MS = 600L;
    private static final long POLL_INTERVAL_MS = 400L;
    private static final int MAX_RETRY = 75;

    private static volatile boolean nativeLoaded = false;

    @Override
    public void onModuleLoaded(ModuleLoadedParam param) {
        log(Log.INFO, TAG, "onModuleLoaded: " + param.getProcessName()
                + ", framework=" + getFrameworkName()
                + " (" + getFrameworkVersionCode() + "), API=" + getApiVersion());
    }

    @Override
    public void onPackageLoaded(PackageLoadedParam param) {
        try {
            if (!TARGET.equals(param.getPackageName())) return;
            log(Log.INFO, TAG, "attached to " + param.getPackageName()
                    + ", pid=" + Process.myPid() + ", API=" + getApiVersion());

            Thread worker = new Thread(() -> {
                try {
                    Thread.sleep(INITIAL_DELAY_MS);
                } catch (InterruptedException ignored) {
                    return;
                }
                if (!loadNative()) {
                    log(Log.ERROR, TAG, "cannot load libnorecall.so, abort");
                    return;
                }
                for (int i = 0; i < MAX_RETRY; i++) {
                    try {
                        int r = NativeBridge.tryPatch();
                        if (r == 0) {
                            if (BLOCK_OUTGOING) {
                                int r2 = NativeBridge.blockOutgoing(true);
                                log(Log.INFO, TAG, "outgoing block ret=" + r2);
                            }
                            log(Log.INFO, TAG, "PATCH OK: incoming recall disabled");
                            return;
                        }
                        if (r == -9) {
                            log(Log.INFO, TAG, "disabled by /data/local/tmp/norecall_off");
                            return;
                        }
                        if (r == -8) {
                            log(Log.INFO, TAG, "diag mode, no memory write");
                            return;
                        }
                    } catch (Throwable t) {
                        log(Log.ERROR, TAG, "tryPatch error: " + t);
                        return;
                    }
                    try {
                        Thread.sleep(POLL_INTERVAL_MS);
                    } catch (InterruptedException ignored) {
                        return;
                    }
                }
                log(Log.WARN, TAG, "patch not applied after " + MAX_RETRY + " retries");
            }, "norecall-safe");
            worker.setDaemon(true);
            worker.start();
        } catch (Throwable ignored) {
            // 绝不向目标 App 抛异常
        }
    }

    /** 优先常规 loadLibrary；失败时用框架提供的模块 nativeLibraryDir 绝对路径加载 */
    private boolean loadNative() {
        if (nativeLoaded) return true;
        try {
            System.loadLibrary("norecall");
            nativeLoaded = true;
            log(Log.INFO, TAG, "libnorecall.so loaded via loadLibrary");
            return true;
        } catch (Throwable ignored) {
        }
        try {
            String dir = getModuleApplicationInfo().nativeLibraryDir;
            File so = new File(dir, "libnorecall.so");
            System.load(so.getAbsolutePath());
            nativeLoaded = true;
            log(Log.INFO, TAG, "libnorecall.so loaded via " + so.getAbsolutePath());
            return true;
        } catch (Throwable t) {
            log(Log.ERROR, TAG, "load libnorecall.so failed: " + t);
            return false;
        }
    }
}
