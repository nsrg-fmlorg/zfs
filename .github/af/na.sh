#!/bin/bash
# acl/nfsv4/nfsacl_001 of openzfs/zfs#16967, with its python module installed:
# $1 = plain (the pull request alone) or full (with aclmode=full on top).
set -uxo pipefail
out=$RUNNER_TEMP/out; mkdir -p $out
git config --global advice.detachedHead false
p=$RUNNER_TEMP/w; git worktree add -q --detach $p $PR16967
if [ $1 = full ]; then
	git diff $BASE $TIP -- module include > $RUNNER_TEMP/tip.diff
	patch -d $p -f -p1 -i $RUNNER_TEMP/tip.diff < /dev/null
	python3 .github/af/p16967.py $p || exit 1
	perl -0pi -e 's/(zfs_acl_chmod\(S_ISDIR\(mode\), mode, B_TRUE,\s*[^;]*?,\s*)(\w+\);)/$1B_FALSE, 0, 0, $2/' $p/module/os/linux/zfs/zfs_acl.c
fi
(cd $p && ./autogen.sh >/dev/null 2>&1 && ./configure --enable-debug --with-config=all >/dev/null 2>&1 &&
    make -j$(nproc) -s >$out/build.log 2>&1) || { grep -B2 -A6 'error:' $out/build.log | head -60; exit 1; }
sudo $p/scripts/zfs-helpers.sh -i >/dev/null; sudo $p/scripts/zfs.sh || exit 1
run() {
	(cd $p && ./scripts/zfs-tests.sh -v -T nfsv4) > $out/$1.log 2>&1
	grep -E 'Test.*\[(PASS|FAIL|SKIP|KILLED)' $out/$1.log
	d=$(ls -d /var/tmp/test_results/2* | tail -1); sudo cat $d/log > $out/$1-full.txt
	grep -E 'Error|FAIL|ERROR|Ran |^OK' $out/$1-full.txt | head -40
}
run without
sudo python3 -c 'import libzfsacl'
(cd $p/lib/libzfsacl && ls && find . -name '*.so' -o -name '*.egg-info')
l=$(cd $p/lib/libzfsacl && find $PWD/build -maxdepth 1 -name 'lib*' | head -1); ls -R $l
sudo cp -r $l/. $(python3 -c 'import site; print(site.getsitepackages()[0])')/
sudo mkdir -p $(python3 -c 'import site; print(site.getsitepackages()[0])')/zfsacltests
sudo cp $p/lib/libzfsacl/zfsacltests/*.py $(python3 -c 'import site; print(site.getsitepackages()[0])')/zfsacltests/
sudo python3 -c 'import libzfsacl, zfsacltests; print(libzfsacl.__file__)' || exit 1
sudo install -m 755 $p/zfs_getnfs4facl $p/zfs_setnfs4facl /usr/local/bin/ || sudo install -m 755 $(find $p -name zfs_getnfs4facl -type f) $(find $p -name zfs_setnfs4facl -type f) /usr/local/bin/ || exit 1
head -1 /usr/local/bin/zfs_getnfs4facl
run with
