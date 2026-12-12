#!/usr/bin/env python3
"""Cross-check FSR4 descriptor layout types and writes (C++) against shader bindings (GLSL).

Regression guard for astra-ember/023: the C++ feature layout declared bindings
4/5 STORAGE_BUFFER while the shader samples sampler2D there - UB that Turnip
tolerated and that permanently poisoned validation-layer runs. This script
parses both sides and fails on any mismatch, so the class cannot recur
silently. Pure text analysis; no device, no Vulkan.

Usage: python3 probes/npu_probe/fsr4_layout_check.py [--self-test]
Exit 0 = all pipelines match.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "runtime/graphics/metal/shaders"
CPP = ROOT / "runtime/graphics/metal/fsr4_pipeline.cpp"

SB = "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER"
CIS = "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER"
SI = "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE"

# shader file -> C++ pipeline slot name used below. The last three are
# integrated only when their create_pipeline calls exist in the C++ (optional
# slots, so this checker stays green on a tree without them).
PIPELINES = {
    "fsr4_features_tex.comp": "feature",
    "fsr4_post.comp": "post",
    "fsr4_rcas.comp": "rcas",
    "fsr4_present.comp": "present",
    "fsr4_present16.comp": "present16",
    "fsr4_stamp.comp": "stamp",
    "fsr4_post_lite.comp": "post_lite",
    "fsr4_rcas_direct.comp": "rcas_direct",
    "fsr4_rcas_direct16.comp": "rcas_direct16",
    "fsr4_post_compact.comp": "post_compact",
}
OPTIONAL_SLOTS = {"post_lite", "rcas_direct", "rcas_direct16", "post_compact"}


def shader_types(path):
    text = path.read_text()
    out = {}
    for m in re.finditer(
        r"layout\s*\(\s*binding\s*=\s*(\d+)(?:\s*,[^)]*)?\)\s*"
        r"(?:readonly\s+|writeonly\s+)?(buffer|uniform\s+sampler2D|uniform\s+image2D)",
        text,
    ):
        binding, kind = int(m.group(1)), re.sub(r"\s+", " ", m.group(2))
        out[binding] = {
            "buffer": SB,
            "uniform sampler2D": CIS,
            "uniform image2D": SI,
        }[kind]
    return [out[i] for i in sorted(out)]


def cpp_var_types(text, var):
    m = re.search(var + r"\s*=\s*\{([^}]*)\}", text, re.S)
    if not m:
        raise SystemExit(f"cannot find {var} initializer in fsr4_pipeline.cpp")
    toks = re.findall(r"st\[0\]|VK_DESCRIPTOR_TYPE_[A-Z_]+", m.group(1))
    return [SB if t == "st[0]" else t for t in toks]


def cpp_inline_types(text, macro):
    m = re.search(r"create_pipeline\(" + macro + r"[^}]*?\{([^}]*)\}", text, re.S)
    if not m:
        raise SystemExit(f"cannot find inline types for {macro}")
    toks = re.findall(r"st\[0\]|VK_DESCRIPTOR_TYPE_[A-Z_]+", m.group(1))
    return [SB if t == "st[0]" else t for t in toks]


def pool_demand(cpp):
    """Descriptor demand implied by the set allocations in init(): kSlots
    feature+post sets, one rcas set, kPresentSets per present variant, one
    stamp set. Multipliers are parsed from the constants, not hardcoded."""
    text = CPP.read_text()
    kslots = int(re.search(r"kSlots\s*=\s*(\d+)", text).group(1))
    kpresent = int(re.search(r"kPresentSets\s*=\s*(\d+)", text).group(1))
    mult = {
        "feature": kslots,
        "post": kslots,
        "rcas": 1,
        "present": kpresent,
        "present16": kpresent,
        "stamp": 1,
        "post_lite": kslots,
        "rcas_direct": kpresent,
        "rcas_direct16": kpresent,
        "post_compact": kslots,
    }
    mult = {s: n for s, n in mult.items() if s in cpp}
    demand = {}
    for slot, types in cpp.items():
        for t in types:
            demand[t] = demand.get(t, 0) + mult[slot]
    sets = sum(mult.values())
    pool = {}
    start = text.find("VkDescriptorPoolSize sizes")
    segment = text[start : text.find("};", start)]
    for typ, n in re.findall(r"(VK_DESCRIPTOR_TYPE_[A-Z_]+),\s*(\d+)", segment):
        pool[typ] = int(n)
    max_sets = int(re.search(r"maxSets\s*=\s*(\d+)", text).group(1))
    return demand, pool, sets, max_sets


def compare_pool(demand, pool, sets, max_sets):
    bad = []
    for typ, need in sorted(demand.items()):
        have = pool.get(typ, 0)
        if need > have:
            bad.append(f"pool {typ}: demand {need} > pool {have}")
    if sets > max_sets:
        bad.append(f"pool sets: demand {sets} > maxSets {max_sets}")
    return bad


def slot_of(set_expr):
    e = set_expr or ""
    if "feature_set" in e:
        return ["feature"]
    if "post_compact_set" in e:
        return ["post_compact"]
    if "post_lite_set" in e:
        return ["post_lite"]
    if "post_set" in e:
        return ["post"]
    if "rcas_direct" in e:
        return ["rcas_direct", "rcas_direct16"]
    if "present" in e:
        return ["present", "present16"]
    if "stamp" in e:
        return ["stamp"]
    if "rcas" in e:
        return ["rcas"]
    return []


def observed_writes(text):
    """(slot, binding) -> descriptor type for every write pattern in the module:
    bind_storage helper calls, explicit VkWriteDescriptorSet blocks, and the
    writes[2] loops that rebind feature bindings 4+i per frame."""
    obs = {}

    def put(slots, binding, typ):
        for s in slots:
            obs.setdefault(s, {})[binding] = typ

    # Local aliases: `VkDescriptorSet set = g.rcas_direct_sets[...]` then `w.dstSet = set`
    # hides the slot in the variable name; resolve one level of indirection.
    alias = {}
    for m in re.finditer(r"VkDescriptorSet\s+(\w+)\s*=\s*([^;]+);", text):
        alias[m.group(1)] = slot_of(m.group(2))

    def resolve(expr):
        e = expr.strip()
        return alias[e] if e in alias else slot_of(e)

    for m in re.finditer(r"bind_storage\(([^,]+),\s*(\d+)", text):
        put(resolve(m.group(1)), int(m.group(2)), SB)
    for m in re.finditer(
        r"dstSet\s*=\s*([^;]+);\s*(?:\w+\.)?dstBinding\s*=\s*(\d+);.*?descriptorType\s*=\s*(VK_DESCRIPTOR_TYPE_[A-Z_]+)",
        text,
        re.S,
    ):
        put(resolve(m.group(1)), int(m.group(2)), m.group(3))
    for m in re.finditer(
        r"dstSet\s*=\s*([^;]*feature_set[^;]*);\s*(?:[\w\[\]]+\.)?dstBinding\s*=\s*static_cast<uint32_t>\(\s*(\d+)\s*\+\s*i\);"
        r".*?descriptorType\s*=\s*(VK_DESCRIPTOR_TYPE_[A-Z_]+)",
        text,
        re.S,
    ):
        base = int(m.group(2))
        put(["feature"], base, m.group(3))
        put(["feature"], base + 1, m.group(3))
    return obs


def check_writes(slot, want, observed):
    bad = []
    for binding, typ in sorted(observed.items()):
        if binding >= len(want):
            bad.append(f"{slot} write binding {binding}: no such shader binding")
        elif typ != want[binding]:
            bad.append(f"{slot} write binding {binding}: write={typ} shader={want[binding]}")
    for binding in range(len(want)):
        if binding not in observed:
            bad.append(f"{slot} binding {binding}: never written")
    return bad


def strip_comments(s):
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", s, flags=re.S))


def expand_glsl(decls):
    out = []
    for d in decls:
        m = re.match(r"(vec2|vec3|vec4|float|uint)\s+(\w+)$", d.strip())
        if not m:
            continue
        typ, name = m.groups()
        if typ == "float":
            out.append((name, "F"))
        elif typ == "uint":
            out.append((name, "U"))
        else:
            n = int(typ[-1])
            out += [(f"{name}_{s}", "F") for s in ["x", "y", "z", "w"][:n]]
    return out


def glsl_push(path):
    text = strip_comments(path.read_text())
    m = re.search(r"layout\(push_constant\)\s*uniform\s+Push\s*\{([^}]*)\}", text)
    return expand_glsl(m.group(1).split(";")) if m else []


def cpp_fields(decls):
    out = []
    for d in decls:
        m = re.match(r"(float|uint32_t)\s+(.+)$", d.strip())
        if not m:
            continue
        kind = "F" if m.group(1) == "float" else "U"
        out += [(n.strip(), kind) for n in m.group(2).split(",")]
    return out


def cpp_struct(text, name):
    m = re.search(r"struct\s+" + name + r"\s*\{([^}]*)\}", strip_comments(text))
    return cpp_fields(m.group(1).split(";")) if m else []


def cpp_inline(text, var):
    m = re.search(r"struct\s*\{([^}]*)\}\s*" + var + r"\s*\{", strip_comments(text))
    return cpp_fields(m.group(1).split(";")) if m else []


def post_param_kinds(shader_text):
    seg = re.search(r"void load_params\(\)\s*\{([^}]*)\}", shader_text, re.S).group(1)
    floats = {int(i) for i in re.findall(r"uintBitsToFloat\(par\[(\d+)\]\)", seg)}
    idx = sorted({int(i) for i in re.findall(r"par\[(\d+)\]", seg)})
    return ["F" if i in floats else "U" for i in idx]


def compare_pairs(name, want, got, names=True):
    bad = []
    wk = [k for _, k in want]
    gk = [k for _, k in got]
    if wk != gk:
        bad.append(f"{name} push kinds: shader={wk} cpp={gk}")
    if names and [n for n, _ in want] != [n for n, _ in got]:
        bad.append(f"{name} push names: shader={[n for n,_ in want]} cpp={[n for n,_ in got]}")
    return bad


def compare(name, want, got):
    bad = []
    if len(want) != len(got):
        bad.append(f"{name}: length shader={len(want)} cpp={len(got)}")
    for i, (w, g) in enumerate(zip(want, got)):
        if w != g:
            bad.append(f"{name} binding {i}: shader={w} cpp={g}")
    return bad


def self_test():
    # Synthetic old-023 shape: storage buffer where the shader samples.
    bad = compare("synthetic", [SB, CIS], [SB, SB])
    assert bad, "checker failed to flag a synthetic mismatch"
    assert not compare("synthetic", [SB, CIS], [SB, CIS])
    assert compare_pool({CIS: 13}, {CIS: 12}, 12, 32), "checker failed to flag pool overflow"
    assert not compare_pool({CIS: 12}, {CIS: 12}, 32, 32)
    assert check_writes("synthetic", [SB, CIS], {0: SB, 1: SB})
    assert check_writes("synthetic", [SB, CIS], {0: SB})
    assert not check_writes("synthetic", [SB, CIS], {0: SB, 1: CIS})
    assert compare_pairs("synthetic", [("expo", "F"), ("reset", "F")], [("reset", "F"), ("expo", "F")])
    assert not compare_pairs("synthetic", [("expo", "F")], [("expo", "F")])
    print("self-test PASS (flags type/pool/write/push-order mismatches; accepts matches)")


def main():
    if "--self-test" in sys.argv:
        self_test()
        return 0
    text = CPP.read_text()
    cpp = {
        "feature": cpp_var_types(text, "feature_types"),
        "post": cpp_var_types(text, "post_types"),
        "rcas": cpp_var_types(text, "rcas_types"),
        "present": cpp_inline_types(text, "kFsr4PresentSpv"),
        "present16": cpp_inline_types(text, "kFsr4Present16Spv"),
        "stamp": cpp_inline_types(text, "kFsr4StampSpv"),
    }
    if "kFsr4PostLiteSpv" in text:
        cpp["post_lite"] = cpp["post"]  # created with post_types by construction
    if "kFsr4PostCompactSpv" in text:
        cpp["post_compact"] = cpp["post"]  # created with post_types by construction
    for macro, slot in [("kFsr4RcasDirectSpv", "rcas_direct"), ("kFsr4RcasDirect16Spv", "rcas_direct16")]:
        if macro in text:
            cpp[slot] = cpp_inline_types(text, macro)
    failures = []
    for fname, slot in PIPELINES.items():
        if slot not in cpp:
            print(f"{slot:>9}: not integrated in C++ yet (skipped)")
            continue
        want = shader_types(SHADERS / fname)
        got = cpp[slot]
        failures += compare(slot, want, got)
        print(f"{slot:>9}: shader bindings={len(want)} cpp types={len(got)}")
    obs = observed_writes(text)
    for fname, slot in PIPELINES.items():
        if slot not in cpp:
            continue
        want = shader_types(SHADERS / fname)
        failures += check_writes(slot, want, obs.get(slot, {}))
    demand, pool, sets, max_sets = pool_demand(cpp)
    failures += compare_pool(demand, pool, sets, max_sets)
    short = {t.split("_TYPE_")[-1]: f"{demand.get(t, 0)}/{pool.get(t, 0)}" for t in sorted(set(demand) | set(pool))}
    print(f"     pool demand/pool: {short} sets {sets}/{max_sets}")
    # Push-constant / post-params word order: sizes are static_asserted in C++, order is not.
    failures += compare_pairs("feature", glsl_push(SHADERS / "fsr4_features_tex.comp"), cpp_struct(text, "FeaturePush"))
    failures += compare_pairs("rcas", glsl_push(SHADERS / "fsr4_rcas.comp"), cpp_struct(text, "RcasPush"))
    failures += compare_pairs("present", glsl_push(SHADERS / "fsr4_present.comp"), cpp_inline(text, "present_push"), names=False)
    failures += compare_pairs("present16", glsl_push(SHADERS / "fsr4_present16.comp"), cpp_inline(text, "present_push"), names=False)
    failures += compare_pairs("stamp", glsl_push(SHADERS / "fsr4_stamp.comp"), cpp_inline(text, "stamp"))
    if "rcas_direct" in cpp:
        failures += compare_pairs("rcas_direct", glsl_push(SHADERS / "fsr4_rcas_direct.comp"), cpp_struct(text, "RcasPush"))
    if "rcas_direct16" in cpp:
        failures += compare_pairs("rcas_direct16", glsl_push(SHADERS / "fsr4_rcas_direct16.comp"), cpp_struct(text, "RcasPush"))
    post_want = post_param_kinds((SHADERS / "fsr4_post.comp").read_text())
    post_got = [k for _, k in cpp_struct(text, "PostPush")][: len(post_want)]
    if post_want != post_got:
        failures.append(f"post params kinds: shader={post_want} cpp={post_got}")
    print("     push blocks: feature/rcas/present/present16/stamp + post SSBO words checked")
    if failures:
        print("\nMISMATCHES:")
        for f in failures:
            print("  " + f)
        print("VERDICT=FAIL")
        return 1
    print("\nVERDICT=PASS (all FSR4 descriptor layouts match their shaders)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
