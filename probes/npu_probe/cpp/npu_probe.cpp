// NPU feasibility probe for CyPort-Android (spec issue #4, decision D3).
//
// Answers one question before any runtime work: can a normal sideloaded app on this retail phone reach the Hexagon
// NPU? Two routes exist, and they are NOT the same question:
//
//   A. The supported route: the QNN runtime (QAIRT SDK) is shipped INSIDE the APK (jniLibs/arm64-v8a), the app sets
//      ADSP_LIBRARY_PATH to its own native library directory, and the HTP backend loads the v81 skeleton onto the
//      cDSP through fastrpc. This is how LiteRT/GenAI/ONNX Runtime QNN work on retail phones, and it needs no root
//      and no vendor library from /vendor.
//   B. The unsupported route: dlopen() the phone's own /vendor/lib64/libSNPE.so or a QNN library the OEM happened to
//      ship. Android's linker namespaces (clns-*) block that for every normal app since Android 7, so a failure here
//      says nothing about route A.
//
// The first version of this probe only tested route B and reported "blocked", which was wrong: it never put the QNN
// client libraries into the APK. This version tests route A first and keeps route B only as a diagnostic.
//
// Report goes to logcat ("CYP_NPU") and to npu_caps.txt in the app's external files directory.

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <unistd.h>

#include <android/NeuralNetworks.h>

#include <cerrno>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(__has_include)
#if __has_include("QnnInterface.h")
#define CYP_HAVE_QNN_HEADERS 1
#include "QnnBackend.h"
#include "QnnCommon.h"
#include "QnnDevice.h"
#include "QnnHtpCommon.h"
#include "QnnInterface.h"
#endif
#endif

namespace {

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
bool g_qnn_loaded = false;      // libQnnHtp.so came from the app itself
bool g_qnn_provider = false;    // QnnInterface_getProviders returned at least one backend
bool g_qnn_bundled_any = false; // at least one QNN file sits in the app's native library directory
bool g_qnn_device = false;      // QnnDevice_create succeeded: the Hexagon is reachable from this app

// ---- route A: the QNN client that the app ships itself ------------------------------------------------------------

// QNN's entry point. The real signature is
//   Qnn_ErrorHandle_t QnnInterface_getProviders(const QnnInterface_t*** providerList, uint32_t* numProviders)
// with Qnn_ErrorHandle_t a 64-bit integer. Only the count is used here: reading the provider structs needs the SDK
// headers, which this probe deliberately does not vendor.
using QnnInterfaceGetProvidersFn = uint64_t (*)(const void*** providerList, uint32_t* numProviders);

bool file_there(const std::string& dir, const char* name) {
    const std::string p = dir + "/" + name;
    const bool ok = ::access(p.c_str(), R_OK) == 0;
    add("bundled %s=%s", name, ok ? "present" : "MISSING");
    return ok;
}

void probe_bundled_qnn(const std::string& lib_dir) {
    add("native_lib_dir=%s", lib_dir.c_str());
    if (lib_dir.empty()) {
        add("bundled_qnn=SKIPPED (no native library dir)");
        return;
    }

    // The HTP backend hands the DSP skeleton path to the kernel through this variable, so it has to point at a real
    // directory (extractNativeLibs=true in the manifest) before libQnnHtp.so is loaded.
    ::setenv("ADSP_LIBRARY_PATH", lib_dir.c_str(), 1);
    const char* adsp = ::getenv("ADSP_LIBRARY_PATH");
    add("ADSP_LIBRARY_PATH=%s", adsp ? adsp : "(unset)");

    // Every file is reported, so no short-circuit: the point is to list what is missing, not to stop at the first.
    bool any = file_there(lib_dir, "libQnnHtp.so");
    any = file_there(lib_dir, "libQnnSystem.so") || any;
    any = file_there(lib_dir, "libQnnHtpV81Stub.so") || any;
    any = file_there(lib_dir, "libQnnHtpV81Skel.so") || any;
    g_qnn_bundled_any = any;

    void* htp = ::dlopen("libQnnHtp.so", RTLD_NOW | RTLD_LOCAL);
    if (!htp) {
        const char* err = ::dlerror();
        add("dlopen bundled libQnnHtp.so=FAIL %s", err ? err : "?");
        add("route_a=NOT_TESTED (the QNN client libraries are not in this APK)");
        return;
    }
    g_qnn_loaded = true;
    add("dlopen bundled libQnnHtp.so=OK");

    // The transport stub is loaded by the HTP backend itself; loading it here as well proves it resolves from the
    // same directory the backend will look in.
    if (void* stub = ::dlopen("libQnnHtpV81Stub.so", RTLD_NOW | RTLD_LOCAL)) {
        add("dlopen bundled libQnnHtpV81Stub.so=OK");
        ::dlclose(stub);
    } else {
        const char* err = ::dlerror();
        add("dlopen bundled libQnnHtpV81Stub.so=FAIL %s", err ? err : "?");
    }

    auto get_providers = reinterpret_cast<QnnInterfaceGetProvidersFn>(::dlsym(htp, "QnnInterface_getProviders"));
    if (!get_providers) {
        add("QnnInterface_getProviders=missing");
        return;
    }
    const void** providers = nullptr;
    uint32_t count = 0;
    const uint64_t rc = get_providers(&providers, &count);
    add("QnnInterface_getProviders rc=0x%llx providers=%u", static_cast<unsigned long long>(rc), count);
    if (rc != 0 || count == 0 || !providers) {
        add("route_a=PROVIDER_EMPTY (libQnnHtp.so loaded but no backend was returned)");
        return;
    }
    g_qnn_provider = true;

#ifdef CYP_HAVE_QNN_HEADERS
    // The real test: create the backend and the device. deviceCreate is what loads the v81 skeleton onto the cDSP, so
    // its return code is the answer to "can this app reach the Hexagon?".
    const auto* list = reinterpret_cast<const QnnInterface_t* const*>(providers);
    const QnnInterface_t* htp_provider = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (!list[i]) continue;
        add("provider[%u] backendId=%u name=%s", i, list[i]->backendId,
            list[i]->providerName ? list[i]->providerName : "(null)");
        if (!htp_provider && list[i]->backendId == QNN_BACKEND_ID_HTP) htp_provider = list[i];
    }
    if (!htp_provider) htp_provider = list[0];

    const auto& api = htp_provider->QNN_INTERFACE_VER_NAME;
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    const uint64_t rc_backend = api.backendCreate(nullptr, nullptr, &backend);
    add("QnnBackend_create rc=0x%llx backend=%s", static_cast<unsigned long long>(rc_backend),
        backend ? "ok" : "null");
    if (rc_backend == QNN_SUCCESS && backend) {
        const uint64_t rc_device = api.deviceCreate(nullptr, nullptr, &device);
        add("QnnDevice_create rc=0x%llx device=%s", static_cast<unsigned long long>(rc_device),
            device ? "ok" : "null");
        if (rc_device == QNN_SUCCESS && device) {
            g_qnn_device = true;
            add("route_a=DEVICE_CREATED (the HTP backend created a device: the Hexagon is reachable)");
            api.deviceFree(device);
        } else {
            add("route_a=DEVICE_FAILED (backend loaded, but no device: skeleton/signing/permission problem)");
        }
        api.backendFree(backend);
    } else {
        add("route_a=BACKEND_FAILED");
    }
#else
    add("route_a=PROVIDER_LOADED (SDK headers absent: build with the QAIRT include dir for the device test)");
#endif
}

// ---- route B: the phone's own vendor libraries (diagnostic only) ----------------------------------------------------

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
Java_com_cyport_android_npuprobe_ProbeActivity_nativeRun(JNIEnv* env, jclass /*clazz*/, jstring lib_dir) {
    g_lines.clear();
    g_qnn_loaded = g_qnn_provider = g_qnn_bundled_any = g_qnn_device = false;
    g_nnapi_accelerator = false;

    const char* dir = lib_dir ? env->GetStringUTFChars(lib_dir, nullptr) : nullptr;
    const std::string lib_dir_str = dir ? dir : "";
    if (dir) env->ReleaseStringUTFChars(lib_dir, dir);

    // Route A first: this is the one that is supposed to work on a retail phone.
    probe_bundled_qnn(lib_dir_str);

    // Route B and NNAPI, kept as diagnostics: they explain why the naive "use the phone's own libraries" attempt
    // fails, which is expected and is not a verdict on route A.
    add("--- diagnostics (not the verdict) ---");
    probe_nnapi();
    probe_dlopen("libQnnHtp.so");  // resolves from the APK if bundled, from /vendor otherwise
    probe_dlopen("libSNPE.so");
    probe_dlopen("libcdsprpc.so");
    probe_dlopen("/vendor/lib64/libSNPE.so");
    probe_files();

    if (g_qnn_device) {
        add("verdict=QNN_DEVICE_CREATED (NPU reachable: QnnDevice_create succeeded on the HTP backend)");
    } else if (g_qnn_provider) {
        add("verdict=QNN_PROVIDER_LOADED");
    } else if (g_qnn_loaded) {
        add("verdict=QNN_LOADED_NO_PROVIDER");
    } else if (g_qnn_bundled_any) {
        add("verdict=QNN_BUNDLE_INCOMPLETE (files present but libQnnHtp.so did not load)");
    } else {
        add("verdict=NEEDS_QNN_LIBS (put libQnnHtp.so, libQnnSystem.so, libQnnHtpV81Stub.so and "
            "libQnnHtpV81Skel.so into probes/npu_probe/libs/arm64-v8a/ and rebuild)");
    }

    jobjectArray arr = env->NewObjectArray(static_cast<jsize>(g_lines.size()), env->FindClass("java/lang/String"),
                                           nullptr);
    for (jsize i = 0; i < static_cast<jsize>(g_lines.size()); ++i) {
        env->SetObjectArrayElement(arr, i, env->NewStringUTF(g_lines[static_cast<size_t>(i)].c_str()));
    }
    return arr;
}
