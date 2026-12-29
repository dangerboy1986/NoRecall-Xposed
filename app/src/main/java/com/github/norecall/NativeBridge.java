package com.github.norecall;

/** so 由 HookEntry.loadNative() 显式加载，此处不再放 static 块 */
public final class NativeBridge {

    /** 返回 0 表示 libjmtoolkit.so 已加载且撤回处理函数已成功置空 */
    public static native int tryPatch();

    /** 可选：设为 true 时同时阻止本机主动发起撤回 */
    public static native int blockOutgoing(boolean enable);

    private NativeBridge() {}
}
