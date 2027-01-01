#!/bin/bash
# Builds and runs every program of this folder, with the compiler's own checks on.
cd "$(dirname "$0")"; out=$(mktemp -d); bad=0
for f in *.cpp; do
    ${CXX:-g++} -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I../../OptiScaler -Istandin "$f" -pthread -o "$out/t" && "$out/t" || { echo "FAILED $f"; bad=1; }
done
rm -rf "$out"; exit $bad
