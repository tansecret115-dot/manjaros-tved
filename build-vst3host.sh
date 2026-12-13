#!/bin/sh
# Build the bundled 64-bit Windows VST3 host.
# Requires mingw-w64-gcc and the Steinberg VST3 SDK (vst3sdk on Arch).
set -eu

SDK="${VST3SDK:-/usr/src/vst3sdk}"
CXX="${CXX:-x86_64-w64-mingw32-g++}"
OUT="${OUT:-vst3host64.exe}"

if [ ! -f "$SDK/public.sdk/source/vst/hosting/module.cpp" ]; then
    echo "VST3 SDK not found at $SDK (set VST3SDK)" >&2
    exit 1
fi

"$CXX" -std=c++17 -O2 -DRELEASE=1 -static -static-libgcc -static-libstdc++ \
    -I"$SDK" -o "$OUT" vst3host.cpp \
    "$SDK/public.sdk/source/vst/hosting/module.cpp" \
    "$SDK/public.sdk/source/vst/hosting/module_win32.cpp" \
    "$SDK/public.sdk/source/vst/hosting/plugprovider.cpp" \
    "$SDK/public.sdk/source/vst/hosting/connectionproxy.cpp" \
    "$SDK/public.sdk/source/vst/hosting/hostclasses.cpp" \
    "$SDK/public.sdk/source/vst/hosting/pluginterfacesupport.cpp" \
    "$SDK/public.sdk/source/vst/hosting/processdata.cpp" \
    "$SDK/public.sdk/source/vst/hosting/parameterchanges.cpp" \
    "$SDK/public.sdk/source/vst/hosting/eventlist.cpp" \
    "$SDK/public.sdk/source/vst/utility/stringconvert.cpp" \
    "$SDK/public.sdk/source/common/commonstringconvert.cpp" \
    "$SDK/public.sdk/source/common/commoniids.cpp" \
    "$SDK/public.sdk/source/common/threadchecker_win32.cpp" \
    "$SDK/public.sdk/source/vst/vstinitiids.cpp" \
    "$SDK/pluginterfaces/base/funknown.cpp" \
    "$SDK/pluginterfaces/base/coreiids.cpp" \
    "$SDK/base/source/fobject.cpp" \
    "$SDK/base/source/fstring.cpp" \
    "$SDK/base/source/fdebug.cpp" \
    "$SDK/base/source/baseiids.cpp" \
    "$SDK/base/thread/source/flock.cpp" \
    -lole32 -luuid -lshlwapi

if command -v x86_64-w64-mingw32-strip >/dev/null 2>&1; then
    x86_64-w64-mingw32-strip -s "$OUT"
fi
echo "built $OUT"
