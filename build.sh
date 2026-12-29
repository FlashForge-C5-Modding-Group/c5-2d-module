#!/bin/bash
# Build c5_2d.ko for the FlashForge Creator 5's stock kernel. See README.md.
#
#   ./build.sh KERNEL_SRC TOOLCHAIN_DIR
#
# KERNEL_SRC     kernel/kernel-5.10 of Ingenic's X2600 SDK (Linux 5.10.186)
# TOOLCHAIN_DIR  mips-xburst2-linux-toolchain-r6.0.0 (contains bin/)
#
# Output: dist/c5_2d.ko, dist/c5_2d_test, dist/gpu_demo(.sh), dist/SHA256SUMS
set -euo pipefail

KSRC=$(realpath "${1:?kernel source dir}")
TC=$(realpath "${2:?toolchain dir}")
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-$HERE/out}
DIST=$HERE/dist
DEFCONFIG=x2600_module_base_linux_mmc0_defconfig
VERMAGIC="5.10.186+ SMP preempt mod_unload MIPS32_R5 32BIT "

die() { echo "build: $*" >&2; exit 1; }

grep -q '^SUBLEVEL = 186$' "$KSRC/Makefile" || die "$KSRC is not Linux 5.10.186"
[ -x "$TC/bin/mips-xburst2-linux-gnu-gcc" ] || die "no mips-xburst2-linux-gnu-gcc in $TC/bin"

export PATH=$TC/bin:$PATH ARCH=mips CROSS_COMPILE=mips-xburst2-linux-gnu-
JOBS=${JOBS:-$(nproc)}
mkdir -p "$OUT/kernel" "$OUT/module" "$DIST"

# The kernel's own configuration, as in c5-usb-serial-modules
if [ ! -f "$OUT/kernel/scripts/module.lds" ]; then
    make -C "$KSRC" O="$OUT/kernel" $DEFCONFIG >/dev/null
    "$KSRC/scripts/kconfig/merge_config.sh" -m -O "$OUT/kernel" "$OUT/kernel/.config" "$HERE/stock.fragment" >/dev/null
    make -C "$KSRC" O="$OUT/kernel" olddefconfig >/dev/null
    # without a tool for signing certificates, which needs OpenSSL and isn't used
    make -C "$KSRC" O="$OUT/kernel" -j"$JOBS" CONFIG_SYSTEM_TRUSTED_KEYRING= modules_prepare >/dev/null
fi

cp "$HERE"/Kbuild "$HERE"/*.[ch] "$OUT/module/"
make -C "$KSRC" O="$OUT/kernel" M="$OUT/module" KBUILD_MODPOST_WARN=1 modules 2>&1 |
    grep -vE 'undefined!$|Module.symvers|may not have|modpost will'

"${CROSS_COMPILE}objcopy" -O binary -j .modinfo "$OUT/module/c5_2d.ko" "$OUT/modinfo.bin"
got=$(tr '\0' '\n' < "$OUT/modinfo.bin" | sed -n 's/^vermagic=//p')
[ "$got" = "$VERMAGIC" ] || die "vermagic '$got', want '$VERMAGIC'"

# static: it runs whatever C library the firmware has
"${CROSS_COMPILE}gcc" -O2 -Wall -Wextra -static -s -o "$DIST/c5_2d_test" "$HERE/c5_2d_test.c" -lm
"${CROSS_COMPILE}gcc" -O3 -march=xburst2 -Wall -Wextra -static -s -o "$DIST/gpu_demo" "$HERE/demo/gpu_demo.c" -lm
cp "$HERE/demo/gpu_demo.sh" "$DIST/"
"${CROSS_COMPILE}objcopy" --strip-debug "$OUT/module/c5_2d.ko" "$DIST/c5_2d.ko"
(cd "$DIST" && sha256sum c5_2d.ko c5_2d_test | tee SHA256SUMS)
