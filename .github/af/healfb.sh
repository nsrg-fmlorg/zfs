#!/bin/sh
# FreeBSD: heal.sh with the module and the tools of the change.
env ASSUME_ALWAYS_YES=YES pkg install -y gettext-runtime python3 >/dev/null 2>&1
tar -C / -xf /var/tmp/ko/draft-user.tgz && ldconfig -m /usr/local/lib || exit 1
kldstat -qn zfs.ko && kldunload zfs; mkdir -p /var/tmp/m /var/tmp/out && cp /var/tmp/ko/draft.ko /var/tmp/m/openzfs.ko && kldload /var/tmp/m/openzfs.ko || exit 1
export PATH=/usr/local/sbin:/usr/local/bin:$PATH; zfs version
sh /var/tmp/s/heal.sh >/var/tmp/out/heal.txt 2>&1; r=$?
cat /var/tmp/out/heal.txt; dmesg | grep -iE 'panic|assert|VERIFY' | head
exit $r
