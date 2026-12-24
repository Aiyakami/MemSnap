package com.viz.uires;

import android.app.Application;
import android.util.Log;

import java.lang.reflect.Method;
import java.util.concurrent.atomic.AtomicBoolean;

import de.robv.android.xposed.XSharedPreferences;
import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface;

/**
 * Modern libxposed API entry (META-INF/xposed/java_init.list), mirroring
 * Layout.Inspect's ModernHook. The framework instantiates this class with a
 * no-arg constructor and calls onPackageLoaded/onPackageReady per scoped
 * process. The legacy Entry (assets/xposed_init) remains for old-framework
 * compatibility; the native side is idempotent so only one of them may run.
 */
public class ModernHook extends XposedModule {

    private static final AtomicBoolean DISPATCHED = new AtomicBoolean(false);

    public ModernHook() {
    }

    @Override
    public void onModuleLoaded(XposedModuleInterface.ModuleLoadedParam param) {
        // The modern API hook chain is the one this framework actively
        // maintains; the legacy XC_MethodHook path never fires for modules
        // loaded through java_init.list.
        try {
            Method onCreate = Application.class.getDeclaredMethod("onCreate");
            hook(onCreate).intercept(chain -> {
                Object app = chain.getThisObject();
                if (app != null) {
                    Entry.nativeOnApp(app);
                    CtlReceiver.register((android.content.Context) app);
                }
                return chain.proceed();
            });
        } catch (Throwable t) {
            Log.e("vc", "[vz] modern hook fail", t);
        }
    }

    @Override
    public void onPackageLoaded(XposedModuleInterface.PackageLoadedParam param) {
        dispatch(param.getPackageName());
        tryAppReady();
    }

    @Override
    public void onPackageReady(XposedModuleInterface.PackageReadyParam param) {
        dispatch(param.getPackageName());
        tryAppReady();
    }

    /**
     * The modern API delivers onPackageReady after the application object is
     * created; grab it directly instead of gambling on attach-hook timing.
     */
    /**
     * The modern API delivers onPackageReady during handleBindApplication,
     * before the Application object exists. Poll for it on the main looper.
     */
    private static void tryAppReady() {
        try {
            // ActivityThread is a boot class; its hidden currentApplication()
            // works from any classloader (AndroidAppHelper is not resolvable).
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object app = at.getMethod("currentApplication").invoke(null);
            if (app == null) {
                Object thread = at.getMethod("currentActivityThread").invoke(null);
                if (thread != null) {
                    app = thread.getClass().getMethod("getApplication").invoke(thread);
                }
            }
            if (app != null) {
                Entry.nativeOnApp(app);
                CtlReceiver.register((android.content.Context) app);
            }
        } catch (Throwable ignored) {
            // The native watcher thread retries independently.
        }
    }

    /**
     * Modern API: daemon-side remote preferences are the reliable config
     * path on recent framework forks; the legacy XSharedPreferences is the
     * fallback (and the primary path on classic frameworks).
     */
    private Cfg readConfig() {
        // Legacy-first, exactly like the old tool's readConfig; the modern
        // remote preferences are the fallback.
        Cfg cfg = new Cfg();
        try {
            XSharedPreferences prefs = new XSharedPreferences(Entry.MODULE_PACKAGE, Entry.PREFS_NAME);
            prefs.makeWorldReadable();
            prefs.reload();
            cfg = Cfg.load(prefs);
            Log.i("vc", "[vz] cfg legacy compat=" + cfg.compat);
        } catch (Throwable t) {
            Log.e("vc", "[vz] cfg legacy fail", t);
        }
        if (!cfg.compat) {
            try {
                Cfg remote = Cfg.load(getRemotePreferences(Cfg.NAME));
                if (remote.compat) {
                    Log.i("vc", "[vz] cfg remote compat=true");
                    return remote;
                }
            } catch (Throwable ignored) {
            }
        }
        return cfg;
    }

    private void dispatch(String packageName) {
        if (packageName == null || Entry.MODULE_PACKAGE.equals(packageName)) return;
        if (!DISPATCHED.compareAndSet(false, true)) return;

        Cfg cfg = readConfig();
        Cfg.sCompat = cfg.compat;
        if (cfg.focus != null && !cfg.focus.trim().isEmpty()
                && !cfg.focus.trim().equals(packageName)) {
            return;
        }
        // Java-side module log: this is the channel pipeline verifiers grep
        // (the native XposedBridge lookup fails on some forks, Java works).
        try {
            de.robv.android.xposed.XposedBridge.log(
                    (cfg.compat ? "[DexDumper] " : "[vz] ") + "target matched: " + packageName);
        } catch (Throwable ignored) {
        }
        Cb.ensureInstalled(cfg.engine);
        Entry.nativeStart(packageName, cfg.engine, cfg.flags(),
                cfg.compat ? 1 : 0, cfg.delayMinMs(), cfg.delayMaxMs());
    }
}
