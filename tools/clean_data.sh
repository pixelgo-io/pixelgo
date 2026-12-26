#!/bin/sh
# Deletes what pixelgo's users made: workspaces, the history of the runs, the
# log. Nothing can rebuild any of it, so it is a target of its own, it says what
# it will delete, and it asks.
#
# Run it through `make clean-data`, from the root of the project.

set -eu

if [ -f pixelgo.pid ]; then
    pid=$(cut -d' ' -f1 pixelgo.pid)
    case "$pid" in
        ''|*[!0-9]*) ;;
        *)
            if kill -0 "$pid" 2>/dev/null; then
                echo "The server is running (pid $pid). Stop it first: ./pixelgo serve stop" >&2
                exit 1
            fi ;;
    esac
fi

if [ ! -e workspaces ] && [ ! -e jobs ] && [ ! -e pixelgo.log ] && [ ! -e pixelgo.pid ]; then
    echo "Nothing to delete."
    exit 0
fi

echo "This deletes, for good:"
if [ -d workspaces ]; then
    for ws in workspaces/*/; do
        [ -d "$ws" ] && echo "  $ws  ($(du -sh "$ws" | cut -f1))"
    done
fi
if [ -d jobs ]; then
    echo "  jobs/  ($(find jobs -name '*.json' | wc -l | tr -d ' ') runs)"
fi
for f in pixelgo.log pixelgo.pid; do
    [ -e "$f" ] && echo "  $f"
done

if [ ! -t 0 ]; then
    echo "Not deleting: there is no terminal to ask on." >&2
    exit 1
fi

printf 'Type "yes" to delete: '
read -r answer || answer=""
if [ "$answer" != "yes" ]; then
    echo "Nothing was deleted."
    exit 1
fi

rm -rf workspaces jobs
rm -f pixelgo.pid pixelgo.log
echo "Deleted."
