package com.viz.uires;

import android.app.Application;
import android.content.Context;
import android.util.Log;

import java.util.concurrent.atomic.AtomicBoolean;

import de.robv.android.xposed.XC_MethodHook;
import de.robv.android.xposed.XposedBridge;
import de.robv.android.xposed.XposedHelpers;

/**
 * Hook callback whose bodies are native methods bound at library load time.
 * The {@code kind} discriminator selects the hook site the instance serves.
 */
public final class Cb extends XC_MethodHook {

    /** Application#attach(Context) — captures the Context and arms the worker. */
    static final int KIND_ATTACH = 0;
    /** DexPathList constructors — snapshots in-memory buffers before ART consumes them. */
    static final int KIND_DEX_PATH = 1;
    /** Application#onCreate() — thisObject is itself a Context. */
    static final int KIND_ON_CREATE = 2;

    private static final AtomicBoolean INSTALLED = new AtomicBoolean(false);

    final int kind;

    public Cb(int kind) {
        this.kind = kind;
    }

    /**
     * Installs the (minimal) Java-side hooks. Done from Java because the
     * classloader chain resolves the Xposed API reliably here, while
     * JNI-side FindClass may not.
     */
    static void ensureInstalled(int engine) {
        if (!INSTALLED.compareAndSet(false, true)) return;
        try {
            XposedHelpers.findAndHookMethod(Application.class, "attach", Context.class, new Cb(0));
            XposedHelpers.findAndHookMethod(Application.class, "onCreate", new Cb(2));
            if (engine == 1) {
                // DexPathList is a hidden API class; resolve it at runtime.
                Class<?> dexPathList = Class.forName("dalvik.system.DexPathList");
                XposedBridge.hookAllConstructors(dexPathList, new Cb(1));
            }
        } catch (Throwable t) {
            Log.e("vc", "[vz] hooks fail", t);
        }
    }

    @Override
    protected void beforeHookedMethod(MethodHookParam param) {
        nBefore(param);
    }

    @Override
    protected void afterHookedMethod(MethodHookParam param) {
        nAfter(param);
    }

    private native void nBefore(Object param);

    private native void nAfter(Object param);
}
