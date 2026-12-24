package com.viz.uires;

import android.content.SharedPreferences;

import de.robv.android.xposed.XSharedPreferences;

/** Settings model shared by the module UI and the injected engine. */
final class Cfg {

    static final String NAME = "uires_cfg";
    static final String K_FOCUS = "focus";
    static final String K_ENGINE = "engine";
    static final String K_SCAN_MAIN = "scan_main";
    static final String K_KEEP_NAME = "keep_name";
    static final String K_COMPAT = "compat";
    static final String K_DELAY_MIN = "delay_min";
    static final String K_DELAY_MAX = "delay_max";

    /** 0=default 1=data 2=pointer */
    static final int ENGINE_DEFAULT = 0;
    static final int ENGINE_DATA = 1;
    static final int ENGINE_POINTER = 2;

    String focus = "";
    int engine = ENGINE_POINTER;
    boolean scanMain = true;
    boolean keepName = true;
    /** Compat mode: replicate the legacy tool's external interface (output
     *  layout, broadcast actions, fixed short delay, log prefix) for
     *  pipeline backends. */
    boolean compat = BuildConfig.COMPAT_DEFAULT;
    /** Random delay window (seconds) for stealth mode. */
    int delayMin = 45;
    int delayMax = 150;

    /** Set by load() so the broadcast receiver knows whether to register. */
    static volatile boolean sCompat = false;

    int flags() {
        return (scanMain ? 1 : 0) | (keepName ? 2 : 0);
    }

    int delayMinMs() {
        return compat ? 1500 : delayMin * 1000;
    }

    int delayMaxMs() {
        return compat ? 1500 : delayMax * 1000;
    }

    static Cfg load(SharedPreferences prefs) {
        Cfg c = new Cfg();
        try {
            c.focus = prefs.getString(K_FOCUS, "");
            c.engine = clampEngine(prefs.getInt(K_ENGINE, ENGINE_POINTER));
            c.scanMain = prefs.getBoolean(K_SCAN_MAIN, true);
            c.keepName = prefs.getBoolean(K_KEEP_NAME, true);
            c.compat = prefs.getBoolean(K_COMPAT, c.compat);
            c.delayMin = Math.max(1, prefs.getInt(K_DELAY_MIN, 45));
            c.delayMax = Math.max(c.delayMin, prefs.getInt(K_DELAY_MAX, 150));
        } catch (Throwable ignored) {
        }
        sCompat = c.compat;
        return c;
    }

    static int clampEngine(int v) {
        if (v < ENGINE_DEFAULT || v > ENGINE_POINTER) return ENGINE_POINTER;
        return v;
    }
}
