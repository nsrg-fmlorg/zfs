#!/bin/bash
# Two VMs, a pool in each, and a volume that is replicated between them.
# usage: test.sh kernel initrd workdir [rounds]
set -u
trap '' PIPE
kernel=$1
initrd=$2
dir=$3
rounds=${4:-6}
failures=0
mkdir -p "$dir"
cd "$dir" || exit 1

declare -A pid port=([a]=9100 [b]=9200) addr=([a]=10.9.0.1 [b]=10.9.0.2)
declare -A mac=([a]=01 [b]=02) udp=([a]=7701 [b]=7702) peer=([a]=7702 [b]=7701)

say() { echo "=== $*"; }
bad() { echo "FAIL: $*"; failures=$((failures + 1)); }

# Run a command in a VM.  Its exit code is ours.
r() {
	local vm=$1 line rc=99 fd
	shift
	{ exec {fd}<>"/dev/tcp/127.0.0.1/${port[$vm]}"; } 2>/dev/null ||
	    return 99
	printf '(%s\n)\necho "@@RC=$?"\nexit\n' "$*" >&"$fd" 2>/dev/null
	while IFS= read -r -t 180 line <&"$fd"; do
		case $line in
		@@RC=*) rc=${line#@@RC=}; break ;;
		*) printf '%s\n' "$line" ;;
		esac
	done 2>/dev/null
	exec {fd}>&-
	[ "$rc" != 99 ] || echo "no answer from $vm: $*" >&2
	return "$rc"
}

boot() {
	local vm=$1 i
	qemu-system-x86_64 -enable-kvm -cpu host -m 3072 -smp 2 -nographic \
	    -no-reboot -kernel "$kernel" -initrd "$initrd" \
	    -append "console=ttyS0 panic=-1 quiet ip1=${addr[$vm]}" \
	    -drive "file=$vm-pool.img,format=raw,if=virtio,cache=writeback" \
	    -drive "file=$vm-ledger.img,format=raw,if=virtio,cache=writeback" \
	    -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:${port[$vm]}-:9000" \
	    -device virtio-net-pci,netdev=n0 \
	    -netdev "dgram,id=n1,remote.type=inet,remote.host=127.0.0.1,remote.port=${peer[$vm]},local.type=inet,local.host=127.0.0.1,local.port=${udp[$vm]}" \
	    -device "virtio-net-pci,netdev=n1,mac=52:54:00:09:00:${mac[$vm]}" \
	    >>"$vm-console.log" 2>&1 </dev/null &
	pid[$vm]=$!
	for i in $(seq 60); do
		if [ "$(r "$vm" 'echo up' 2>/dev/null)" = up ]; then
			r "$vm" 'cd /sys/module/zfs/parameters && \
			    ls zfs_syncrepl_debug >/dev/null' && return 0
			say "$vm runs the wrong zfs.ko"
			exit 1
		fi
		sleep 1
	done
	say "$vm does not boot"
	tail -30 "$vm-console.log"
	exit 1
}

# Pull the plug.
crash() {
	[ -n "${pid[$1]:-}" ] || return 0
	kill -9 "${pid[$1]}"
	wait "${pid[$1]}" 2>/dev/null
	pid[$1]=
}

import() {
	r "$1" 'zpool import -f -d /dev tank && for i in $(seq 100); do
	    [ -b /dev/zd0 ] && exit 0; sleep 0.1; done; exit 1' ||
	    bad "$1: import"
}
state() { r "$1" 'zfs syncrepl status tank/vol' | sed -n 's/^state:	//p'; }

wait_state() {
	local i
	for i in $(seq "${3:-60}"); do
		[ "$(state "$1")" = "$2" ] && return 0
		sleep 0.5
	done
	bad "$1 is $(state "$1"), not $2"
	logs
	return 1
}

logs() {
	local vm
	for vm in a b; do
		say "logs of $vm"
		r $vm 'zfs syncrepl status tank/vol; tail -5 /run/connect.log \
		    /run/serve.log /run/writer.log; dmesg | tail -5' 2>&1
	done
}

# connect primary secondary
connect() {
	r "$1" "setsid zfs syncrepl connect -t 5 -e 'socat -t 1 - \
	    TCP:${addr[$2]}:9001' tank/vol >/run/connect.log 2>&1 </dev/null &"
}
stop_connect() { r "$1" 'pkill -f "syncrepl connect"; true'; }
stop_serve() { r "$1" 'pkill -f "zfs syncrepl serve"; sleep 0.3; true'; }

write_on() {
	r "$1" "setsid syncrepl_io write ${2:-} /dev/zd0 /dev/vdb \
	    >/run/writer.log 2>&1 </dev/null &
	    sleep 0.1; setsid sh -c 'while pidof syncrepl_io; do
	    zpool sync tank; sleep 0.02; done' >/dev/null 2>&1 </dev/null &"
}
stop_write() {
	r "$1" 'pkill -TERM syncrepl_io; for i in $(seq 100); do
	    pidof syncrepl_io >/dev/null || break; sleep 0.1; done
	    cat /run/writer.log'
}
fsyncs() {
	# Sum over the pages of the ledger.
	local t n=0 v
	for t in 0 1 2 3 4 5 6 7; do
		v=$(od -An -tu8 -j $((t * 4096 + 16)) -N 8 "$1-ledger.img")
		n=$((n + v))
	done
	echo $n
}
# verify vm-with-the-volume vm-with-the-ledger
verify() {
	local out
	[ "$1" = "$2" ] || cp "$2-ledger.img" "$1-ledger.img"
	out=$(r "$1" 'syncrepl_io verify /dev/zd0 /dev/vdb')
	local rc=$?
	echo "$out" | tail -4
	return $rc
}
same_content() {
	local x y
	x=$(r a 'sha256sum </dev/zd0')
	y=$(r b 'sha256sum </dev/zd0')
	if [ -n "$x" ] && [ "$x" = "$y" ]; then
		say "both volumes are the same: ${x%% *}"
	else
		bad "volumes differ: $x / $y"
	fi
}
# A planned change of sides: the writer on $1 is stopped already.
switchover() {
	r "$1" 'zfs syncrepl demote tank/vol' || { bad "$1: demote"; logs; }
	stop_serve "$2"
	r "$2" 'zfs syncrepl promote tank/vol' || { bad "$2: promote"; logs; }
}
fresh() {
	local vm
	for vm in a b; do
		[ -n "${pid[$vm]:-}" ] && crash $vm
		rm -f $vm-pool.img $vm-ledger.img
		truncate -s 4G $vm-pool.img
		truncate -s 1M $vm-ledger.img
	done
	for vm in a b; do
		boot $vm
		r $vm "zpool create -O compression=off tank /dev/vda" ||
		    { bad "zpool create"; logs; exit 1; }
	done
	r a "zfs create -V 64M ${1:--b 4k} tank/vol"' && sleep 1 && ls -l /dev/zd0' ||
	    exit 1
}
snapshots() {
	r "$1" 'for i in 1 2 3 4 5 6 7 8; do zfs snapshot tank/vol@u$i;
	    sleep 0.2; zfs destroy tank/vol@u$i; done'
}

################################################################
main_test() {
	local p=a s=b t n i

	say "initial sync while the volume is written to"
	fresh
	write_on a
	sleep 2
	r a 'zfs syncrepl enable tank/vol' || bad enable
	connect a b
	wait_state a insync || return
	[ "$(state b)" = promotable ] || bad "b is $(state b)"

	for i in $(seq "$rounds"); do
		say "round $i: $p is the primary"
		snapshots $p
		if [ $((i % 3)) = 0 ]; then
			say "$s loses power, then $p does, and $s comes back"
			crash $s
			sleep 1
			crash $p
			boot $s
			import $s
		elif [ $((i % 2)) = 0 ]; then
			say "$s loses power"
			crash $s
			sleep 7
			n=$(fsyncs $p)
			sleep 2
			[ "$n" = "$(fsyncs $p)" ] ||
			    bad "$p completed an fsync without $s"
			[ "$(state $p)" = blocked ] ||
			    bad "$p is $(state $p)"
			boot $s
			import $s
			connect $p $s
			wait_state $p insync || return
			sleep 1
			[ "$(fsyncs $p)" -gt "$n" ] || bad "$p still blocks"
		fi
		if [ $((i % 3)) != 0 ]; then
			sleep $((1 + RANDOM % 3)).$((RANDOM % 1000))
			say "$p loses power after $(fsyncs $p) fsyncs"
			crash $p
			stop_serve $s
		fi
		r $s 'zfs syncrepl promote tank/vol' ||
		    { bad "$s: promote"; logs; return; }
		verify $s $p || bad "round $i: $s lacks what $p promised"
		write_on $s
		sleep 1

		boot $p
		import $p
		say "$p is back as a second primary"
		[ "$(state $p)" = blocked ] || bad "$p is $(state $p)"
		r $p 'setsid dd if=/dev/zero of=/dev/zd0 bs=4k count=1 seek=9000 \
		    conv=fsync,notrunc >/run/dd.log 2>&1 </dev/null & sleep 3;
		    pidof dd >/dev/null' || bad "$p completed an fsync"
		r $p "zfs syncrepl connect -e 'socat -t 1 - \
		    TCP:${addr[$s]}:9001' tank/vol 2>&1" &&
		    bad "two primaries connected"
		r $p 'zfs syncrepl demote tank/vol 2>&1' && bad "demoted"
		r $p 'zfs syncrepl demote -f tank/vol 2>&1; rc=$?;
		    cat /run/dd.log; exit $rc' || { bad "demote -f"; logs; }
		connect $s $p
		wait_state $s insync || return
		t=$p; p=$s; s=$t
	done

	say "planned change of sides"
	stop_write $p
	switchover $p $s
	same_content
	verify $s $p || bad "$s lacks writes after a planned change"
	for vm in a b; do
		r $vm 'zpool scrub -w tank; zpool status -v tank | tail -8;
		    zpool export tank && zpool import -d /dev tank &&
		    zfs syncrepl status tank/vol'
		r $vm 'zpool status -x tank | grep -q healthy' ||
		    bad "$vm: pool is not healthy"
	done
}

################################################################
split_test() {
	say "the link is cut, and b is promoted while a still runs"
	fresh
	write_on a
	r a 'zfs syncrepl enable tank/vol' || bad enable
	connect a b
	wait_state a insync || return
	sleep 1
	r b 'ip link set eth1 down'
	sleep 7
	wait_state a blocked
	local n
	n=$(fsyncs a)
	sleep 2
	[ "$n" = "$(fsyncs a)" ] || bad "a completed an fsync alone"
	stop_serve b
	r b 'zfs syncrepl promote tank/vol' || { bad promote; logs; }
	verify b a || bad "b lacks what a promised"
	r b 'dd if=/dev/urandom of=/dev/zd0 bs=4k count=8 seek=8000 \
	    conv=fsync,notrunc 2>&1' || bad "b cannot write"
	[ "$n" = "$(fsyncs a)" ] || bad "a completed an fsync alone"

	say "the link is back, neither side may take over the other"
	r b 'ip link set eth1 up'
	r a "zfs syncrepl connect -e 'socat -t 1 - TCP:${addr[b]}:9001' \
	    tank/vol 2>&1" && bad "a replicated to a primary"
	r b "zfs syncrepl connect -e 'socat -t 1 - TCP:${addr[a]}:9001' \
	    tank/vol 2>&1" && bad "b replicated to a primary"

	say "things a secondary or primary must refuse"
	r a 'zfs syncrepl demote -f tank/vol' || { bad "demote -f"; logs; }
	r a 'cat /run/writer.log'
	r a 'dd if=/dev/zero of=/dev/zd0 bs=4k count=1 2>&1' &&
	    bad "wrote to a secondary"
	r a 'zfs set readonly=off tank/vol; dd if=/dev/zero of=/dev/zd0 \
	    bs=4k count=1 2>&1' && bad "wrote to a secondary"
	r a 'zfs set volsize=128M tank/vol 2>&1' && bad "resized a secondary"
	r a 'zfs destroy -r tank/vol 2>&1' && bad "destroyed a secondary"
	r a 'zfs promote tank/vol 2>&1; zfs syncrepl promote tank/vol 2>&1' &&
	    bad "promoted a volume that is to be discarded"
	r b 'zfs rollback -r $(zfs list -Ho name -t snapshot tank/vol |
	    head -1) 2>&1' && bad "rolled back a primary"

	say "a gives up its own writes"
	connect b a
	wait_state b insync || return
	r b 'zfs set volsize=128M tank/vol 2>&1' && bad "resized while connected"
	same_content_after_switch b a

	say "a volume of another origin"
	r a 'zfs syncrepl disable -f tank/vol && zfs syncrepl enable tank/vol' ||
	    bad "enable again"
	r a "zfs syncrepl connect -e 'socat -t 1 - TCP:${addr[b]}:9001' \
	    tank/vol 2>&1" && bad "replicated over an unrelated generation"

	say "frames that no primary sends"
	stop_serve b
	local before
	before=$(r b 'sha256sum </dev/zd0')
	r b 'syncrepl_frame tank/vol' || bad "a frame was not refused"
	[ "$before" = "$(r b 'sha256sum </dev/zd0')" ] ||
	    bad "a frame that was refused changed the volume"
	r b 'syncrepl_frame tank/vol 300 | tail -1'
	r b 'zpool scrub -w tank && zpool status -x tank | grep healthy' ||
	    bad "b: pool is not healthy"
}
same_content_after_switch() {
	switchover "$1" "$2"
	same_content
}

################################################################
continue_test() {
	local n
	say "policy continue"
	fresh
	write_on a
	r a 'zfs syncrepl enable -p continue tank/vol' || bad enable
	connect a b
	wait_state a insync || return
	r b 'ip link set eth1 down'
	sleep 8
	n=$(fsyncs a)
	sleep 2
	[ "$(fsyncs a)" -gt "$n" ] || bad "a does not go on alone"
	[ "$(state a)" = alone ] || bad "a is $(state a)"
	stop_serve b
	r b 'zfs syncrepl promote tank/vol 2>&1' &&
	    bad "b was promoted without force"
	r a 'zfs set volsize=80M tank/vol' || bad "resize while alone"
	r b 'ip link set eth1 up'
	connect a b
	wait_state a insync || return
	say "a goes alone on purpose"
	r a 'zfs syncrepl alone tank/vol' || bad alone
	sleep 2
	[ "$(state a)" = alone ] || bad "a is $(state a)"
	connect a b
	wait_state a insync || return
	stop_write a
	switchover a b
	same_content
	verify b a || bad "b lacks writes"
	r b 'zfs syncrepl disable tank/vol && zfs get -H \
	    feature@syncrepl tank 2>/dev/null; zpool get -H \
	    feature@syncrepl tank' || bad disable
	r a 'zfs syncrepl disable -f tank/vol && zpool get -Ho value \
	    feature@syncrepl tank | grep -x enabled' || bad "still active"
}

################################################################
# Take the safety out, and see that the test notices.  $1 is a value of
# zfs_syncrepl_debug, which exists on this branch only, $2 the pause of the
# writer, $4 what has to happen.
control_test() {
	local i lost=0
	say "debug $1: $3"
	for i in 1 2 3; do
		fresh
		r a "echo $1 >/sys/module/zfs/parameters/zfs_syncrepl_debug"
		write_on a "-p $2"
		r a 'zfs syncrepl enable tank/vol' || bad enable
		connect a b
		wait_state a insync || return
		sleep 4
		crash a
		stop_serve b
		r b 'zfs syncrepl promote tank/vol' || bad promote
		verify b a || lost=$((lost + 1))
	done
	say "debug $1: $lost of 3 crashes lost promised writes"
	if [ "$4" = loses ]; then
		[ $lost -gt 0 ] || bad "the test does not notice: $3"
	else
		[ $lost = 0 ] || bad "lost writes: $3"
	fi
}

crash_and_verify() {
	crash a
	stop_serve b
	r b 'zfs syncrepl promote tank/vol' || { bad "promote"; logs; }
	verify b a || bad "$1"
}

big_block_test() {
	local opts
	for opts in "-b 128k" "-b 128k -o logbias=throughput" \
	    "-b 16k -o sync=always"; do
		say "volume with $opts"
		fresh "$opts"
		r a 'zfs syncrepl enable tank/vol' || bad enable
		connect a b
		wait_state a insync || return
		write_on a -n
		r a 'dd if=/dev/urandom of=/dev/zd0 bs=1M count=40 seek=20 \
		    conv=notrunc oflag=direct 2>/dev/null
		    dd if=/dev/urandom of=/dev/zd0 bs=3k count=2000 seek=3000 \
		    conv=notrunc 2>/dev/null
		    blkdiscard -o 25165824 -l 10485760 /dev/zd0
		    dd if=/dev/urandom of=/dev/zd0 bs=1M count=4 seek=28 \
		    conv=notrunc oflag=direct 2>/dev/null' || bad "big writes"
		sleep 1
		stop_write a
		switchover a b
		same_content
		verify b a || bad "b lacks writes"

		connect b a
		wait_state b insync || return
		cp a-ledger.img b-ledger.img
		write_on b -n
		sleep 2
		crash b
		stop_serve a
		r a 'zfs syncrepl promote tank/vol' || bad promote
		verify a b || bad "a lacks what b promised"
	done
}

sync_disabled_test() {
	say "both lose power, and the secondary has sync=disabled"
	fresh
	r a 'zfs syncrepl enable tank/vol' || bad enable
	r b 'zfs set sync=disabled tank'
	connect a b
	wait_state a insync || return
	write_on a
	sleep 3
	crash b
	crash_a_with_b_back

	say "the primary has sync=disabled"
	fresh
	r a 'zfs set sync=disabled tank/vol; zfs syncrepl enable tank/vol' ||
	    bad enable
	connect a b
	wait_state a insync || return
	write_on a
	sleep 2
	stop_write a
	switchover a b
	same_content
}
crash_a_with_b_back() {
	crash a
	boot b
	import b
	r b 'zfs syncrepl promote tank/vol' || { bad "promote"; logs; }
	verify b a || bad "b lost what it acknowledged"
}

overflow_test() {
	say "more is written than may be queued"
	fresh
	r a 'zfs syncrepl enable tank/vol' || bad enable
	connect a b
	wait_state a insync || return
	r a 'echo 4 >/sys/module/zfs/parameters/zfs_syncrepl_debug
	    echo 262144 >/sys/module/zfs/parameters/zfs_syncrepl_queue_max
	    dd if=/dev/urandom of=/dev/zd0 bs=4k count=8000 oflag=direct \
	    conv=notrunc 2>&1'
	wait_state a blocked
	r a 'cat /run/connect.log; grep -q "too many" /run/connect.log' ||
	    bad "the queue did not overflow"
	r a 'echo 0 >/sys/module/zfs/parameters/zfs_syncrepl_debug
	    echo 268435456 >/sys/module/zfs/parameters/zfs_syncrepl_queue_max'
	connect a b
	wait_state a insync || return
	write_on a
	sleep 1

	say "a snapshot of a replicated volume is sent elsewhere"
	r a 'zfs snapshot tank/vol@x && zfs send tank/vol@x |
	    zfs receive tank/copy && zfs send tank/vol@x | zfs receive -F \
	    tank/vol 2>&1' && bad "received into a primary"
	r a 'zfs clone tank/vol@x tank/c1; zfs clone tank/copy@x tank/c2
	    zfs list -Ho name -t all -r tank
	    sleep 2; cd /dev; ls zd*
	    set -- $(for d in zd*; do sha256sum <$d; done | sort | uniq -c |
	    sort -rn | head -1); echo "$1 volumes are equal"; [ "$1" -ge 3 ]' ||
	    bad "the copy of a snapshot differs"
	crash_and_verify "b lacks writes after an overflow"
}

latency_test() {
	say "fsync latency with 8 writers"
	fresh
	r a 'syncrepl_io write -T 5 -p 0 /dev/zd0 /dev/vdb'
	r a 'zfs syncrepl enable tank/vol' || bad enable
	connect a b
	wait_state a insync || return
	r a 'syncrepl_io write -T 5 -p 0 /dev/zd0 /dev/vdb'
	r a 'ping -c 5 -i 0.2 10.9.0.2 | tail -1'
}

main_test
split_test
continue_test
big_block_test
sync_disabled_test
overflow_test
latency_test
control_test 1 1000 "send only what the ZIL writes" loses
control_test 0 1000 "the same writer, nothing broken" keeps
control_test 6 40 "slow link, and do not wait for the peer" loses
control_test 4 40 "slow link, nothing broken" keeps

grep -E 'VERIFY|ASSERT|BUG|Oops|PANIC|Call Trace' a-console.log b-console.log |
    sort | uniq -c | head -20
grep -qE 'VERIFY|ASSERT|BUG:|Oops|PANIC' a-console.log b-console.log &&
    bad "the kernel complained"
for vm in a b; do crash $vm; done
say "$failures failures"
[ $failures = 0 ]
