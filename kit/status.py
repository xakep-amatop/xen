#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare the 32 working branches with a remote, without fetching or pushing."""
import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def refs(prefix):
    rows = git("for-each-ref", "--format=%(objectname) %(refname)", prefix)
    return {name[len(prefix):]: sha for sha, name in
            (line.split() for line in rows.splitlines()) if name.startswith(prefix)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--live", action="store_true", help="use git ls-remote, not cached refs")
    p.add_argument("--remote", default="origin", help="configured Git remote")
    p.add_argument("--upstream", help="also count non-merge patches unmatched by this local ref")
    args = p.parse_args()
    if args.remote not in git("remote").splitlines() or args.remote.startswith("-"):
        p.error("unknown remote")
    base = None
    if args.upstream:
        base = git("rev-parse", "--verify", "--end-of-options", args.upstream + "^{commit}")
    snapshot = {name: sha for sha, name in
                (line.split() for line in (ROOT / "tips.tsv").read_text().splitlines())}
    names = (ROOT / "branches.txt").read_text().splitlines()
    if list(snapshot) != names or len(names) != 32:
        p.error("branches.txt and tips.tsv must describe the same 32 branches")
    local = refs("refs/heads/")
    if args.live:
        rows = git("ls-remote", "--heads", args.remote)
        remote = {name[len("refs/heads/"):]: sha for sha, name in
                  (line.split() for line in rows.splitlines())}
    else:
        remote = refs(f"refs/remotes/{args.remote}/")
    print(args.remote, "(live)" if args.live else "(cached)")
    if base:
        print(f"PATCHES = unmatched / checked against {args.upstream} {base[:12]}")
    print(f"{'BRANCH':39} {'LOCAL':12} {'REMOTE':12} {'STATE':16} " +
          ("PATCHES" if base else ""))
    matched = 0
    for name in names + ["handoff/gic-its"]:
        a, b = local.get(name), remote.get(name)
        if not a:
            state = "no local branch"
        elif not b:
            state = "absent on remote" if args.live else "not cached"
        elif a == b:
            state = "same"
            matched += int(name in snapshot)
        else:
            state = "different"
        counts = ""
        if base and a and name in snapshot:
            lines = git("cherry", base, a).splitlines()
            counts = f"{sum(row.startswith('+') for row in lines)}/{len(lines)}"
        if name in snapshot and a and a != snapshot[name]:
            counts += " *"
        print(f"{name:39} {(a or '-')[:12]:12} {(b or '-')[:12]:12} {state:16} {counts}".rstrip())
    print(f"{matched}/{len(names)} working branches match. * local tip changed since snapshot.")


if __name__ == "__main__":
    main()
