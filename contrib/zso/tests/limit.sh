#!/bin/bash
# limit.sh seconds command...: when it takes too long, show where it waits.
N=$1; shift
setsid "$@" & P=$!
i=0
while kill -0 $P 2>/dev/null; do
	sleep 1; i=$((i + 1))
	[ $i -lt "$N" ] && continue
	echo "limit.sh: $1 did not finish in $N s"
	for p in $(ps -o pid= -s $P); do
		echo "== $p $(tr '\0' ' ' < /proc/$p/cmdline)"
		for t in /proc/$p/task/*; do echo "-- $(cat $t/comm)"
			head -12 $t/stack; done
	done 2>/dev/null | head -400
	echo "== blocked"; echo w > /proc/sysrq-trigger; sleep 1
	kill -KILL -- -$P; wait $P; exit 124
done
wait $P
