#!/bin/sh
# Boot a kernel in QEMU with the virtual card and test the driver.
# Usage: QEMU=... KERNEL=... scripts/run-test.sh [path/to/di5655.ko]
# KERNEL must be the version the module was built for. The pppd scenario also
# needs pppd, chat and that kernel's modules (below MODROOT, default /); it is
# skipped with a message when they are missing, or fails with NEED_PPP=1.
set -eu
top=$(cd "$(dirname "$0")/.." && pwd)
ko=${1:-$top/driver/di5655.ko}
QEMU=${QEMU:-qemu-system-x86_64}
KERNEL=${KERNEL:-/boot/vmlinuz-$(uname -r)}
BUSYBOX=${BUSYBOX:-$(command -v busybox)}
MODROOT=${MODROOT:-/}
accel=tcg; [ -w /dev/kvm ] && accel=kvm
PATH=$PATH:/usr/sbin:/sbin

tmp=$(mktemp -d)
exchanges=
trap 'kill $exchanges 2>/dev/null || true; rm -rf "$tmp"' EXIT
root=$tmp/root
for dir in bin proc sys dev tmp modules etc/ppp run var; do
	mkdir -p "$root/$dir"
done
ln -s /run "$root/var/run"

# Copy a program together with the shared libraries it needs, if any.
copy_bin() {
	cp -L "$1" "$root/bin/$2"
	for lib in $(ldd "$1" 2>/dev/null | grep -o '/[^ ]*' || true); do
		mkdir -p "$root$(dirname "$lib")"
		cp -L "$lib" "$root$lib"
	done
}
copy_bin "$BUSYBOX" busybox
# Some distributions ship a cut-down busybox: take missing tools from the host.
for t in mount insmod rmmod stty timeout head cmp cat cut tail grep dmesg tr \
	 sed sleep md5sum nc pidof ping wc poweroff; do
	"$BUSYBOX" --list | grep -qx "$t" || copy_bin "$(command -v "$t")" "$t"
done
cp "$ko" "$root/di5655.ko"
install -m 755 "$top/scripts/guest-init.sh" "$root/init"
head -c 300000 /dev/urandom > "$root/payload"

# pppd and the kernel modules it needs, in load order
ppp=yes
kver=$(modinfo -F vermagic "$ko" | cut -d' ' -f1)
if command -v pppd > /dev/null && command -v chat > /dev/null &&
   modprobe -d "$MODROOT" -S "$kver" --show-depends ppp_async > "$tmp/deps" 2>/dev/null; then
	copy_bin "$(command -v pppd)" pppd
	copy_bin "$(command -v chat)" chat
	: > "$root/etc/ppp/options"
	# pppd 2.5 exits unless OpenSSL can load its legacy provider
	crypto=$(ldd "$(command -v pppd)" | grep -o '/[^ ]*libcrypto[^ ]*' || true)
	legacy=${crypto%/*}/ossl-modules/legacy.so
	if [ -n "$crypto" ] && [ -f "$legacy" ]; then
		mkdir -p "$root${legacy%/*}"
		cp -L "$legacy" "$root$legacy"
	fi
	n=10
	while read -r kind file _; do
		[ "$kind" = insmod ] || continue	# "builtin NAME"
		out=$root/modules/$n-$(basename "$file" | sed 's/\.ko.*/.ko/')
		case $file in
		*.zst) zstd -qdc "$file" > "$out";;
		*.xz)  xz -dc "$file" > "$out";;
		*.gz)  gzip -dc "$file" > "$out";;
		*)     cp "$file" "$out";;
		esac
		n=$((n+1))
	done < "$tmp/deps"
else
	ppp=no
fi
(cd "$root" && find . | cpio -o -H newc --quiet) > "$tmp/initrd"

boot() {	# SCENARIO QEMU_ARGS...
	log=$tmp/$1.log; test=$1; shift
	timeout 150 "$QEMU" -accel $accel -cpu max -m 512 -nographic -no-reboot \
		-nic none -kernel "$KERNEL" -initrd "$tmp/initrd" \
		-append "console=ttyS0 quiet panic=-1 di_test=$test" "$@" \
		< /dev/null > "$log" 2>&1 || true
}
exchange() {	# NAME ARGS...
	name=$1; shift
	python3 "$top/scripts/exchange.py" "$@" > "$tmp/$name.log" 2>&1 &
	exchanges="$exchanges $!"
	n=0; until grep -q ready "$tmp/$name.log"; do
		n=$((n+1)); [ $n -lt 50 ] || { cat "$tmp/$name.log"; exit 1; }
		sleep 0.1; done
}
modem() {	# SCENARIO SOCKET
	boot "$1" -device di5655,chardev=line,exchange=on \
		-chardev "socket,id=line,path=$2,reconnect-ms=200"
}

exchange exchange-phone --modem 101="$tmp/p101" --phone 200=busy \
	--phone 201=ignore --phone 202=answer --phone 203=callback
exchange exchange-ppp --modem 101="$tmp/101" --modem 102="$tmp/102"

tests="real loop line peer unplugged phone"
boot real -device di5655,mailbox=off & jobs=$!
boot loop -device di5655 & jobs="$jobs $!"
boot line -device di5655,chardev=line \
	-chardev "socket,id=line,path=$tmp/line.sock,server=on,wait=off" & jobs="$jobs $!"
{ python3 "$top/scripts/line-peer.py" "$tmp/line.sock" &&
	echo "ALL TESTS PASSED"; } > "$tmp/peer.log" 2>&1 & jobs="$jobs $!"
modem unplugged "$tmp/nowhere" & jobs="$jobs $!"
modem phone "$tmp/p101" & jobs="$jobs $!"
if [ $ppp = yes ]; then
	tests="$tests isp friend"
	modem isp "$tmp/102" & jobs="$jobs $!"
	modem friend "$tmp/101" & jobs="$jobs $!"
fi
wait $jobs || true	# the logs tell what failed

failed=
for t in $tests; do
	echo "######## $t"; sed 's/.*card: /card: /' "$tmp/$t.log"
	grep -q "ALL TESTS PASSED" "$tmp/$t.log" || failed="$failed $t"
done
for x in exchange-phone exchange-ppp; do
	echo "######## $x"; cat "$tmp/$x.log"; done
echo "######## result for $kver"
if [ $ppp = no ]; then
	echo "SKIPPED: isp, friend (no pppd or no ppp_async module)"
	[ -z "${NEED_PPP:-}" ] || failed="$failed ppp"
fi
[ -z "$failed" ] || { echo "FAILED:$failed"; exit 1; }
echo "PASSED: $tests"
