#!/usr/bin/env bash
# GPU-vs-CPU PPU check on the original CC0 homebrews (needs a Vulkan/GL adapter; Mesa lavapipe is fine).
#   tests/valhalla/gpu_verify.sh WORKDIR [FRAMES]
# Builds the CPU and GPU variants of pattern + features, compares screenshots, and runs the in-guest
# verify build (VH_GPU=verify: CPU composes too; the final frame is white wherever any rendered frame
# ever differed, so an all-black result means pixel-identical).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"; ROOT="$HERE/../.."; W="$(mkdir -p "${1:?workdir}" && cd "$1" && pwd)"; N="${2:-900}"
export VALHALLA="${VALHALLA:-/home/user/valhalla/target/release/valhalla}"; V="$VALHALLA"
if [ ! -x "$W/native/gba_recompile" ]; then
  cmake -S "$ROOT" -B "$W/native" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
  ninja -C "$W/native" gba_recompile
fi
for g in pattern features; do
  "$HERE/build_rom.sh" "$W/rom" "$g"
  "$W/native/gba_recompile" --rom "$W/rom/$g.gba" --entry 0x08000000 --config "$W/rom/$g.toml" --out "$W/gen_$g"
done
"$ROOT/platform/valhalla/build.sh" "$W/gen_pattern" "$W/cpu_pattern"          # needs one build per ROM (generated code differs)
"$ROOT/platform/valhalla/build.sh" "$W/gen_features" "$W/cpu_features"
VH_GPU=1 "$ROOT/platform/valhalla/build.sh" "$W/gen_pattern" "$W/gpu_pattern"
VH_GPU=1 "$ROOT/platform/valhalla/build.sh" "$W/gen_features" "$W/gpu_features"
VH_GPU=verify "$ROOT/platform/valhalla/build.sh" "$W/gen_features" "$W/ver_features"
for g in pattern features; do
  "$ROOT/platform/valhalla/pack.sh" "$W/cpu_$g/main.wasm" "$W/rom/$g.gba" "$W/cpu_$g.hall"
  MANIFEST="$ROOT/platform/valhalla/manifest_gpu.toml" "$ROOT/platform/valhalla/pack.sh" "$W/gpu_$g/main.wasm" "$W/rom/$g.gba" "$W/gpu_$g.hall"
  for f in 1 10 100 300; do
    "$V" run "$W/cpu_$g.hall" --frames $f --screenshot "$W/cpu_${g}_$f.png" >/dev/null 2>&1
    "$V" run "$W/gpu_$g.hall" --frames $f --screenshot "$W/gpu_${g}_$f.png" >/dev/null 2>&1
    cmp "$W/cpu_${g}_$f.png" "$W/gpu_${g}_$f.png" && echo "OK   $g frame $f identical"
  done
done
MANIFEST="$ROOT/platform/valhalla/manifest_gpu.toml" "$ROOT/platform/valhalla/pack.sh" "$W/ver_features/main.wasm" "$W/rom/features.gba" "$W/ver_features.hall"
"$V" run "$W/ver_features.hall" --frames "$N" --hashes /dev/null --screenshot "$W/ver.png" >/dev/null 2>&1
python3 -I - "$W/ver.png" <<'PY'
import sys,zlib,struct
d=open(sys.argv[1],'rb').read(); p=8; idat=b''
while p<len(d):
    n,t=struct.unpack('>I4s',d[p:p+8]); c=d[p+8:p+8+n]
    if t==b'IHDR': w,h,bd,ct=struct.unpack('>IIBB',c[:10])
    if t==b'IDAT': idat+=c
    p+=12+n
raw=zlib.decompress(idat); bpp={2:3,6:4}[ct]; stride=w*bpp; prev=bytearray(stride); bad=0; o=0
for y in range(h):
    f=raw[o]; row=bytearray(raw[o+1:o+1+stride]); o+=1+stride
    for i in range(stride):
        a=row[i-bpp] if i>=bpp else 0; b=prev[i]; c=prev[i-bpp] if i>=bpp else 0
        if f==1: row[i]=(row[i]+a)&255
        elif f==2: row[i]=(row[i]+b)&255
        elif f==3: row[i]=(row[i]+((a+b)>>1))&255
        elif f==4:
            pa=abs(b-c); pb=abs(a-c); pc=abs(a+b-2*c); row[i]=(row[i]+(a if pa<=pb and pa<=pc else b if pb<=pc else c))&255
    bad+=sum(1 for i in range(stride) if row[i] and i%bpp<3); prev=row
print("OK   verify: GPU == CPU over all frames" if bad==0 else f"FAIL verify: {bad} differing channel bytes")
sys.exit(1 if bad else 0)
PY
