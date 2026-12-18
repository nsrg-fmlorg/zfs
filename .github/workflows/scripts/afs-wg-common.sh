# Sourced by afs-wg-stock.sh and afs-wg-vm.sh.
as() { u=$1; shift; setpriv --reuid $u --regid 5000 --clear-groups "$@"; }
# The LOCK operations nfsd has done: proc4ops counts each operation by
# its number, and LOCK is 12 (RFC 8881 16.1).
lockops() { awk '/^proc4ops/ { print $(3 + 12) }' /proc/net/rpc/nfsd; }
T=/sys/kernel/tracing
traceon() {
	for p in 'p:afs/nfsd4_lock nfsd:nfsd4_lock' \
	    'r:afs/zpl_dirscope_lock zfs:zpl_dirscope_lock ret=$retval:s32' \
	    'r:afs/zpl_dirscope_flock zfs:zpl_dirscope_flock ret=$retval:s32' \
	    'p:afs/zfs_lock_check zfs:zfs_lock_check wr=%si:s32 euid=+24(%dx):u32 fsuid=+32(%dx):u32' \
	    'p:afs/nfs_lock nfs:nfs_lock cmd=%si:s32' \
	    'p:afs/nfs_flock nfs:nfs_flock cmd=%si:s32'; do
		echo "$p" >> $T/kprobe_events || echo "kprobe refused: $p"
	done
	echo 1 > $T/events/afs/enable
	for e in $T/events/nfsd/*deleg* $T/events/nfsd/*lock* $T/events/nfsd/nfsd_compound_status; do
		[ -e $e/enable ] && echo 1 > $e/enable && echo "event ${e##*/}"
	done
	echo 1 > $T/tracing_on
}
# lockrun <label> <mountpoint> <dir on the client>: each of nu2 (k) and
# nu3 (no k) takes a shared lock with fcntl and with flock.
lockrun() {
	local label=$1 m=$2 dir=$3 u how l0 l1 r rc
	echo > $T/trace
	for u in 5002 5003; do
		for how in fcntl flock; do
			l0=$(lockops)
			r=$(as $u python3 $A/aclscope_lock.py r $how $dir/f 2>&1)
			rc=$?
			l1=$(lockops)
			echo "RESULT $label uid=$u $how rc=$rc nfsd_LOCK_ops=$((l1 - l0)) $r"
		done
	done
	echo "-- trace $label"
	grep -v '^#' $T/trace
}
# The helpers, where the test users can read them.
helpers() {
	mkdir -p /run/afswg
	cp $A/aclscope_lock.py $A/aclscope_nfs4acl.py /run/afswg/
	chmod -R a+rX /run/afswg
	A=/run/afswg
}
# mnt <options> <export> <mountpoint>, waiting for nfsd after a restart.
mnt() {
	for i in 1 2 3 4 5 6 7 8 9 10; do
		mount -t nfs -o $1 127.0.0.1:$2 $3 2> /dev/null && return 0
		sleep 3
	done
	mount -t nfs -o $1 127.0.0.1:$2 $3
}
# The k directory: nu2 reads with k, nu3 reads without.
kdir() {
	k=$1
	mkdir $k; chmod 0700 $k
	nfs4_setfacl -s A::OWNER@:rwaDdxtTnNcCoy $k
	nfs4_setfacl -a A:d:5002:xtncy $k
	nfs4_setfacl -a A:d:5003:xtncy $k
	nfs4_setfacl -a A:fdi:5003:rtncy $k
	python3 $A/aclscope_nfs4acl.py add $k 5002 raRcs+k fdi
	echo hello > $k/f; chown 5001:5000 $k/f; chmod 0600 $k/f
	python3 $A/aclscope_nfs4acl.py show $k/f
}
# The operations nfsd failed since the trace was cleared.
nfserrs() {
	echo "-- nfsd operations that failed"
	grep -v '^#' $T/trace | grep compound_status | grep -v 'status=0$' | grep -v -E 'status=0[^0-9]' || true
}
