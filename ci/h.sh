#!/bin/sh
# h.sh step [variant] : host side
. ci/ver
R=$PWD
mkdir -p $R/out
case $1 in
deps)
	sudo apt-get -qq update
	sudo DEBIAN_FRONTEND=noninteractive apt-get -qq install -y virtme-ng \
	    qemu-system-x86 zstd build-essential bc bison flex libelf-dev \
	    libssl-dev autoconf automake libtool gawk uuid-dev libblkid-dev \
	    libudev-dev zlib1g-dev libaio-dev libattr1-dev libtirpc-dev \
	    python3 python3-setuptools python3-cffi libffi-dev \
	    libcurl4-openssl-dev >/dev/null || exit 1
	sudo chmod 666 /dev/kvm; ls -l /dev/kvm
	gcc -O2 -Wall -o $R/out/nx ci/nx.c || exit 1
	sudo install -m 755 $R/out/nx /usr/local/bin/nx
	vng --version; vng --help > $R/out/vng-help.txt 2>&1
	nproc; free -g | head -2; df -h / | tail -1
	;;
kbuild)
	cd $HOME || exit 1
	curl -fsSL https://codeload.github.com/truenas/linux/tar.gz/$KSHA | tar xz || exit 1
	mv linux-$KSHA lk && cd lk || exit 1
	sh $R/ci/kcfg.sh $2 > $R/out/kcfg.log 2>&1 || { tail -40 $R/out/kcfg.log; exit 1; }
	tail -20 $R/out/kcfg.log
	make -j$(nproc) > $R/out/kbuild.log 2>&1 || { tail -60 $R/out/kbuild.log; exit 1; }
	tail -3 $R/out/kbuild.log; ls -l arch/x86/boot/bzImage; make -s kernelrelease
	cd $HOME && tar -I 'zstd -T0 -3' -cf lk.tar.zst lk && ls -l lk.tar.zst
	;;
kunpack)
	cd $HOME && tar -I zstd -xf lk.tar.zst && ls -l lk/arch/x86/boot/bzImage
	;;
zbuild)
	cd $HOME || exit 1
	git clone -q --filter=blob:none https://github.com/truenas/zfs zb || exit 1
	cd zb && git checkout -q $ZSHA && git fetch -q origin $ZFIX || exit 1
	git log -1 --format='%H %s'
	sh autogen.sh > $R/out/zconf.log 2>&1
	./configure --with-linux=$HOME/lk >> $R/out/zconf.log 2>&1 || { tail -40 $R/out/zconf.log; exit 1; }
	make -j$(nproc) -s > $R/out/zbuild.log 2>&1 || { tail -60 $R/out/zbuild.log; exit 1; }
	mkdir -p mods/stock mods/fixed mods/instr
	cp module/spl.ko module/zfs.ko mods/stock/ || exit 1
	git cherry-pick -n $ZFIX || exit 1
	git diff --cached --stat
	make -C module -j$(nproc) -s > $R/out/zfixed.log 2>&1 || { tail -40 $R/out/zfixed.log; exit 1; }
	cp module/spl.ko module/zfs.ko mods/fixed/
	git reset -q --hard
	python3 $R/ci/instr.py module/os/linux/zfs/zfs_acl.c && git diff --stat
	make -C module -j$(nproc) -s > $R/out/zinstr.log 2>&1 || { tail -40 $R/out/zinstr.log; exit 1; }
	cp module/spl.ko module/zfs.ko mods/instr/
	git checkout -q module/os/linux/zfs/zfs_acl.c
	ls -l mods/*/
	sudo make install > $R/out/zinst.log 2>&1; sudo ldconfig
	which zpool zfs || { tail -30 $R/out/zinst.log; exit 1; }
	cd $HOME && tar -I 'zstd -T0 -3' -cf zb.tar.zst zb && ls -l zb.tar.zst
	;;
zunpack)
	cd $HOME && tar -I zstd -xf zb.tar.zst && cd zb || exit 1
	sudo make install > $R/out/zinst.log 2>&1; sudo ldconfig
	which zpool zfs || { tail -30 $R/out/zinst.log; exit 1; }
	;;
test)
	K=$HOME/lk/arch/x86/boot/bzImage
	run() {
		n=$1; a=$2; shift 2
		echo "=== $n"
		timeout -s KILL 900 vng -r $K --user root --cpus 2 --memory 6G \
		    --verbose --append "$a" -- sh $R/ci/g.sh "$@" \
		    > $R/out/$n.log 2>&1
		echo "vng rc $?" >> $R/out/$n.log
		grep -aE '^(###|nx:|rc |vng rc)|BUG|KASAN|Redzone|fortify|detected buffer|Oops' \
		    $R/out/$n.log | cut -c1-220 | head -150
	}
	if [ "$2" = k ]; then
		run k-base "kasan_multi_shot" base stock
		run k-fixed "kasan_multi_shot" base fixed
	else
		run p-base "loglevel=7" base stock
		run p-slub "slub_debug=FZ" slub stock
		run p-slubu "slub_debug=FZU" slub stock
		run p-instr "loglevel=7" instr instr
		run p-fixed "loglevel=7" base fixed
		run p-e3 "loglevel=7" e3 stock
		run p-e2 "loglevel=7" e2 stock
	fi
	ls -l $R/out
	;;
esac
