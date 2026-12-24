#!/bin/bash
# Move datasets between machines, with a client that uses them.
# usage: test.sh workdir [test]...		(as root)
set -u
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../.." && pwd)
dir=$1
shift
failures=0
mkdir -p "$dir"
cd "$dir" || exit 1
rel=$(uname -r)

declare -A pid addr=([a]=10.9.0.1 [b]=10.9.0.2 [c]=10.9.0.3)
nqn=nqn.2026-12.org.example:vol
uuid=5e1f0a3c-7d42-4b8e-9c15-2a6b8d3f4e70
service=10.9.0.100

say() { echo "=== $(date +%T) $*"; }
bad() { echo "FAIL: $*"; failures=$((failures + 1)); }

sshopts="-i $dir/id -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR -o ConnectTimeout=5 -o ServerAliveInterval=1
    -o ServerAliveCountMax=4"
# shellcheck disable=SC2086
r() {
	local vm=$1
	shift
	timeout 300 ssh $sshopts "root@${addr[$vm]}" "$*"
}

setup() {
	[ -e id ] || ssh-keygen -qt ed25519 -N '' -f id
	[ -e host ] || ssh-keygen -qt ed25519 -N '' -f host
	chmod 755 .
	printf '#!/bin/bash\nexport KEYS=%s\n' "$dir" >guest.sh
	sed "s,^tree=.*,tree=$tree," "$here/guest" | tail -n +2 >>guest.sh
	chmod 755 guest.sh
	sh "$here/mkinitrd.sh" "$rel" initrd || exit 1
	ip link show br9 >/dev/null 2>&1 || {
		ip link add br9 type bridge
		ip addr add 10.9.0.254/24 dev br9
		ip link set br9 up
	}
	sysctl -qw net.bridge.bridge-nf-call-iptables=0 2>/dev/null
	local vm
	for vm in a b c; do
		ip link show "tap$vm" >/dev/null 2>&1 && continue
		ip tuntap add "tap$vm" mode tap
		ip link set "tap$vm" master br9 up
	done
}

boot() {
	local vm=$1 i want
	qemu-system-x86_64 -enable-kvm -cpu host -m 3072 -smp 2 -nographic \
	    -no-reboot -kernel "/boot/vmlinuz-$rel" -initrd initrd -append \
	    "console=ttyS0 panic=-1 quiet name=$vm addr=${addr[$vm]} net.ifnames=0 guest=$dir/guest.sh" \
	    -drive "file=$vm-pool.img,format=raw,if=virtio,cache=writeback" \
	    -drive "file=$vm-ledger.img,format=raw,if=virtio,cache=writeback" \
	    -drive "file=$vm-pool2.img,format=raw,if=virtio,cache=writeback" \
	    -virtfs "local,path=/,mount_tag=host,security_model=none,readonly=on,multidevs=remap" \
	    -netdev "tap,id=n0,ifname=tap$vm,script=no,downscript=no" \
	    -device "virtio-net-pci,netdev=n0,mac=52:54:00:09:00:0${addr[$vm]##*.}" \
	    >>"$vm-console.log" 2>&1 </dev/null &
	pid[$vm]=$!
	for i in $(seq 90); do
		want=$(modinfo -F srcversion "$tree/module/zfs.ko")
		case $(r "$vm" 'cat /sys/module/zfs/srcversion' 2>/dev/null) in
		"$want") return 0 ;;
		"") ;;
		*) say "$vm runs the wrong zfs.ko"; exit 1 ;;
		esac
		sleep 1
	done
	say "$vm does not boot"
	tail -40 "$vm-console.log"
	exit 1
}

# Pull the plug.
crash() {
	[ -n "${pid[$1]:-}" ] || return 0
	kill -9 "${pid[$1]}"
	wait "${pid[$1]}" 2>/dev/null
	pid[$1]=
}

fresh() {
	local vm
	for vm in "$@"; do
		crash "$vm"
		rm -f "$vm"-*.img
		truncate -s 6G "$vm-pool.img" "$vm-pool2.img"
		truncate -s 1M "$vm-ledger.img"
	done
	for vm in "$@"; do
		boot "$vm"
	done
	for vm in a b; do
		[ -z "${pid[$vm]:-}" ] ||
		    r $vm "zpool create -O mountpoint=/$vm p$vm /dev/vda" ||
		    { bad "$vm: zpool create"; exit 1; }
	done
}

logs() {
	local vm
	for vm in a b c; do
		[ -n "${pid[$vm]:-}" ] || continue
		say "logs of $vm"
		r $vm 'tail -n 60 /run/zmove.log /run/writer.log 2>/dev/null
		    zfs get -Hs local -o name,property,value all | grep zmove | cut -c1-90
		    dmesg | tail -n +3 | grep -v "RPC:\|id_\|evm\|zfs:" | tail -15' 2>&1
	done
}

# As a machine would be set up to serve: the namespace is not accessible
# until zmove, or this script, has said so.
# target machine [volume | - [nolink]]
target() {
	local min=1 max=32767
	[ "$1" = a ] || { min=32768; max=65519; }
	r "$1" "set -e
	cd /sys/kernel/config/nvmet
	[ -d ports/1 ] || {
		mkdir ports/1
		echo tcp >ports/1/addr_trtype
		echo ipv4 >ports/1/addr_adrfam
		echo ${addr[$1]} >ports/1/addr_traddr
		echo 4420 >ports/1/addr_trsvcid
	}
	[ -n '${2:-}' ] || exit 0
	s=subsystems/$nqn
	mkdir -p ports/1/ana_groups/2 \$s
	echo inaccessible >ports/1/ana_groups/2/ana_state
	echo 0123456789 >\$s/attr_serial
	echo ZFS >\$s/attr_model
	echo 1 >\$s/attr_allow_any_host
	echo $max >\$s/attr_cntlid_max
	echo $min >\$s/attr_cntlid_min
	if [ '${2:-}' != - ]; then
		mkdir -p \$s/namespaces/1
		echo /dev/zvol/${2:-} >\$s/namespaces/1/device_path
		echo 2 >\$s/namespaces/1/ana_grpid
		echo $uuid >\$s/namespaces/1/device_uuid
		echo 1 >\$s/namespaces/1/enable || :
	fi
	[ -n '${3:-}' ] || ln -s \$PWD/\$s \$PWD/ports/1/subsystems/$nqn
	" || { bad "$1: target"; logs; }
}
link() {
	r "$1" "cd /sys/kernel/config/nvmet
	[ -e ports/1/subsystems/$nqn ] || ln -s \$PWD/subsystems/$nqn \
	    \$PWD/ports/1/subsystems/$nqn" || { bad "$1: link"; logs; }
}
# Wait until the client is connected to a machine.
connected() {
	r c "for i in \$(seq 300); do
		grep -l 'traddr=${addr[$1]},' /sys/class/nvme/nvme*/address |
		    while read -r f; do cat \${f%address}state; done |
		    grep -qx live && exit 0
		sleep 0.1
	done
	exit 1" || { bad "the client does not connect to $1"; logs; }
}
linked() {
	r "$1" "for i in \$(seq 300); do
		[ ! -e /sys/kernel/config/nvmet/ports/1/subsystems/$nqn ] ||
		    exit 0
		sleep 0.1
	done
	exit 1" || { bad "$1 is not set up"; logs; }
}
# Start a move, and let the client know of the destination.
introduce() {
	local rc
	start_zmove a b "-w -a 1 -i 0.5 -H nvmet pa/vol pb/vol"
	linked b
	if r b '[ -d /sys/kernel/debug/nvmet ]'; then
		sleep 2
		r a 'zmove cutover pa/vol'
		rc=$(zmove_status a)
		say "the client is not connected to b: $rc"
		[ "$rc" = 1 ] || { bad "zmove: $rc"; logs; }
		one_volume
		alive c
	else
		say "there is no way to know who is connected"
		r a 'pkill -9 -x zmove'
	fi
	connect b
	connected b
}
optimized() {
	r "$1" 'echo optimized >/sys/kernel/config/nvmet/ports/1/ana_groups/2/ana_state'
}
connect() {
	r c "nvme connect -t tcp -a ${addr[$1]} -s 4420 -n $nqn \
	    --reconnect-delay=1 --ctrl-loss-tmo=600 --keep-alive-tmo=5" || {
		bad "connect to $1"
		logs
	}
}

# zmove from to command...	in the background, its status in /run/zmove.rc
zmove() {
	local from=$1 to=$2
	shift 2
	r "$from" "rm -f /run/zmove.rc; cat >/run/zmove.env <<-'END'
	export ZMOVE_NFS_ADDR=$service/24 ZMOVE_NFS_DEV=eth0
	rsh='ssh $(echo $sshopts) -o ControlMaster=auto -o ControlPath=/run/zm-%h -o ControlPersist=300 root@${addr[$to]}'
	END
	. /run/zmove.env
	setsid sh -c '$*; echo \$? >/run/zmove.rc' >>/run/zmove.log 2>&1 \
	    </dev/null &"
}
start_zmove() {
	local from=$1 to=$2
	shift 2
	zmove "$from" "$to" ". /run/zmove.env; zmove start -r \"\$rsh\" $*"
}
zmove_status() {
	local i rc
	for i in $(seq "${2:-120}"); do
		rc=$(r "$1" 'cat /run/zmove.rc 2>/dev/null')
		[ -z "$rc" ] || { echo "$rc"; return; }
		sleep 0.5
	done
	echo timeout
}
# Wait until a move has come to the cutover, and up to so many ms more.
at_cutover() {
	local ms=$((RANDOM % $2))
	r "$1" 'for i in $(seq 1500); do
		pgrep -f "zmove.d/[a-z]* quiesce" >/dev/null && exit 0
		[ ! -e /run/zmove.rc ] || exit 0
		sleep 0.02
	done
	exit 1' || say "$1 did not come to the cutover"
	sleep $((ms / 1000)).$(printf %03d $((ms % 1000)))
}
recover() {
	r "$1" ". /run/zmove.env 2>/dev/null; export ZMOVE_NFS_ADDR=$service/24 ZMOVE_NFS_DEV=eth0
	    zmove recover $2 >>/run/zmove.log 2>&1"
}

write_on() {
	r "$1" "rm -f /run/writer.log; setsid dataset_move write $2 /dev/vdb \
	    >/run/writer.log 2>&1 </dev/null &"
	# Its lock is not granted in the grace period of an NFS server.
	r "$1" 'for i in $(seq 600); do
		set -- /proc/$(pidof dataset_move)/task/*
		[ $# -lt 2 ] || exit 0
		sleep 0.1
	done
	exit 1' || bad "the writer does not start"
	sleep 1
	alive "$1"
}
alive() {
	r "$1" 'pidof dataset_move >/dev/null' && return 0
	bad "the writer failed: $(r "$1" cat /run/writer.log)"
	logs
	return 1
}
stop_write() {
	r "$1" 'pkill -TERM -x dataset_move; for i in $(seq 600); do
	    pidof dataset_move >/dev/null || break; sleep 0.1; done
	    cat /run/writer.log'
	r "$1" 'grep -q "writes, the longest" /run/writer.log' ||
	    { bad "the writer failed"; logs; }
}
verify() {
	r "$1" "echo 3 >/proc/sys/vm/drop_caches; dataset_move verify $2 /dev/vdb" ||
	    bad "data was lost"
}
healthy() {
	r "$1" 'for p in $(zpool list -Ho name); do zpool scrub -w $p; done
	    zpool status -x' | tee /dev/stderr | grep -q "all pools are healthy" ||
	    bad "$1: a pool is not healthy"
}

################################################################
client_volume=/dev/nvme0n1
volume_setup() {
	fresh a b c
	r a 'zfs create -V 1G pa/vol && zvol_wait && dd if=/dev/urandom of=/dev/zvol/pa/vol \
	    bs=1M count=300 seek=100 oflag=direct 2>&1 | tail -1
	    zfs snapshot pa/vol@user'
	target a pa/vol
	optimized a
	target b
	connect a
	r c 'for i in $(seq 100); do [ -b /dev/nvme0n1 ] && break; sleep 0.1; done
	    cat /sys/module/nvme_core/parameters/multipath'
	write_on c $client_volume
}

test_volume() {
	local from=a to=b i t
	say "a volume is moved while it is used by NVMe over TCP"
	volume_setup
	for i in 1 2 3 4; do
		say "from $from to $to"
		start_zmove $from $to "-v -w -i 0.5 -H nvmet p$from/vol p$to/vol"
		if [ $i = 1 ]; then
			linked b
			connect b
		fi
		sleep 3
		r $from "zmove cutover p$from/vol"
		t=$(zmove_status $from)
		[ "$t" = 0 ] || { bad "zmove: $t"; logs; return; }
		r $from 'grep "writes were held" /run/zmove.log | tail -1'
		alive c || return
		r $from "zfs get -Ho value readonly p$from/vol; zfs destroy -r p$from/vol" ||
		    bad "can't destroy the source"
		t=$from; from=$to; to=$t
		sleep 2
	done
	r c 'nvme list-subsys'
	stop_write c
	verify c $client_volume
	healthy a
	healthy b
}

# Whether the volume is in service on just one of them
one_volume() {
	local n
	n=$(for vm in a b; do
		r $vm 'grep -lx optimized /sys/kernel/config/nvmet/ports/1/ana_groups/2/ana_state' 2>/dev/null
	done | wc -l)
	[ "$n" = 1 ] || { bad "the volume is accessible on $n machines"; logs; }
}

# As if zmove had died right after it made the source read-only.
fenced() {
	local from=$1 to=$2 what=$3 rc
	r "$from" "zfs set -u readonly=on org.openzfs.zmove:phase=fenced p$from/$what"
	recover "$from" "p$from/$what"
	rc=$?
	say "died when p$from/$what was read-only: $rc"
	[ $rc = 1 ] || { bad "recover: $rc"; logs; }
	[ "$(r "$from" "zfs get -Ho value readonly p$from/$what")" = off ] ||
	    bad "p$from/$what is read-only"
	r "$to" "! zfs list p$to/$what 2>/dev/null &&
	    zfs list -Ho name | grep '^p$to/$what.zmove-' |
	    xargs -n1 zfs destroy -r" || { bad "the copy was not renamed"; logs; }
}

test_volume_killed() {
	local from=a to=b i t rc moved=0
	say "zmove is killed while it moves a volume to another machine"
	volume_setup
	introduce
	r a 'echo inaccessible >/sys/kernel/config/nvmet/ports/1/ana_groups/2/ana_state
	    sleep 0.5'
	fenced a b vol
	one_volume
	alive c || return
	for i in $(seq 16); do
		start_zmove $from $to "-i 0.2 -H nvmet p$from/vol p$to/vol"
		at_cutover $from 1500
		r $from 'pkill -9 -x zmove'
		rc=$(zmove_status $from 4)
		if [ "$rc" != 0 ]; then
			recover $from p$from/vol
			rc=$?
		fi
		say "round $i: from $from, $rc"
		case $rc in
		0)	moved=$((moved + 1))
			r $from "zfs destroy -r p$from/vol" || bad "destroy"
			t=$from; from=$to; to=$t
			;;
		1)	;;
		*)	bad "recover: $rc"; logs; return ;;
		esac
		one_volume
		alive c || return
	done
	say "moved $moved times"
	sleep 1
	stop_write c
	verify c $client_volume
	healthy a
	healthy b
}

# A machine without anybody to look after it
back() {
	local vm=$1
	boot "$vm"
	target "$vm"
	r "$vm" "zpool import -f -d /dev p$vm && zvol_wait" || bad "$vm: import"
}

# What b would have been set up to do after it was given the volume.
serve_b() {
	r b "grep -qx 1 /sys/kernel/config/nvmet/subsystems/$nqn/namespaces/1/enable" \
	    2>/dev/null || target b pb/vol nolink
	optimized b
	link b
}

test_volume_crash() {
	local i rc vm
	say "either machine loses power while a volume is moved"
	volume_setup
	introduce
	for i in $(seq 10); do
		start_zmove a b "-i 0.2 -a 1 -H nvmet pa/vol pb/vol"
		vm=a
		[ $((i % 2)) = 1 ] || vm=b
		at_cutover a 1500
		crash $vm
		say "round $i: $vm lost power"
		sleep $((RANDOM % 4))
		back $vm
		if [ $vm = b ]; then
			rc=$(zmove_status a 60)
			if [ "$rc" = 0 ]; then
				# It may not have been able to clean up.
				serve_b
				rc=
			fi
		else
			target a pa/vol nolink
			# It knows nothing of what was in /run.
			zmove a b true
			sleep 1
			rc=
		fi
		if [ "$rc" != 0 ]; then
			recover a pa/vol
			rc=$?
			if [ $vm = b ] && [ $rc = 3 ]; then
				serve_b
				recover a pa/vol
				rc=$?
			fi
		fi
		say "round $i: $rc"
		# A move that had not begun is nothing to recover from.
		[ $rc != 1 ] || optimized a
		if [ $vm = a ]; then
			connected b
			link a
		elif [ $rc = 1 ]; then
			r b "[ -d /sys/kernel/config/nvmet/subsystems/$nqn ]" ||
			    target b - nolink
			link b
		fi
		connected a
		connected b
		one_volume
		alive c || return
		if [ $rc = 0 ]; then
			# and home again
			r a 'zfs destroy -r pa/vol' || bad destroy
			start_zmove b a "-H nvmet pb/vol pa/vol"
			rc=$(zmove_status b)
			[ "$rc" = 0 ] || { bad "back: $rc"; logs; return; }
			r b 'zfs destroy -r pb/vol' || bad destroy
		elif [ $rc != 1 ]; then
			bad "recover: $rc"
			logs
			return
		fi
		r b 'zfs list -Ho name | grep "vol.zmove-" |
		    xargs -r -n1 zfs destroy -r'
	done
	stop_write c
	verify c $client_volume
	healthy a
	healthy b
}

################################################################
test_nfs() {
	local from=a to=b i t
	say "a file system is moved while it is used by NFS"
	fresh a b c
	r a "zfs create -o mountpoint=/srv/fs pa/fs &&
	    dd if=/dev/urandom of=/srv/fs/data bs=1M count=200 2>&1 | tail -1
	    ip addr add $service/24 dev eth0
	    nfsdcld; exportfs -o rw,sync,no_root_squash,no_subtree_check \
	    10.9.0.0/24:/srv/fs && rpc.mountd && rpc.nfsd 8; exportfs -s" ||
	    { bad "nfs server"; logs; return; }
	r c "mkdir -p /mnt/fs && mount -t nfs4 -o vers=4.2,hard \
	    $service:/srv/fs /mnt/fs" || { bad "nfs mount"; logs; return; }
	write_on c /mnt/fs/file || return
	r c 'setsid sh -c "exec 9>/mnt/fs/removed 8</mnt/fs/data; echo x >&9
	    rm /mnt/fs/removed; echo ready >/run/holder; while sleep 0.2; do
	    echo y >&9 || echo bad >/run/holder
	    [ -e /run/check ] && { xxh128sum <&8 >/run/sum; rm /run/check; }
	    done" >/run/holder.log 2>&1 </dev/null &'
	t=$(r a 'xxh128sum </srv/fs/data')
	local sum=$t
	for i in 1 2 3 4; do
		say "from $from to $to"
		start_zmove $from $to "-v -i 1 -H nfs p$from/fs p$to/fs"
		t=$(zmove_status $from)
		[ "$t" = 0 ] || {
			bad "zmove: $t"
			logs
			say "once more, with a trace"
			r $from 'sed -i "s/sh -ec/sh -xec/; 2i set -x" \
			    /usr/local/libexec/zfs/zmove.d/nfs \
			    /usr/local/libexec/zfs/zmove.d/common
			    : >/run/zmove.log'
			start_zmove $from $to "-vv -a 1 -H nfs p$from/fs p$to/fs"
			zmove_status $from
			r $from 'cat /run/zmove.log' | cut -c1-160 | tail -n 200
			return
		}
		r $from 'grep "writes were held" /run/zmove.log | tail -1'
		r c 'timeout 120 sh -c "echo test >/mnt/fs/new && rm /mnt/fs/new"' ||
		    { bad "the client hangs"; logs; return; }
		alive c || return
		r $from "zfs destroy -r p$from/fs" || bad "can't destroy the source"
		t=$from; from=$to; to=$t
		sleep 5
	done
	r c 'touch /run/check; while [ -e /run/check ]; do sleep 0.1; done
	    cat /run/holder /run/holder.log'
	[ "$(r c 'cat /run/sum')" = "$sum" ] || bad "an open file differs"
	[ "$(r c 'cat /run/holder')" = ready ] || bad "a removed file is stale"
	stop_write c
	verify c /mnt/fs/file
	healthy a
	healthy b

	say "zmove is killed while it moves a file system to another machine"
	write_on c /mnt/fs/file || return
	for i in $(seq 12); do
		start_zmove $from $to "-i 0.2 -H nfs p$from/fs p$to/fs"
		at_cutover $from 3000
		r $from 'pkill -9 -x zmove'
		sleep 0.5
		t=$(zmove_status $from 4)
		if [ "$t" != 0 ]; then
			recover $from p$from/fs
			t=$?
		fi
		say "round $i: from $from, $t"
		case $t in
		0)	r $from "zfs destroy -r p$from/fs" || bad "destroy"
			t=$from; from=$to; to=$t
			;;
		1)	;;
		*)	bad "recover: $t"; logs; return ;;
		esac
		r c 'timeout 150 sh -c "echo test >/mnt/fs/new && rm /mnt/fs/new"' ||
		    { bad "the client hangs"; logs; return; }
		alive c || return
	done
	stop_write c
	verify c /mnt/fs/file

	say "a hook that fails gives the clients back"
	write_on c /mnt/fs/file || return
	r $to 'mv /usr/sbin/rpc.nfsd /usr/sbin/rpc.nfsd.x; printf "#!/bin/sh\nexit 1\n" \
	    >/usr/sbin/rpc.nfsd; chmod 755 /usr/sbin/rpc.nfsd'
	start_zmove $from $to "-a 1 -H nfs p$from/fs p$to/fs"
	t=$(zmove_status $from)
	[ "$t" = 1 ] || { bad "zmove: $t"; logs; }
	r c 'timeout 120 sh -c "echo test >/mnt/fs/new && rm /mnt/fs/new"' ||
	    { bad "the client hangs"; logs; return; }
	alive c || return
	stop_write c
	verify c /mnt/fs/file
}

################################################################
test_local_crash() {
	local i src dst t what target
	for what in fs vol; do
		say "power is lost while a $what is moved within a machine"
		fresh a
		r a 'zpool create -O mountpoint=/a2 pa2 /dev/vdc'
		if [ $what = fs ]; then
			r a 'zfs create -o mountpoint=/srv/fs pa/fs'
			target=/srv/fs/file
		else
			r a 'zfs create -V 128M pa/vol; zvol_wait'
		fi
		src=pa/$what
		dst=pa2/$what
		for i in $(seq 10); do
			[ $what = fs ] || target=/dev/zvol/$src
			write_on a $target || return
			r a "setsid zmove start -i 0.2 $src $dst \
			    >/run/zmove.log 2>&1 </dev/null &"
			sleep $((RANDOM % 3)).$((RANDOM % 10))
			alive a || return
			crash a
			boot a
			r a 'for p in pa pa2; do zpool import -f -d /dev $p ||
			    exit 1; done; zvol_wait' || bad import
			t=9
			if [ "$(r a "zfs get -Ho value org.openzfs.zmove:phase $src")" != - ]
			then
				r a "zmove recover $src"
				t=$?
			elif [ "$(r a "zfs get -Ho value readonly $src")" = off ]; then
				t=1
			fi
			say "round $i: $src, $t"
			case $t in
			0)
				r a "zfs destroy -r $src" || bad destroy
				t=$src; src=$dst; dst=$t
				;;
			1)	;;
			*)	bad "recover: $t"; logs; return ;;
			esac
			[ $what = fs ] || target=/dev/zvol/$src
			[ $what = vol ] || [ "$(r a "zfs get -Ho value mounted $src")" = yes ] ||
			    bad "$src is not mounted"
			verify a $target
		done
		healthy a
	done
}

################################################################
setup
for t in "${@:-volume}"; do
	before=$failures
	"test_$t"
	for vm in a b c; do crash $vm; done
	rm -f ./*.img
	[ "$failures" = "$before" ] && say "PASS $t" || say "FAILED $t"
	grep -hE 'VERIFY|ASSERT|BUG:|panic|Oops|WARNING:|blocked for more' \
	    ./*-console.log | head -20
done
exit $((failures != 0))
