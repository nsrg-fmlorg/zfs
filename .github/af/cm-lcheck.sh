#!/bin/bash
# Build each commit; W=1, W=2 and sparse on the touched files, base against
# tip; ZTS -T acl on the tip.
set -uxo pipefail
out=$RUNNER_TEMP/out
mkdir -p $out
git config --global advice.detachedHead false
fail=0
# The packaged sparse is too old for the runner's kernel; build it.
git clone -q --depth 1 https://git.kernel.org/pub/scm/devel/sparse/sparse.git $RUNNER_TEMP/sparse
make -C $RUNNER_TEMP/sparse -j$(nproc) -s >/dev/null && export PATH=$RUNNER_TEMP/sparse:$PATH
sparse --version || exit 1
: > $out/series.txt
for c in $(git rev-list --reverse $BASE..$TIP); do
	git checkout -q $c
	s=$(git log -1 --format='%h %s')
	if ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >$out/series-$(git log -1 --format=%h).log 2>&1; then
		echo "OK   $s" >> $out/series.txt
	else
		echo "FAIL $s" >> $out/series.txt
		tail -40 $out/series-$(git log -1 --format=%h).log
		fail=1
	fi
done
cat $out/series.txt
[ $fail = 0 ] || exit 1

files=$(git diff --name-only $BASE $TIP -- '*.c' '*.h' | tr '\n' '|' | sed 's/|$//')
for r in base tip; do
	rev=$BASE; [ $r = tip ] && rev=$TIP
	git worktree add -q --detach $RUNNER_TEMP/w-$r $rev
	(cd $RUNNER_TEMP/w-$r && ./autogen.sh >/dev/null 2>&1 &&
	    ./configure --with-config=kernel >/dev/null &&
	    make -C module -j$(nproc) W=12 C=2 CHECK=sparse KCFLAGS=-Wno-error \
	    >$out/w1-$r.out 2>$out/w1-$r.log)
	grep -c 'CHECK' $out/w1-$r.out || exit 1
	
	grep -E 'warning:|error:' $out/w1-$r.log | sed -e "s|$RUNNER_TEMP/w-$r/||" \
	    -e 's/:[0-9]*:[0-9]*:/:/' | grep -E "^($files):" | sort -u > $out/w1-$r.txt
	grep -cE 'warning:|error:' $out/w1-$r.log
done
wc -l $out/w1-base.txt $out/w1-tip.txt
comm -13 $out/w1-base.txt $out/w1-tip.txt | tee $out/w1-new.txt
[ -s $out/w1-new.txt ] && fail=1

zts() { # label dir
	(cd $2 && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
	    make -j$(nproc) -s >/dev/null 2>&1) || { echo "build $1 failed"; return 1; }
	sudo $2/scripts/zfs-helpers.sh -i
	sudo $2/scripts/zfs.sh || return 1
	cat /sys/module/zfs/version
	(cd $2 && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-$1.log 2>&1; rc=$?
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-$1.log | tee $out/zts-$1-summary.txt
	sed -n '/^Results Summary/,$p' $out/zts-$1.log
	sudo $2/scripts/zfs.sh -u
	sudo $2/scripts/zfs-helpers.sh -r >/dev/null
	return $rc
}
Bm=$((0x80|0x8|0x20000|0x100000))
gcc -Wall -o $RUNNER_TEMP/setacl $RUNNER_TEMP/fu-lx-setacl.c || exit 1
SA="sudo $RUNNER_TEMP/setacl"
v=$RUNNER_TEMP/vd; mkdir -p $v
fpool() { # label dir: the pool made on FreeBSD
	local x um
	xz -dc $RUNNER_TEMP/fbsd/fi.img.xz > $v/fi.img
	sudo $2/zpool import -d $v fi || return 1
	for x in d n; do
		echo "$1 | fbsd pool fi/$x acltype $(sudo $2/zfs get -H -o value acltype fi/$x)"
		for um in 022 077; do
			sudo sh -c "umask $um; touch /fi/$x/top/f$um; mkdir /fi/$x/top/d$um; touch /fi/$x/top/d$um/g"
			echo "$1 | fbsd pool fi/$x umask $um: file $(sudo stat -c %A /fi/$x/top/f$um) dir $(sudo stat -c %A /fi/$x/top/d$um) file one level down $(sudo stat -c %A /fi/$x/top/d$um/g)"
		done
		sudo sh -c "umask 022; touch /fi/$x/dw/f; mkdir /fi/$x/dw/d; touch /fi/$x/dw/d/g; umask 002; touch /fi/$x/gw/f"
		echo "$1 | fbsd pool fi/$x everyone@ write denied, umask 022: file $(sudo stat -c %A /fi/$x/dw/f) dir $(sudo stat -c %A /fi/$x/dw/d) file one level down $(sudo stat -c %A /fi/$x/dw/d/g); group@ write denied, umask 002: file $(sudo stat -c %A /fi/$x/gw/f)"
	done
	sudo $2/zpool destroy fi; rm -f $v/fi.img
}
lpool() { # label dir: ACLs set on Linux, #16967 only
	local ai am d um
	truncate -s 256M $v/l.img
	sudo $2/zpool create -O acltype=nfsv4 -O mountpoint=/l l $v/l.img || return 1
	for ai in noallow restricted passthrough passthrough-x; do for am in discard groupmask passthrough restricted; do
		sudo $2/zfs create -o aclinherit=$ai -o aclmode=$am l/$ai-$am
		d=/l/$ai-$am/top; sudo mkdir $d
		$SA $d 0:3:owner@:$((0x1f01ff)) 0:3:group@:$((0x27|Bm)) 0:3:everyone@:$((0x21|Bm)) 0:3:u2999:$((0x27|Bm))
		for um in 022 077; do
			sudo sh -c "umask $um; touch $d/f$um; mkdir $d/d$um; touch $d/d$um/g"
			echo "$1 | aclinherit=$ai aclmode=$am umask $um: file $(sudo stat -c %A $d/f$um) dir $(sudo stat -c %A $d/d$um) file one level down $(sudo stat -c %A $d/d$um/g)"
		done
		[ $am = discard ] && { $SA $d/f077; $SA $d/d077; } | sed "s/^/$1 |     /"
	done; done
	sudo $2/zpool destroy l; rm -f $v/l.img
}
load() { sudo $1/scripts/zfs-helpers.sh -i >/dev/null; sudo $1/scripts/zfs.sh && echo "loaded $(cat /sys/module/zfs/version) $(cat /sys/module/zfs/srcversion)"; }
unload() { sudo $1/scripts/zfs.sh -u; sudo $1/scripts/zfs-helpers.sh -r >/dev/null; }
bld() { (cd $1 && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 && make -j$(nproc) -s >$out/bld.log 2>&1) || { grep -A5 'error:' $out/bld.log | head -40; exit 1; }; }

git diff $BASE $TIP -- module/os/linux > $RUNNER_TEMP/tip.diff
for x in base:$BASE tip:$TIP; do
	l=${x%%:*}; w=$RUNNER_TEMP/w-$l
	bld $w; load $w || exit 1
	fpool master-$l $w | tee -a $out/create.txt
	unload $w
	p=$RUNNER_TEMP/w-16967-$l
	git worktree add -q --detach $p $PR16967
	[ $l = tip ] && { patch -d $p -f -p1 -i $RUNNER_TEMP/tip.diff < /dev/null || exit 1
		# #16967 has one more caller, which applies a mode as chmod does.
		sed -i 's/zfs_acl_chmod(S_ISDIR(mode), mode, B_TRUE,/zfs_acl_chmod(S_ISDIR(mode), mode, B_FALSE, B_TRUE,/' $p/module/os/linux/zfs/zfs_acl.c
		grep -n 'zfs_acl_chmod(' $p/module/os/linux/zfs/zfs_acl.c; }
	bld $p; load $p || exit 1
	fpool 16967-$l $p | tee -a $out/create.txt
	lpool 16967-$l $p | tee -a $out/create.txt
	(cd $p && ./scripts/zfs-tests.sh -v -T acl) > $out/zts-16967-$l.log 2>&1
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/zts-16967-$l.log | tee $out/zts-16967-$l-summary.txt
	sed -n '/^Results Summary/,$p' $out/zts-16967-$l.log
	unload $p
done
zts tip $RUNNER_TEMP/w-tip || fail=1
exit $fail
