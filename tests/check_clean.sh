#!/bin/sh
# `make clean` must never delete what a person made.
#
# It used to remove workspaces/ and jobs/ next to the object files. Neither is
# tracked by git, so a clean before a rebuild lost every agent and every file
# the agents had written. This runs the real Makefile in a copy.

set -eu
root=$(pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0

check() {
    if [ "$2" = 0 ]; then echo "    ok    $1"; else echo "    FAIL  $1"; failed=1; fi
}
there()   { if [ -e "$2" ]; then check "$1" 0; else check "$1" 1; fi; }
missing() { if [ -e "$2" ]; then check "$1" 1; else check "$1" 0; fi; }

echo
echo "  make clean keeps the data"

mkdir -p "$tmp/tools" "$tmp/tests" "$tmp/src/core" "$tmp/src/web" \
         "$tmp/workspaces/keep-me/shared" "$tmp/jobs"
cp "$root/Makefile" "$tmp/"
cp "$root/tools/clean_data.sh" "$tmp/tools/"
cd "$tmp"
touch workspaces/keep-me/shared/article.txt jobs/1.json pixelgo.log
echo "999999999 8080" > pixelgo.pid
touch pixelgo src/core/flow.o src/core/flow.d src/web/web_assets.c

make clean >/dev/null 2>&1
there   "the workspace is still there"   workspaces/keep-me/shared/article.txt
there   "the runs are still there"       jobs/1.json
there   "the log is still there"         pixelgo.log
there   "the PID file is still there"    pixelgo.pid
missing "the binary is gone"             pixelgo
missing "the objects are gone"           src/core/flow.o
missing "the dependency files are gone"  src/core/flow.d
missing "the generated assets are gone"  src/web/web_assets.c

echo
echo "  make clean-data asks first"

if echo yes | make clean-data >/dev/null 2>&1; then check "without a terminal it refuses" 1
else check "without a terminal it refuses" 0; fi
there "and deletes nothing" workspaces/keep-me/shared/article.txt

echo "$$ 8080" > pixelgo.pid
out=$(make clean-data </dev/null 2>&1 || true)
case "$out" in
    *"server is running"*) check "it refuses while the server runs" 0 ;;
    *)                     check "it refuses while the server runs" 1 ;;
esac
there "and deletes nothing then either" workspaces/keep-me/shared/article.txt

echo
if [ "$failed" = 0 ]; then echo "  clean: all passed"; else echo "  clean: FAILED"; fi
echo
exit "$failed"
