#!/bin/sh
# Every name this FH exports must start with fh_, ENet's included: a program
# that embeds FH may link an ENet of its own. See src/net/enet_names.h.
#
#     tests/net/check_symbols.sh        # after make
set -eu
cd "$(dirname "$0")/../.."

[ -f src/net/transport.o ] || { echo "src/net/transport.o not found, run make first"; exit 1; }
# -flto objects of clang are bitcode, which Apple's nm reads; GNU nm needs the
# plugin, so compile this one file without it.
obj=$(mktemp "${TMPDIR:-/tmp}/fh_transport.XXXXXX")
trap 'rm -f "$obj"' EXIT
${CC:-cc} -std=c99 -c src/net/transport.c -o "$obj"

strangers=$(nm -g "$obj" | awk 'NF == 3 && $2 != "U" { sub(/^_/, "", $3); print $3 }' | grep -v '^fh_' || true)
if [ -n "$strangers" ]; then
    echo "exported without the fh_ prefix (add them to src/net/enet_names.h):"
    echo "$strangers"
    exit 1
fi
echo "ok, all exported names start with fh_"
