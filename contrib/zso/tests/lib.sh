# Common part of the tests.  Run as root.  BIN is the directory with the
# programs, ZFS the directory with zfs and zpool.

: "${BIN:=$PWD/obj-test}" "${T:=/var/tmp/zso}"
export BIN T ASAN_OPTIONS=detect_leaks=0:abort_on_error=0
KEY=$T/key
FAILS=0 PASSES=0

ok() { PASSES=$((PASSES + 1)); echo "  ok    $*"; }
bad() { FAILS=$((FAILS + 1)); echo "  FAIL  $*"; }
check() { # name, command...
	_n=$1; shift
	if "$@"; then ok "$_n"; else bad "$_n"; fi
}
same() { # name, wanted, got
	if [ "$2" = "$3" ]; then ok "$1"; else bad "$1: want '$2', got '$3'"; fi
}
finish() {
	# A sanitizer, or an exit that nobody asked for.
	if grep -l -E 'ERROR: AddressSanitizer|runtime error:' "$T"/*.log
	then
		bad "sanitizer report"
		grep -h -A25 -E 'ERROR: AddressSanitizer|runtime error:' \
		    "$T"/*.log | head -80
	fi
	echo "$0: $PASSES passed, $FAILS failed"
	[ "$FAILS" = 0 ]
}
wait_for() { # file, text
	_i=0
	until grep -q "$2" "$1" 2>/dev/null; do
		_i=$((_i + 1))
		[ $_i -gt 150 ] && { echo "no '$2' in $1"; cat "$1"; return 1; }
		sleep 0.1
	done
}
wait_mount() {
	_i=0
	until mountpoint -q "$1"; do
		_i=$((_i + 1))
		[ $_i -gt 150 ] && { echo "$1 is not mounted"; return 1; }
		sleep 0.1
	done
}
make_key() { (umask 077; openssl rand -hex 32 > "$KEY"); }
cut_net() { # port: both directions, as if the cable were pulled
	iptables -w -I INPUT -p tcp --dport "$1" -j DROP
	iptables -w -I INPUT -p tcp --sport "$1" -j DROP
}
join_net() {
	iptables -w -D INPUT -p tcp --dport "$1" -j DROP
	iptables -w -D INPUT -p tcp --sport "$1" -j DROP
}
