#!/usr/bin/env bash
# Linux loopback comparison. The same client and handlers drive both libraries.
set -euo pipefail
cd "$(dirname "$0")/.."

rounds=${BENCH_ROUNDS:-5}
samples=${BENCH_SAMPLES:-1200}
idle=${BENCH_IDLE:-2048}
for value in "$rounds" "$samples" "$idle"; do
    if [[ ! $value =~ ^[1-9][0-9]{0,5}$ ]]; then
        echo 'BENCH_ROUNDS, BENCH_SAMPLES and BENCH_IDLE must be positive integers up to 999999.' >&2
        exit 1
    fi
done

# The client and server run in a single process, with two FDs per connection.
required=$((2 * idle + 64))
limit=$(ulimit -Sn)
if [[ $limit != unlimited ]] && ((limit < required)); then
    ulimit -Sn "$required" || {
        echo "Need $required open files. Raise the limit or lower BENCH_IDLE." >&2
        exit 1
    }
fi

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
base=${BENCH_BASE:-}
if [[ -z $base ]]; then
    base="$tmp/base"
    mkdir "$base"
    git archive main src include | tar xf - -C "$base"
fi

build() {
    local dir=$1
    local output=$2

    gcc -std=gnu11 -O2 -g -Wall -Wextra -I"$dir/include" -I"$dir/src" \
        -DSAMPLES="$samples" -DIDLE_CLIENTS="$idle" benchmarks/bench_http1.c "$dir"/src/*.c \
        -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup \
        -o "$tmp/$output" -pthread -lcjson -lz -lnghttp2
}

build "$base" main
build "$PWD" branch

echo 'round,revision,case,idle,samples,connections,ops_sec,cpu_ns_op,p50_ns,p95_ns,p99_ns,allocs_op,bytes_op'
for ((i = 1; i <= rounds; ++i)); do
    order=(main branch)
    if ((i % 2 == 0)); then
        order=(branch main)
    fi
    for rev in "${order[@]}"; do
        echo "HTTP/1.1 round $i $rev" >&2
        timeout 90 "$tmp/$rev" | sed "s/^/$i,$rev,/"
    done
done
