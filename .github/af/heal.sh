#!/bin/sh
# heal.sh: corrective receives of streams with the aclmode_full flag, and
# streams of volumes, below a file system with aclmode=full and with the flag
# set by hand.  Runs as root with zfs, zpool, zdb, zhack and python3 in PATH.
here=$(cd "$(dirname "$0")" && pwd)
d=/var/tmp/heal; rm -rf $d; mkdir -p $d/v; w=$d/w; mkdir $w
n=0 bad=0
is() { n=$((n + 1)); if [ "$2" = "$3" ]; then echo "ok   $1: $3"; else bad=$((bad + 1)); echo "BAD  $1: $3, not $2"; fi; }
rc() { "$@" >$w/err 2>&1; r=$?; [ $r = 0 ] && echo yes || echo no; }
recv() { f=$1; shift; zfs receive "$@" <$f; }
prop() { zfs get -H -o value,source aclmode $1 | tr '\t' ' '; }
feat() { zpool get -H -o value feature@aclmode_full $1; }
flag() { zstream dump $1 | awk '/features =/ { print $3 }' | python3 -c 'import sys; print("yes" if any(int(x, 16) >> 31 & 1 for x in sys.stdin) else "no")'; }
ex() { i=0; until zpool export $1 2>$w/exerr; do i=$((i + 1)); [ $i -lt 20 ] || { cat $w/exerr; exit 1; }; sleep 1; done; }
im() { zpool import -l -d $d/v $1 </dev/null >/dev/null 2>&1; zpool list -H -o name $1 >/dev/null || exit 1; }
reimport() { ex $1; im $1; }
# How many dsl_dirs the feature counts.
count() { ex $1; zhack -d $d/v feature stat $1 | awk '/aclmode_full = / { print $3; exit }'; im $1; }
digest() { zfs send ${2:-} $1 2>/dev/null >$w/dg && python3 $here/flag.py data $w/dg - || echo unreadable; }
wvol() { i=0; while [ ! -e /dev/zvol/$1 ] && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done; dd if=/dev/urandom of=/dev/zvol/$1 bs=64k count=16 2>/dev/null; sync; }
# Overwrite the first sector of each data block of an object.
corrupt() { # pool dataset object
	zpool sync $1
	zdb -ddddd $2 $3 | awk '$2 == "L0" { split($3, a, ":"); print a[2] }' >$w/blocks
	ex $1
	while read -r off; do
		dd if=/dev/urandom of=$d/v/$1 bs=512 count=1 conv=notrunc seek=$(((0x$off + 4194304) / 512)) 2>/dev/null
	done <$w/blocks
	im $1
	echo "     $(wc -l <$w/blocks | tr -d ' ') blocks of $2 overwritten"
}
heal() { # what pool dataset snap object stream sendopt
	b=$(digest $3@$4 $7); corrupt $2 $3@$4 $5
	is "$1: read before the healing" unreadable "$(digest $3@$4 $7)"
	is "$1: healed" yes "$(rc recv $6 -c $3@$4)"; cat $w/err
	reimport $2
	is "$1: the data" "$b" "$(digest $3@$4 $7)"
}

for p in src new old; do truncate -s 512m $d/v/$p; done
zpool create -O mountpoint=/heal_src src $d/v/src && zpool create -O mountpoint=/heal_new new $d/v/new &&
    zpool create -O mountpoint=/heal_old -o feature@aclmode_full=disabled old $d/v/old || exit 1
echo 12345678 >$w/key

echo "== corrective receive"
zfs create -o aclmode=full src/f; zfs create src/plain; zfs create src/later
zfs create -o aclmode=full -o encryption=on -o keyformat=passphrase -o keylocation=file://$w/key src/enc
for f in f plain later enc; do dd if=/dev/urandom of=/heal_src/$f/a bs=128k count=8 2>/dev/null; done; sync
zfs snapshot -r src@s
o() { ls -i "$1" | awk '{ print $1 }'; }
zfs send src/f@s >$w/f; zfs send -p src/f@s >$w/fp; zfs send -w src/enc@s >$w/encw; zfs send src/enc@s >$w/enc; zfs send src/later@s >$w/later0
dd if=/dev/urandom of=/heal_src/f/b bs=128k count=8 2>/dev/null; sync; zfs snapshot src/f@t; zfs send -i @s src/f@t >$w/fi
for s in f fp encw enc fi; do is "flag of the stream $s" yes "$(flag $w/$s)"; done
is "flag of the stream later0" no "$(flag $w/later0)"
is "dirs counted in src" 2 "$(count src)"

heal "full stream" src src/f s $(o /heal_src/f/a) $w/f
heal "stream with properties" src src/f s $(o /heal_src/f/a) $w/fp
heal "incremental" src src/f t $(o /heal_src/f/b) $w/fi
echo "     aclmode after -p: $(prop src/f)"
heal "raw" src src/enc s $(o /heal_src/enc/a) $w/encw -w
heal "not raw, encrypted" src src/enc s $(o /heal_src/enc/a) $w/enc
is "aclmode, raw" "full local" "$(prop src/enc)"
is "dirs counted in src" 2 "$(count src)"

echo "-- a target that does not have the value"
recv $w/f new/set; zfs set aclmode=restricted new/set
heal "set to restricted" new new/set s $(o /heal_new/set/a) $w/f
is "aclmode" "restricted local" "$(prop new/set)"
recv $w/f -x aclmode new/x
heal "received with -x" new new/x s $(o /heal_new/x/a) $w/f
is "aclmode" "discard default" "$(prop new/x)"
is "aclmode, received" full "$(zfs get -H -o received aclmode new/x)"
recv $w/later0 new/later; zfs set aclmode=full src/later; zfs send src/later@s >$w/later1; zfs send -p src/later@s >$w/later2
is "flag of the stream later1" yes "$(flag $w/later1)"
c=$(count new)
heal "the source was set to full later" new new/later s $(o /heal_new/later/a) $w/later1
is "aclmode" "discard default" "$(prop new/later)"
is "dirs counted in new" "$c" "$(count new)"
heal "the same with -p" new new/later s $(o /heal_new/later/a) $w/later2
is "aclmode, the property of the stream" "full received" "$(prop new/later)"
zfs send src/plain@s >$w/plain; recv $w/plain -o compression=gzip new/plain; zfs set compression=lz4 src/plain; zfs send -p src/plain@s >$w/plainp
is "a corrective receive with -p, any stream" yes "$(rc recv $w/plainp -c new/plain@s)"
echo "     compression was gzip local, is $(zfs get -H -o value,source compression new/plain)"

echo "-- a pool without the feature"
recv $w/later0 old/later
b=$(digest old/later@s); corrupt old old/later@s $(o /heal_old/later/a)
is "healing with the flag" no "$(rc recv $w/later1 -c old/later@s)"; cat $w/err
is "aclmode" "discard default" "$(prop old/later)"; is "feature" disabled "$(feat old)"
is "healing without the flag" yes "$(rc recv $w/later0 -c old/later@s)"; cat $w/err; reimport old
is "the data" "$b" "$(digest old/later@s)"

echo "-- wrong uses leave nothing"
is "healing what is not there" no "$(rc recv $w/f -c new/none@s)"
is "healing another snapshot" no "$(rc recv $w/f -c new/later@s)"
for x in $(zfs list -H -o name -d 1 new | sed 1d); do zfs destroy -r $x; done
is "dirs counted in new, all destroyed" 0 "$(count new)"; is "feature" enabled "$(feat new)"

echo "== volumes"
zfs create -o aclmode=full src/d; zfs create src/d/sub; zfs create -s -V 16m src/d/v; wvol src/d/v
zfs create -o aclmode=full src/e; zfs create -s -V 16m -o encryption=on -o keyformat=passphrase -o keylocation=file://$w/key src/e/ve; wvol src/e/ve
zfs snapshot -r src/d@s; zfs snapshot -r src/e@s; wvol src/d/v; zfs snapshot -r src/d@t
zfs send src/d/v@s >$w/v; zfs send -p src/d/v@s >$w/vp; zfs send -i @s src/d/v@t >$w/vi; zfs send -w src/e/ve@s >$w/vw; zfs send -R src/d@t >$w/R; zfs send src/d@s >$w/ds
for s in v vp vi vw; do is "flag of the stream $s" no "$(flag $w/$s)"; done
is "flag of the file system above" yes "$(flag $w/ds)"
for p in old new; do
	is "$p receives v" yes "$(rc recv $w/v $p/v)"; is "$p receives vi" yes "$(rc recv $w/vi -F $p/v)"
	is "$p receives vp" yes "$(rc recv $w/vp $p/vp)"; is "$p receives vw" yes "$(rc recv $w/vw $p/vw)"
	is "$p, the data" "$(digest src/d/v@s)" "$(digest $p/v@s)"
	is "$p, the data of the encrypted volume" "$(digest src/e/ve@s -w)" "$(digest $p/vw@s -w)"
	for v in v vp vw; do zfs destroy -r $p/$v; done
done
is "feature of old" disabled "$(feat old)"; is "feature of new" enabled "$(feat new)"
is "old receives -R" no "$(rc recv $w/R old/R)"; cat $w/err
is "new receives -R" yes "$(rc recv $w/R new/R)"; cat $w/err
zfs list -H -r -o name,type,aclmode old new | sed 's/^/     /'
is "the volume of -R" "$(digest src/d/v@t)" "$(digest new/R/v@t)"
is "dirs counted in new" 1 "$(count new)"
b=$(digest new/R/v@s)
heal "a volume below aclmode=full" new new/R/v s 1 $w/v
is "dirs counted in new" 1 "$(count new)"
zfs destroy -r new/R; is "feature of new" enabled "$(feat new)"

echo "-- the flag set by hand on the stream of a volume"
python3 $here/flag.py keep $w/v $w/keep || exit 1
is "flag.py reads the records" yes "$(rc cmp $w/v $w/keep)"
python3 $here/flag.py set $w/v $w/vbad; python3 $here/flag.py set $w/vi $w/vibad; python3 $here/flag.py set $w/vw $w/vwbad
is "flag of vbad" yes "$(flag $w/vbad)"
for s in vbad vwbad; do
	echo "     new receives $s: $(rc recv $w/$s new/$s)"; cat $w/err
	is "$s: feature" enabled "$(feat new)"; is "$s: dirs counted" 0 "$(count new)"
	is "$s: the data" "$(digest src/$([ $s = vbad ] && echo d/v || echo e/ve)@s $([ $s = vwbad ] && echo -w))" "$(digest new/$s@s $([ $s = vwbad ] && echo -w))"; zfs destroy -r new/$s
done
recv $w/v new/v; echo "     new receives vibad: $(rc recv $w/vibad -F new/v)"; cat $w/err
is "vibad: feature" enabled "$(feat new)"
heal "a volume with vbad" new new/v s 1 $w/vbad
is "vbad, healing: feature" enabled "$(feat new)"
echo "     old receives vbad: $(rc recv $w/vbad old/vbad)"; cat $w/err
for x in $(zfs list -H -o name -d 1 new | sed 1d); do zfs destroy -r $x; done
is "feature, all destroyed" enabled "$(feat new)"; is "dirs counted in new" 0 "$(count new)"

for p in src new old; do zpool scrub -w $p; zpool status -x $p; zpool destroy $p; done
echo "$n checks, $bad bad"
[ $bad = 0 ]
