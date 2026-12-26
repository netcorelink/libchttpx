#!/usr/bin/env bash
# Linux loopback measurements. Each six-round cycle includes all permutations.
# Usage: BENCH_ROUNDS=6 bash benchmarks/compare-runtime.sh http2 > http2.csv
# For HTTP/1.1 set BENCH_PARALLEL_ONLY=1 for eight concurrent clients or
# BENCH_CLOSE_ONLY=1 for the two explicit Connection: close scenarios.
set -euo pipefail

if [[ $# != 1 || ( $1 != http1 && $1 != http2 ) ]]; then
    echo "Usage: $0 http1|http2" >&2
    exit 2
fi

protocol=$1
rounds=${BENCH_ROUNDS:-6}
samples=${BENCH_SAMPLES:-1200}
idle=${BENCH_IDLE:-2048}

for value in "$rounds" "$samples" "$idle"; do
    if [[ ! $value =~ ^[1-9][0-9]{0,5}$ ]]; then
        echo 'BENCH_ROUNDS, BENCH_SAMPLES and BENCH_IDLE must be positive integers up to 999999.' >&2
        exit 2
    fi
done

if ((samples % 8 != 0)); then
    echo 'BENCH_SAMPLES must be divisible by 8.' >&2
    exit 2
fi

if ((rounds % 6 != 0)); then
    echo 'A multiple of six rounds gives each version equal time in each position.' >&2
fi

cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT

# The benchmark source is always taken from the working tree. Only library
# sources and headers come from the selected revision or exported directory.
base=${BENCH_BASE:-}
before=${BENCH_BEFORE:-}

if [[ -z $base ]]; then
    base="$tmp/src-main"
    mkdir "$base"
    git archive main src include | tar xf - -C "$base"
fi

if [[ -z $before ]]; then
    before="$tmp/src-before"
    mkdir "$before"
    git archive 684bd861c76ef4fe025faa678e6c806791d7a9c2 src include | tar xf - -C "$before"
fi

flags=(-std=gnu11 -O2 -g -DSAMPLES="$samples")
wrap=(-Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=strdup)

if [[ $protocol == http1 ]]; then
    # The client and server share a process and use two descriptors per pair.
    required=$((2 * idle + 64))
    limit=$(ulimit -Sn)
    if [[ $limit != unlimited ]] && ((limit < required)); then
        ulimit -Sn "$required" || {
            echo "Need $required open files. Raise the limit or lower BENCH_IDLE." >&2
            exit 1
        }
    fi

    driver=benchmarks/bench_http1.c
    flags+=(-Wall -Wextra -DIDLE_CLIENTS="$idle")
    header='round,revision,case,idle,samples,connections,ops_sec,cpu_ns_op,p50_ns,p95_ns,p99_ns,allocs_op,bytes_op'
else
    driver=benchmarks/bench.c
    wrap+=(-Wl,--wrap=accept,--wrap=connect)
    header='round,revision,mode,case,samples,mean_ns,p50_ns,p95_ns,p99_ns,allocs,bytes'
fi

build() {
    local dir=$1
    local revision=$2
    local file
    local sources=()

    for file in "$dir"/src/*.c; do
        # The HTTP/2 driver includes cHTTPX_http2.c directly.
        if [[ $protocol == http2 && $file == */cHTTPX_http2.c ]]; then
            continue
        fi
        sources+=("$file")
    done

    gcc "${flags[@]}" -I"$dir/include" -I"$dir/src" "$driver" "${sources[@]}" \
        "${wrap[@]}" -o "$tmp/$revision" -pthread -lcjson -lz -lnghttp2
}

build "$base" main
build "$before" before
build "$PWD" current

# Rotate the starting version and follow each order with its reverse.
orders=(
    'main before current'
    'current before main'
    'before current main'
    'main current before'
    'current main before'
    'before main current'
)

echo "$header"
for ((i = 1; i <= rounds; ++i)); do
    read -r -a order <<< "${orders[(i - 1) % 6]}"
    for rev in "${order[@]}"; do
        echo "$protocol round $i/$rounds $rev" >&2
        if [[ $protocol == http2 ]]; then
            BENCH_TCP_ONLY=1 BENCH_NODELAY=1 timeout 90 "$tmp/$rev" | sed "s/^/$i,$rev,control,/"
        else
            timeout 90 "$tmp/$rev" | sed "s/^/$i,$rev,/"
        fi
    done
done
