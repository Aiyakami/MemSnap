# MemSnap (v2.0)

LSPosed 模块，复刻 `Layout.Inspect` 的三模式脱壳引擎（全版本兼容），并按其反检测思路重构。仅用于授权 CTF / 逆向脱壳。

## v2.0 反检测重构

对标 Layout.Inspect 的实现方式（Java 空壳 + native 引擎 + 字符串混淆 + 手动/延迟触发），本版做了：

- **改特征**：包名 `com.ctf.dexdumper` → `com.viz.uires`（伪装为布局/资源检查工具 "MemSnap"），库名 `libdexdumper.so` → `libvizcore.so`，manifest 去掉存储权限与 exported receiver，R8 开启（`minifyEnabled true`）。
- **Java 层掏空**：目标进程内只加载 3 个类——`Entry`（入口，调 native 后立即返回）、`Cb`（hook 回调，方法体是 native）、`Cfg`（配置读取，键名无语义）。引擎（ClassLoader 遍历、DexFile 反射、三模式 dump、sha1 去重、落盘）全部在 native 内通过 JNI 反射完成。
- **native 字符串混淆**：所有敏感字面量（`/proc/self/maps`、`mCookie`、`dexElements`、LSPHooker 标记、类/方法签名）经编译期 XOR 混淆（`obfstr.h`），二进制内无连续明文；符号全部 hidden，仅导出 `JNI_OnLoad`，方法绑定走运行时 `RegisterNatives`。
- **触发时机（保持自动）**：`Application.attach` 后由 **native pthread**（非主线程 Handler）随机延迟 45–150 秒执行采集，避开加固启动期自检窗口；写文件之间加随机抖动。
- **落盘策略**：不再写 `/sdcard/<模块名>` 与 `code_cache/dex_*.dex` 临时文件；每张镜像经 sha1 去重后**一次性写**入目标 App 专属目录 `files/res_cache/`，文件名 `res_<sha8>.bin`（不带 .dex 后缀），索引 `cache.idx`。
- **收窄 hook 面**：只 hook `Application.attach`（+ data 模式时的 `DexPathList` 全部构造器）；删除 `loadClass` hook、目标进程内运行时 receiver、Toast。

## 三模式

| 模式 | 原理 | 适用 |
|------|------|------|
| `default` | 落盘直读：APK 内 `classes*.dex`（native zlib 解压）与 `.dex/.odex/.vdex` 磁盘文件 | 未加壳 / 落盘 dex |
| `data` | native 捕获 `DexPathList` 构造器里的 `ByteBuffer[]`，在 ART 消费前后各快照一次 | InMemoryDexClassLoader / 加载后清零 |
| `pointer` | native 解码 `DexFile.mCookie` → 魔数扫描定位 `begin_` → 按页保护并复制 DEX/CDEX 完整镜像 | 加壳 / 运行时已解密 dex（最强） |

`pointer` 模式不硬编码 ART 结构体偏移、不依赖被 strip 的 ART 符号：运行时在对象前 2KB 内扫描指向 DEX/CDEX 魔数的指针，并做两级有界图扫描兼容 `OatDexFile → dex_file_ → DexFile` 间接布局。文件长度优先读取 DEX header 的 `file_size`，支持 DEX 035–041 与 `cdex001`。

## 构建

使用本机现役工具链（无需拷贝 tools/）：

- SDK：`D:\tools\android\SDK`（platforms 35/36、NDK 28.2.13676358、cmake 3.22.1）
- JDK：`D:\Software\AndroidStudio\jbr`（Java 21）
- Gradle：`~/.gradle/wrapper/dists` 里已缓存的 9.5.0；AGP 9.3.0 与 Xposed `api-82` 均在 gradle 缓存中，可离线解析

构建脚本会自动设置以上环境（`build-apk.ps1` / `build-release-apk.ps1`）：

```powershell
# Debug（不混淆，便于排查）
./build-apk.ps1
# Release（自动生成签名 + R8 混淆）
./build-release-apk.ps1
```

产物：`dist/MemSnap-release.apk`。

## 用法

1. 安装 APK，在 LSPosed 管理器启用模块，把目标 App 加入作用域。
2. 打开 "MemSnap" 图标选引擎模式（默认 `pointer`），保存配置。
3. 强停 / 重启目标 App。`Application.attach` 后 **45–150 秒** 内（随机）自动采集，无需手动操作。
4. 取回（root）：

```bash
adb root
adb pull /sdcard/Android/data/<目标包名>/files/res_cache/
```

目录内：`res_<sha8>.bin`（**即 dex 镜像，分析时重命名为 .dex**，jadx/jeb 可直接拖入）+ `cache.idx`（`<文件名> <大小> [来源名]` 索引）。

日志（LSPosed 日志）看 `[vz]` 前缀。

## LSPosed 兼容性（实机验证）

- **新派生版 LSPosed（lsposed.zip v2.x、it 版等）**：走 `META-INF/xposed/module.prop` + `java_init.list` 的 ModernHook 入口（与 Layout.Inspect 同构的双声明，同时保留 `assets/xposed_init` 兼容老版）。
- **dump 产物已修复 header**：引擎内置 `repairDexHeader()`（SHA-1 签名 + adler32 校验和重算，注意 adler 初始值必须是 1 不是 0），产物可直接拖入 jadx/jeb，无需手动修补。
- Context 获取四重冗余（某些 fork 上 Java 侧延迟执行不可靠）：legacy attach/onCreate hook、新 API intercept、ActivityThread 反射、native watcher 线程轮询。
- **诊断提示**：这些 fork 会吞掉模块日志（logcat 扩 4MB 也没用）——"没日志"≠"没执行"，以产物文件为准。

## 已知限制

- 采集是**单次延迟触发**：延迟窗口后新热加载的 dex 不会自动再采（`data` 模式的构造器捕获在采集时刻前持续有效）。
- 多进程目标会在每个进程各自随机延迟执行（sha 去重保证文件唯一）。
- `pointer` 模式 cookie 若为 `String`（个别版本 oat 路径）取不到指针，会记日志跳过——可换 `data` 模式。
- `.vdex/.cdex` 在 `default` 模式下整文件拷贝（未剥离 dex 段），优先用 `pointer` 拿已解密 dex。
- 无 root 时 Android 11+ 的 `/sdcard/Android/data/<pkg>/` 无法直接 pull；输出回退到内部 `filesDir`（`/data/data/<pkg>/files/res_cache/`，同样需要 root）。
