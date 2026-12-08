package com.cyport.android.npuprobe;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;

import java.io.File;
import java.io.FileWriter;

/** Runs the NPU feasibility checks (see npu_probe.cpp) and writes the report next to the app's external files. */
public class ProbeActivity extends Activity {
    private static final String TAG = "CYP_NPU";

    static {
        System.loadLibrary("npuprobe");
    }

    private static native String[] nativeRun(String nativeLibraryDir);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        StringBuilder sb = new StringBuilder();
        sb.append("# CyPort NPU probe\n");
        sb.append("sdk=").append(Build.VERSION.SDK_INT).append('\n');
        sb.append("device=").append(Build.MANUFACTURER).append(' ').append(Build.MODEL).append('\n');
        sb.append("soc=").append(Build.SOC_MANUFACTURER).append(' ').append(Build.SOC_MODEL).append('\n');
        try {
            String[] lines = nativeRun(getApplicationInfo().nativeLibraryDir);
            if (lines != null) {
                for (String line : lines) {
                    sb.append(line).append('\n');
                    Log.i(TAG, line);
                }
            }
        } catch (Throwable t) {
            sb.append("native_failed=").append(t).append('\n');
            Log.e(TAG, "native run failed", t);
        }
        File out = new File(getExternalFilesDir(null), "npu_caps.txt");
        try (FileWriter w = new FileWriter(out)) {
            w.write(sb.toString());
        } catch (Exception e) {
            Log.e(TAG, "could not write " + out, e);
        }
        finish();
    }
}
