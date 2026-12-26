#!/usr/bin/env bash
# Run from a Linux checkout. Compare the working tree against local main.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
rounds=${BENCH_ROUNDS:-5}
if [[ ! $rounds =~ ^[1-9][0-9]{0,2}$ ]]; then
    echo 'BENCH_ROUNDS must be an integer from 1 to 999.' >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
base=${BENCH_BASE:-}
if [[ -z "$base" ]]; then
    base="$tmp/base"
    mkdir "$base"
    git archive main src include | tar xf - -C "$base"
fi

build() {
    local dir=$1
    local output=$2
    local sources=()
    for file in "$dir"/src/*.c; do
        [[ $file == */cHTTPX_http2.c ]] || sources+=("$file")
    done
    gcc -std=gnu11 -O2 -g -I"$dir/include" -I"$dir/src" "$root/benchmarks/bench.c" "${sources[@]}" \
        -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup,--wrap=accept,--wrap=connect \
        -o "$tmp/$output" -pthread -lcjson -lz -lnghttp2
}
build "$base" main
build "$root" branch

echo 'round,revision,mode,case,samples,mean_ns,p50_ns,p95_ns,p99_ns,allocs,bytes'
for ((i = 1; i <= rounds; ++i)); do
    order=(main branch)
    if ((i % 2 == 0)); then order=(branch main); fi
    for rev in "${order[@]}"; do
        echo "Round $i $rev" >&2
        if [[ -z ${BENCH_TCP_ONLY:-} ]]; then
            env -u BENCH_NODELAY timeout 90 "$tmp/$rev" | sed "s/^/$i,$rev,default,/"
        fi
        BENCH_NODELAY=1 timeout 90 "$tmp/$rev" | sed "s/^/$i,$rev,control,/"
    done
done
