"""Emit a QAIRT quantization-overrides JSON from the QDQ FSR4 ONNX.

Every QuantizeLinear/DequantizeLinear edge in the reference graph carries its per-tensor scale and zero point; the
converter wants them as name-keyed encodings instead. Weights stay int8 and are listed as param encodings.
"""
import json, sys
import numpy as np
import onnx
from onnx import numpy_helper

src, dst = sys.argv[1], sys.argv[2]
m = onnx.load(src)
g = m.graph
inits = {i.name: numpy_helper.to_array(i) for i in g.initializer}
consumed = set()
for n in g.node:
    consumed.update(n.input)
weights = {k: v for k, v in inits.items() if v.dtype in (np.int8, np.uint8)}

act, par = {}, {}
def enc(scale, zp, sym):
    # QAIRT expects a list of encodings per tensor (per-channel models put several there).
    return [{"bitwidth": 8, "dtype": "int", "is_symmetric": "True" if sym else "False",
             "scale": float(scale), "offset": int(zp)}]

for n in g.node:
    if n.op_type not in ("QuantizeLinear", "DequantizeLinear"):
        continue
    if len(n.input) < 2:
        continue
    scale_t = n.input[1]
    if scale_t not in inits:
        continue
    s = inits[scale_t]
    zp = inits[n.input[2]] if len(n.input) > 2 and n.input[2] in inits else np.zeros_like(s, dtype=np.int8)
    s = np.asarray(s).reshape(-1)
    zp = np.asarray(zp).reshape(-1)
    if zp.dtype != np.int64 and zp.dtype != np.int32:
        zp = zp.astype(np.int64)
    if s.size != 1:      # per-channel weight scale: leave to the converter's default
        continue
    src_name = n.input[0]
    sym = int(zp[0]) == 128 or int(zp[0]) == 0
    if n.op_type == "DequantizeLinear" and src_name in weights:
        par[src_name] = enc(s[0], int(zp[0]), True)
    else:
        # The float tensor before Q / after DQ is the graph tensor the converter sees.
        act[src_name] = enc(s[0], int(zp[0]), sym)

out = {"activation_encodings": act, "param_encodings": par}
json.dump(out, open(dst, "w"), indent=1)
print(f"activation encodings: {len(act)}, param encodings: {len(par)} -> {dst}")
