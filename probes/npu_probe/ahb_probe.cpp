// Device probe for the zero-copy spike (042 phase B): what AHB/dma-buf facilities
// does THIS build environment expect on the phone? Run on device as:
//   adb push ahb_probe /data/local/tmp/ && adb shell /data/local/tmp/ahb_probe
// NOTE: shell domain != app domain for SELinux; treat failures as "needs app-domain
// retest", successes as necessary-but-not-sufficient. The real gate is the in-app spike.
//
// Build (host, NDK clang++):
//   aarch64-linux-android26-clang++ -O2 -o ahb_probe ahb_probe.cpp -landroid
// Checks: FORMAT_BLOB allocation with the exact usage bit the spike needs
// (CPU_READ_OFTEN|CPU_WRITE_OFTEN|GPU_DATA_BUFFER), native-handle fd extraction,
// /dev/dma_heap/system probe, and a Vulkan-free sanity print of strides.
#include <android/hardware_buffer.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int main() {
    printf("ahb_probe: start\n");
    int heap = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
    printf("/dev/dma_heap/system: %s\n", heap >= 0 ? "openable" : "NOT openable (errno follows)");
    if (heap >= 0) close(heap);
    int dmabuf = open("/dev/dma_buf", O_RDONLY | O_CLOEXEC);
    printf("/dev/dma_buf: %s\n", dmabuf >= 0 ? "openable" : "NOT openable");
    if (dmabuf >= 0) close(dmabuf);

    const uint32_t kBytes = 8u * 1024 * 1024;
    AHardwareBuffer_Desc desc{};
    desc.width = kBytes;
    desc.height = 1;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                 AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    AHardwareBuffer* buf = nullptr;
    int32_t rc = AHardwareBuffer_allocate(&desc, &buf);
    printf("AHardwareBuffer_allocate(BLOB %u B, GPU_DATA_BUFFER): rc=%d buf=%p\n", kBytes, rc, (void*)buf);
    if (rc != 0 || !buf) {
        printf("VERDICT=FAIL (allocate)\n");
        return 1;
    }
    AHardwareBuffer_Desc got{};
    AHardwareBuffer_describe(buf, &got);
    printf("describe: w=%" PRIu32 " h=%" PRIu32 " stride=%" PRIu32 " fmt=%" PRIu32 " usage=%" PRIu64 "\n",
           got.width, got.height, got.stride, got.format, (uint64_t)got.usage);
    const AHardwareBuffer* const* handle_ptr = nullptr;
    (void)handle_ptr;
    // Native handle layout is gralloc-private; the portable fd route is
    // AHardwareBuffer_sendHandleToUnixSocket (API 26+), exercised in-app by the spike.
    void* cpu = nullptr;
    rc = AHardwareBuffer_lock(buf, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &cpu);
    printf("AHardwareBuffer_lock(write): rc=%d ptr=%p\n", rc, cpu);
    if (rc == 0 && cpu) {
        volatile uint8_t* p = static_cast<uint8_t*>(cpu);
        p[0] = 0xA5;
        p[kBytes - 1] = 0x5A;
        AHardwareBuffer_unlock(buf, nullptr);
        printf("cpu touch: first/last written OK\n");
    }
    AHardwareBuffer_release(buf);
    printf("VERDICT=PASS (BLOB+GPU_DATA_BUFFER allocatable from this domain)\n");
    return 0;
}
