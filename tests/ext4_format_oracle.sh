#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Independent on-disk validation of the actual Common V2 formatter output.
set -eu
testbin=${1:?formatter regression executable required}
checker=${2:?e2fsck required}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
"$testbin" "$work/single.img" 64 512
"$checker" -f -n "$work/single.img"
"$testbin" "$work/multiple.img" 140 4096
"$checker" -f -n "$work/multiple.img"
for sector in 512 4096; do
    IFS_TEST_INTERRUPT=1 "$testbin" "$work/$sector-fault.img" 64 "$sector"
done

# Exercise our replay on both host geometries. Independently hand a
# still-pending transaction to e2fsprogs. Both must restore every byte.
for sector in 512 4096; do
    local_image="$work/$sector-local.img"
    other_image="$work/$sector-independent.img"
    IFS_TEST_JBD2=1 "$testbin" "$local_image" 140 "$sector"
    "$checker" -f -n "$local_image"
    IFS_TEST_JBD2=1 IFS_TEST_FOREIGN_REPLAY=1 "$testbin" "$other_image" 140 "$sector"
    "$checker" -E journal_only -p "$other_image" || test "$?" -eq 1
    "$checker" -f -n "$other_image"
    for name in Alpha Beta Gamma; do
        debugfs -R "dump /$name $work/$sector-$name.local" "$local_image"
        debugfs -R "dump /$name $work/$sector-$name.independent" "$other_image"
        test -s "$work/$sector-$name.local"
        cmp "$work/$sector-$name.local" "$work/$sector-$name.independent"
    done
done
