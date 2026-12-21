#!/bin/sh
# After the Linux client: read everything back after export/import, and
# look at what is on disk.
set -x
D=/var/tmp/ace; O=$D/out; cd $D
service nfsd stop; service mountd stop
ls -li /t/fs
zpool export t && zpool import -d $D t || exit 1
for f in /t/fs/*; do ./fbsd_ace get $f; done
zpool sync t
for f in /t/fs/*; do echo "obj $(ls -i $f | awk '{print $1}') $f"; done
sh ./zdbscan.sh t t/fs fs $O
zpool destroy t
