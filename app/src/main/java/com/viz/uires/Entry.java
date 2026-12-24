package com.viz.uires;

import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.XSharedPreferences;
import de.robv.android.xposed.callbacks.XC_LoadPackage;

/**
 * Module entry. Loads the native engine and hands over immediately; all real
 * logic lives behind {@link #nativeStart} so the injected DEX exposes nothing
 * beyond two generic stubs. LSPosed scope decides which apps are affected;
 * the optional "focus" package is a secondary filter only.
 */
public final class Entry implements IXposedHookLoadPackage {

    static {
        System.loadLibrary("vizcore");
    }

    public static final String MODULE_PACKAGE = BuildConfig.APPLICATION_ID;
    public static final String PREFS_NAME = Cfg.NAME;

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (lpparam == null || lpparam.packageName == null) return;
        if (MODULE_PACKAGE.equals(lpparam.packageName)) return;

        Cfg cfg = new Cfg();
        try {
            XSharedPreferences prefs = new XSharedPreferences(MODULE_PACKAGE, PREFS_NAME);
            prefs.makeWorldReadable();
            prefs.reload();
            cfg = Cfg.load(prefs);
        } catch (Throwable ignored) {
        }
        Cfg.sCompat = cfg.compat;
        if (cfg.focus != null && !cfg.focus.trim().isEmpty()
                && !cfg.focus.trim().equals(lpparam.packageName)) {
            return;
        }
        try {
            de.robv.android.xposed.XposedBridge.log(
                    (cfg.compat ? "[DexDumper] " : "[vz] ") + "target matched: " + lpparam.packageName);
        } catch (Throwable ignored) {
        }
        Cb.ensureInstalled(cfg.engine);
        nativeStart(lpparam.packageName, cfg.engine, cfg.flags(),
                cfg.compat ? 1 : 0, cfg.delayMinMs(), cfg.delayMaxMs());
    }

    static native void nativeStart(String packageName, int engine, int flags,
                                   int compat, int delayMinMs, int delayMaxMs);

    /** Manual re-dump (legacy broadcast control). */
    static native void nativeDumpNow();

    /** "N dex in <dir>" status line (legacy broadcast control). */
    static native String nativeStatusLine();

    /** Remove persisted artifacts (legacy broadcast control). */
    static native void nativeClearOutput();

    /** Log into the module log with the active prefix. */
    static native void nativeLogI(String message);

    /**
     * Called from the modern API path once the application object exists;
     * sets the engine context directly instead of relying on the
     * Application#attach hook timing.
     */
    static native void nativeOnApp(Object application);
}
