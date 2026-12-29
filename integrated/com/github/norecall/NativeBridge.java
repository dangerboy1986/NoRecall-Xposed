package com.github.norecall;

/** JNI 桥接，与 libnorecall.so 中的 Java_com_github_norecall_NativeBridge_* 对应 */
public final class NativeBridge {

    public static native int tryPatch();

    public static native int blockOutgoing(boolean enable);

    private NativeBridge() {}
}
