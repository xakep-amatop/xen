#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Try the small series in a disposable index. No checkout or rebase."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIRST = ["gic-vgic-clear-queued-edge", "gic-vgic-init-unwind", "@7a951b5266",
         "gic-vgicv2-private-active", "gic-vgicv2-ppi-disable"]
REVIEW = ["gic-its-event-limit", "gic-vits-mmio", "gic-lpi-reuse-hint",
          "gic-vgic-espi-idbits", "gic-vits-enable-cmdq"]


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def resolve(ref):
    return git("rev-parse", "--verify", "--end-of-options", ref + "^{commit}")


def sequence(base, ref):
    if ref.startswith("@"):
        return [resolve(ref[1:])]
    rev = resolve(ref)
    if git("rev-list", "--merges", "--max-count=1", base + ".." + rev):
        raise SystemExit(f"{ref} has merges. Select only the intended commits using @SHA.")
    # Skip equivalent patches already in the target, including CLEAR and INV.
    pending = {row[2:] for row in git("cherry", base, rev).splitlines() if row.startswith("+ ")}
    return [c for c in git("rev-list", "--reverse", base + ".." + rev).splitlines()
            if c in pending]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--base", default="4d908c5ec815")
    p.add_argument("--three-way", action="store_true")
    p.add_argument("refs", nargs="*", help="branches or @SHA in application order")
    args = p.parse_args()
    base = resolve(args.base)
    if not args.refs:
        print("Default: first five submissions plus five reviewed branches, both orders.")
    attempts = [args.refs] if args.refs else [FIRST + REVIEW, REVIEW + FIRST]
    patches = {ref: sequence(base, ref) for ref in dict.fromkeys(sum(attempts, []))}
    objects = git("rev-parse", "--path-format=absolute", "--git-path", "objects")
    print("Base", base, flush=True)
    for order in attempts:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ, GIT_INDEX_FILE=tmp + "/index",
                       GIT_OBJECT_DIRECTORY=tmp, GIT_ALTERNATE_OBJECT_DIRECTORIES=objects)
            subprocess.run(["git", "read-tree", base], cwd=ROOT, env=env, check=True)
            for ref in order:
                print(ref, " ".join(c[:12] for c in patches[ref]) or "(already covered)", flush=True)
                for commit in patches[ref]:
                    diff = subprocess.check_output(["git", "diff", "--binary", "--no-ext-diff",
                                                    commit + "^", commit], cwd=ROOT)
                    cmd = ["git", "apply", "--cached"]
                    if args.three_way:
                        cmd.append("--3way")
                    result = subprocess.run(cmd, input=diff, cwd=ROOT, env=env)
                    if result.returncode:
                        raise SystemExit(f"FAIL {ref} at {commit[:12]}")
            print("PASS", sum(len(patches[r]) for r in order), "commits applied", flush=True)


if __name__ == "__main__":
    main()
