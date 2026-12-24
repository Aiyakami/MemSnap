# Xposed API is compileOnly; classes are provided by the framework at runtime.
-dontwarn de.robv.android.xposed.**

# The entry class is named by the xposed_init asset and reached via JNI
# RegisterNatives from the native library; keep it verbatim.
-keep class com.viz.uires.Entry { *; }

# Hook callbacks are instantiated and invoked via reflection-style JNI
# registration (field/method names must survive R8).
-keep class com.viz.uires.Cb { *; }
-keep class com.viz.uires.CtlReceiver { *; }

# Modern libxposed entry (java_init.list) is instantiated by the framework
# with a no-arg constructor; keep it verbatim.
-keep class com.viz.uires.ModernHook { *; }

# Safety net: any class with native methods keeps its member names.
-keepclasseswithmembernames class * {
    native <methods>;
}
