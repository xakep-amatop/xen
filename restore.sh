#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# From a fresh clone on handoff/gic-its, create only missing local branches.
set -euo pipefail
cd "$(dirname "$0")"
remote=${1:-origin}
cmp <(cut -f2 tips.tsv) branches.txt
[[ $(wc -l < branches.txt) == 32 ]]
updates=()
while IFS=$'\t' read -r expected name; do
    git check-ref-format "refs/heads/$name"
    ref="refs/remotes/$remote/$name"
    if ! tip=$(git rev-parse -q --verify "$ref^{commit}"); then
        echo "Missing $ref. Fetch all branches first." >&2
        exit 1
    fi
    if [[ $tip != "$expected" ]]; then
        echo "$name differs from the snapshot. Using $ref at $tip" >&2
    fi
    if git show-ref --verify --quiet "refs/heads/$name"; then
        echo "Keeping local $name"
    else
        updates+=("create refs/heads/$name $tip")
    fi
done < tips.tsv
if (( ${#updates[@]} )); then
    printf '%s\n' "${updates[@]}" | git update-ref --stdin
fi
printf 'Created %d local branches. No existing branches changed.\n' "${#updates[@]}"
