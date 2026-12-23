#!/bin/sh
# Olly installer: downloads the source, compiles it, installs the binary and
# puts it on your PATH.
#
#   curl -fsSL https://raw.githubusercontent.com/locodarwin/olly/main/install.sh | sh
#
# Options go after "sh -s --":
#
#   curl -fsSL .../install.sh | sh -s -- --prefix /opt/tools
#
# What it touches: a temporary directory, removed at the end; the binary, in
# ~/.local/bin (/usr/local/bin when run as root); and, only if that directory
# isn't on your PATH yet, one line in your shell's startup file. It never runs
# sudo. Running it again updates to the newest source.

set -eu

NAME=olly
TITLE=Olly
REPO=locodarwin/olly
SYSTEMS="Linux Darwin"

say()  { printf '%s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die()  { printf 'error: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

usage() {
  cat <<USAGE
$TITLE installer

Usage: install.sh [options]

  --prefix DIR   install to DIR/bin (default: ~/.local, or /usr/local as root)
  --ref REF      build this branch, tag or commit (default: main)
  --no-path      leave the shell startup files alone
  -h, --help     show this help
USAGE
}

# The command that installs a compiler, make and tar on this machine.
tools_hint() {
  if   have apt-get; then say "sudo apt-get update && sudo apt-get install -y gcc libc6-dev make tar gzip"
  elif have dnf;     then say "sudo dnf install -y gcc make tar gzip"
  elif have yum;     then say "sudo yum install -y gcc make tar gzip"
  elif have pacman;  then say "sudo pacman -S --needed gcc make tar gzip"
  elif have zypper;  then say "sudo zypper install -y gcc make tar gzip"
  elif have apk;     then say "sudo apk add gcc musl-dev make tar gzip"
  elif have xbps-install; then say "sudo xbps-install -S gcc make tar gzip"
  elif [ "$(uname -s)" = Darwin ]; then say "xcode-select --install"
  else return 1
  fi
}

need_tools() {
  hint=$(tools_hint) || die "$1. Install a C compiler, make, tar and gzip, then run this again."
  # Already root, as in a container: there may be no sudo to call.
  if [ "$(id -u)" -eq 0 ]; then
    hint=$(say "$hint" | sed 's/sudo //g')
  fi
  die "$1. Install what's missing, then run this again:

  $hint
"
}

fetch() {
  if have curl; then
    curl -fsSL -o "$2" "$1"
  elif have wget; then
    wget -q -O "$2" "$1"
  else
    die "curl or wget is needed to download the source"
  fi
}

# Add line $2 to startup file $1 unless it is already there.
add_line() {
  if [ -f "$1" ] && grep -qxF -- "$2" "$1"; then
    return 0
  fi
  mkdir -p "$(dirname "$1")" 2>/dev/null || return 1
  # The blank line also ends a last line that has no newline.
  { printf '\n# Added by the %s installer\n%s\n' "$NAME" "$2" >>"$1"; } 2>/dev/null || return 1
  say "Added $BINDIR to PATH in $1"
}

# Put $BINDIR on the PATH of new shells.
set_path() {
  # Written as $HOME where possible, so the line suits a shared dotfile and
  # Olly and Molly recognize each other's.
  # shellcheck disable=SC2016 # $HOME is for the startup file to expand
  case $BINDIR in
    "$HOME"/.local/bin) dir='$HOME/.local/bin' ;;
    *)                  dir=$BINDIR ;;
  esac
  now="export PATH=\"$dir:\$PATH\""
  line="case \":\$PATH:\" in *\":$dir:\"*) ;; *) $now ;; esac"
  when="New terminals will find $NAME."

  shell=$(basename "${SHELL:-sh}")
  ok=yes
  if [ "$EDIT_PATH" = no ]; then
    ok=no
  else
    case $shell in
      bash)
        add_line "$HOME/.bashrc" "$line" || ok=no
        # A login shell reads only the first of these, which usually, but not
        # always, goes on to read .bashrc.
        login=$HOME/.profile
        for f in "$HOME/.bash_profile" "$HOME/.bash_login"; do
          if [ -f "$f" ]; then login=$f; break; fi
        done
        if ! { [ -f "$login" ] && grep -q bashrc "$login"; }; then
          add_line "$login" "$line" || ok=no
        fi
        ;;
      zsh)
        add_line "${ZDOTDIR:-$HOME}/.zshrc" "$line" || ok=no
        ;;
      fish)
        add_line "${XDG_CONFIG_HOME:-$HOME/.config}/fish/config.fish" \
          "contains -- \"$dir\" \$PATH; or set -gx PATH \"$dir\" \$PATH" || ok=no
        now="set -gx PATH \"$dir\" \$PATH"
        ;;
      *)
        add_line "$HOME/.profile" "$line" || ok=no
        when="Your shell will find $NAME the next time you log in."
        ;;
    esac
  fi

  say ""
  if [ "$ok" = yes ]; then
    say "$when To use it in this terminal, run:"
  else
    [ "$EDIT_PATH" = no ] || warn "couldn't write your shell's startup file"
    say "$BINDIR is not on your PATH. Add this to your shell's startup file:"
  fi
  say ""
  say "  $now"
}

main() {
  PREFIX=
  REF=main
  EDIT_PATH=yes
  while [ $# -gt 0 ]; do
    case $1 in
      --prefix)   [ $# -ge 2 ] || die "--prefix needs a directory"; PREFIX=$2; shift ;;
      --prefix=*) PREFIX=${1#*=} ;;
      --ref)      [ $# -ge 2 ] || die "--ref needs a branch, tag or commit"; REF=$2; shift ;;
      --ref=*)    REF=${1#*=} ;;
      --no-path)  EDIT_PATH=no ;;
      -h|--help)  usage; exit 0 ;;
      *)          usage >&2; die "unknown option: $1" ;;
    esac
    shift
  done

  system=$(uname -s)
  case " $SYSTEMS " in
    *" $system "*) ;;
    *) die "$TITLE doesn't support $system" ;;
  esac

  [ -n "${HOME:-}" ] || die "HOME is not set"
  if [ -z "$PREFIX" ]; then
    if [ "$(id -u)" -eq 0 ]; then PREFIX=/usr/local; else PREFIX=$HOME/.local; fi
  fi
  case $PREFIX in
    *[:\$\"\`\\]*) die "--prefix can't contain any of : \$ \" \` \\" ;;
    /*) ;;
    *)  die "--prefix needs an absolute path, not '$PREFIX'" ;;
  esac
  BINDIR=${PREFIX%/}/bin

  # Everything that can be checked is, before anything is downloaded.
  if ! have tar || ! have gzip; then
    need_tools "tar and gzip are needed to unpack the source"
  fi
  MAKE=
  for m in gmake make; do
    if have "$m"; then MAKE=$m; break; fi
  done
  [ -n "$MAKE" ] || need_tools "make was not found"
  if [ -z "${CC:-}" ]; then
    for c in cc gcc clang; do
      if have "$c"; then CC=$c; break; fi
    done
  fi
  [ -n "${CC:-}" ] || need_tools "no C compiler was found"

  TMP=$(mktemp -d "${TMPDIR:-/tmp}/$NAME-install.XXXXXX") || die "couldn't make a temporary directory"
  trap 'rm -rf "$TMP"' EXIT
  trap 'exit 1' HUP INT TERM

  # A compiler with no C library headers is a common half-installed state.
  printf '#include <stdio.h>\nint main(void) { return puts("ok") < 0; }\n' >"$TMP/probe.c"
  # shellcheck disable=SC2086 # CC may carry arguments, such as "ccache cc"
  $CC "$TMP/probe.c" -o "$TMP/probe" >/dev/null 2>&1 ||
    need_tools "the C compiler ($CC) can't build a program"

  mkdir -p "$BINDIR" 2>/dev/null || :
  [ -w "$BINDIR" ] || die "can't write to $BINDIR. Choose another place with --prefix DIR."

  say "Downloading $TITLE ($REF)..."
  fetch "https://github.com/$REPO/archive/$REF.tar.gz" "$TMP/source.tar.gz" ||
    die "couldn't download $REF from https://github.com/$REPO"
  mkdir "$TMP/source"
  tar -xzf "$TMP/source.tar.gz" -C "$TMP/source" || die "couldn't unpack the source"
  # The archive holds one directory, named after the repository and the ref.
  set -- "$TMP"/source/*/
  [ -f "$1/Makefile" ] || die "the download isn't $TITLE's source"
  src=$1

  say "Compiling with $CC..."
  if ! "$MAKE" -C "$src" CC="$CC" "$NAME" >"$TMP/build.log" 2>&1; then
    cat "$TMP/build.log" >&2
    die "the build failed; the output is above.
If the compiler rejected a hardening flag, run this again with HARDEN= set:
  curl -fsSL https://raw.githubusercontent.com/$REPO/main/install.sh | HARDEN= sh"
  fi
  version=$("$src/$NAME" --version) || die "the new binary doesn't run"

  "$MAKE" -C "$src" CC="$CC" PREFIX="${PREFIX%/}" DESTDIR= install >"$TMP/install.log" 2>&1 || {
    cat "$TMP/install.log" >&2
    die "couldn't install to $BINDIR"
  }
  say "Installed $version to $BINDIR/$NAME"

  # Under sudo, neither PATH nor HOME says anything about the person's own shell.
  if [ "$(id -u)" -eq 0 ] && [ -n "${SUDO_USER:-}" ]; then
    say ""
    say "Run it with: $NAME (if that isn't found, add $BINDIR to your PATH)"
    return 0
  fi

  case ":$PATH:" in
    *":$BINDIR:"*)
      found=$(command -v "$NAME" || :)
      if [ "$found" != "$BINDIR/$NAME" ] && [ -n "$found" ]; then
        warn "another $NAME comes first on your PATH: $found"
      fi
      say ""
      say "Run it with: $NAME"
      ;;
    *) set_path ;;
  esac
}

# Last, so a download that was cut short runs nothing.
main "$@"
