#!/usr/bin/env bash
#
# Puts libssh's release tarball into vcpkg's downloads folder before vcpkg looks for it.
#
# The vcpkg libssh port knows one URL, https://www.libssh.org/files/..., and when that host is
# unreachable every build that has to compile libssh fails ("curl operation failed with error
# code 7"), although the file is mirrored byte for byte elsewhere. vcpkg checks its downloads
# folder before it downloads, and checks the SHA512 of what it finds there, so a copy placed in
# advance is used exactly as if it had been fetched from libssh.org.
#
# Debian's .orig.tar.xz is the upstream tarball unchanged. The version and SHA512 are read from
# the port in the vcpkg checkout - the one this build will use - and the file is kept only if it
# matches, so this can never hand vcpkg anything the port would not have accepted. Failing to
# fetch it is not an error: vcpkg then tries libssh.org as usual.
#
# Usage: seed-libssh-download.sh <vcpkg root>

set -uo pipefail

vcpkg_root="${1:?usage: $0 <vcpkg root>}"
port_dir="$vcpkg_root/ports/libssh"
downloads="$vcpkg_root/downloads"

# sha512sum on Linux and on Windows' Git Bash; macOS runners have shasum instead.
sha512_of() {
  if command -v sha512sum >/dev/null 2>&1; then sha512sum "$1" | cut -d' ' -f1
  else shasum -a 512 "$1" | cut -d' ' -f1
  fi
}

if [ ! -f "$port_dir/vcpkg.json" ] || [ ! -f "$port_dir/portfile.cmake" ]; then
  echo "libssh port not found under $port_dir - nothing to seed"
  exit 0
fi

version=$(sed -n 's/^[[:space:]]*"version"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' "$port_dir/vcpkg.json" | head -n1)
sha512=$(sed -n 's/^[[:space:]]*SHA512[[:space:]]\{1,\}\([0-9a-fA-F]\{128\}\).*/\1/p' "$port_dir/portfile.cmake" | head -n1 | tr 'A-F' 'a-f')
if [ -z "$version" ] || [ -z "$sha512" ]; then
  echo "could not read libssh's version or SHA512 from the port - nothing to seed"
  exit 0
fi

target="$downloads/libssh-$version.tar.xz"
mkdir -p "$downloads"

if [ -f "$target" ] && [ "$(sha512_of "$target")" = "$sha512" ]; then
  echo "libssh-$version.tar.xz already in vcpkg downloads"
  exit 0
fi

mirror="https://deb.debian.org/debian/pool/main/libs/libssh/libssh_${version}.orig.tar.xz"
partial="$target.seed-partial"
if ! curl -fsSL --retry 3 --max-time 120 -o "$partial" "$mirror"; then
  rm -f "$partial"
  echo "::warning::could not fetch libssh $version from $mirror - vcpkg will try libssh.org"
  exit 0
fi

actual=$(sha512_of "$partial")
if [ "$actual" != "$sha512" ]; then
  rm -f "$partial"
  echo "::warning::libssh $version from $mirror does not match the port's SHA512 - discarded, vcpkg will try libssh.org"
  exit 0
fi

mv -f "$partial" "$target"
echo "seeded libssh-$version.tar.xz into vcpkg downloads from $mirror (SHA512 matches the port)"
