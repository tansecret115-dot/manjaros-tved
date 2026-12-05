#!/usr/bin/env bash
# Update tved from the latest GitHub source, then recompile it.
set -euo pipefail

RAW_URL="${TVED_RAW_URL:-https://raw.githubusercontent.com/tansecret115-dot/manjaros-tved/main/tved.c}"
SELF_DIR="$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"

if [ -n "${TVED_BIN:-}" ]; then
  TARGET="$TVED_BIN"
elif [ -x "$SELF_DIR/tved" ]; then
  TARGET="$SELF_DIR/tved"
elif command -v tved >/dev/null 2>&1; then
  TARGET="$(command -v tved)"
else
  TARGET="${HOME}/.local/bin/tved"
fi

say()  { printf '\033[1;33m==>\033[0m %s\n' "$*"; }
ok()   { printf '\033[1;32m  ✓\033[0m %s\n' "$*"; }
die()  { printf '\033[1;31mtved update:\033[0m %s\n' "$*" >&2; exit 1; }

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
  cat <<EOF
Update tved from source.

  tved-update             download, compile, and replace the installed tved
  tved-update --check     verify the download without installing
  TVED_BIN=/path/to/tved tved-update
  TVED_RAW_URL=... tved-update

Default target: $TARGET
EOF
  exit 0
fi

CC_BIN="${CC:-}"
if [ -n "$CC_BIN" ] && command -v "$CC_BIN" >/dev/null 2>&1; then
  :
else
  CC_BIN=""
  for c in cc gcc clang; do
    if command -v "$c" >/dev/null 2>&1; then CC_BIN="$c"; break; fi
  done
fi
[ -n "$CC_BIN" ] || die "no C compiler found"

fetch() {
  local url="$1" out="$2"
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL --retry 2 --connect-timeout 15 "$url" -o "$out"
  elif command -v wget >/dev/null 2>&1; then
    wget -q -O "$out" "$url"
  else
    die "need curl or wget to download tved.c"
  fi
}

TMP="$(mktemp -d "${TMPDIR:-/tmp}/tved-update.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT INT TERM

say "downloading latest tved.c"
fetch "$RAW_URL" "$TMP/tved.c" || die "download failed: $RAW_URL"
grep -q "tiny text-driven video editor" "$TMP/tved.c" || die "download does not look like tved.c"
ok "download verified"

if [ "${1:-}" = "--check" ]; then
  ok "tved can be updated; target is $TARGET"
  exit 0
fi

say "compiling"
"$CC_BIN" -O2 -Wall -Wextra -o "$TMP/tved" "$TMP/tved.c" -lm
[ -x "$TMP/tved" ] || die "compiler did not produce a binary"
ok "compiled tved"

mkdir -p "$(dirname -- "$TARGET")" 2>/dev/null || true
if [ -w "$(dirname -- "$TARGET")" ] && { [ ! -e "$TARGET" ] || [ -w "$TARGET" ]; }; then
  install -m 0755 "$TMP/tved" "$TARGET"
else
  if [ "$(id -u)" -eq 0 ]; then
    install -m 0755 "$TMP/tved" "$TARGET"
  elif command -v sudo >/dev/null 2>&1; then
    sudo install -m 0755 "$TMP/tved" "$TARGET"
  else
    die "$TARGET is not writable (use sudo or set TVED_BIN)"
  fi
fi

ok "updated $TARGET"
"$TARGET" help >/dev/null 2>&1 || true
