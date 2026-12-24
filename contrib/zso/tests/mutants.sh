#!/bin/bash
# Break one rule at a time.  The tests must notice, or they show nothing.
HERE=$(cd "$(dirname "$0")" && pwd)
missed=0
try() { # rule, test, what must fail
	out=$(ZSO_BREAK=$1 "$HERE/cache.sh" $2 2>&1)
	if echo "$out" | grep -q "FAIL  $3"; then
		echo "  ok    without '$1', $2 fails: $(echo "$out" |
		    grep "FAIL  $3" | head -1)"
	else
		echo "  FAIL  without '$1', $2 does not notice"; echo "$out" | tail -30
		missed=$((missed + 1))
	fi
}
try noinval race "race, open"
try noinval rollback "rollback: "
try seq race_nodeleg "race without delegations, open"
try epoch rollback_nodeleg "rollback and as many writes"
try epoch rollback_away "rollback while the cache was away"
try synced crash "a crash and as many writes"
try epoch rewind "a rewind and as many writes"
try expiry cut "no old contents after the write"
try noguard killed "no old contents after the write"
echo "$missed rules without a test"
[ $missed = 0 ]
