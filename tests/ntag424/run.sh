#!/bin/sh
set -eu

test_directory=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repository_directory=$(CDPATH= cd -- "$test_directory/../.." && pwd)

# The driver needs real AES and CMAC: a host mbedtls 3.x, e.g. Homebrew's
# mbedtls@3. Override with MBEDTLS_PREFIX.
mbedtls_prefix=${MBEDTLS_PREFIX:-$(brew --prefix mbedtls@3 2>/dev/null || true)}
if [ -z "$mbedtls_prefix" ] || [ ! -f "$mbedtls_prefix/include/mbedtls/cmac.h" ]; then
  echo "mbedtls 3.x not found; install it (brew install mbedtls@3) or set MBEDTLS_PREFIX" >&2
  exit 1
fi

test_build_directory=$(mktemp -d "${TMPDIR:-/tmp}/contactless-ntag424.XXXXXX")
test_binary="$test_build_directory/test_ntag424"
trap 'rm -f "$test_binary"; rmdir "$test_build_directory"' EXIT HUP INT TERM

"${CC:-clang}" -std=gnu11 -O1 -fno-omit-frame-pointer \
  -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I"$test_directory/stubs" \
  -I"$repository_directory/components/nanopb" \
  -I"$repository_directory/components/nanopb/nanopb" \
  -I"$mbedtls_prefix/include" \
  "$test_directory/test_ntag424.c" \
  -L"$mbedtls_prefix/lib" -lmbedcrypto -o "$test_binary"
"$test_binary"
