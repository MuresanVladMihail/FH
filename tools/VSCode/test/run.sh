#!/bin/sh
# Run the FH extension's tests in an installed VS Code (or Cursor), in a
# throwaway profile, so the user's settings and extensions are not touched.
#
#   tools/VSCode/test/run.sh
#   VSCODE=/path/to/Electron tools/VSCode/test/run.sh
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
ext="$(cd "$here/../extensions/gwl.fh-0.1.0" && pwd)"

if [ -z "${VSCODE:-}" ]; then
    for candidate in \
        "/Applications/Visual Studio Code.app/Contents/MacOS/Electron" \
        "/Applications/Visual Studio Code.app/Contents/MacOS/Code" \
        "$(command -v code 2>/dev/null || true)"; do
        if [ -n "$candidate" ] && [ -x "$candidate" ]; then VSCODE="$candidate"; break; fi
    done
fi
[ -n "${VSCODE:-}" ] || { echo "VS Code not found; set VSCODE" >&2; exit 2; }

profile="$(mktemp -d)"
trap 'rm -rf "$profile"' EXIT
unset ELECTRON_RUN_AS_NODE
"$VSCODE" \
    --extensionDevelopmentPath="$ext" \
    --extensionTestsPath="$here/suite.js" \
    --user-data-dir="$profile/data" \
    --extensions-dir="$profile/extensions" \
    --disable-workspace-trust --skip-welcome --skip-release-notes \
    --new-window
