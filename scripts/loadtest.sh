#!/bin/sh
cd "$(dirname "$0")/.."

PORT=${PORT:-8090}
WORKERS=${WORKERS:-4}
DUR=${DUR:-10}
REPEAT=${REPEAT:-3}
SECTIONS=${SECTIONS:-"1 2 3 4"}
OUT=results
mkdir -p "$OUT" logs

HEADER="conns,established,failed,served,duration_s,requests,rps,errors,non2xx,total_mib,agg_mib_s,conn_min_mib_s,conn_avg_mib_s,conn_median_mib_s,conn_max_mib_s,lat_avg_ms,lat_p50_ms,lat_p99_ms,lat_max_ms"

has() {
    case " $SECTIONS " in
    *" $1 "*) return 0 ;;
    esac
    return 1
}

./httpd -p "$PORT" -r www -w "$WORKERS" -l logs/loadtest.log -v warn -T 60 &
PID=$!
trap 'kill $PID 2>/dev/null' EXIT
sleep 0.5
./bench -p "$PORT" -u /index.html -c 10 -d 2 > /dev/null
sleep 3

run() {
    file=$1
    shift
    line=$(./bench -p "$PORT" -C "$@")
    echo "$line" >> "$file"
    echo "  $* -> $line"
}

if has 1; then
    echo "1. Max connections (/index.html, keep-alive), $REPEAT runs per point"
    F="$OUT/max_connections.csv"
    echo "$HEADER" > "$F"
    for c in ${CONNS:-100 500 1000 2000 3000 4000 5000 6000 7000 8000 9000}; do
        r=1
        while [ "$r" -le "$REPEAT" ]; do
            run "$F" -u /index.html -c "$c" -t 8 -b 8 -T 20 -d "$DUR"
            sleep 3
            r=$((r + 1))
        done
    done
fi

if has 2; then
    echo "2. Throughput per connection and aggregate"
    for size in 1m 10m 128m; do
        F="$OUT/throughput_$size.csv"
        echo "$HEADER" > "$F"
        for c in 1 2 4 8 16 32 64 128; do
            run "$F" -u "/test/$size.bin" -c "$c" -t 4 -d "$DUR"
        done
    done
fi

if has 3; then
    echo "3. Small files, request rate"
    F="$OUT/rps_small.csv"
    echo "$HEADER" > "$F"
    for c in 1 10 50 100 500 1000; do
        run "$F" -u /test/1k.bin -c "$c" -t 8 -d "$DUR"
    done
fi

if has 4; then
    echo "4. Without keep-alive (connection per request)"
    F="$OUT/no_keepalive.csv"
    echo "$HEADER" > "$F"
    for c in 1 10 50 100; do
        sleep 35
        run "$F" -u /index.html -c "$c" -t 4 -d "$DUR" -K
    done
fi

kill -TERM $PID
wait $PID 2>/dev/null
trap - EXIT
echo "results saved to $OUT/"
