#!/usr/bin/env python3
"""Patch the pinned CET macOS source tree for the GOG 2.5.0 arm64 game binary.

Usage:
  CET_BUILD_ROOT=/tmp/cet-build \
  CYBERPUNK_GOG_BIN=/path/to/Cyberpunk2077 \
  python3 -B modding/tools/apply_gog_cet.py

The input tree is expected to contain the pinned checkouts used by the CET macOS CMake build:
  $CET_BUILD_ROOT/cet, sdk, codeware, vendor-mac, and spdlog/include.
The address rows are read from modding/data/cet-gog-2.5.0-rows.json.
"""
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(os.environ.get('CET_BUILD_ROOT', '/tmp/cet-build'))
CET = ROOT / 'cet'
SDK_RELOC = ROOT / 'sdk/include/RED4ext/Relocation-inl.hpp'
CW_ROWS = ROOT / 'codeware/macos/MacSdkRows.inc'
CET_ROWS = CET / 'macos/CetSdkRows.inc'
ROWS_JSON = Path(__file__).resolve().parent.parent / 'data/cet-gog-2.5.0-rows.json'
BIN = Path(os.environ['CYBERPUNK_GOG_BIN']) if os.environ.get('CYBERPUNK_GOG_BIN') else None

# The GOG binary's LC_SYMTAB offsets, verified against the pinned 2.5.0 executable.
GOG_SYMOFF = 155135304
GOG_NSYMS = 74238
GOG_STROFF = 156571376
GOG_STRSIZE = 7472152
GOG_IMAGE_BASE = 0x100000000

# Core pool proxy exports read from the GOG binary symbol table (fused array in MacVault.cpp).
CORE_POOLS = {
    '8PoolRTTI': [0x41A0CC8, 0x41A0DE4, 0x41A0F10, 0x41A1048, 0x41A112C],
    '16PoolRTTIFunction': [0x41A13B0, 0x41A14CC, 0x41A15F8, 0x41A1730, 0x41A1814],
    '16PoolRTTIProperty': [0x41A1A98, 0x41A1BB4, 0x41A1CE0, 0x41A1E18, 0x41A1EFC],
    '10PoolScript': [0xF7CB58, 0xF7CC74, 0xF7CDA0, 0xF7CED8, 0xF7CFBC],
    '10PoolEngine': [0x1F7B4, 0x1F8D0, 0x1F9FC, 0x1FB34, 0x1FC18],
    '12PoolRefCount': [0x1FE9C, 0x1FFB8, 0x200E4, 0x2021C, 0x20300],
    '11PoolDefault': [0x222BC, 0x22484, 0x22654, 0x22828, 0x2290C],
}


def load_rows():
    data = json.loads(ROWS_JSON.read_text())
    rows = {}
    for h, entry in data['rows'].items():
        rva = entry['rva'] if isinstance(entry, dict) else entry
        rows[int(h)] = int(rva, 16) if isinstance(rva, str) else int(rva)
    return rows


def patch_rows(path, rows):
    text = path.read_text()
    pat = re.compile(r'(\{\s*)(\d+)(\s*,\s*)0x[0-9A-Fa-f]+(\s*\})')
    missing = []

    def repl(m):
        h = int(m.group(2))
        if h not in rows:
            missing.append(h)
            return m.group(0)
        return f'{m.group(1)}{h}{m.group(3)}0x{rows[h]:X}{m.group(4)}'

    new = pat.sub(repl, text)
    if missing:
        raise SystemExit(f'{path}: no GOG row for hashes {sorted(set(missing))}')
    path.write_text(new)
    print(f'patched rows: {path} ({len(pat.findall(text))} rows)')


def patch_vault(path):
    text = path.read_text()
    for name, vals in CORE_POOLS.items():
        arr = ', '.join(f'0x{v:X}' for v in vals)
        pat = re.compile(r'(\{"' + re.escape(name) + r'",\s*[^,]+,\s*\{)[^}]*(\})')
        text2, n = pat.subn(lambda m: m.group(1) + arr + m.group(2), text)
        if n != 1:
            raise SystemExit(f'MacVault: expected one line for {name}, got {n}')
        text = text2
    path.write_text(text)
    print('patched MacVault expect arrays')


def patch_addresses(path):
    text = path.read_text()
    pat = re.compile(r'(constexpr uintptr_t ScriptBinderLoad = )0x[0-9A-Fa-f]+;')
    if not pat.search(text):
        raise SystemExit('MacAddresses: ScriptBinderLoad row not found')
    path.write_text(pat.sub(r'\g<1>0x420E77C;', text))
    print('patched MacAddresses ScriptBinderLoad')


def patch_shims(path):
    text = path.read_text()
    text = text.replace(
        'case 0x37CE05C: return "archivexl_mac_hook_chain_attach"; // TweakDB::LoadOptimized',
        'case 0x3418744: return "archivexl_mac_hook_chain_attach"; // TweakDB::LoadOptimized (GOG 2.5)')
    text = text.replace(
        'case 0xFFFCB8: return "codeware_mac_hook_chain_attach";  // PlayerSystem::OnPlayerMainObjectSpawned',
        'case 0x12B02F0: return "codeware_mac_hook_chain_attach";  // PlayerSystem::OnPlayerMainObjectSpawned (GOG 2.5)')
    path.write_text(text)
    print('patched MacShims shared target RVAs')


def generate_pools(path):
    if BIN is None or not BIN.is_file():
        raise SystemExit('CYBERPUNK_GOG_BIN must point to the GOG 2.5.0 Cyberpunk2077 executable for pool-table generation')
    d = BIN.read_bytes()
    methods = ['8AllocateEy', '15AllocateAlignedEyj', '10ReallocateERNS0_5BlockEy',
               '17ReallocateAlignedERNS0_5BlockEyj', '4FreeERNS0_5BlockE']
    pref = '__ZN3red6memory16PoolStorageProxyI'
    types = {}
    for i in range(GOG_NSYMS):
        strx, ntype, nsect, ndesc, nval = struct.unpack_from('<IBBHQ', d, GOG_SYMOFF + i * 16)
        if strx >= GOG_STRSIZE:
            continue
        start = GOG_STROFF + strx
        end = min(GOG_STROFF + GOG_STRSIZE, start + 300)
        e = d.find(b'\0', start, end)
        if e < 0:
            continue
        n = d[start:e].decode('utf-8', 'replace')
        if not n.startswith(pref):
            continue
        for m in methods:
            if n.endswith(m):
                t = n[len(pref):-len(m) - 1]
                types.setdefault(t, []).append(nval - GOG_IMAGE_BASE)
                break
    syms = [pref + t + 'E8AllocateEy' for t in types]
    p = subprocess.run(['c++filt'], input='\n'.join(syms), capture_output=True, text=True, check=True)
    lines = []
    seen = set()
    for t, dem in zip(types, p.stdout.splitlines()):
        m = re.search(r'PoolStorageProxy<(.*)>::Allocate', dem)
        if not m:
            continue
        bare = m.group(1).split('::')[-1].split('<')[0]
        if bare in seen:
            continue
        seen.add(bare)
        lines.append((bare, t))
    lines.sort()
    out = ['// Generated from the GOG 2.5.0 arm64 executable symbol table (exported red::memory::PoolStorageProxy methods).\n',
           '// Duplicate pool names: first entry kept.\n']
    for bare, t in lines:
        out.append(f'{{"{bare}", "{t}"}},\n')
    path.write_text(''.join(out))
    print(f'wrote MacPools.inc: {len(lines)} pools')


def patch_image_version(path):
    text = path.read_text()
    if 'if (shortVersion.empty())' in text:
        print('Image.cpp version fallback already present')
        return
    if '#include <fstream>' not in text:
        text = text.replace('#include <stdafx.h>\n\n#include <string>\n',
                            '#include <stdafx.h>\n\n#include <fstream>\n#include <iterator>\n#include <string>\n')
    anchor = '\n    unsigned major = 0, minor = 0, patch = 0;\n'
    if anchor not in text:
        raise SystemExit('Image.cpp: version parsing anchor not found')
    fallback = (
        '    if (shortVersion.empty())\n'
        '    {\n'
        '        // CyPort does not implement CFBundleGetValueForInfoDictionaryKey (it is resolved to a null stub).\n'
        '        // Fall back to the bundle\'s Info.plist next to the executable path obtained through dladdr.\n'
        '        const auto plistPath = CetMac::ExePath().parent_path().parent_path() / "Info.plist";\n'
        '        std::ifstream plist(plistPath, std::ios::binary);\n'
        '        if (plist)\n'
        '        {\n'
        '            const std::string text((std::istreambuf_iterator<char>(plist)), std::istreambuf_iterator<char>());\n'
        '            const auto key = text.find("<key>CFBundleShortVersionString</key>");\n'
        '            if (key != std::string::npos)\n'
        '            {\n'
        '                const auto start = text.find("<string>", key);\n'
        '                const auto end = start == std::string::npos ? std::string::npos : text.find("</string>", start + 8);\n'
        '                if (start != std::string::npos && end != std::string::npos)\n'
        '                    shortVersion = text.substr(start + 8, end - (start + 8));\n'
        '            }\n'
        '        }\n'
        '    }\n'
    )
    text = text.replace(anchor, fallback + anchor, 1)
    path.write_text(text)
    print('patched Image.cpp Info.plist version fallback')

def patch_cmake(path):
    text = path.read_text()
    if 'CET_GIT_TAG MATCHES' not in text:
        needle = 'string(REGEX MATCH "^v?([0-9]+)\\\\.([0-9]+)\\\\.([0-9]+)" _ver "${CET_GIT_TAG}")'
        if needle not in text:
            raise SystemExit('CMakeLists: version regex line not found')
        fallback = (
            'if(NOT CET_GIT_TAG MATCHES "^v?[0-9]+\\\\.[0-9]+\\\\.[0-9]+")\n'
            '    set(CET_GIT_TAG "v1.38.0")\n'
            '    set(CET_GIT_TAG_LONG "v1.38.0-0-g${CET_GIT_COMMIT}")\n'
            'endif()\n'
        )
        text = text.replace(needle, fallback + needle)
    marker_re = re.compile(r'set\(SDK_ROWS_MARKER "\s*\{\s*4201325776,\s*0x[0-9A-Fa-f]+\s*\},[^"]*"')
    text = marker_re.sub('set(SDK_ROWS_MARKER "        { 4201325776, 0x419AF7C },  // CGlobalFunction_ctor\\\\n"', text)
    text = text.replace('    "${HOMEBREW_PREFIX}/lib/libspdlog.a"\n', '')
    spdlog_inc = str((ROOT / 'spdlog/include').resolve())
    if spdlog_inc not in text and '"${HOMEBREW_PREFIX}/include"' in text:
        text = text.replace(
            '    "${HOMEBREW_PREFIX}/include"\n',
            f'    "{spdlog_inc}"\n    "${{HOMEBREW_PREFIX}}/include"\n')
    path.write_text(text)
    print('patched CMakeLists version fallback, row anchor, header-only spdlog include')


if __name__ == '__main__':
    rows = load_rows()
    patch_rows(SDK_RELOC, rows)
    patch_rows(CW_ROWS, rows)
    patch_rows(CET_ROWS, rows)
    patch_vault(CET / 'macos/MacVault.cpp')
    patch_addresses(CET / 'macos/MacAddresses.hpp')
    patch_shims(CET / 'macos/MacShims.cpp')
    patch_image_version(CET / 'src/Image.cpp')
    patch_cmake(CET / 'macos/CMakeLists.txt')
    generate_pools(CET / 'macos/MacPools.inc')
