// NPU feasibility probe for CyPort-Android (spec issue #4, decision D3).
//
// Answers one question before any runtime work: can a normal sideloaded app on this retail phone reach the Hexagon
// NPU at all? It checks, in order:
//   1. NNAPI - the only NPU path that needs no vendor SDK and no root: which accelerators does the framework expose?
//   2. The vendor libraries - QNN (libQnnHtp.so, absent on this phone) and SNPE (libSNPE.so + the HTP v81 skel in
//      /vendor/lib/rfsa/adsp): are they even loadable from an app's linker namespace?
//   3. The DSP device nodes - /dev/fastrpc-* opened read-write as the app's UID: this is where SELinux or the device
//      permissions decide the question, whatever the libraries say.
// The report goes to logcat ("CYP_NPU") and to npu_caps.txt in the app's external files directory.

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <unistd.h>

#include <android/NeuralNetworks.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr const char* kTag = "CYP_NPU";
std::vector<std::string> g_lines;

void add(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_lines.emplace_back(buf);
}

bool g_nnapi_accelerator = false;

void probe_nnapi() {
    uint32_t count = 0;
    const int rc = ANeuralNetworks_getDeviceCount(&count);
    add("nnapi_device_count=%u (rc=%d)", count, rc);
    for (uint32_t i = 0; i < count; ++i) {
        ANeuralNetworksDevice* dev = nullptr;
        if (ANeuralNetworks_getDevice(i, &dev) != ANEURALNETWORKS_NO_ERROR || !dev) {
            add("nnapi_device[%u]=unavailable", i);
            continue;
        }
        const char* name = nullptr;
        int32_t type = 0;
        int64_t feature = 0;
        ANeuralNetworksDevice_getName(dev, &name);
        ANeuralNetworksDevice_getType(dev, &type);
        ANeuralNetworksDevice_getFeatureLevel(dev, &feature);
        add("nnapi_device[%u]=%s type=%d feature=%lld", i, name ? name : "?", type,
            static_cast<long long>(feature));
        if (type == ANEURALNETWORKS_DEVICE_ACCELERATOR) g_nnapi_accelerator = true;
    }
    if (count == 0) add("nnapi=NO_ACCELERATOR");
}

void probe_dlopen(const char* lib) {
    void* h = ::dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (h) {
        add("dlopen %s=OK", lib);
        for (const char* sym : {"QnnInterface_getProviders", "Snpe_Util_GetVersion", "Snpe_SNPEBuilder_Create"}) {
            if (::dlsym(h, sym)) add("  symbol %s=present", sym);
        }
        ::dlclose(h);
    } else {
        const char* err = ::dlerror();
        add("dlopen %s=FAIL %s", lib, err ? err : "?");
    }
}

void probe_files() {
    const char* paths[] = {
        "/vendor/lib64/libSNPE.so",
        "/vendor/lib/rfsa/adsp/libSnpeHtpV81Skel.so",
        "/odm/lib/rfsa/adsp/libSnpeHtpV81Skel.so",
        "/system_ext/lib64/litert/libQnnHtpV75Skel.so",
        "/dev/fastrpc-cdsp",
        "/dev/fastrpc-adsp",
        "/dev/fastrpc-cdsp-secure",
    };
    for (const char* p : paths) {
        const bool readable = ::access(p, R_OK) == 0;
        int fd = -1;
        int err = 0;
        if (readable && std::strncmp(p, "/dev/", 5) == 0) {
            errno = 0;
            fd = ::open(p, O_RDWR | O_CLOEXEC);
            err = errno;
            if (fd >= 0) ::close(fd);
        }
        if (std::strncmp(p, "/dev/", 5) == 0) {
            if (!readable) {
                add("node %s readable=0 (no access at all)", p);
            } else {
                add("node %s readable=1 open(RDWR)=%s%s", p, fd >= 0 ? "ok" : "FAIL",
                    fd >= 0 ? "" : std::strerror(err));
            }
        } else {
            add("file %s readable=%d", p, readable ? 1 : 0);
        }
    }
}

}  // namespace

extern "C" JNIEXPORT jobjectArray JNICALL
Java_com_cyport_android_npuprobe_ProbeActivity_nativeRun(JNIEnv* env, jclass /*clazz*/) {
    g_lines.clear();
    probe_nnapi();
    probe_dlopen("libQnnHtp.so");
    probe_dlopen("libQnnHtpV81Stub.so");
    probe_dlopen("libSNPE.so");
    probe_dlopen("libcdsprpc.so");
    probe_dlopen("/vendor/lib64/libSNPE.so");
    probe_files();

    // Verdict: NNAPI accelerator, or a loadable vendor library with a writable DSP node.
    const bool nnapi_acc = g_nnapi_accelerator;
    bool snpe_ok = false, dsp_ok = false;
    for (const auto& l : g_lines) {
        if (l.find("dlopen libSNPE.so=OK") == 0 || l.find("dlopen /vendor/lib64/libSNPE.so=OK") == 0) snpe_ok = true;
        if (l.find("node /dev/fastrpc-cdsp") == 0 && l.find("open(RDWR)=ok") != std::string::npos) dsp_ok = true;
    }
    add("verdict=%s", nnapi_acc ? "NNAPI_ACCELERATOR" : (snpe_ok && dsp_ok) ? "SNPE_REACHABLE" : "BLOCKED");

    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(g_lines.size()), env->FindClass("java/lang/String"),
                                           nullptr);
    for (jsize i = 0; i < static_cast<jsize>(g_lines.size()); ++i) {
        env->SetObjectArrayElement(arr, i, env->NewStringUTF(g_lines[static_cast<size_t>(i)].c_str()));
    }
    return arr;
}
