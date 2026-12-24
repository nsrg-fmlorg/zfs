#!/bin/bash
# on the runner: worm-run.sh N OF: run every OFth test in VM N, one by one.
# A test that hangs or panics costs a reset of the VM, not the results.
n=$1; of=$2; vm=vm$n
O=$RUNNER_TEMP/out/$vm; mkdir -p $O
V='$HOME/zfs/.github/worm-vm.sh'
SSH="ssh -o ConnectTimeout=10 -o ServerAliveInterval=15 -o ServerAliveCountMax=6 zfs@$vm"
con=/var/tmp/test_results/$vm/console.txt
up() {
	for _ in $(seq 60); do timeout 20 $SSH true 2>/dev/null && break; sleep 5; done
	timeout 120 $SSH "$V prep"
}
up; bad=0; i=0
while read -r kind t limit; do
	i=$((i + 1)); [ $((i % of)) = $((n % of)) ] || continue
	f=$O/$t.txt; c0=$(stat -c %s $con)
	arg=
	if [ $kind = mutant ]; then arg=$limit; limit=1800; fi
	timeout ${limit:-300} $SSH "$V $kind $t $arg" >$f 2>&1 </dev/null; rv=$?
	if [ $rv = 124 ] || [ $rv = 255 ]; then
		timeout 60 $SSH "$V stack" >$O/$t.ps 2>&1 </dev/null
		sleep 5
		echo "$vm HUNG $t ($rv)"
		sudo tail -c +$((c0 + 1)) $con | tail -c 200000 >$O/$t.console
		grep -aE 'VERIFY|ASSERT|PANIC|BUG:|Oops|blocked for|soft lockup|Out of memory' $O/$t.console | head -5
		sudo virsh reset $vm >/dev/null 2>&1 || sudo virsh start $vm; sleep 20; up
		bad=$((bad + 1))
	else
		echo "$vm rv=$rv $t"
		grep -aE '\[(FAIL|KILLED|SKIP)\]' $f
		[ $rv = 0 ] || bad=$((bad + 1))
	fi
done < .github/worm-list.$OS
echo "$vm: $bad bad"
[ $bad = 0 ]
