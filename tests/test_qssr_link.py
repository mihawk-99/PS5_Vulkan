#!/usr/bin/env python3
# PS5_Vulkan - The QSSR link recipe (tools/qssr-link.sh) without a console.
# Copyright (C) 2026 Mihawk-99
# SPDX-License-Identifier: GPL-3.0-or-later
#
# A title's link script sources the recipe and calls it with `|| exit`, which
# turns errexit off inside it: every step that fails has to end it by itself.
# The module is Sony's and not here, so a made-up one stands in for it, and
# sha256sum answers for it where the test is about what comes after the check.

import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
SHIPPED = (0x13590001, 0x13000062)
STAGED = (0x08050001, 0x02000009)
VERSIONS_AT = 0x100 + 0x10

CALLER = """set -euo pipefail
cc() { while (($#)); do [[ $1 != -o ]] || : > "$2"; shift; done; }
source "$ROOT/tools/qssr-link.sh"
qssr_link_prepare "$PWD/work" "$ROOT" "$PWD/sdk" "$PWD/tool" "$PWD/module.prx" || exit $?
printf 'inputs %s\\n' "${QSSR_LINK_INPUTS[@]}"
printf 'tool %s\\n' "${QSSR_TOOL_ARGS[@]}"
printf 'null %s\\n' "${QSSR_NULL_LIBRARIES[@]}"
printf 'staged %s\\n' "$QSSR_STAGED_FSELF"
"""
LINKER = """#!/usr/bin/env bash
while (($#)); do [[ $1 != -o ]] || : > "$2"; shift; done
"""
# Signing wraps a file and extracting unwraps it: here both are a copy
TOOL = """#!/usr/bin/env bash
set -e
[[ ${FAIL_TOOL:-} != "$2" ]] || exit 3
while (($#)); do
    case $1 in --in | --file) from=$2 ;; --out) to=$2 ;; esac
    shift
done
cp "$from" "$to"
[[ -z ${DAMAGE:-} || $to != *extracted* ]] || printf x >> "$to"
"""
ACCEPT = """#!/usr/bin/env bash
if [[ ${1:-} == --check ]]; then cat > /dev/null; exit 0; fi
exec "$REAL_SHA256SUM" "$@"
"""


def module(versions=SHIPPED, kind=0x61000002):
    """An ELF header, one PT_DYNLIBDATA record and the version words in it."""
    data = bytearray(0x200)
    data[:4] = b"\x7fELF"
    struct.pack_into("<Q", data, 0x20, 0x40)
    struct.pack_into("<HH", data, 0x36, 0x38, 1)
    struct.pack_into("<IIQQQQQQ", data, 0x40, kind, 4, 0x100, 0, 0, 0x40, 0x40, 8)
    struct.pack_into("<II", data, VERSIONS_AT, *versions)
    return bytes(data)


class QssrLinkTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.dir = Path(directory.name)
        self.script("sdk/bin/prospero-lld", LINKER)
        self.script("tool", TOOL)

    def script(self, name, text):
        path = self.dir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        path.chmod(0o755)

    def prepare(self, data, accept=True, **values):
        (self.dir / "module.prx").write_bytes(data)
        environment = dict(os.environ, ROOT=str(ROOT), **values)
        if accept:
            environment["REAL_SHA256SUM"] = subprocess.check_output(
                ["bash", "-c", "type -P sha256sum"], text=True).strip()
            self.script("bin/sha256sum", ACCEPT)
            environment["PATH"] = f"{self.dir / 'bin'}:{environment['PATH']}"
        result = subprocess.run(["bash", "-c", CALLER], cwd=self.dir, env=environment,
                                check=False, capture_output=True, text=True)
        self.assertEqual((self.dir / "module.prx").read_bytes(), data, "the module itself was changed")
        return result

    def refused(self, result):
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("staged ", result.stdout)

    def test_the_module_is_staged_with_the_title_s_version_words(self):
        result = self.prepare(module())
        self.assertEqual(result.returncode, 0, result.stderr)
        work = self.dir / "work"
        stub, staged = work / "stubs/libScePsmlMfsr2b.so", work / "libScePsmlMfsr2b.prx"
        for line in (f"inputs {stub}", "tool --stub", f"tool {stub}", f"null {stub}", f"staged {staged}"):
            self.assertIn(line, result.stdout.splitlines())
        self.assertEqual(staged.read_bytes(), module(STAGED))

    def test_another_module_is_refused_before_anything_is_made(self):
        self.refused(self.prepare(module(), accept=False))
        self.assertFalse((self.dir / "work").exists())

    def test_a_missing_module_is_refused(self):
        (self.dir / "module.prx").unlink(missing_ok=True)
        environment = dict(os.environ, ROOT=str(ROOT))
        result = subprocess.run(["bash", "-c", CALLER], cwd=self.dir, env=environment,
                                check=False, capture_output=True, text=True)
        self.refused(result)
        self.assertIn("PSML_PRX", result.stderr)

    def test_other_version_words_or_no_record_are_refused(self):
        for data in (module((1, 2)), module(kind=1), b"not an ELF" * 60):
            with self.subTest(data[:8]):
                self.refused(self.prepare(data))

    def test_a_step_that_fails_ends_it(self):
        for values in ({"FAIL_TOOL": "--sign"}, {"FAIL_TOOL": "--extract"}, {"DAMAGE": "1"}):
            with self.subTest(values):
                self.refused(self.prepare(module(), **values))
        self.script("sdk/bin/prospero-lld", "#!/usr/bin/env bash\nexit 3\n")
        self.refused(self.prepare(module()))


if __name__ == "__main__":
    unittest.main()
