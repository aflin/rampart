#!/bin/bash

srcdir=`dirname $0`
dbranch=""
# the last commit that changed texis itself (extern/texis), not the repo's
# latest: otherwise every rampart commit changes tsql and rampart-sql
commitsecs=`(cd $srcdir && git log -1 --format=%cd --date=raw -- ..) | cut -d" " -f 1`
# Try and get the date of the commit.
# If that fails, use the current time.
if ! [[ "$commitsecs" =~ ^[0-9]+$ ]]; then
	commitsecs=`date +%s`;
	dbranch="-compiled";
fi
if ! [[ "$commitsecs" =~ ^[0-9]+$ ]]; then
	echo "Could not get commit time or current time"
	exit 1;
fi
branch=`(cd $srcdir && git rev-parse --abbrev-ref HEAD)`
#dirty=`[[ -z $(cd $srcdir && git status -s) ]] || echo '-dirty'`
dirty="";
if [[ $branch = master ]]; then
	/bin/true ;
else
	dbranch=`echo "$dbranch-$branch"`
fi

cat << EOF > texver.c.new
#include "txcoreconfig.h"
const long TxSeconds = $commitsecs;

char *
TXtexisver()
{
	static char txver[] = "$1.$2.$commitsecs$dbranch$dirty";
	return txver;
}

EOF
# replace texver.c only when it changed: rewriting it every build recompiles
# it and relinks tsql and rampart-sql, which gives them a new UUID on macOS
if cmp -s texver.c.new texver.c; then
	rm -f texver.c.new
else
	mv -f texver.c.new texver.c
fi
