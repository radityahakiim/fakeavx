#!/bin/sh
# Long-run stress test of the translation (bench/fakeavx-stress.ts) in the
# Penryn VM. The kernels are built on the host (with the same Bun), then Bun
# and bench/ are copied into the VM, which runs the test as root (dmesg is
# watched too). Arguments go to the stress test.
#
#   KERNEL=bzImage QEMU=qemu-system-x86_64 BUN=/path/to/bun [CPU=core2duo] [ACCEL=kvm] \
#       ./stress.sh -v --duration 30m
#
# Use Bun's baseline build: the other one targets Haswell throughout.
# Under TCG the VM is slow (each trap costs tens of microseconds), so the
# test does far fewer calls than on a real Core 2; under KVM POPCNT and
# SSE4.2 run natively and only AVX traps.
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$here/../..
: "${BUN:?set BUN to a bun executable (the baseline build)}"
"$BUN" "$top/bench/fakeavx-stress.ts" --build-only
# Bun checks CPUID for SSE4.2 before its first trap: register its cpuid
# sites up front, as "fakeavx-cpuid add" (or an earlier run) does on the T61
sites=$(mktemp)
trap 'rm -f "$sites"' EXIT
"$top/tools/fakeavx-cpuid" scan "$BUN" > "$sites"
EXTRA="$top/bench" SITES="$sites" "$here/run-app.sh" "$BUN" "/app /tmp/bench/fakeavx-stress.ts $*"
