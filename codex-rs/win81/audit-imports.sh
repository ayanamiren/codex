#!/usr/bin/env bash
# Import-table audit for the Windows 8.1 build of codex.exe.
# Fails if the exe imports any function that the MinGW-w64 headers only
# declare for Windows 10 (_WIN32_WINNT=0x0A00) and not for Windows 8.1 (0x0603).
# usage: audit-imports.sh path/to/codex.exe
set -euo pipefail
EXE="$1"
HERE="$(cd "$(dirname "$0")" && pwd)"
CC="${CC_AUDIT:-x86_64-w64-mingw32-gcc-posix}"
work="$(mktemp -d)"

ids() { # $1 = _WIN32_WINNT value
  "$CC" -E -P -D_WIN32_WINNT="$1" -DWINVER="$1" -DSECURITY_WIN32 \
    "$HERE/win-headers.c" 2>/dev/null | grep -oE '[A-Za-z_][A-Za-z0-9_]*' | sort -u
}
ids 0x0603 > "$work/ids81"
ids 0x0A00 > "$work/ids10"

x86_64-w64-mingw32-objdump -p "$EXE" | awk '
  /DLL Name:/ { dll = $3; next }
  dll && /^\t[0-9a-f]+\t +[0-9]+ +[A-Za-z_]/ { print tolower(dll) " " $3 }' \
  | sort -u > "$work/imports"
awk '{print $2}' "$work/imports" | sort -u > "$work/names"

echo "imports: $(wc -l < "$work/imports")"
comm -12 "$work/names" <(comm -13 "$work/ids81" "$work/ids10") > "$work/win10only"

# The functions that the official build imports directly and that this
# port replaces with run-time lookups; they must never come back.
for f in ResizePseudoConsole CreatePseudoConsole GetDiskSpaceInformationW \
         CreateFileMappingFromApp MapViewOfFileFromApp IsApiSetImplemented \
         CompareObjectHandles DeriveCapabilitySidsFromName GetDpiForWindow; do
  grep -qx "$f" "$work/names" && echo "$f" >> "$work/win10only" || true
done
sort -u -o "$work/win10only" "$work/win10only"

echo "--- not declared in any header (informational):"
comm -23 "$work/names" "$work/ids10" | tr '\n' ' '; echo
if [[ -s "$work/win10only" ]]; then
  echo "::error::Windows 10-only imports found:"
  cat "$work/win10only"
  exit 1
fi
echo "OK: no Windows 10-only imports"
