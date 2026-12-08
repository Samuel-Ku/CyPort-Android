#!/usr/bin/env python3
"""Dumps the DXBC shaders embedded in Lossless.dll: name, constant buffers (weight arrays), bound resources, and an
opcode histogram. Everything here is a fact read from the binary; the topology conclusions are printed separately."""

import struct
import sys

data = open(sys.argv[1] if len(sys.argv) > 1 else 'Lossless.dll', 'rb').read()

OPCODES = {
    0: 'add', 1: 'and', 2: 'break', 3: 'breakc', 4: 'call', 5: 'callc', 6: 'case', 7: 'continue', 8: 'continuec',
    9: 'cut', 10: 'default', 11: 'deriv_rtx', 12: 'deriv_rty', 13: 'discard', 14: 'div', 15: 'dp2', 16: 'dp3',
    17: 'dp4', 18: 'else', 19: 'emit', 20: 'emitthencut', 21: 'endif', 22: 'endloop', 23: 'endswitch', 24: 'eq',
    25: 'exp', 26: 'frc', 27: 'fround', 28: 'ftoi', 29: 'ftou', 30: 'ge', 31: 'iadd', 32: 'if', 33: 'ieq',
    34: 'ige', 35: 'ilt', 36: 'imad', 37: 'imax', 38: 'imin', 39: 'imul', 40: 'ine', 41: 'ineg', 42: 'ishl',
    43: 'ishr', 44: 'itof', 45: 'label', 46: 'ld', 47: 'ld_structured', 48: 'log', 49: 'loop', 50: 'lt', 51: 'mad',
    52: 'min', 53: 'max', 54: 'mov', 55: 'movc', 56: 'mul', 57: 'ne', 58: 'nop', 59: 'not', 60: 'or', 61: 'popc',
    62: 'ret', 63: 'retc', 64: 'round_ne', 65: 'round_ni', 66: 'round_pi', 67: 'round_z', 68: 'rsq', 69: 'sample',
    70: 'sample_b', 71: 'sample_c', 72: 'sample_d', 73: 'sample_l', 74: 'switch', 75: 'sincos', 76: 'sqrt',
    77: 'store', 78: 'store_structured', 79: 'sub', 80: 'synct', 81: 'tex', 82: 'texb', 83: 'texc', 84: 'texl',
    85: 'uclamp', 86: 'umad', 87: 'umax', 88: 'umin', 89: 'umul', 90: 'umul_hi', 91: 'fma', 92: 'fma_abs',
    93: 'nop', 94: 'nop', 95: 'nop', 96: 'nop', 97: 'ne', 98: 'nop', 99: 'nop', 100: 'nop', 101: 'nop',
    116: 'gather4', 117: 'sample_pos', 118: 'sample_pos_grad', 119: 'nop', 120: 'nop', 121: 'nop',
    122: 'sampleinfo', 123: 'nop', 124: 'nop', 125: 'nop', 126: 'nop', 127: 'nop', 128: 'nop',
}

BIND_TYPE = {0: 'cbuffer', 1: 'tbuffer', 2: 'texture', 3: 'sampler', 4: 'uav', 5: 'resource'}


def u32(buf, off):
    return struct.unpack_from('<I', buf, off)[0]


def cstr(buf, off):
    end = buf.find(b'\0', off)
    if end < 0:
        return ''
    return buf[off:end].decode('latin-1', 'replace')


def parse_blob(blob):
    chunks = []
    if blob[0:4] != b'DXBC':
        return None
    chunk_count = u32(blob, 0x1C)
    for i in range(chunk_count):
        off = u32(blob, 0x20 + 4 * i)
        tag = blob[off:off + 4].decode('latin-1', 'replace')
        size = u32(blob, off + 4)
        chunks.append((tag, blob[off + 8:off + 8 + size]))
    return chunks


def parse_rdef(buf):
    out = {'cbs': [], 'bindings': [], 'target': ''}
    cb_count = u32(buf, 0)
    cb_off = u32(buf, 4)
    bind_count = u32(buf, 8)
    bind_off = u32(buf, 12)
    try:
        out['target'] = f"{buf[16]}.{buf[17]}"
    except Exception:
        pass
    for i in range(min(cb_count, 64)):
        base = cb_off + i * 24
        name = cstr(buf, u32(buf, base))
        size = u32(buf, base + 12)
        if name:
            out['cbs'].append((name, size))
    for i in range(min(bind_count, 64)):
        base = bind_off + i * 32
        name = cstr(buf, u32(buf, base))
        btype = u32(buf, base + 4)
        out['bindings'].append((name, BIND_TYPE.get(btype, f'type{btype}')))
    return out


def parse_stat(buf):
    # Instruction count sits at the end of the STAT chunk for SM5.
    if len(buf) >= 4:
        return u32(buf, len(buf) - 4)
    return 0


def opcode_hist(buf):
    """Rough instruction histogram: SM5 opcodes are 32-bit tokens, but distinguishing them from operands needs a full
    parser. Counting tentative tokens by their opcode field is still useful for finding activation families."""
    hist = {}
    i = 0
    while i + 4 <= len(buf):
        tok = u32(buf, i)
        op = tok & 0x7FF
        if op in OPCODES:
            hist[OPCODES[op]] = hist.get(OPCODES[op], 0) + 1
        i += 4
    return hist


blobs = []
pos = 0
while True:
    i = data.find(b'DXBC', pos)
    if i < 0:
        break
    if i + 0x20 <= len(data):
        total = u32(data, i + 0x18)
        chunks_n = u32(data, i + 0x1C)
        if 32 < total < 5_000_000 and 0 < chunks_n < 40 and i + total <= len(data):
            blobs.append(data[i:i + total])
    pos = i + 4

print(f"# {len(blobs)} DXBC shaders\n")
for n, blob in enumerate(blobs):
    chunks = parse_blob(blob)
    if not chunks:
        continue
    info = {'cbs': [], 'bindings': [], 'target': '', 'instr': 0, 'hist': {}}
    for tag, body in chunks:
        if tag == 'RDEF':
            info.update(parse_rdef(body))
        elif tag == 'STAT':
            info['instr'] = parse_stat(body)
        elif tag == 'SHEX':
            info['hist'] = opcode_hist(body)
    textures = [b for b in info['bindings'] if b[1] in ('texture', 'resource')]
    big_cbs = [cb for cb in info['cbs'] if cb[1] >= 64]
    print(f"[{n:03d}] target={info['target']} instr~{info['instr']} tex={len(textures)} cbuffers={len(info['cbs'])}")
    for name, size in big_cbs[:6]:
        print(f"      cb {name!r} size={size}")
    for name, kind in textures[:6]:
        print(f"      bind {name!r} ({kind})")
    interesting = {k: v for k, v in info['hist'].items() if k in ('sample', 'ld', 'fma', 'mad', 'mul', 'dp4', 'log', 'exp', 'max', 'min', 'rsq', 'sqrt', 'mov', 'movc', 'add')}
    if interesting:
        print(f"      ops {dict(sorted(interesting.items(), key=lambda kv: -kv[1]))}")
