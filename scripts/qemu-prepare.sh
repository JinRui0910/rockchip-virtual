#!/usr/bin/env bash
# qemu-prepare.sh — apply patches/qemu/*.patch on top of the pinned upstream
# QEMU submodule working tree (v8.2.2).  Re-run after changing the patches;
# tracked files are reset and files added by a previous run are removed first
# (qemu/build is untouched / ignored).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
if [ ! -e qemu/.git ]; then
    echo "qemu/ is not a submodule checkout; run:" >&2
    echo "  git submodule update --init --depth 1 qemu" >&2
    exit 1
fi
git -C qemu checkout -- .
git -C qemu clean -fdq -- hw include
for p in "$root"/patches/qemu/*.patch; do
    echo "applying $(basename "$p")"
    git -C qemu apply "$p"
done
echo "QEMU patch series applied ($(git -C qemu rev-parse --short HEAD) + $(ls "$root"/patches/qemu/*.patch | wc -l) patches)"
