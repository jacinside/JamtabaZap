#!/bin/bash
# Copyright (c) 2026 Javier Cordero
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compiles ninjamzap-server for Windows, for the tests: windows-ninjam-server.sh <its sources> <ninjamsrv.exe>
set -e
out=$(realpath -m "$2")
cd "$1/ninjam/server"
host=x86_64-w64-mingw32.static-
objects=$(make -n ninjamsrv | tr ' ' '\n' | grep '\.o$' | sort -u)
make CC=${host}gcc CXX=${host}g++ CFLAGS="-O2 -w -pthread" $objects
${host}g++ -static -s -o "$out" $objects -lws2_32 -lole32
