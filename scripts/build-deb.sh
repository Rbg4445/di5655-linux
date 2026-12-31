#!/bin/sh
# Build the DKMS package: scripts/build-deb.sh [OUTPUT_DIR]
# The version comes from MODULE_VERSION in the driver.
set -eu
umask 022
top=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$top}
ver=$(sed -n 's/^MODULE_VERSION("\(.*\)");/\1/p' "$top/driver/di5655_main.c")
[ -n "$ver" ]

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
pkg=$tmp/pkg
src=$pkg/usr/src/di5655-$ver
doc=$pkg/usr/share/doc/di5655-dkms
mkdir -p "$pkg/DEBIAN" "$src" "$doc"
cp "$top"/driver/*.[ch] "$top/driver/Makefile" "$src/"
cp "$top/README.md" "$doc/"
cat > "$doc/copyright" <<EOF
Source: https://github.com/Rbg4445/di5655-linux
License: GPL-2.0-or-later
 On Debian and Ubuntu the full text is in /usr/share/common-licenses/GPL-2.
EOF

# make runs in the kernel tree: DKMS sets KERNELRELEASE, which would make
# driver/Makefile believe that kbuild is already reading it.
cat > "$src/dkms.conf" <<EOF
PACKAGE_NAME="di5655"
PACKAGE_VERSION="$ver"
BUILT_MODULE_NAME[0]="di5655"
DEST_MODULE_LOCATION[0]="/updates/dkms"
MAKE[0]="make -C \${kernel_source_dir} M=\${dkms_tree}/di5655/$ver/build modules"
CLEAN="make -C \${kernel_source_dir} M=\${dkms_tree}/di5655/$ver/build clean"
BUILD_EXCLUSIVE_KERNEL="^(6\.([6-9]|[1-9][0-9])|[7-9]|[1-9][0-9])[.]"
AUTOINSTALL="yes"
EOF

cat > "$pkg/DEBIAN/control" <<EOF
Package: di5655-dkms
Version: $ver
Architecture: all
Maintainer: Rbg4445 <Rbg4445@users.noreply.github.com>
Section: kernel
Priority: optional
Depends: dkms (>= 3.0)
Recommends: linux-headers-generic
Homepage: https://github.com/Rbg4445/di5655-linux
Description: Creative Modem Blaster DI5655 driver (DKMS source)
 Skeleton driver for the ESS ES2898 based PCI modem. It works as a modem with
 the virtual card for QEMU only: a real card can be tested, but not used yet.
EOF
cat > "$pkg/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
if [ "\$1" = configure ]; then
	/usr/lib/dkms/common.postinst di5655 $ver "" "\$2"
fi
EOF
cat > "$pkg/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
case "\$1" in
remove|upgrade|deconfigure)
	if [ -n "\$(dkms status -m di5655 -v $ver)" ]; then
		dkms remove -m di5655 -v $ver --all
	fi;;
esac
EOF
chmod 755 "$pkg/DEBIAN/postinst" "$pkg/DEBIAN/prerm"

deb=$out/di5655-dkms_${ver}_all.deb
dpkg-deb --root-owner-group -Zxz --build "$pkg" "$deb"
