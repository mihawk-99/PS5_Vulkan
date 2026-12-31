#!/usr/bin/env bash
# PS5_Vulkan - link/stage recipe for titles that use runtime/qssr.
# Copyright (C) 2026 Mihawk-99
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Sourced by a title's link-title.sh after its cc()/tool/sdk variables exist:
#
#   source "$vulkan/tools/qssr-link.sh"
#   qssr_link_prepare "$work/link" "$vulkan" "$sdk" "$tool" "$psml_prx" || exit
#
# errexit is off inside a function called that way, so every step that fails
# returns by itself (tests/test_qssr_link.py).
#
# qssr_link_prepare verifies the shipped base-PS5 QSSR PRX identity, builds
# the libScePsmlMfsr2b provider stub (SONAME /app0/psml/libScePsmlMfsr2b.prx),
# stages a title-local normalized FSELF copy for this fake-signed loader, and
# sets these arrays for the caller's link/null-import/tool-link commands:
#
#   QSSR_LINK_INPUTS     provider stub passed to prospero-lld
#   QSSR_TOOL_ARGS       --stub provider arguments for ps5-native-tool link
#   QSSR_NULL_LIBRARIES  provider stub scanned for null-import checks
#   QSSR_STAGED_FSELF    normalized FSELF to copy to <app>/psml/
#   QSSR_STAGING_SHA / QSSR_FSELF_SHA
#
# Never modifies the shipped raw PRX.

qssr_link_prepare() {
    local work=$1 vulkan=$2 sdk=$3 tool=$4 psml_prx=$5
    local expected=757ae2046fde3104548289a7908ec3b94a20eecff12a20fe2ea016bae84be75b
    local source="$vulkan/runtime/qssr/libScePsmlMfsr2b_link_stub.c"
    QSSR_LINK_INPUTS=()
    QSSR_TOOL_ARGS=()
    QSSR_NULL_LIBRARIES=()
    QSSR_STAGED_FSELF=
    QSSR_STAGING_SHA=
    QSSR_FSELF_SHA=
    [[ -f $source ]] || { echo "missing QSSR link stub: $source" >&2; return 2; }
    [[ -f $psml_prx ]] || { echo "missing shipped QSSR PRX: $psml_prx (set PSML_PRX)" >&2; return 2; }
    echo "$expected  $psml_prx" | sha256sum --check --strict --quiet || {
        echo "not the QSSR PRX this recipe is for: $psml_prx" >&2
        return 2
    }
    mkdir -p "$work/stubs" || return
    local stub_obj="$work/qssr_link_stub.o"
    local stub_so="$work/stubs/libScePsmlMfsr2b.so"
    cc -std=c11 -O2 -fPIC -c "$source" -o "$stub_obj" || return
    "$sdk/bin/prospero-lld" --shared -soname "/app0/psml/libScePsmlMfsr2b.prx" \
        -o "$stub_so" "$stub_obj" || return

    # Title-local staging copy only (never the shipped artifact): raw game dump
    # is wrapped as a plaintext FSELF, with dynlibdata version words normalized
    # to this fake-signed title loader's values (runtime/libc.prx pair).
    local staging_raw="$work/libScePsmlMfsr2b.staging-raw.prx"
    local fself="$work/libScePsmlMfsr2b.prx"
    python3 - "$psml_prx" "$staging_raw" <<'PY' || return
import struct
import sys
from pathlib import Path
source, destination = map(Path, sys.argv[1:3])
data = bytearray(source.read_bytes())
if data[:4] != b"\x7fELF":
    raise SystemExit("Psml staging source is not an ELF/PRX")
phoff = struct.unpack_from("<Q", data, 0x20)[0]
phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
dynoff = None
for index in range(phnum):
    p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, _memsz, _align = (
        struct.unpack_from("<IIQQQQQQ", data, phoff + index * phentsize)
    )
    if p_type == 0x61000002:
        dynoff = p_offset
        if p_filesz < 0x20:
            raise SystemExit("Psml dynlibdata is shorter than expected")
        break
if dynoff is None:
    raise SystemExit("Psml has no PT_DYNLIBDATA record to normalize")
version_words = struct.unpack_from("<II", data, dynoff + 0x10)
expected = (0x13590001, 0x13000062)
if version_words != expected:
    raise SystemExit(
        f"unexpected Psml dynlibdata version words {version_words!r}; expected {expected!r}"
    )
struct.pack_into("<II", data, dynoff + 0x10, 0x08050001, 0x02000009)
destination.write_bytes(data)
print(
    f"==> Psml staging: dynlibdata@{dynoff:#x}+0x10 "
    f"{expected[0]:#010x}/{expected[1]:#010x} -> 0x08050001/0x02000009"
)
PY
    echo "$expected  $psml_prx" | sha256sum --check --strict --quiet || return
    "$tool" self --sign --in "$staging_raw" --out "$fself" || return
    local extracted="$work/libScePsmlMfsr2b.extracted.prx"
    "$tool" self --extract --file "$fself" --out "$extracted" || return
    cmp --silent "$extracted" "$staging_raw" || {
        echo "the signed QSSR PRX does not hold what was signed: $fself" >&2
        return 1
    }
    rm -f "$extracted"
    QSSR_STAGING_SHA=$(sha256sum "$staging_raw" | awk '{print $1}') || return
    QSSR_FSELF_SHA=$(sha256sum "$fself" | awk '{print $1}') || return
    QSSR_LINK_INPUTS=("$stub_so")
    QSSR_TOOL_ARGS=(--stub "$stub_so")
    QSSR_NULL_LIBRARIES=("$stub_so")
    QSSR_STAGED_FSELF=$fself
    echo "$QSSR_STAGING_SHA  $staging_raw"
    echo "$QSSR_FSELF_SHA  $fself"
}
