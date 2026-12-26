#!/bin/sh
# pair.sh create|chmod A B: the results with A and with B must be the same
set -u
what=$1 a=$2 b=$3 out=/var/tmp/out fail=0
mkdir -p /var/tmp/ko $out
cp /var/tmp/kos/$a.ko /var/tmp/ko/base.ko
for i in new draft; do cp /var/tmp/kos/$b.ko /var/tmp/ko/$i.ko; done
cd /var/tmp/s
# n FILE1 FILE2: count and compare, without the name of the module
same() {
	sed "s/^base //" $1 > $1.c; sed "s/^draft //" $2 > $2.c
	n=$(wc -l < $1.c)
	[ $n -gt 0 ] || fail=1
	if cmp $1.c $2.c; then echo "RESULT $a $b $(basename $1) $n lines, same"
	else echo "RESULT $a $b $(basename $1) $n lines, DIFFERENT $(diff $1.c $2.c | grep -c '^<')"; diff $1.c $2.c | head -20; fail=1; fi
}
case $what in
create)
	for ai in "restricted" "noallow discard" "passthrough passthrough-x"; do
		for w in acl special; do
			sh run.sh $w $ai || fail=1
			set -- $ai; same $out/$w-$1-base.txt $out/$w-$1-new.txt
		done
	done ;;
chmod)
	sh chm2.sh || fail=1
	same $out/chm2-base.txt $out/chm2-draft.txt; same $out/nfs-base.txt $out/nfs-draft.txt
	grep -c 'rc 0' $out/chm2-draft.txt
	# with the three together, creation is not that of the one alone
	[ $b = all ] || for ai in "restricted" "noallow discard" "passthrough passthrough-x"; do
		sh create.sh $ai || fail=1
		set -- $ai; same $out/acl-$1-base.txt $out/acl-$1-draft.txt
	done ;;
esac
echo "RESULT exit $fail"
exit $fail
