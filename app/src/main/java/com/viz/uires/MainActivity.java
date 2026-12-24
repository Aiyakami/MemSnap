package com.viz.uires;

import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.Bundle;
import android.text.InputType;
import android.view.Gravity;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;

public class MainActivity extends Activity {
    private EditText focusEdit;
    private RadioGroup engineGroup;
    private CheckBox scanMainCheck;
    private CheckBox keepNameCheck;
    private CheckBox compatCheck;
    private EditText delayMinEdit;
    private EditText delayMaxEdit;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (applyFromIntent(getIntent())) {
            finish();
            return;
        }
        buildUi();
        loadConfig();
    }

    /**
     * Config-from-intent: {@code am start -n com.viz.uires/.MainActivity
     * --ez autocfg true [--ez compat true] [--es focus <pkg>]
     * [--ei engine 0|1|2] [--ei delay_min 45] [--ei delay_max 150]}.
     * Lets pipelines (and shells) write the module config without UI.
     */
    private boolean applyFromIntent(Intent intent) {
        if (intent == null || !intent.getBooleanExtra("autocfg", false)) return false;
        android.content.SharedPreferences sp = getSharedPreferences(Cfg.NAME, MODE_PRIVATE);
        if (intent.hasExtra(Cfg.K_FOCUS)) {
            sp.edit().putString(Cfg.K_FOCUS, intent.getStringExtra(Cfg.K_FOCUS)).apply();
        }
        if (intent.hasExtra(Cfg.K_ENGINE)) {
            sp.edit().putInt(Cfg.K_ENGINE, Cfg.clampEngine(intent.getIntExtra(Cfg.K_ENGINE, Cfg.ENGINE_POINTER))).apply();
        }
        if (intent.hasExtra(Cfg.K_SCAN_MAIN)) {
            sp.edit().putBoolean(Cfg.K_SCAN_MAIN, intent.getBooleanExtra(Cfg.K_SCAN_MAIN, true)).apply();
        }
        if (intent.hasExtra(Cfg.K_KEEP_NAME)) {
            sp.edit().putBoolean(Cfg.K_KEEP_NAME, intent.getBooleanExtra(Cfg.K_KEEP_NAME, true)).apply();
        }
        if (intent.hasExtra(Cfg.K_COMPAT)) {
            sp.edit().putBoolean(Cfg.K_COMPAT, intent.getBooleanExtra(Cfg.K_COMPAT, false)).apply();
        }
        if (intent.hasExtra(Cfg.K_DELAY_MIN)) {
            sp.edit().putInt(Cfg.K_DELAY_MIN, Math.max(1, intent.getIntExtra(Cfg.K_DELAY_MIN, 45))).apply();
        }
        if (intent.hasExtra(Cfg.K_DELAY_MAX)) {
            sp.edit().putInt(Cfg.K_DELAY_MAX, Math.max(1, intent.getIntExtra(Cfg.K_DELAY_MAX, 150))).apply();
        }
        makePrefsReadable();
        Toast.makeText(this, "配置已写入", Toast.LENGTH_SHORT).show();
        return true;
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(16);
        root.setPadding(pad, pad, pad, pad);
        scroll.addView(root);

        TextView title = new TextView(this);
        title.setText("MemSnap");
        title.setTextSize(24);
        title.setGravity(Gravity.CENTER_HORIZONTAL);
        root.addView(title);

        TextView desc = new TextView(this);
        desc.setText("授权 CTF/逆向分析用。在 LSPosed 中启用模块并把目标 App 加入作用域，重启目标 App 即自动采集；引擎在随机延迟后运行，无需手动触发。包名留空则对作用域内全部 App 生效。");
        desc.setPadding(0, dp(8), 0, dp(12));
        root.addView(desc);

        focusEdit = edit("可留空");
        root.addView(label("Focus package（可选二次过滤）"));
        root.addView(focusEdit);

        TextView out = new TextView(this);
        out.setText("输出目录：目标 App 专属目录 files/res_cache/（root 取回）\n产物为 res_<sha8>.bin，分析时重命名为 .dex 即可；cache.idx 为索引。");
        out.setPadding(0, dp(10), 0, dp(8));
        root.addView(out);

        root.addView(label("引擎"));
        engineGroup = new RadioGroup(this);
        RadioButton r0 = new RadioButton(this); r0.setText("default — 落盘直读（包内 classes*.dex / 磁盘文件）");
        RadioButton r1 = new RadioButton(this); r1.setText("data — 内存缓冲（构造器捕获，对抗加载后清零）");
        RadioButton r2 = new RadioButton(this); r2.setText("pointer — 原生指针直拷（内存镜像定位，最强）");
        engineGroup.addView(r0); engineGroup.addView(r1); engineGroup.addView(r2);
        root.addView(engineGroup);

        scanMainCheck = check("扫描主包 sourceDir + splits");
        keepNameCheck = check("记录来源文件名");
        compatCheck = check("兼容模式（复刻老版输出/广播控制/短时序/日志前缀，供后端流水线）");
        delayMinEdit = edit("45");
        delayMaxEdit = edit("150");
        root.addView(scanMainCheck);
        root.addView(keepNameCheck);
        root.addView(compatCheck);
        root.addView(label("随机延迟下限（秒，兼容模式下固定 1.5s）"));
        root.addView(delayMinEdit);
        root.addView(label("随机延迟上限（秒）"));
        root.addView(delayMaxEdit);

        Button save = new Button(this);
        save.setText("保存配置");
        save.setOnClickListener(v -> saveConfig());
        root.addView(save, new LinearLayout.LayoutParams(-1, -2));

        TextView tips = new TextView(this);
        tips.setPadding(0, dp(12), 0, 0);
        tips.setText("采集时机：Application.attach 后随机 45–150 秒（native 线程执行）。\n取回：adb pull /sdcard/Android/data/<目标包名>/files/res_cache/");
        root.addView(tips);

        setContentView(scroll);
    }

    private void loadConfig() {
        SharedPreferences sp = getSharedPreferences(Cfg.NAME, MODE_PRIVATE);
        focusEdit.setText(sp.getString(Cfg.K_FOCUS, ""));
        int engine = Cfg.clampEngine(sp.getInt(Cfg.K_ENGINE, Cfg.ENGINE_POINTER));
        RadioButton rb = (RadioButton) engineGroup.getChildAt(engine);
        if (rb != null) rb.setChecked(true);
        scanMainCheck.setChecked(sp.getBoolean(Cfg.K_SCAN_MAIN, true));
        keepNameCheck.setChecked(sp.getBoolean(Cfg.K_KEEP_NAME, true));
        compatCheck.setChecked(sp.getBoolean(Cfg.K_COMPAT, false));
        delayMinEdit.setText(String.valueOf(sp.getInt(Cfg.K_DELAY_MIN, 45)));
        delayMaxEdit.setText(String.valueOf(sp.getInt(Cfg.K_DELAY_MAX, 150)));
        makePrefsReadable();
    }

    private void saveConfig() {
        int engine = Cfg.ENGINE_POINTER;
        for (int i = 0; i < engineGroup.getChildCount(); i++) {
            if (((RadioButton) engineGroup.getChildAt(i)).isChecked()) {
                engine = i;
                break;
            }
        }
        int delayMin = parseIntSafe(delayMinEdit.getText().toString(), 45);
        int delayMax = Math.max(delayMin, parseIntSafe(delayMaxEdit.getText().toString(), 150));
        getSharedPreferences(Cfg.NAME, MODE_PRIVATE).edit()
                .putString(Cfg.K_FOCUS, focusEdit.getText().toString().trim())
                .putInt(Cfg.K_ENGINE, engine)
                .putBoolean(Cfg.K_SCAN_MAIN, scanMainCheck.isChecked())
                .putBoolean(Cfg.K_KEEP_NAME, keepNameCheck.isChecked())
                .putBoolean(Cfg.K_COMPAT, compatCheck.isChecked())
                .putInt(Cfg.K_DELAY_MIN, delayMin)
                .putInt(Cfg.K_DELAY_MAX, delayMax)
                .apply();
        makePrefsReadable();
        Toast.makeText(this, "已保存。请在 LSPosed 中启用模块并重启目标 App。", Toast.LENGTH_LONG).show();
    }

    private void makePrefsReadable() {
        try {
            File data = new File(getApplicationInfo().dataDir);
            File spDir = new File(data, "shared_prefs");
            File spFile = new File(spDir, Cfg.NAME + ".xml");
            data.setExecutable(true, false);
            data.setReadable(true, false);
            spDir.setExecutable(true, false);
            spDir.setReadable(true, false);
            spFile.setReadable(true, false);
        } catch (Throwable ignored) {}
    }

    private TextView label(String s) {
        TextView v = new TextView(this);
        v.setText(s);
        v.setPadding(0, dp(10), 0, dp(2));
        return v;
    }

    private EditText edit(String hint) {
        EditText e = new EditText(this);
        e.setSingleLine(true);
        e.setHint(hint);
        e.setInputType(InputType.TYPE_CLASS_TEXT);
        return e;
    }

    private CheckBox check(String text) {
        CheckBox c = new CheckBox(this);
        c.setText(text);
        return c;
    }

    private int parseIntSafe(String s, int def) {
        try { return Integer.parseInt(s.trim()); } catch (Throwable t) { return def; }
    }

    private int dp(int v) { return (int) (v * getResources().getDisplayMetrics().density + 0.5); }
}
