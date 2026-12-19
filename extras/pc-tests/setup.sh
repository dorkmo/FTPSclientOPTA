#!/bin/bash
# SPDX-License-Identifier: CC0-1.0
#
# setup.sh [work folder]
#
# Fetches what the PC tests are built against and builds the test driver.
#
#   <work>/mbed-os   Mbed OS 6.17.0 (sparse): Mbed TLS 2.25.0, the TLS socket, SocketAddress
#   <work>/core      ArduinoCore-mbed 4.6.0 (sparse): the patches it applies to Mbed OS
#   <work>/patched   Mbed's TLSSocketWrapper with those patches, as in the Opta's core
#   <work>/certs     test certificates (made here, good for 30 days)
#   <work>/build     Mbed TLS and the driver: build/ftpscli-lib
#
# The work folder defaults to FTPS_PC_WORK, or to "work" beside this script
# (git ignores it). About 150 MB and one to two minutes. Needs git, gcc, g++,
# openssl and python3. Nothing is installed and no root is needed.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
W=${1:-${FTPS_PC_WORK:-$HERE/work}}
mkdir -p "$W"
W=$(cd "$W" && pwd)

MBED_OS_TAG=mbed-os-6.17.0
CORE_TAG=4.6.0

echo "== sources ($MBED_OS_TAG, ArduinoCore-mbed $CORE_TAG)"
if [ ! -d "$W/mbed-os" ]; then
  git clone -q --filter=blob:none --depth 1 --branch $MBED_OS_TAG --sparse \
    https://github.com/ARMmbed/mbed-os.git "$W/mbed-os"
  git -C "$W/mbed-os" sparse-checkout set connectivity/libraries/nanostack-libservice \
    connectivity/mbedtls connectivity/netsocket platform
fi
if [ ! -d "$W/core" ]; then
  git clone -q --filter=blob:none --depth 1 --branch $CORE_TAG --sparse \
    https://github.com/arduino/ArduinoCore-mbed.git "$W/core"
  git -C "$W/core" sparse-checkout set patches \
    cores/arduino/mbed/connectivity/netsocket/include/netsocket
fi

# Mbed's TLS socket with the Arduino core's patches: the source the Opta's
# libmbed.a was built from. The patched header is checked against the one the
# core ships, which tells when the list of patches is no longer right.
echo "== TLSSocketWrapper with the core's patches"
T=$(mktemp -d)
mkdir -p "$T/connectivity/netsocket/source" "$T/connectivity/netsocket/include/netsocket"
cp "$W/mbed-os/connectivity/netsocket/source/TLSSocketWrapper.cpp" "$T/connectivity/netsocket/source/"
cp "$W/mbed-os/connectivity/netsocket/include/netsocket/TLSSocketWrapper.h" "$T/connectivity/netsocket/include/netsocket/"
git -C "$T" init -q .
for p in 0007 0133 0134 0135 0136 0137 0138 0221 0230 0240; do
  git -C "$T" apply --include='connectivity/netsocket/source/TLSSocketWrapper.cpp' \
    --include='connectivity/netsocket/include/netsocket/TLSSocketWrapper.h' "$W"/core/patches/$p-*.patch
done
mkdir -p "$W/patched/netsocket"
cp "$T/connectivity/netsocket/source/TLSSocketWrapper.cpp" "$W/patched/"
cp "$T/connectivity/netsocket/include/netsocket/TLSSocketWrapper.h" "$W/patched/netsocket/"
rm -rf "$T"
if ! cmp -s "$W/patched/netsocket/TLSSocketWrapper.h" \
    "$W/core/cores/arduino/mbed/connectivity/netsocket/include/netsocket/TLSSocketWrapper.h"; then
  echo "error: the patched TLSSocketWrapper.h differs from the header the core ships; check the patch list" >&2
  exit 1
fi

echo "== certificates"
C=$W/certs
if [ ! -f "$C/rsa.pem" ]; then
  mkdir -p "$C"
  # the servers' certificate, and its SHA-256 fingerprint for the pin
  openssl req -x509 -newkey rsa:2048 -nodes -days 30 -keyout "$C/rsa.key" -out "$C/rsa.crt" \
    -subj "/CN=localhost/O=FTPSclientOPTA PC tests" -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" 2>/dev/null
  cat "$C/rsa.key" "$C/rsa.crt" > "$C/rsa.pem"
  openssl x509 -in "$C/rsa.crt" -noout -fingerprint -sha256 | sed 's/.*=//; s/://g' > "$C/rsa.fp"
  # a certificate for another name, for the checks of a wrong root CA
  openssl req -x509 -newkey rsa:2048 -nodes -days 30 -keyout "$C/other.key" -out "$C/other.crt" \
    -subj "/CN=other.example/O=FTPSclientOPTA PC tests" 2>/dev/null
  cat "$C/other.key" "$C/other.crt" > "$C/other.pem"
fi

echo "== build (Mbed TLS takes a minute)"
bash "$HERE/build.sh" "$W"
echo "done. Next: python3 $HERE/regress.py --work $W"
