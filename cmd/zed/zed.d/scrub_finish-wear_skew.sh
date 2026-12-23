#!/bin/sh
# shellcheck disable=SC2154,SC3043
#
# Keep the SSDs of a top-level vdev from wearing out at the same time.
#
# Every disk of a mirror, and nearly always every disk of a raidz or draid,
# is written at the same rate, so disks which were installed together reach
# their rated endurance together.  When the vdev property wear_skew is set,
# replace the most worn disk early enough that each following disk of the
# same vdev can be replaced wear_skew percentage points after the one before
# it, and still no later than at wear_limit.  The new disks then stay that
# far apart for good.
#
# A finished scrub is the moment to do so: the wear moves slowly, and the
# redundancy of the pool has just been verified.  The worn disk stays in
# the pool until the resilver of the new one is complete, so the redundancy
# is never reduced.
#
# Exit codes:
#   0: a disk was replaced, retired or reported
#   1: error
#   2: wear_skew is not set in this pool
#   3: nothing to do
#   9: internal error

[ -f "${ZED_ZEDLET_DIR}/zed.rc" ] && . "${ZED_ZEDLET_DIR}/zed.rc"
. "${ZED_ZEDLET_DIR}/zed-functions.sh"

WEAR_LIMIT_DEFAULT=90
WEAR_LOCK="zed.wear_skew.lock"

# Set on a disk which is being replaced because of its wear.
WEAR_RETIRE_PROP="org.openzfs:wear_retire"

[ -n "${ZEVENT_POOL}" ] || exit 9
[ -n "${ZEVENT_SUBCLASS}" ] || exit 9
zed_check_cmd "${ZPOOL}" awk sort || exit 9


# vdev_prop (vdev, property)
#
# Print the value of a vdev property, or "-" when it has none.
#
vdev_prop()
{
    local value

    value="$("${ZPOOL}" get -Hp -o value "$2" "${ZEVENT_POOL}" "$1" \
        2>/dev/null)"
    printf '%s\n' "${value:--}"
}


# wear_setting (vdev, property, default, min, max)
#
# Print a setting of a top-level vdev.  One which is not set there is taken
# from the root vdev, and one which is set nowhere is the default.  A value
# out of range is treated like one which is not set.
#
wear_setting()
{
    local vdev
    local value

    for vdev in "$1" root-0; do
        value="$(vdev_prop "${vdev}" "$2")"
        case "${value}" in
        ""|*[!0-9]*|????*)
            ;;
        *)
            if [ "${value}" -ge "$4" ] && [ "${value}" -le "$5" ]; then
                echo "${value}"
                return
            fi
            ;;
        esac
    done
    echo "$3"
}


# parse_status
#
# Turn "zpool status -c wear" into one line for each vdev:
#
#   scan                     a scrub, resilver or rebuild is running
#   errors                   the pool has data errors
#   top VDEV                 top-level vdev
#   disk VDEV NAME WEAR      disk of a top-level vdev
#   swap GROUP NAME STATE    disk below a spare-N or replacing-N vdev
#   spare NAME WEAR          available spare
#
# WEAR is "-" when the disk does not report it.  The names come first in
# each line of the config, so one with a space in it leaves something other
# than a state in the second field; "bad" is printed for that.
#
parse_status()
{
    awk '
    # NVMe reports up to 255%, and more than 100% is a valid value.
    function wear(    value) {
        if ($NF !~ /^[0-9]+%$/ || length($NF) > 4)
            return ("-")
        value = substr($NF, 1, length($NF) - 1) + 0
        return (value <= 255 ? value : "-")
    }
    function flush_top() {
        # A top-level vdev without children is a disk itself.
        if (top != "" && !children)
            print "disk", top, top, topwear
        top = ""
    }
    /^ *scan:/ && / in progress/ { print "scan" }
    /^errors:/ { config = 0; if (!/No known data errors/) print "errors" }
    /^config:/ { config = 1; next }
    !config || !/^\t/ { next }
    {
        line = substr($0, 2)
        match(line, /^ */)
        depth = RLENGTH
        if (depth == 0) {
            flush_top()
            section = $1
            next
        }
        if ($2 !~ /^(ONLINE|DEGRADED|FAULTED|OFFLINE|REMOVED|UNAVAIL|AVAIL|INUSE)$/) {
            print "bad"
            next
        }
        if (/\((resilvering|awaiting resilver)\)/)
            print "scan"
    }
    section == "spares" {
        # A distributed spare can not take the place of a disk for good.
        if ($2 == "AVAIL" && $1 !~ /^draid/)
            print "spare", $1, wear()
        next
    }
    # Cache devices hold no redundancy.
    section == "cache" { next }
    depth == 2 {
        flush_top()
        top = $1
        topwear = wear()
        children = 0
        print "top", top
        next
    }
    depth == 4 {
        children++
        group = ""
        if (top ~ /^(spare|replacing)-[0-9]+$/)
            print "swap", top, $1, $2
        else if ($1 ~ /^(spare|replacing)-[0-9]+$/)
            group = $1
        else
            print "disk", top, $1, wear()
        next
    }
    depth >= 6 { print "swap", top "/" group, $1, $2 }
    END { flush_top() }'
}


# wear_slack (skew, limit)
#
# Read "wear name" lines of the disks of one vdev and print how much further
# the most worn one may wear, followed by its wear and name.  It has to be
# replaced once the slack is not above zero.
#
# Work back from the disk which reaches the limit last.  Each disk is
# replaced at the limit at the latest, and skew before the one after it.
#
wear_slack()
{
    sort -k1,1nr -k2 | awk -v skew="$1" -v limit="$2" '
    { wear[NR] = $1; name[NR] = $2 }
    END {
        if (NR == 0)
            exit
        slack = limit - wear[NR]
        for (i = NR - 1; i >= 1; i--) {
            slack -= skew
            if (limit - wear[i] < slack)
                slack = limit - wear[i]
        }
        print slack, wear[1], name[1]
    }'
}


# find_due
#
# Print "slack wear name skew limit top" for the most urgent of the disks
# which have to be replaced, or nothing.
#
find_due()
{
    local skew
    local limit

    printf '%s\n' "${vdevs}" | awk '$1 == "top" { print $2 }' |
    while read -r top; do
        skew="$(wear_setting "${top}" wear_skew 0 0 50)"
        [ "${skew}" -gt 0 ] || continue
        limit="$(wear_setting "${top}" wear_limit \
            "${WEAR_LIMIT_DEFAULT}" 1 100)"
        printf '%s\n' "${vdevs}" | awk -v top="${top}" \
            '$1 == "disk" && $2 == top && $4 != "-" { print $4, $3 }' |
        wear_slack "${skew}" "${limit}" |
        while read -r slack wear name; do
            [ "${slack}" -le 0 ] || continue
            echo "${slack} ${wear} ${name} ${skew} ${limit} ${top}"
        done
    done | sort -k1,1n | head -n 1
}


# wear_skew_enabled
#
# Return 0 if wear_skew is set for any vdev of the pool.
#
wear_skew_enabled()
{
    "${ZPOOL}" get -Hp -o value wear_skew "${ZEVENT_POOL}" all-vdevs \
        2>/dev/null | grep -q '^[1-9]'
}


# notify (subject, text)
#
notify()
{
    local pathname

    zed_log_msg "${ZEVENT_POOL}: $1"
    umask 077
    pathname="$(mktemp)" || return 1
    {
        printf '%s\n' "$2"
        echo
        echo "   eid: ${ZEVENT_EID}"
        echo "  host: $(hostname)"
        echo "  time: ${ZEVENT_TIME_STRING}"
        echo
        printf '%s\n' "${status}"
    } > "${pathname}"
    zed_notify "ZFS SSD wear on pool ${ZEVENT_POOL}: $1" "${pathname}"
    rm -f "${pathname}"
}


# retire_replaced
#
# Detach the worn disks whose replacement is complete, which also turns the
# spare into a permanent member of the vdev.  The kernel refuses to detach
# a disk which still holds the only copy of something.  Print the name of
# each detached disk.
#
retire_replaced()
{
    local others

    printf '%s\n' "${vdevs}" | awk '$1 == "swap" { print $2, $3 }' |
    while read -r group name; do
        [ "$(vdev_prop "${name}" "${WEAR_RETIRE_PROP}")" = "on" ] || continue
        others="$(printf '%s\n' "${vdevs}" | awk -v group="${group}" -v name="${name}" \
            '$1 == "swap" && $2 == group && $3 != name && $4 == "ONLINE"')"
        [ -n "${others}" ] || continue
        if "${ZPOOL}" detach "${ZEVENT_POOL}" "${name}" >/dev/null 2>&1; then
            echo "${name}"
        else
            zed_log_err "cannot detach worn disk ${name}"
        fi
    done
}


# replace_worn (name, wear, skew)
#
# Replace a disk by the first spare which is accepted, and which is an SSD
# with at least skew less wear.  Print the name of the spare.
#
replace_worn()
{
    local mark="${WEAR_RETIRE_PROP}"
    local spare

    # Mark it first, so that it is still known as worn after a crash.
    "${ZPOOL}" set "${mark}=on" "${ZEVENT_POOL}" "$1" || return 1

    for spare in $(printf '%s\n' "${vdevs}" | awk -v max="$(($2 - $3))" \
        '$1 == "spare" && $3 != "-" && $3 <= max { print $2 }'); do
        if "${ZPOOL}" replace "${ZEVENT_POOL}" "$1" "${spare}" \
            >/dev/null 2>&1; then
            echo "${spare}"
            return 0
        fi
        zed_log_err "cannot replace worn disk $1 by ${spare}"
    done

    "${ZPOOL}" set "${mark}=" "${ZEVENT_POOL}" "$1"
    return 1
}


# read_pool
#
# Set status and vdevs.  Return 0 if the pool is healthy and at rest.
#
read_pool()
{
    # The script "wear" of zpool status prints the wear in percent.
    status="$(ZPOOL_SCRIPTS_AS_ROOT=1 "${ZPOOL}" status -p -c wear \
        "${ZEVENT_POOL}")" || return 1
    vdevs="$(printf '%s\n' "${status}" | parse_status)"

    if printf '%s\n' "${vdevs}" | grep -q '^bad$'; then
        zed_log_err "cannot parse the status of ${ZEVENT_POOL}"
        return 1
    fi
    printf '%s\n' "${vdevs}" | grep -Eq '^(scan|errors)$' && return 1
    [ "$("${ZPOOL}" list -H -o health "${ZEVENT_POOL}")" = "ONLINE" ]
}


# handle_wear
#
# Take at most one disk of the pool out of service at a time.
#
handle_wear()
{
    local due
    local retired
    local spare

    wear_skew_enabled || return 2
    read_pool || return 3

    retired="$(retire_replaced)"
    if [ -n "${retired}" ]; then
        notify "worn disk retired" "These disks were replaced because of \
their wear and can be removed:

${retired}"
        read_pool || return 3
    fi

    # Wait for any replacement which is still in the pool.
    printf '%s\n' "${vdevs}" | grep -q '^swap ' && return 3

    due="$(find_due)"
    if [ -z "${due}" ]; then
        [ -n "${retired}" ] && return 0
        return 3
    fi

    # shellcheck disable=SC2086
    set -- ${due}
    if [ "${ZED_WEAR_SKEW_REPLACE:-0}" = "1" ] &&
        spare="$(replace_worn "$3" "$2" "$4")"; then
        notify "replacing worn disk $3" "Disk $3 of $6 is $2% worn and is \
being replaced by the spare ${spare}, so that the disks of $6 can be \
replaced ${4}% apart and before they are ${5}% worn."
        return 0
    fi
    notify "disk $3 should be replaced" "Disk $3 of $6 is $2% worn.  \
Replace it now, so that the disks of $6 can be replaced ${4}% apart and \
before they are ${5}% worn:

    zpool replace ${ZEVENT_POOL} $3 <new disk>"
    return 0
}


zed_lock "${WEAR_LOCK}"
handle_wear; rv=$?
zed_unlock "${WEAR_LOCK}"
exit "${rv}"
