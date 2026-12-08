# Lossless.dll 3.2.2.0 — what is actually inside (first pass)

Analysed from the local copy (`~/Downloads/Lossless.dll`, 7 521 280 bytes, PE32+ x64). Everything below is read from
the binary; conclusions are marked as such.

## Facts

| item | measurement |
|---|---|
| format | PE32+ x64 DLL, 6 sections, `.rsrc` is 7 196 080 bytes — the bulk of the file |
| compiled shaders | **202 DXBC blobs**, each with 5–6 chunks (`RDEF`, `ISGN`, `OSGN`, `SHEX`, `STAT`) |
| algorithms present (RTTI class names) | `Anime4k_S`, `Anime4k_M`, `Anime4k_L`, `Anime4k_VL`, `Anime4k_UL`, `LS1`, `LS1_P`, `LSFG`, `LSFG2`, `LSFG3`, `FSR`, `NIS`, `Bicubic_CAS` |
| shader binding names | generic: `Input1…N`, `Output1…N`, `InputTexture`, `OutputTexture`, `MainTexture`, `UpdateMapTexture`, `Sampler`, `cb` |
| binding counts over all 202 shaders | texture 641, UAV 489, cbuffer 165, sampler 158 |
| **largest constant buffer** | **112 bytes** — i.e. no weight arrays in constant buffers |
| instruction counts | up to 864 instructions per shader (`SHEX`), median far lower |

## What this means for D3

1. **The claim "weights are hardcoded in constant buffers" is not true for this build.** The biggest cbuffer is 112
   bytes, which is uniform parameters (resolution, sharpness, matrix rows), not CNN weights. The weights must live
   either as immediate constants inside the shader bytecode, in separate binary blobs in `.rsrc`, or in structured
   buffers uploaded from the DLL's data — none of which is directly readable without a full DXBC disassembly.
2. **The shader set is real and matches the described feature list**, so the DLL is a valid reference for *which*
   algorithms exist, not for their exact topology.
3. **Anime4K is MIT-licensed and its topologies are published upstream.** Using the upstream source gives exact layer
   counts, channel widths and activation types without reverse-engineering, and leaves the DLL for what it uniquely
   has: LS1/LS1_P and the LSFG pipeline.

## To go further on the binary (not done)

- A correct SM5 disassembler (or `fxc.exe` / RenderDoc on Windows / `dxc` with `-dumpbin`) would turn each `SHEX` into
  readable HLSL with the immediate constants and the texture-fetch pattern per layer.
- The `.rsrc` tree would need walking for non-DXBC blobs (candidate weight payloads).
- This is a separate, sizeable task and is not on the critical path for D3: the topology can be taken from Anime4K
  upstream, and the HTP pipeline is already verified end to end.

Script: `probes/npu_probe/dxbc_dump.py` (lists blobs, RDEF bindings, cbuffers, opcode histogram).
