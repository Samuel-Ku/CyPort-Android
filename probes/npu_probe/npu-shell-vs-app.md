# The NPU is not disabled on the POCO F8 Ultra - only the app's SELinux domain is blocked

Evidence from the phone (2026-12-10), and why the rp6-npu-unlock approach does not apply here.

## What was believed until now

All our in-app probes failed: QNN deviceCreate from the game's process gave `0x3f1`
(QNN_COMMON_ERROR_LOADING_BINARIES), and SELinux denied `untrusted_app_34` access to the vendor DSP paths. The
conclusion was "the NPU is closed on this firmware".

## What the shell-domain run shows

    cd /data/local/tmp/qnn
    export LD_LIBRARY_PATH=/data/local/tmp/qnn ADSP_LIBRARY_PATH=/data/local/tmp/qnn
    ./zero_copy_exec_probe

    deviceCreate with arch=V81 config
    deviceGetInfrastructure rc=0x0
    graph finalize rc=0x0 inputs=1 outputs=1
    buffer 512x512 stride=768 / 1024x512 stride=1280
    memRegister in rc=0x0 out rc=0x0
    warm-up RAW rc=0x0 MEM rc=0x0
    RAW       avg=1.441 ms min=1.131 ms
    MEMHANDLE avg=1.061 ms min=0.818 ms
    VERDICT=MEMHANDLE_FASTER

So on this phone the Hexagon v81 device is created, a graph is finalized, and inference runs at ~1 ms with
zero-copy memory handles. `/dev/fastrpc-cdsp` and `/dev/fastrpc-nsp1000` exist and are reachable from the shell
domain. The block is the **app** domain only (SELinux neverallow on the fastrpc devices for untrusted_app).

## Why rp6-npu-unlock is not the tool for this

That project re-enables a CDSP the vendor disabled in the device tree (Retroid Pocket 6): an unlocked bootloader,
EDL and a modified dtbo that clones the hexagon node under a path the flipper does not touch. On this phone the
DSP was never disabled - it is running, and the shell can already use it. Flashing a dtbo is not needed and would
be a risk with no upside.

## What the fsr4-hexagon project does that is relevant

Its daemon is exactly the shape this phone needs: a native ARM64 process, outside the app's SELinux domain, that
runs the FSR4 W8A8 graph on the HTP and exchanges frames with the game over shared memory. Their game side
intercepts DLSS because it runs under Wine; ours does not need to - the port owns the renderer and the MetalFX
hook, so the frame bridge plugs into our own upscaler pass instead.

## The plan this unlocks

1. A QNN daemon in the shell domain (started over adb, one process per session) hosting the upscale graph.
2. Frame exchange with the port over a shared-memory ring (AHB/dmabuf, zero-copy - the MEMHANDLE path measured
   above is the faster one).
3. The port renders at a lower internal resolution and composites the NPU result instead of its own GPU upscaler.
4. The model: FSR4 W8A8 must be regenerated from AMD's FidelityFX SDK with the QAIRT toolchain for HTP v81 (the
   weights are not shipped); a smaller learned upscaler is the fallback while that pipeline is built.

Latency: the reference project reports a few frames of added input delay - the bridge has to stay one frame behind,
not queue.

## What a learned upscale costs on this HTP (measured 2026-12-10)

The cached `anime720` model (1280x720x4 uint8 in, small conv net, the earlier Anime4K-style experiment) through
`qnn-throughput-net-run --config cfg_anime720.json`, 100 executions, HTP burst profile:

    htp_thread:anime:graphExecute:  avg 1444 us, min 1233 us, max 5295 us

~1.4 ms per 720p frame: inference is not the bottleneck. The frame bridge and the model quality are.
