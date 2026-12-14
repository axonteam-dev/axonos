#!/usr/bin/env bash
# Build an AxonOS-profile ET_REL module; never overwrite an existing output.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:?usage: build-core-module.sh OUTPUT.ko [core|autofs4]}"
MODE="${2:-core}"
case "$MODE" in
    core) ENTRY=core-module ;;
    autofs4) ENTRY=autofs4-module ;;
    *) echo "unknown module mode: $MODE" >&2; exit 1 ;;
esac
OUT="$(realpath -m "$OUT")"
mkdir -p "$(dirname "$OUT")"
[[ ! -e "$OUT" ]] || { echo "output exists: $OUT" >&2; exit 1; }
WORK="$(mktemp -d "$(dirname "$OUT")/.autofs-core.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
FLAGS=(-m64 -O2 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector
       -fno-pic -fno-pie -mno-red-zone -mcmodel=kernel -mgeneral-regs-only
       -fno-asynchronous-unwind-tables -DAUTOFS_PROTOCOL=1 "-I$ROOT/inc")
for source in fs/virt/autofs_proto.c fs/virt/autofs.c fs/virt/autofs_options.c \
              fs/virt/autofs_ioctl.c "tools/autofs-test/$ENTRY.c"; do
    obj="$WORK/$(basename "$source").o"
    gcc "${FLAGS[@]}" -c "$ROOT/$source" -o "$obj"
done
gcc -m64 -c "$ROOT/tools/autofs-test/$ENTRY.S" -o "$WORK/meta.o"
ld -r -z noexecstack -o "$WORK/module.ko" \
    "$WORK/meta.o" "$WORK/autofs_proto.c.o" "$WORK/autofs.c.o" \
    "$WORK/autofs_options.c.o" "$WORK/autofs_ioctl.c.o" "$WORK/$ENTRY.c.o"
# `ln` publishes atomically and refuses to replace an existing user file.
ln "$WORK/module.ko" "$OUT"
echo "Built $OUT"
