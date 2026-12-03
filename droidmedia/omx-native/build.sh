#!/bin/sh
# Build libdroidmedia.so from the native HIDL OMX backend.
#
#   ./build.sh
#   OUT=/tmp/libdroidmedia.so ./build.sh
#   CXXFLAGS=-DDROIDMEDIA_DUMP_FRAME ./build.sh
set -eu

src_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${OUT:-"$src_dir/libdroidmedia.so"}
cxx=${CXX:-g++}

# shellcheck disable=SC2086
exec "$cxx" -shared -fPIC -O2 ${CXXFLAGS:-} \
	-o "$out" "$src_dir/droidmedia_native.cpp" -ldl -pthread
