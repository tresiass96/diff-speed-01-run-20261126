#!/bin/sh
# Rebuild diff.node from the C sources (same command used for the shipped binary).
# gcc with the system node headers; N-API only, so the module loads on any
# Node >= 10 with the same architecture and a compatible libc.
set -e
cd "$(dirname "$0")"
gcc -O3 -march=x86-64-v2 -fPIC -shared -I/usr/include/node diff.c native.c -o diff.node
strip diff.node
