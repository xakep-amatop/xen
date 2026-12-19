#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compile selected Xen functions from Git with local C test doubles."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HERE = ROOT / "kit/native"
CASES = {
    "idbits": ("gic-vgic-espi-idbits", "vgic-v3.c", ["vgic_v3_domain_init"]),
    "classic": ("gic-vgic-init-unwind", "vgic.c",
                ["vgic_num_spi_lines", "init_vgic_espi", "vgic_num_alloc_irqs",
                 "domain_vgic_init", "domain_vgic_free"]),
    "new": ("gic-vgic-init-unwind", "vgic/vgic-init.c",
            ["domain_vgic_init", "domain_vgic_free"]),
    "mapc": ("7a951b5266", "vgic-v3-its.c", ["its_handle_mapc"]),
    "hint": ("gic-lpi-reuse-hint", "gic-v3-lpi.c", ["gicv3_free_host_lpi_block"]),
    "events": ("gic-its-event-limit", "gic-v3-its.c", ["gicv3_its_map_guest_device"]),
    "its_frame": ("gic-its-frame-revision", "gic-v3-its.c", ["gicv3_its_prepare_single_its"]),
}


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def function(rev, path, name):
    code = git("show", f"{rev}:xen/arch/arm/{path}")
    match = re.search(r"^\w[^;\n]*\b" + name + r"\([^;]*?^\{\n[\s\S]*?^\}", code, re.M)
    if not match:
        raise ValueError(f"Check fixture against {rev[:12]}: {path}, {name}")
    return match[0]


def run(case, ref):
    branch, path, functions = CASES[case]
    rev = git("rev-parse", "--verify", "--end-of-options", (ref or branch) + "^{commit}")
    code = "\n\n".join(function(rev, path, f) for f in functions)
    source, include, options = case, "production.inc", [[]]
    if case in ("classic", "new", "idbits"):
        include = "xen-functions.inc"
        if case == "idbits":
            options.append(["-DCONFIG_GICV3_ESPI"])
        else:
            source = "lifetime"
            if case == "classic":
                options = [["-DCLASSIC", "-DCONFIG_GICV3_ESPI"]]
    if case == "events":
        # The table size validation is embedded in a larger device mapping routine.
        start = code.index("return -EINVAL;", code.index("if ( host_devid >=")) + len("return -EINVAL;")
        end = code.index("/* check for already existing", start)
        code = ("static int event_check(const struct caps *hw_its, uint64_t nr_events)\n{\n"
                "    const bool valid = true;\n" + code[start:end] + "return 0;\n}")
    with tempfile.TemporaryDirectory(dir=ROOT / "out") as tmp:
        work = Path(tmp)
        (work / include).write_text(code + "\n")
        for opts in options:
            subprocess.run([os.getenv("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra",
                            "-Werror", "-Wno-unused-parameter", "-Wno-unused-function",
                            "-Wno-unused-variable", "-Wno-sign-compare", "-O2",
                            "-I", work, *opts, HERE / (source + ".c"), "-o", work / "test"],
                           cwd=work, check=True)
            subprocess.run([work / "test"], cwd=work, check=True)
            print("PASS", case, rev[:12], *opts, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", nargs="?", choices=CASES)
    parser.add_argument("--ref", help="override the revision of one test")
    args = parser.parse_args()
    if args.ref and not args.case:
        parser.error("select a case for --ref")
    (ROOT / "out").mkdir(exist_ok=True)
    for test in ([args.case] if args.case else CASES):
        run(test, args.ref)
