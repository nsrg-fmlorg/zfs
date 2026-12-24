#!/usr/bin/env bash
# in the test VM: worm-vm.sh prep | worm-vm.sh test NAME | worm-vm.sh tags TAG
export PATH=$PATH:/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/sbin:/usr/local/bin
R=/var/tmp/test_results
if [ $(uname) = FreeBSD ]; then T=/usr/local/share/zfs; else T=/usr/share/zfs; fi
last() { ls -td $R/2*/ | head -1; }
case $1 in
prep)
	sudo rm -f /etc/zfs/zpool.cache
	if [ $(uname) = FreeBSD ]; then
		cd $HOME
		sudo kldstat -n zfs 2>/dev/null && sudo kldunload zfs
		sudo -E ./zfs/scripts/zfs.sh || exit 1
		sudo sysctl debug.debugger_on_panic=0 >/dev/null
		sudo mount -o noatime /dev/vtbd1 /mnt 2>/dev/null || {
			sudo newfs -U -t -L tmp /dev/vtbd1 >/dev/null
			sudo mount -o noatime /dev/vtbd1 /mnt
		}
	else
		sudo modprobe zfs || exit 1
		echo 1 | sudo tee /sys/module/spl/parameters/spl_panic_halt >/dev/null
		sudo sysctl -q kernel.hung_task_timeout_secs=60 kernel.hung_task_warnings=30
		sudo blkid /dev/vdb >/dev/null || sudo mkfs.xfs -fq /dev/vdb
		sudo mount -o noatime /dev/vdb /mnt
		sudo dmesg -n 8
	fi
	sudo mkdir -p /mnt/t; sudo chmod 1777 /mnt/t
	;;
test)
	$T/zfs-tests.sh -vKO -d /mnt/t -s 3GB -t "$2"; rv=$?
	[ $rv = 0 ] || { echo "== log"; awk '/Performing test-fail/{exit} {print}' $(last)log | tail -40; }
	exit $rv ;;
tags)
	$T/zfs-tests.sh -vKO -d /mnt/t -s 3GB -T "$2"; rv=$?
	[ $rv = 0 ] || { echo "== log"; grep -a "\[FAIL\]" -A40 $(last)log | grep -aE "FAIL|ERROR|SUCCESS" | tail -300; }
	exit $rv ;;
mutant)
	# take one guard out, and run the test that has to notice
	cd $HOME/zfs || exit 9
	git checkout -q -- module
	python3 .github/mut.py $2 || exit 9
	[ -f .mutconf ] || { ./configure --with-config=kernel --enable-debug >/mnt/t/conf.log 2>&1 && touch .mutconf; } || { tail /mnt/t/conf.log; exit 9; }
	make -j$(nproc) -C module modules >/mnt/t/mut.log 2>&1 || { tail -20 /mnt/t/mut.log; exit 9; }
	git checkout -q -- module
	sync
	sudo rmmod zfs || exit 9
	sudo insmod module/zfs.ko || exit 9
	$0 test $3 ;;
stack)
	if [ $(uname) = FreeBSD ]; then sudo procstat -kka; else
		echo w | sudo tee /proc/sysrq-trigger
		ps -eo pid,stat,etimes,wchan:32,args | grep -v '\]$'
	fi ;;
esac
