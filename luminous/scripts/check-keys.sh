#!/bin/sh
# Says whether a built Luminous.app holds every key its build takes from
# outside the repository, and ends with 1 if one is missing.
#
# The list of keys is the build's own: luminous-keys.txt in the build folder,
# written at configure time by indra/cmake/LuminousKeys.cmake. Each line names
# a generated header, the name it defines, `text` or `set`, and the key's name
# for people. A key passes when the header defines it to something, and, for
# `text`, when the program holds that same text. No key is ever printed.
#
#   scripts/check-keys.sh                    the app in build-darwin-universal
#   scripts/check-keys.sh <app>              another built Luminous.app
#   scripts/check-keys.sh <app> <folder>     with the list and headers in <folder>
#
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
APP="${1:-$REPO/build-darwin-universal/newview/Release/Luminous.app}"
PROGRAM="$APP/Contents/MacOS/Luminous"
[ -f "$PROGRAM" ] || { echo "No program at $PROGRAM -- build the viewer first." >&2; exit 1; }
DIR="${2:-$(cd "$APP/../.." && pwd)}"
LIST="$DIR/luminous-keys.txt"
[ -f "$LIST" ] || { echo "No key list at $LIST -- configure the build again." >&2; exit 1; }

seen=0
missing=0
while read -r header define mode label; do
    [ -n "$header" ] || continue
    seen=$((seen + 1))
    value=$(sed -n "s/^#define $define \"\(.*\)\"\$/\1/p" "$DIR/$header" 2>/dev/null || true)
    if [ -z "$value" ]; then
        echo "MISSING: $label -- this build was configured without it." >&2
        missing=$((missing + 1))
    elif [ "$mode" = text ] && ! LC_ALL=C grep -q -a -F -e "$value" "$PROGRAM"; then
        echo "MISSING: $label -- the app does not hold the one its build was configured with; build it again." >&2
        missing=$((missing + 1))
    else
        echo "ok: $label"
    fi
done < "$LIST"
unset value

if [ "$seen" -eq 0 ]; then
    echo "The key list at $LIST is empty -- configure the build again." >&2
    exit 1
fi
[ "$missing" -eq 0 ] || exit 1
