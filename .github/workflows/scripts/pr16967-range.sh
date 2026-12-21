#!/bin/bash
# Set BASE, TIP and SKIP_SERIES for the later steps from the branch name.
set -eu
echo "TIP=$(git rev-parse HEAD~1)" >> $GITHUB_ENV
case $GITHUB_REF_NAME in
pr16967-aclscope-ci*)
	echo "BASE=$REBASED" >> $GITHUB_ENV
	echo "SKIP_SERIES=1" >> $GITHUB_ENV ;;
*)
	echo "BASE=$MASTER" >> $GITHUB_ENV
	echo "SKIP_SERIES=0" >> $GITHUB_ENV ;;
esac
cat $GITHUB_ENV
