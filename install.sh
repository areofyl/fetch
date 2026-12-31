#!/bin/sh
# 3dfetch installer for Linux and macOS.
#
#   curl -fsSL https://raw.githubusercontent.com/areofyl/fetch/main/install.sh | sh
#
# Options can be passed through a pipe with `sh -s -- ...`:
#
#   ... | sh -s -- --prefix /usr/local
#   ... | sh -s -- --version v0.5.2
#   ... | sh -s -- --no-verify
#
# Environment: VERSION, PREFIX, BIN_DIR, NO_VERIFY=1, INSTALL_FETCH=auto|always|never
set -eu

REPO="areofyl/fetch"
PROG="3dfetch"

die() {
  printf '%s: %s\n' "$PROG" "$*" >&2
  exit 1
}

warn() {
  printf '%s: warning: %s\n' "$PROG" "$*" >&2
}

info() {
  printf '%s: %s\n' "$PROG" "$*" >&2
}

usage() {
  cat <<'EOF'
Install 3dfetch from the latest (or a chosen) GitHub release.

Usage:
  install.sh [options]

Options:
  -v, --version <tag>   Release tag to install (default: latest)
      --prefix <dir>    Install under <dir>/bin (default: ~/.local, or /usr/local as root)
      --bin-dir <dir>   Install directly into <dir>
      --no-verify       Skip SHA256 checksum verification
      --with-fetch      Also install a `fetch` alias/symlink
      --no-fetch        Do not install the `fetch` alias
  -h, --help            Show this help

Examples:
  curl -fsSL https://raw.githubusercontent.com/areofyl/fetch/main/install.sh | sh
  curl -fsSL https://raw.githubusercontent.com/areofyl/fetch/main/install.sh | sh -s -- --prefix /usr/local
  curl -fsSL https://raw.githubusercontent.com/areofyl/fetch/main/install.sh | sh -s -- --version v0.5.2
EOF
}

VERSION="${VERSION:-}"
PREFIX="${PREFIX:-}"
BIN_DIR="${BIN_DIR:-}"
VERIFY=1
[ "${NO_VERIFY:-0}" = "1" ] && VERIFY=0
INSTALL_FETCH="${INSTALL_FETCH:-auto}"

while [ $# -gt 0 ]; do
  case "$1" in
    -v|--version)
      [ $# -ge 2 ] || die "$1 needs a value"
      VERSION="$2"
      shift 2
      ;;
    --prefix)
      [ $# -ge 2 ] || die "$1 needs a value"
      PREFIX="$2"
      shift 2
      ;;
    --bin-dir)
      [ $# -ge 2 ] || die "$1 needs a value"
      BIN_DIR="$2"
      shift 2
      ;;
    --no-verify)
      VERIFY=0
      shift
      ;;
    --with-fetch)
      INSTALL_FETCH=always
      shift
      ;;
    --no-fetch)
      INSTALL_FETCH=never
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      die "unknown option: $1 (try --help)"
      ;;
  esac
done

command -v curl >/dev/null 2>&1 || die "curl is required"

OS=$(uname -s)
ARCH=$(uname -m)

case "$OS" in
  Linux)
    case "$ARCH" in
      x86_64|amd64) TARGET="linux-x86_64" ;;
      aarch64|arm64) TARGET="linux-aarch64" ;;
      armv7l|armv7|armhf|armv6l) TARGET="linux-armv7" ;;
      *) die "unsupported Linux architecture: $ARCH" ;;
    esac
    ;;
  Darwin)
    case "$ARCH" in
      x86_64|amd64) TARGET="macos-x86_64" ;;
      arm64|aarch64) TARGET="macos-arm64" ;;
      *) die "unsupported macOS architecture: $ARCH" ;;
    esac
    ;;
  *)
    die "unsupported OS: $OS (3dfetch supports Linux and macOS)"
    ;;
esac

ASSET="3dfetch-$TARGET"

if [ -z "$VERSION" ]; then
  info "Looking up the latest release..."
  latest_url=$(curl -fsSL -o /dev/null -w '%{url_effective}' \
    "https://github.com/$REPO/releases/latest") || \
    die "could not determine the latest release"
  VERSION=${latest_url##*/tag/}
  case "$VERSION" in
    ""|releases|latest) die "could not determine the latest release" ;;
  esac
fi

case "$VERSION" in
  v*) ;;
  *) VERSION="v$VERSION" ;;
esac

BASE_URL="https://github.com/$REPO/releases/download/$VERSION"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/3dfetch.XXXXXX") || die "could not create a temp directory"
trap 'rm -rf "$WORK"' EXIT INT HUP TERM

download() {
  curl -fsSL --retry 3 --retry-delay 1 --proto '=https' -o "$2" "$1"
}

sha256_of() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  elif command -v openssl >/dev/null 2>&1; then
    openssl dgst -sha256 "$1" | awk '{print $NF}'
  else
    return 1
  fi
}

# 0 = verified, 1 = mismatch, 2 = asset not listed, 3 = no SHA256 tool.
verify_asset() {
  expected=$(grep -E "[[:space:]]${ASSET}\$" "$1" | awk '{print $1}' | head -n 1 || true)
  [ -n "$expected" ] || return 2
  actual=$(sha256_of "$WORK/$ASSET") || return 3
  [ "$actual" = "$expected" ] || return 1
  return 0
}

download_asset() {
  download "$BASE_URL/$ASSET$1" "$WORK/$ASSET" || \
    die "no $ASSET asset for $VERSION. See https://github.com/$REPO/releases"
}

download_sums() {
  download "$BASE_URL/SHA256SUMS$1" "$WORK/SHA256SUMS"
}

info "Downloading $ASSET ($VERSION)..."
download_asset ""

if [ "$VERIFY" -eq 1 ]; then
  if ! download_sums ""; then
    info "Refreshing release metadata..."
    download_sums "?cb=$(date +%s)-$$" || die "could not download SHA256SUMS"
  fi

  verify_rc=0
  verify_asset "$WORK/SHA256SUMS" || verify_rc=$?

  # A replaced release asset can be served from a stale CDN copy for a while.
  # If the checksum does not line up (or the asset is missing from the sums),
  # retry once with a cache-buster before giving up.
  if [ "$verify_rc" -eq 1 ] || [ "$verify_rc" -eq 2 ]; then
    info "Refreshing checksums..."
    download_asset "?cb=$(date +%s)-$$"
    download_sums "?cb=$(date +%s)-$$" || die "could not download SHA256SUMS"
    verify_rc=0
    verify_asset "$WORK/SHA256SUMS" || verify_rc=$?
  fi

  case "$verify_rc" in
    0) info "Checksum verified." ;;
    1) die "checksum verification failed for $ASSET" ;;
    2) warn "$ASSET is not listed in SHA256SUMS; skipping verification" ;;
    3) warn "no SHA256 tool found; skipping verification" ;;
  esac
fi

if [ -n "$BIN_DIR" ]; then
  :
elif [ -n "$PREFIX" ]; then
  BIN_DIR="$PREFIX/bin"
elif [ "$(id -u)" -eq 0 ]; then
  BIN_DIR="/usr/local/bin"
else
  BIN_DIR="$HOME/.local/bin"
fi

mkdir -p "$BIN_DIR" 2>/dev/null || \
  die "cannot create $BIN_DIR (try --prefix \"\$HOME/.local\" or run as root)"

if ! install -m 755 "$WORK/$ASSET" "$BIN_DIR/$PROG" 2>/dev/null; then
  die "cannot write to $BIN_DIR (try --prefix /usr/local with sudo)"
fi
info "Installed $BIN_DIR/$PROG"

case "$INSTALL_FETCH" in
  always)
    ln -sf "$PROG" "$BIN_DIR/fetch"
    info "Linked $BIN_DIR/fetch"
    ;;
  auto)
    if [ ! -e "$BIN_DIR/fetch" ] && [ ! -L "$BIN_DIR/fetch" ]; then
      ln -sf "$PROG" "$BIN_DIR/fetch"
      info "Linked $BIN_DIR/fetch (use --no-fetch to skip)"
    fi
    ;;
  never) ;;
esac

case ":${PATH:-}:" in
  *":$BIN_DIR:"*) ;;
  *)
    printf '\n%s: add %s to your PATH:\n  export PATH="%s:$PATH"\n' \
      "$PROG" "$BIN_DIR" "$BIN_DIR" >&2
    ;;
esac

info "Done. Run: $PROG"
