#!/usr/bin/env bash
# tved installer
# Downloads, compiles, and installs tved plus the tved-update command.
set -euo pipefail

RAW_URL="${TVED_RAW_URL:-https://raw.githubusercontent.com/tansecret115-dot/manjaros-tved/main/tved.c}"
BIN_DIR=""
PREFIX=""
MODE="auto"
SOURCE=""
WRITE_UPDATER=1
NO_DEPS=0

say()  { printf '\033[1;33m==>\033[0m %s\n' "$*"; }
ok()   { printf '\033[1;32m  ✓\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m  !\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31mtved install:\033[0m %s\n' "$*" >&2; exit 1; }

usage() {
  cat <<'EOF'
Install tved from source.

Usage:
  ./install.sh                 # ~/.local/bin, or /usr/local/bin when run as root
  ./install.sh --system        # /usr/local/bin (uses sudo if needed)
  ./install.sh --user          # ~/.local/bin
  ./install.sh --prefix DIR    # DIR/bin
  ./install.sh --bin-dir DIR   # exact directory for the tved binary
  ./install.sh --from FILE     # compile a local tved.c
  ./install.sh --no-update     # don't install tved-update
  ./install.sh --no-deps       # don't install missing system packages

Environment:
  TVED_RAW_URL   override the tved.c download URL
  CC             override the C compiler

The same directory also gets a `tved-update` command which downloads the
latest tved.c from GitHub, recompiles it, and replaces the installed binary.
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --system)        MODE="system"; shift ;;
    --user)          MODE="user"; shift ;;
    --prefix)        PREFIX="${2:?--prefix needs a directory}"; shift 2 ;;
    --prefix=*)      PREFIX="${1#*=}"; shift ;;
    --bin-dir)       BIN_DIR="${2:?--bin-dir needs a directory}"; shift 2 ;;
    --bin-dir=*)     BIN_DIR="${1#*=}"; shift ;;
    --from)          SOURCE="${2:?--from needs a file}"; shift 2 ;;
    --from=*)        SOURCE="${1#*=}"; shift ;;
    --no-update)     WRITE_UPDATER=0; shift ;;
    --no-deps)       NO_DEPS=1; shift ;;
    -h|--help)       usage; exit 0 ;;
    *)               die "unknown option: $1 (try --help)" ;;
  esac
done

detect_pm() {
  if [ "$(uname -s)" = "Darwin" ]; then
    echo "mac"
    return
  fi
  if command -v pacman >/dev/null 2>&1; then echo "arch"
  elif command -v apt-get >/dev/null 2>&1; then echo "debian"
  elif command -v dnf >/dev/null 2>&1; then echo "fedora"
  elif command -v yum >/dev/null 2>&1; then echo "rhel"
  elif command -v zypper >/dev/null 2>&1; then echo "suse"
  elif command -v apk >/dev/null 2>&1; then echo "alpine"
  elif command -v xbps-install >/dev/null 2>&1; then echo "void"
  elif command -v eopkg >/dev/null 2>&1; then echo "solus"
  else echo "unknown"
  fi
}

run_priv() {
  if [ "$(id -u)" -eq 0 ]; then
    "$@"
  elif command -v sudo >/dev/null 2>&1; then
    sudo "$@"
  else
    die "missing privileges for: $* (run as root or install sudo)"
  fi
}

have_compiler() {
  if [ -n "${CC:-}" ] && command -v "$CC" >/dev/null 2>&1; then return 0; fi
  command -v cc >/dev/null 2>&1 || command -v gcc >/dev/null 2>&1 || command -v clang >/dev/null 2>&1
}
have_fetch() { command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1; }
have_ffmpeg() { command -v ffmpeg >/dev/null 2>&1 && command -v ffprobe >/dev/null 2>&1; }

install_packages() {
  local pm="$1"
  case "$pm" in
    arch)
      run_priv pacman -S --needed --noconfirm gcc ffmpeg curl
      ;;
    debian)
      run_priv apt-get update
      run_priv env DEBIAN_FRONTEND=noninteractive apt-get install -y build-essential ffmpeg curl
      ;;
    fedora|rhel)
      run_priv dnf install -y gcc make curl 2>/dev/null || run_priv yum install -y gcc make curl
      if ! have_ffmpeg; then
        run_priv dnf install -y ffmpeg-free 2>/dev/null || run_priv dnf install -y ffmpeg 2>/dev/null ||           run_priv yum install -y ffmpeg 2>/dev/null || true
      fi
      ;;
    suse)
      run_priv zypper --non-interactive install gcc make curl ffmpeg
      ;;
    alpine)
      run_priv apk add --no-cache build-base curl ffmpeg
      ;;
    void)
      run_priv xbps-install -Sy gcc make curl ffmpeg
      ;;
    solus)
      run_priv eopkg install -y gcc make curl ffmpeg
      ;;
    mac)
      if ! xcode-select -p >/dev/null 2>&1; then
        warn "Xcode Command Line Tools are missing; run: xcode-select --install"
      fi
      if command -v brew >/dev/null 2>&1; then
        brew install ffmpeg curl || true
      else
        warn "Homebrew is missing; install it from https://brew.sh then run: brew install ffmpeg curl"
      fi
      ;;
    *)
      warn "unknown package manager; install a C compiler, curl/wget, ffmpeg, and ffprobe manually"
      ;;
  esac
}

if [ -z "$BIN_DIR" ]; then
  if [ -n "$PREFIX" ]; then
    BIN_DIR="$PREFIX/bin"
  elif [ "$MODE" = "system" ]; then
    BIN_DIR="/usr/local/bin"
  elif [ "$MODE" = "user" ]; then
    BIN_DIR="$HOME/.local/bin"
  elif [ "$(id -u)" -eq 0 ]; then
    BIN_DIR="/usr/local/bin"
  else
    BIN_DIR="$HOME/.local/bin"
  fi
fi

say "tved installer"
PM="$(detect_pm)"
case "$PM" in
  arch) DISTRO="Arch-based" ;;
  debian) DISTRO="Debian/Ubuntu-based" ;;
  fedora) DISTRO="Fedora-based" ;;
  rhel) DISTRO="RHEL/CentOS-based" ;;
  suse) DISTRO="openSUSE-based" ;;
  alpine) DISTRO="Alpine" ;;
  void) DISTRO="Void Linux" ;;
  solus) DISTRO="Solus" ;;
  mac) DISTRO="macOS" ;;
  *) DISTRO="unknown" ;;
esac
ok "detected: $DISTRO"

MISSING=""
have_compiler || MISSING="$MISSING compiler"
have_fetch || MISSING="$MISSING curl/wget"
have_ffmpeg || MISSING="$MISSING ffmpeg/ffprobe"

if [ -n "$MISSING" ]; then
  if [ "$NO_DEPS" -eq 1 ]; then
    warn "missing:$MISSING (skipped installing because of --no-deps)"
  else
    say "installing missing dependencies:$MISSING"
    install_packages "$PM"
  fi
else
  ok "dependencies already present"
fi

# Find a compiler.
CC_BIN="${CC:-}"
if [ -n "$CC_BIN" ] && command -v "$CC_BIN" >/dev/null 2>&1; then
  :
else
  CC_BIN=""
  for c in cc gcc clang; do
    if command -v "$c" >/dev/null 2>&1; then CC_BIN="$c"; break; fi
  done
fi
[ -n "$CC_BIN" ] || die "no C compiler found (install gcc/clang or rerun without --no-deps)"
command -v install >/dev/null 2>&1 || die "the 'install' command is missing"
have_fetch || die "need curl or wget to download tved.c"
[ -n "$RAW_URL" ] || die "no source URL configured"

# Download helper.
fetch() {
  local url="$1" out="$2"
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL --retry 2 --connect-timeout 15 "$url" -o "$out"
  elif command -v wget >/dev/null 2>&1; then
    wget -q --show-progress -O "$out" "$url"
  else
    die "need curl or wget to download tved.c"
  fi
}

ok "compiler: $CC_BIN"
ok "install directory: $BIN_DIR"

# Create the destination and decide whether sudo is needed.
if ! mkdir -p "$BIN_DIR" 2>/dev/null; then
  if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
    sudo mkdir -p "$BIN_DIR"
  else
    die "can't create $BIN_DIR (try --user, or run with sudo)"
  fi
fi

USE_SUDO=0
if [ ! -w "$BIN_DIR" ]; then
  if [ "$(id -u)" -eq 0 ]; then
    :
  elif command -v sudo >/dev/null 2>&1; then
    USE_SUDO=1
  else
    die "$BIN_DIR is not writable (try --user, or run with sudo)"
  fi
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/tved-install.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ -n "$SOURCE" ]; then
  [ -f "$SOURCE" ] || die "source file not found: $SOURCE"
  SRC="$SOURCE"
  say "using local source: $SRC"
else
  SRC="$TMP/tved.c"
  say "downloading latest tved.c"
  fetch "$RAW_URL" "$SRC" || die "download failed: $RAW_URL"
fi

[ -s "$SRC" ] || die "downloaded source is empty"
grep -q "tiny text-driven video editor" "$SRC" || die "downloaded file does not look like tved.c"

say "compiling"
"$CC_BIN" -O2 -Wall -Wextra -o "$TMP/tved" "$SRC" -lm
[ -x "$TMP/tved" ] || die "compiler did not produce a binary"
ok "compiled tved"

if [ "$USE_SUDO" -eq 1 ]; then
  sudo install -m 0755 "$TMP/tved" "$BIN_DIR/tved"
else
  install -m 0755 "$TMP/tved" "$BIN_DIR/tved"
fi
ok "installed $BIN_DIR/tved"

# Optional Windows VST hosts. These are small self-contained executables used
# by --vst-plugin / --modern-vst-plugin / --multiple-vsts. A failure here only
# disables VST bridging; the main tved binary is already installed.
RAW_BASE="${RAW_URL%/*}"
for host in vsthost32.exe vsthost64.exe vst3host64.exe; do
  if fetch "$RAW_BASE/$host" "$TMP/$host" 2>/dev/null; then
    if [ "$USE_SUDO" -eq 1 ]; then
      sudo install -m 0755 "$TMP/$host" "$BIN_DIR/$host"
    else
      install -m 0755 "$TMP/$host" "$BIN_DIR/$host"
    fi
    ok "installed $BIN_DIR/$host"
  else
    warn "could not download $host; VST bridging may be unavailable"
  fi
done

if [ "$WRITE_UPDATER" -eq 1 ]; then
  cat > "$TMP/tved-update" <<'UPDATER'
#!/usr/bin/env bash
# Rebuild and replace the tved binary from the latest GitHub source.
set -euo pipefail

RAW_URL="${TVED_RAW_URL:-__TVED_RAW_URL__}"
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

  tved-update             download, compile, and replace $TARGET
  tved-update --check     only check whether the download works
  TVED_BIN=/path/to/tved tved-update
  TVED_RAW_URL=... tved-update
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
UPDATER
  sed -i "s|__TVED_RAW_URL__|$RAW_URL|g" "$TMP/tved-update"
  chmod 0755 "$TMP/tved-update"

  if [ "$USE_SUDO" -eq 1 ]; then
    sudo install -m 0755 "$TMP/tved-update" "$BIN_DIR/tved-update"
  else
    install -m 0755 "$TMP/tved-update" "$BIN_DIR/tved-update"
  fi
  ok "installed $BIN_DIR/tved-update"
fi

echo
ok "tved is installed at $BIN_DIR/tved"
if ! printf '%s' ":$PATH:" | grep -q ":$BIN_DIR:"; then
  warn "$BIN_DIR is not on your PATH"
  printf '    Add it with:\n'
  printf '      export PATH="%s:$PATH"\n' "$BIN_DIR"
fi
printf '\nTry it:\n  tved help\n  tved new demo.tved\n  tved edit demo.tved\n'
if ! command -v ffmpeg >/dev/null 2>&1; then
  warn "ffmpeg was not found in PATH — tved needs it to render"
fi
if [ "$WRITE_UPDATER" -eq 1 ]; then
  printf '\nUpdate later:\n  tved-update\n'
fi
