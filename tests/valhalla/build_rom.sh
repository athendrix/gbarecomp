#!/usr/bin/env bash
# Build the pattern homebrew ROM and its gba_recompile config.
# usage: build_rom.sh OUTDIR [NAME]   -> OUTDIR/NAME.gba, OUTDIR/NAME.toml  (NAME: pattern (default) or features)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; OUT="${1:?outdir}"; NAME="${2:-pattern}"; mkdir -p "$OUT"
CC=arm-none-eabi-gcc
$CC -mcpu=arm7tdmi -mthumb -mthumb-interwork -Os -fno-jump-tables -ffreestanding -nostdlib -fno-pic -c "$HERE/$NAME.c" -o "$OUT/$NAME.o"
$CC -mcpu=arm7tdmi -c "$HERE/crt0.S" -o "$OUT/crt0.o"
arm-none-eabi-ld -T "$HERE/gba.ld" "$OUT/crt0.o" "$OUT/$NAME.o" -o "$OUT/$NAME.elf"
arm-none-eabi-objcopy -O binary "$OUT/$NAME.elf" "$OUT/$NAME.gba"
SIZE=$(stat -c %s "$OUT/$NAME.gba"); SHA=$(sha1sum "$OUT/$NAME.gba" | cut -d' ' -f1)
sym() { arm-none-eabi-nm "$OUT/$NAME.elf" | awk -v n="$1" '$3==n{print $1}'; }
{
echo "[program]"; echo "entry_pc = 0x08000000"; echo "load_address = 0x08000000"; echo "size = $SIZE"
echo "static_resume_all = true"; echo; echo "[identity]"; echo "sha1 = \"$SHA\""; echo
# Header bytes 0x04..0xBF are data, not code.
echo "[[data_range]]"; echo "start = 0x08000004"; echo "end = 0x080000C0"; echo
for f in main:thumb irq_handler:arm; do
  n=${f%%:*}; m=${f##*:}; a=$(sym $n); echo "[[extra_func]]"; echo "addr = 0x$a"; echo "mode = \"$m\""; echo "name = \"$n\""; echo
done
} > "$OUT/$NAME.toml"
