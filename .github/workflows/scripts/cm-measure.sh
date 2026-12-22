#!/bin/sh
# What creation gives, with the ZFS that is loaded.  $1: label
set -u
L=$1; Z=${Z:-}
pw groupadd proj -g 3100 2>/dev/null; pw groupadd other -g 3101 2>/dev/null
for u in m1:2101 m2:2102; do pw useradd ${u%:*} -u ${u#*:} -g proj -m 2>/dev/null; done
pw useradd out -u 2103 -g other -m 2>/dev/null
truncate -s 256m /var/tmp/m.img
zpool create -O mountpoint=/m m /var/tmp/m.img || exit 1
chmod 755 /m
as() { u=$1; shift; su -m $u -c "$*" >/dev/null 2>&1 && echo ok || echo refused; }
show() { echo "$L | $1 | $(stat -f %Sp $2)"; getfacl -q $2 | sed 's/^/      /'; }
echo "##### $L module $(sysctl -n vfs.zfs.version.module)"
for ai in restricted passthrough; do
	zfs create -o aclinherit=$ai m/$ai
	d=/m/$ai/shared; mkdir $d; chown root:proj $d; chmod 770 $d
	setfacl -a 0 owner@:modify_set:fd:allow $d
	setfacl -a 1 group@:modify_set:fd:allow $d
	setfacl -a 2 everyone@::fd:allow $d
	for um in 022 002 077; do
		su -m m1 -c "umask $um; echo a > $d/f$um; mkdir $d/d$um"
		show "shared $ai umask $um file" $d/f$um
		show "shared $ai umask $um dir" $d/d$um
		echo "$L | shared $ai umask $um: m2 write file $(as m2 "echo b >> $d/f$um"), m2 create in dir $(as m2 "touch $d/d$um/x"), out read $(as out "cat $d/f$um")"
	done
	# The same, with the group named instead of group@.
	d=/m/$ai/named; mkdir $d; chown root:proj $d; chmod 770 $d
	setfacl -a 0 group:proj:modify_set:fd:allow $d
	su -m m1 -c "umask 022; echo a > $d/f; mkdir $d/d"
	show "named $ai umask 022 file" $d/f
	echo "$L | named $ai umask 022: m2 write file $(as m2 "echo b >> $d/f"), m2 create in dir $(as m2 "touch $d/d/x")"
done
for ai in restricted noallow; do
	zfs create -o aclinherit=$ai m/deny-$ai
	d=/m/deny-$ai/d; mkdir $d; chown m1:proj $d; chmod 775 $d
	setfacl -a 0 everyone@:delete:fd:deny $d
	su -m m1 -c "umask 002; echo a > $d/f; mkdir $d/s; echo a > $d/s/g"
	show "deny-delete $ai file" $d/f
	show "deny-delete $ai dir" $d/s
	echo "$L | deny-delete $ai: owner unlink $(as m1 "rm -f $d/f"), member unlink one level down $(as m2 "rm -f $d/s/g")"
	d=/m/deny-$ai/w; mkdir $d; chown m1:proj $d; chmod 775 $d
	setfacl -a 0 everyone@:write_data/append_data:fi:deny $d
	su -m m1 -c "umask 022; echo a > $d/f"
	show "deny-write $ai file" $d/f
	echo "$L | deny-write $ai: owner write $(as m1 "echo b >> $d/f")"
	d=/m/deny-$ai/dc; mkdir $d; chown m1:proj $d; chmod 775 $d
	setfacl -a 0 group@:delete_child:d:deny $d
	su -m m1 -c "umask 002; mkdir $d/s; echo a > $d/s/g"
	show "deny-delete_child $ai dir" $d/s
	echo "$L | deny-delete_child $ai: member unlink one level down $(as m2 "rm -f $d/s/g")"
done
# Inherited deny entries against the umask: who reads and writes the new file.
zfs create m/dn
i=0
for c in "group@:write_data/append_data 002" "group@:write_data/append_data 022" "everyone@:read_data 022" \
    "everyone@:write_data/append_data 022" "everyone@:write_data/append_data 002" \
    "everyone@:write_data/append_data 000" "everyone@:write_data/append_data 070"; do
	e=${c% *}; um=${c#* }; i=$((i+1)); d=/m/dn/t$i; mkdir $d; chown m1:proj $d; chmod 777 $d
	setfacl -a 0 $e:fd:deny $d
	su -m m1 -c "umask $um; echo a > $d/f; mkdir $d/s; echo a > $d/s/g"
	show "deny $e umask $um file" $d/f
	echo "$L | deny $e umask $um: read m1 $(as m1 "cat $d/f") m2 $(as m2 "cat $d/f") out $(as out "cat $d/f"); write m1 $(as m1 "echo b >> $d/f") m2 $(as m2 "echo b >> $d/f") out $(as out "echo b >> $d/f"); one level down $(stat -f %Sp $d/s/g) write m2 $(as m2 "echo b >> $d/s/g")"
done
d=/m/dn/order; mkdir $d; chown m1:proj $d; chmod 777 $d
setfacl -a 0 owner@:rwxp:fd:allow $d; setfacl -a 1 everyone@:read_data:fd:deny $d
su -m m1 -c "umask 022; echo a > $d/f"
show "allow owner@ then deny everyone@ read, umask 022 file" $d/f
echo "$L | allow owner@ then deny everyone@ read, umask 022: read m1 $(as m1 "cat $d/f") m2 $(as m2 "cat $d/f") out $(as out "cat $d/f")"
cd /; zpool destroy m; rm -f /var/tmp/m.img
