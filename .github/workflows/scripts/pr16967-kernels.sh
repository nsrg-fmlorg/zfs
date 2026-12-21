#!/bin/bash
# Build the module, base and tip, against several kernels and compare the
# W=1 warnings in the files the series touches.  Ubuntu 24.04's own 6.8 and
# HWE kernels are built on the runner; the mainline 7.0 and 7.3 headers are
# built with a newer toolchain, so those run in an Ubuntu 26.04 container.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
TIP=${TIP:-$(git rev-parse HEAD~1)}
git config --global advice.detachedHead false
git config --global --add safe.directory '*'

if [ "${IN_CONTAINER:-}" = "" ]; then
	sudo apt-get update -qq || true
	sudo apt-get install -y -qq build-essential autoconf automake libtool gawk \
	    libelf-dev libssl-dev uuid-dev libblkid-dev libudev-dev libtirpc-dev \
	    zlib1g-dev libaio-dev libattr1-dev libffi-dev python3-dev \
	    linux-headers-generic linux-headers-generic-hwe-24.04 >/dev/null
	kvers=$(ls -d /usr/src/linux-headers-*-generic | sed 's|.*/linux-headers-||' | sort -V)
	for k in $kvers; do
		IN_CONTAINER=no KVER=$k bash $0 one || true
	done
	mkdir -p $RUNNER_TEMP/debs
	for v in 7.0 7.3; do
		d=$RUNNER_TEMP/debs/$v; mkdir -p $d
		idx=$(curl -s https://kernel.ubuntu.com/mainline/v$v/amd64/)
		for f in $(echo "$idx" | grep -o 'linux-headers-[^"]*\.deb' | sort -u); do
			curl -s -o $d/$f https://kernel.ubuntu.com/mainline/v$v/amd64/$f
		done
	done
	docker run --rm -v $PWD:/src -v $RUNNER_TEMP:$RUNNER_TEMP -w /src \
	    -e RUNNER_TEMP=$RUNNER_TEMP -e BASE=$BASE -e TIP=$TIP -e IN_CONTAINER=yes \
	    ubuntu:26.04 bash .github/workflows/scripts/pr16967-kernels.sh
	cat $out/kernels.txt
	exit 0
fi

if [ "$IN_CONTAINER" = yes ]; then
	export DEBIAN_FRONTEND=noninteractive
	apt-get update -qq
	apt-get install -y -qq build-essential autoconf automake libtool gawk git \
	    libelf-dev libssl-dev uuid-dev libblkid-dev libudev-dev libtirpc-dev \
	    zlib1g-dev libaio-dev libattr1-dev libffi-dev python3-dev bc bison \
	    flex kmod cpio rsync libdw-dev >/dev/null
	gcc --version | head -1 | tee $out/container-gcc.txt
	for v in 7.0 7.3; do
		dpkg --force-depends -i $RUNNER_TEMP/debs/$v/*.deb >/dev/null
	done
	for k in $(ls -d /usr/src/linux-headers-*-generic | sed 's|.*/linux-headers-||' | sort -V); do
		IN_CONTAINER=no KVER=$k bash $0 one || true
	done
	exit 0
fi

# one kernel: KVER
files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
ksrc=/usr/src/linux-headers-$KVER
res=""
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	w=$RUNNER_TEMP/k-$KVER-$r
	rm -rf $w
	git worktree add -q --detach $w $rev
	log=$out/k-$KVER-$r.log
	if (cd $w && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel --with-linux=$ksrc --with-linux-obj=$ksrc \
	    >$log.configure 2>&1 &&
	    make -C module -j$(nproc) W=1 KCFLAGS=-Wno-error >/dev/null 2>$log) &&
	    ls $w/module/zfs.ko >/dev/null 2>&1; then
		res="$res $r=OK"
	else
		res="$res $r=FAIL"
		grep -E 'error' $log | head -30
		tail -20 $log.configure
	fi
	grep -E 'warning:' $log | sed -e "s|$w/||" -e 's/:[0-9]*:[0-9]*:/:/' |
	    grep -E "^($files):" | sort -u > $out/k-$KVER-$r.txt
	git worktree remove --force $w
done
new=$(comm -13 $out/k-$KVER-base.txt $out/k-$KVER-tip.txt | tee $out/k-$KVER-new.txt | wc -l)
echo "$KVER$res new-W1-warnings=$new" | tee -a $out/kernels.txt
