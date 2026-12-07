#!/usr/bin/env python3
"""Builds and runs the CyPort NPU probe on the connected phone and prints its report.

The probe is a throwaway APK (package com.cyport.android.npuprobe): NNAPI accelerators, vendor QNN/SNPE libraries and
the fastrpc DSP nodes, checked from a normal app UID. Nothing is installed into the game's package.

Usage: python3 probes/npu_probe/build_and_run.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROBE_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "npu_probe_build"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TC = toolchain.find(java=True)
PLATFORM_JAR = TC.platform_jar
CLANGXX = TC.ndk_wrapper("aarch64-linux-android34-clang++")
D8 = TC.d8
AAPT2 = TC.aapt2
ZIPALIGN = TC.zipalign
APKSIGNER = TC.apksigner
ADB = TC.adb
JAVAC = TC.javac
KEYTOOL = TC.keytool

PKG = "com.cyport.android.npuprobe"
ACT = f"{PKG}/.ProbeActivity"
REPORT = f"/sdcard/Android/data/{PKG}/files/npu_caps.txt"


def run(cmd, **kwargs):
    print(">>", " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], check=True, env=TC.env(), **kwargs)


def main() -> int:
    if WORK.exists():
        shutil.rmtree(WORK)
    (WORK / "classes").mkdir(parents=True)
    (WORK / "dex").mkdir(parents=True)
    (WORK / "apk" / "lib" / "arm64-v8a").mkdir(parents=True)

    so = WORK / "apk" / "lib" / "arm64-v8a" / "libnpuprobe.so"
    run([
        CLANGXX, "-std=c++17", "-O2", "-shared", "-fPIC",
        PROBE_DIR / "cpp" / "npu_probe.cpp", "-o", so,
        "-lneuralnetworks", "-landroid", "-llog", "-ldl", "-static-libstdc++",
    ])

    run([JAVAC, "--release", "17", "-cp", PLATFORM_JAR, "-d", WORK / "classes",
         PROBE_DIR / "src" / "com" / "cyport" / "android" / "npuprobe" / "ProbeActivity.java"])
    classes = list((WORK / "classes").rglob("*.class"))
    run([D8, "--lib", PLATFORM_JAR, "--min-api", "31", "--output", WORK / "dex", *classes])

    unaligned, aligned, signed = WORK / "unaligned.apk", WORK / "aligned.apk", WORK / "npu_probe.apk"
    run([AAPT2, "link", "-I", PLATFORM_JAR, "--manifest", PROBE_DIR / "AndroidManifest.xml",
         "--min-sdk-version", "31", "--target-sdk-version", "35", "-o", unaligned])
    with zipfile.ZipFile(unaligned, "a", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.write(WORK / "dex" / "classes.dex", "classes.dex")
        zf.write(so, "lib/arm64-v8a/libnpuprobe.so")
    run([ZIPALIGN, "-f", "4", unaligned, aligned])

    keystore = ROOT / "work" / "debug.keystore"
    if not keystore.exists():
        run([KEYTOOL, "-genkeypair", "-v", "-keystore", keystore, "-alias", "androiddebugkey", "-keyalg", "RSA",
             "-keysize", "2048", "-validity", "10000", "-storepass", "android", "-keypass", "android",
             "-dname", "CN=CyPort-Android Debug,O=CyPort-Android,C=US"])
    run([APKSIGNER, "sign", "--ks", keystore, "--ks-pass", "pass:android", "--key-pass", "pass:android",
         "--out", signed, aligned])

    run([ADB, "install", "-r", signed])
    subprocess.run([str(ADB), "shell", "rm", "-f", REPORT], check=False)
    run([ADB, "shell", "am", "start", "-n", ACT])

    for _ in range(40):
        time.sleep(0.5)
        res = subprocess.run([str(ADB), "shell", f"test -s {REPORT} && echo READY"], capture_output=True, text=True)
        if "READY" in res.stdout:
            break
    local = ROOT / "work" / "npu_caps.txt"
    run([ADB, "pull", REPORT, local])
    print("\n--- NPU PROBE REPORT ---\n")
    print(local.read_text(encoding="utf-8"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
