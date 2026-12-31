#!/bin/busybox sh
# init of the test machine. run-test.sh picks the scenario with di_test=NAME.
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc; mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
T=/dev/ttyDI5655
fail() { echo "FAIL: $1"; dmesg | tail -40; poweroff -f; }

# at COMMAND EXPECTED: send a line, skip everything up to the final result.
at() { printf '%s\r' "$1" >&3; expect "$2" || fail "$1: got '$l', wanted '$2'"; echo "$1 -> $l"; }
expect() {
	while read -t 15 l <&3; do
		l=$(echo "$l" | tr -d '\r')
		case "$l" in
		"$1") return 0;;
		OK|ERROR|"NO "*|BUSY|CONNECT*) return 1;;
		esac
	done
	l="(timeout)"; return 1
}
# The kernel frees a closed tty from a workqueue, so rmmod may have to wait.
unload() {
	n=0; while ! rmmod di5655 2>/dev/null; do
		n=$((n+1)); [ $n -lt 20 ] || fail "rmmod: still in use"; sleep 0.1; done
}
# stty first: it opens without blocking, while a plain open waits for a carrier
# when the last user, such as pppd, left clocal off.
open_port() { stty -F $T raw -echo clocal || fail stty; exec 3<>$T; }

card=$(grep -l 0x2898 /sys/bus/pci/devices/*/device) || fail "card not found"
card=${card%/device}
echo "card: $(cat $card/vendor $card/device $card/subsystem_vendor $card/subsystem_device | tr '\n' ' ')"

dmesg -c > /dev/null	# judge only what happens from here on
insmod /di5655.ko || fail insmod
[ -c $T ] || fail "no $T"
open_port

pppd_run() {	# NAME PPPD_ARGS... run with &, so that $! is pppd itself
	log=/tmp/$1; shift
	exec pppd $T 115200 noauth nodetach modem crtscts "$@" > $log 2>&1
}
# wait_for SECONDS COMMAND...
wait_for() {
	n=$(($1 * 5)); shift
	while ! "$@" > /dev/null 2>&1; do
		n=$((n-1)); [ $n -gt 0 ] || return 1; sleep 0.2; done
}

test=$(sed 's/.*di_test=\([a-z]*\).*/\1/' /proc/cmdline)
case $test in
line)
	echo "== incoming call, answered with ATA"
	expect RING || fail "no RING"
	at ATE0 OK
	at ATA "CONNECT 115200"
	echo "hello from guest" >&3
	read -t 10 l <&3; [ "$l" = "hello from host" ] || fail "got '$l'"
	head -c 40000 <&3 > /tmp/in || fail read
	echo "sum $(md5sum < /tmp/in)" >&3
	expect "NO CARRIER" || fail "remote hangup not noticed: $l"
	echo "remote hangup -> $l"

	echo "== auto-answer, local hangup"
	at ATS0=2 OK
	expect "CONNECT 115200" || fail "no auto-answer: $l"
	sleep 1.2; printf '+++' >&3; expect OK || fail "no escape: $l"
	at ATH OK
	at ATS0=0 OK

	echo "== DTR drop on close ends the call"
	expect RING || fail "no RING"
	at ATA "CONNECT 115200"
	exec 3>&-
	;;
unplugged)
	echo "== no phone line"
	at ATD102 "NO DIALTONE"
	;;
phone)
	# exchange.py: 200 is busy, 201 ignores, 202 answers, 203 calls back
	echo "== calling telephones"
	sleep 1		# let the line get plugged in
	at ATE0 OK
	at ATD200 BUSY
	at ATD999 "NO CARRIER"
	at ATS7=3 OK
	t=$(cut -d. -f1 /proc/uptime)
	at ATD201 "NO CARRIER"
	t=$(($(cut -d. -f1 /proc/uptime) - t))
	[ $t -ge 2 ] && [ $t -le 5 ] || fail "S7=3 took $t s"
	echo "gave up after about $t s"
	at ATS7=20 OK
	at ATD202 "NO CARRIER"	# a human answers and hangs up

	echo "== a telephone calls the modem"
	at ATS7=3 OK
	at ATD203 "NO CARRIER"
	expect RING || fail "no RING"
	echo "RING"
	at ATA "NO CARRIER"	# nobody whistles back
	at AT OK
	;;
isp)
	for m in /modules/*; do insmod $m || fail "insmod $m"; done
	head -c 300000 /payload > /tmp/file
	echo "== internet provider on 102"
	at ATE0S0=1 OK
	for call in 1 2; do
		n=0; until expect "CONNECT 115200"; do	# skips RING
			n=$((n+1)); [ $n -lt 3 ] || fail "no call $call"; done
		echo "call $call answered"
		pppd_run ppp 10.0.0.1:10.0.0.2 & pid=$!
		wait_for 20 grep -q "remote IP" /tmp/ppp || { cat /tmp/ppp; fail "ppp $call"; }
		timeout 30 nc -l -p 5000 < /tmp/file > /tmp/upload
		cmp /tmp/file /tmp/upload || fail "upload $call differs"
		echo "upload $call identical"
		wait $pid; echo "pppd ended: $?"
		exec 3>&-; open_port
		at ATE0S0=1 OK
	done
	;;
friend)
	for m in /modules/*; do insmod $m || fail "insmod $m"; done
	head -c 300000 /payload > /tmp/file
	exec 3>&-
	sleep 2
	for call in 1 2; do
		echo "== friend dials 102, call $call"
		pppd_run ppp connect "chat -v TIMEOUT 20 ABORT BUSY ABORT 'NO CARRIER' ABORT 'NO DIALTONE' '' ATZ OK ATDT102 CONNECT ''" & pid=$!
		wait_for 25 grep -q "remote IP" /tmp/ppp || { cat /tmp/ppp; fail "ppp $call"; }
		grep "IP address" /tmp/ppp
		ping -c 4 -W 5 10.0.0.1 | tail -2
		ping -c 1 -W 5 10.0.0.1 > /dev/null || fail ping
		timeout 30 nc 10.0.0.1 5000 < /tmp/file > /tmp/download
		cmp /tmp/file /tmp/download || fail "download $call differs"
		echo "300 kB each way identical"
		kill $pid; wait $pid; echo "pppd ended: $?"
		sleep 3
	done
	;;
*)
	echo "== commands"
	at AT OK
	at "at e0 v1 x4 l1 &c1 &d2 s7=45" OK
	at ATS7? OK
	at ATI OK
	at AT+GMM OK
	at ATS0=256 ERROR
	at ATK ERROR
	at ATH OK
	at ATA "NO CARRIER"
	at ATO ERROR
	at "$(head -c 200 /dev/zero | tr '\0' A | sed s/AA/AT/)" ERROR
	printf 'ATV0\r' >&3; [ "$(timeout 1 cat <&3)" = "$(printf '0\r')" ] || fail ATV0
	at ATV1 OK

	echo "== 64 KiB over a dialled call"
	head -c 65536 /dev/urandom > /tmp/in
	at "ATDT 555-1234" "CONNECT 115200"
	timeout 20 head -c 65536 <&3 > /tmp/out & reader=$!
	cat /tmp/in >&3 || fail write
	wait $reader
	cmp /tmp/in /tmp/out || fail "data differs"
	echo "data identical"; grep di5655 /proc/interrupts

	echo "== +++, ATO, ATH"
	printf 'a+++b' >&3; [ "$(timeout 2 cat <&3)" = "a+++b" ] || fail "false escape"
	printf '+++' >&3; expect OK || fail "no escape: $l"
	at ATO "CONNECT 115200"
	sleep 1.2; printf '+++' >&3; expect OK || fail "no escape: $l"
	at ATH OK
	at ATO ERROR

	echo "== hot remove during a call"
	at ATD1 "CONNECT 115200"
	echo 1 > $card/remove
	[ -e $T ] && fail "node still present"
	echo x >&3 2>/dev/null && fail "write succeeded after remove"
	exec 3>&-
	echo 1 > /sys/bus/pci/rescan
	[ -c $T ] || fail "no node after rescan"

	echo "== 20x reload, each closing the port during a call"
	i=0; while [ $i -lt 20 ]; do
		open_port; printf 'ATD1\r' >&3; exec 3>&-
		unload; insmod /di5655.ko || fail reload; i=$((i+1)); done
	;;
esac
exec 3>&-
unload

dmesg | grep -E 'BUG|WARNING|Oops|Call Trace|refcount' && fail "kernel complaint"
echo "ALL TESTS PASSED"
poweroff -f
