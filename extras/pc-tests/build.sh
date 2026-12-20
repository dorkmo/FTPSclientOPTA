#!/bin/bash
# SPDX-License-Identifier: CC0-1.0
#
# build.sh [work folder]
#
# Builds the test driver in <work>/build (setup.sh has to have run once):
# Mbed TLS 2.25.0 as Mbed OS 6.17 configures it, Mbed's TLSSocketWrapper with
# the Arduino core's patches, Mbed's SocketAddress, the library's sources as
# they are, the socket stand-in (src/shim.cpp) and the driver (src/ftpscli.cpp).
#
#   FTPS_LIB_DIR   the library sources to build (default: ../../src)
#   FTPS_LIB_TAG   a name for this build (default: lib). The driver is
#                  build/ftpscli-<tag>, so two versions can stand side by side:
#                    FTPS_LIB_DIR=/other/checkout/src FTPS_LIB_TAG=old bash build.sh
#                    python3 regress.py --tag old
set -e -o pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:-${FTPS_PC_WORK:-$HERE/work}}
W=$(cd "$W" && pwd)
M=$W/mbed-os
LIB=${FTPS_LIB_DIR:-$(cd "$HERE/../../src" && pwd)}
TAG=${FTPS_LIB_TAG:-lib}
B=$W/build
[ -d "$M/connectivity/mbedtls" ] || { echo "no Mbed OS in $W: run setup.sh first" >&2; exit 1; }
mkdir -p "$B/mbedtls" "$B/obj" "$B/$TAG"

DEFS="-DDEVICE_TRNG=1 -DMBEDTLS_SHA1_C -DMBEDTLS_FS_IO -DMBEDTLS_USER_CONFIG_FILE=\"pc_user_config.h\" -DMBED_CONF_TLS_SOCKET_DEBUG_LEVEL=0 -DMBED_CONF_MBED_TRACE_ENABLE=1"
INC="-I$HERE/shim -I$W/patched -I$M/connectivity/netsocket/include -I$M/connectivity/mbedtls/include -I$M/connectivity/mbedtls/include/mbedtls -I$M/connectivity/mbedtls -I$M/platform/include -I$M/platform/include/platform -I$M/platform/cxxsupport -I$M/connectivity/libraries/nanostack-libservice/mbed-client-libservice -I$LIB"

# Mbed TLS, once: four compilers side by side, and the library is kept for
# every later build. Each compiler is waited for by its own process id. A bare
# "wait" answers 0 whatever its children answered, so a source that did not
# compile went unnoticed and the library was made of the rest. The library
# gets its name only when it is whole, for the same reason.
if [ ! -f "$B/libmbedtls.a" ]; then
  compilers=()
  reap() {
    local pid failed=0
    for pid in "${compilers[@]}"; do
      wait "$pid" || failed=1
    done
    compilers=()
    if [ "$failed" -ne 0 ]; then
      echo "build.sh: a source of Mbed TLS did not compile; no library was made" >&2
      exit 1
    fi
  }
  for f in "$M"/connectivity/mbedtls/source/*.c; do
    gcc -O1 -g -w $DEFS $INC -c "$f" -o "$B/mbedtls/$(basename "$f" .c).o" &
    compilers+=("$!")
    if [ "${#compilers[@]}" -ge 4 ]; then reap; fi
  done
  reap
  rm -f "$B/libmbedtls.a.part"
  ar rcs "$B/libmbedtls.a.part" "$B"/mbedtls/*.o
  mv "$B/libmbedtls.a.part" "$B/libmbedtls.a"
fi

# What stands under the library: the stand-in, Mbed's TLS socket and address code. Built again
# when the source or one of the stand-in's headers is newer; the driver, which is built every
# time, shares those headers, and the two have to agree on them.
for f in "$HERE/src/shim.cpp" "$W/patched/TLSSocketWrapper.cpp" "$M/connectivity/netsocket/source/SocketAddress.cpp"; do
  o=$B/obj/$(basename "$f" .cpp).o
  if [ ! -f "$o" ] || [ -n "$(find "$f" "$HERE/shim" -newer "$o" -print -quit)" ]; then
    g++ -std=gnu++14 -O1 -g -w -I"$HERE/shim_sa" $DEFS $INC -c "$f" -o "$o"
  fi
done
S=$M/connectivity/libraries/nanostack-libservice/source
for f in "$S/libip4string/stoip4.c" "$S/libip4string/ip4tos.c" "$S/libip6string/stoip6.c" "$S/libip6string/ip6tos.c" "$S/libBits/common_functions.c"; do
  o=$B/obj/$(basename "$f" .c).o
  [ -f "$o" ] || gcc -O1 -g -w $INC -c "$f" -o "$o"
done

# The library itself, with warnings on, and the driver
CXX="g++ -std=gnu++14 -O1 -g -fno-omit-frame-pointer $DEFS $INC"
for f in "$LIB/FtpsClient.cpp" "$LIB/FtpsTrust.cpp" "$LIB/transport/MbedSecureSocketFtpsTransport.cpp"; do
  $CXX -Wall -Wextra -c "$f" -o "$B/$TAG/$(basename "$f" .cpp).o"
done
$CXX -Wall -c "$HERE/src/ftpscli.cpp" -o "$B/$TAG/ftpscli.o"
$CXX -o "$B/ftpscli-$TAG" "$B/$TAG"/*.o "$B/obj"/*.o "$B/libmbedtls.a"
echo "built $B/ftpscli-$TAG"
