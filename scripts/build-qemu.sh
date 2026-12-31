#!/bin/sh
# Add the di5655 device to a QEMU 11.2 source tree and build it.
# Usage: scripts/build-qemu.sh /path/to/qemu-11.2.0
set -eu
top=$(cd "$(dirname "$0")/.." && pwd)
src=$(cd "${1:?usage: $0 QEMU_SOURCE_DIR}" && pwd)

cp "$top/qemu-device/di5655.c" "$top/driver/di5655_regs.h" "$src/hw/char/"
grep -q CONFIG_DI5655 "$src/hw/char/meson.build" ||
	echo "system_ss.add(when: 'CONFIG_DI5655', if_true: files('di5655.c'))" \
		>> "$src/hw/char/meson.build"
grep -q '^config DI5655' "$src/hw/char/Kconfig" ||
	printf '\nconfig DI5655\n    bool\n    default y if PCI_DEVICES\n    depends on PCI\n' \
		>> "$src/hw/char/Kconfig"

mkdir -p "$src/build"
cd "$src/build"
[ -f build.ninja ] || ../configure --target-list=x86_64-softmmu \
	--without-default-features --enable-kvm --enable-tcg --disable-docs
ninja qemu-system-x86_64
echo "Built: $src/build/qemu-system-x86_64"
