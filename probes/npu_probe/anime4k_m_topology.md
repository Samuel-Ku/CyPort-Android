# Anime4K v3.2 Upscale CNN x2 (M) — real topology, from the MIT upstream shader

Source: `glsl/Upscale/Anime4K_Upscale_CNN_x2_M.glsl` (bloc97/Anime4K, MIT). The shader is generated: every layer is a
separate `//!DESC` pass, weights are `mat4` immediates, activation is expressed as two macros.

## Graph

```
input RGBA (4 ch, H x W)
  └─ L1  conv3x3  4 -> 4                 (no activation before)
  └─ L2  conv3x3  8 -> 4   in = [relu(x), relu(-x)] of L1
  └─ L3  conv3x3  8 -> 4   same on L2
  └─ L4  conv3x3  8 -> 4
  └─ L5  conv3x3  8 -> 4
  └─ L6  conv3x3  8 -> 4
  └─ L7  conv3x3  8 -> 4
  └─ L8  conv1x1 56 -> 4   in = concat over L1..L7 of [relu, relu(-x)]  (7 x 8 = 56)
  └─ D2S: for each output sub-pixel (2x2), take channel i0.y*2+i0.x of L8, replicate to RGBA,
          add the bilinearly upscaled input frame
```

Facts that matter for the port:

- **Activation is a split ReLU, not LeakyReLU with a slope**: `go_0 = max(x,0)`, `go_1 = max(-x,0)`. The pair is
  concatenated, which doubles the channel count going into every later conv (4 -> 8). On QNN this is one `Relu` plus
  one `Neg`+`Relu` (or a `Prelu` with slope -1) feeding a `Concat`.
- **Dense skip connections**: the 1x1 final conv reads *all* seven intermediate layers (56 channels), not just the last
  one. A naive chain misses this and would be both cheaper and lower quality.
- **The output is 4 channels at input resolution, not 16.** The depth-to-space here only *selects* one channel per
  sub-pixel position; each of the four values is replicated to RGBA and added to the bilinear upscale. So the NPU output
  is `H x W x 4` uint8 = the same byte count as the input frame (960x540x4 = 2,073,600 B = exactly an RGBA8888 960x540
  buffer) — an even cleaner zero-copy target than the 16-channel map assumed earlier.

## Cost at 540p (960x540 = 518,400 px)

| layer | FLOPs |
|---|---|
| L1 conv 3x3 4->4 | 0.15 G |
| L2..L7 (6 x conv 3x3 8->4) | 1.79 G |
| L8 conv 1x1 56->4 | 0.23 G |
| **total** | **~2.17 G** |

At the 2.2 TFLOP/s effective rate measured for a small-channel conv chain on this HTP, that is **~1.0 ms** per 540p
frame — the same order as the measured 0.95 ms for the 2-layer/8-channel chain (2.09 GFLOPs). So the real Anime4K-M
topology is affordable at 60 FPS (6 % of the frame) once built as a QNN graph.

Open item: build exactly this graph (including the Concat skips) and measure it, replacing the estimate with a number.
