#!/bin/bash
# Build and run bench_decode: single-thread decoding throughput of the library (no ClickHouse needed)
# Usage: ./make_bench_decode.sh [iterations]
set -e
CXX=${CXX:-g++}
NLOHMANN_JSON_DIR="deps/nlohmann-json"
[[ -f lib/libethereum_decoder.a ]] || ./make_ethereum_decoder_lib.sh
mkdir -p bin
$CXX -std=c++17 -O2 -Wall -I./app/ethereum_decoder/include -I$NLOHMANN_JSON_DIR/include \
    app/bench_decode/main.cpp -Llib -lethereum_decoder -o bin/bench_decode
./bin/bench_decode "$@"
