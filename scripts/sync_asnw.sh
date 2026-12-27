#!/bin/sh
# asnw/ is a copy of https://github.com/haipome/asnw. This makes it anew, or
# checks it, from a clone of that repository.
#
#     scripts/sync_asnw.sh <clone> [commit]     copy the commit, HEAD if none is
#                                               given, and write it to asnw/VERSION
#     scripts/sync_asnw.sh --check <clone>      is the copy what VERSION says it is
#
# Only what is committed there is copied. asnw/makefile and asnw/VERSION are
# our own, all the rest is as it is upstream.
set -eu

PARTS="README.md AGENTS.md LICENSE base http clients rpc"
# what nothing here uses, and the makefiles: asnw/makefile builds all
LEAVE_OUT="base/makefile http/makefile rpc/makefile http/nw_ws_clt.c http/nw_ws_clt.h clients/as_pgsql.c clients/as_pgsql.h"

usage()
{
    echo "usage: $0 <clone of asnw> [commit] | --check <clone of asnw>" >&2
    exit 2
}

# take_out <clone> <commit>: what the copy has to be, in $fresh
take_out()
{
    git -C "$1" archive "$2" $PARTS | tar -x -C "$fresh"
    for file in $LEAVE_OUT; do
        rm "$fresh/$file"
    done
}

[ $# -ge 1 ] || usage
check=no
if [ "$1" = "--check" ]; then
    check=yes
    shift
fi
[ $# -ge 1 ] || usage
clone=$(cd "$1" && pwd)
cd "$(dirname "$0")/../asnw"
fresh=$(mktemp -d)
trap 'rm -r "$fresh"' EXIT

if [ $check = yes ]; then
    commit=$(cat VERSION)
    take_out "$clone" "$commit"
    for name in $PARTS; do
        diff -r -x '*.o' -x '*.d' "$fresh/$name" "$name"
    done
    echo "asnw/ is $commit"
    exit 0
fi

commit=$(git -C "$clone" rev-parse "${2:-HEAD}^{commit}")
take_out "$clone" "$commit"
for name in $PARTS; do
    rm -rf "./$name"
    cp -R "$fresh/$name" "$name"
done
echo "$commit" > VERSION
echo "asnw/ is $commit now"
