#!/bin/sh
cd "$(dirname "$0")/.."

PORT=${PORT:-8089}
BASE="http://127.0.0.1:$PORT"
LOG=logs/func_test.log
mkdir -p logs
rm -f "$LOG"

./httpd -p "$PORT" -r www -l "$LOG" -w 4 -T 5 -v debug &
PID=$!
trap 'kill $PID 2>/dev/null' EXIT
sleep 0.5

PASS=0
FAIL=0

check() {
    desc=$1
    expected=$2
    actual=$3
    if [ "$expected" = "$actual" ]; then
        printf '  [ OK ] %-58s %s\n' "$desc" "$actual"
        PASS=$((PASS + 1))
    else
        printf '  [FAIL] %-58s expected %s, got %s\n' "$desc" "$expected" "$actual"
        FAIL=$((FAIL + 1))
    fi
}

code() {
    curl -s -o /dev/null -w '%{http_code}' "$@"
}

raw() {
    printf "$1" | nc -w 2 127.0.0.1 "$PORT" | head -n 1 | cut -d' ' -f2
}

echo "Status codes:"
check "GET /" 200 "$(code "$BASE/")"
check "GET /index.html" 200 "$(code "$BASE/index.html")"
check "GET /style.css" 200 "$(code "$BASE/style.css")"
check "HEAD /" 200 "$(code -I "$BASE/")"
check "GET /missing.html" 404 "$(code "$BASE/missing.html")"
check "GET /test/forbidden.txt (chmod 000)" 403 "$(code "$BASE/test/forbidden.txt")"
check "GET /nolisting/ (directory without index)" 403 "$(code "$BASE/nolisting/")"
check "GET /.secret (hidden file)" 403 "$(code "$BASE/.secret")"
check "GET /../../etc/passwd (path traversal)" 403 "$(code --path-as-is "$BASE/../../etc/passwd")"
check "GET /%2e%2e/%2e%2e/etc/passwd (encoded traversal)" 403 "$(code --path-as-is "$BASE/%2e%2e/%2e%2e/etc/passwd")"
check "GET /test/passwd_link (symlink out of root)" 403 "$(code "$BASE/test/passwd_link")"
check "GET /index.html%00.txt (null byte)" 400 "$(code --path-as-is "$BASE/index.html%00.txt")"
check "POST /" 405 "$(code -X POST -d 'x=1' "$BASE/")"
check "PUT /" 405 "$(code -X PUT -d 'x=1' "$BASE/")"
check "DELETE /" 405 "$(code -X DELETE "$BASE/")"
check "OPTIONS /" 405 "$(code -X OPTIONS "$BASE/")"
check "Allow header in 405" "Allow: GET, HEAD" "$(curl -s -D - -o /dev/null -X POST "$BASE/" | grep -i '^allow' | tr -d '\r')"
check "malformed request line" 400 "$(raw 'GARBAGE\r\n\r\n')"
check "HTTP/1.1 without Host" 400 "$(raw 'GET / HTTP/1.1\r\n\r\n')"
check "HTTP/2.0 request" 505 "$(raw 'GET / HTTP/2.0\r\nHost: x\r\n\r\n')"
check "HTTP/1.0 without Host" 200 "$(raw 'GET / HTTP/1.0\r\n\r\n')"
check "long URI" 414 "$(code "$BASE/$(head -c 3000 /dev/zero | tr '\0' 'a')")"
check "oversized headers" 431 "$(curl -s -o /dev/null -w '%{http_code}' -H "X-Big: $(head -c 9000 /dev/zero | tr '\0' 'b')" "$BASE/")"

echo "Headers and bodies:"
check "Content-Type of /" "text/html; charset=utf-8" "$(curl -s -o /dev/null -w '%{content_type}' "$BASE/")"
check "Content-Type of /style.css" "text/css; charset=utf-8" "$(curl -s -o /dev/null -w '%{content_type}' "$BASE/style.css")"
check "HEAD has no body" 0 "$(curl -s -I "$BASE/" -o /dev/null -w '%{size_download}')"
check "HEAD Content-Length equals GET size" "$(wc -c < www/index.html | tr -d ' ')" "$(curl -s -I "$BASE/index.html" | grep -i content-length | tr -dc '0-9')"
check "query string ignored" 200 "$(code "$BASE/index.html?x=1#frag")"
check "keep-alive: 3 requests in one connection" 1 "$(curl -s -v "$BASE/" "$BASE/style.css" "$BASE/index.html" -o /dev/null -o /dev/null -o /dev/null 2>&1 | grep -c 'Connected to')"

echo "Large files:"
for f in 1m.bin 10m.bin 128m.bin; do
    want=$(shasum -a 256 "www/test/$f" | cut -d' ' -f1)
    got=$(curl -s "$BASE/test/$f" | shasum -a 256 | cut -d' ' -f1)
    check "SHA-256 of /test/$f" "$want" "$got"
done

echo "Parallel downloads of 128 MiB:"
DL=""
for i in 1 2 3 4 5 6 7 8; do
    curl -s "$BASE/test/128m.bin" -o "logs/dl_$i.bin" &
    DL="$DL $!"
done
for j in $DL; do wait "$j"; done
want=$(shasum -a 256 www/test/128m.bin | cut -d' ' -f1)
ok=0
for i in 1 2 3 4 5 6 7 8; do
    [ "$(shasum -a 256 "logs/dl_$i.bin" | cut -d' ' -f1)" = "$want" ] && ok=$((ok + 1))
    rm -f "logs/dl_$i.bin"
done
check "8 parallel downloads intact" 8 "$ok"

echo "Prefork:"
check "master has 4 worker processes" 4 "$(pgrep -P $PID | wc -l | tr -d ' ')"
CP=""
for i in $(seq 1 40); do curl -s -o /dev/null "$BASE/" & CP="$CP $!"; done
for j in $CP; do wait "$j"; done
check "requests served by several workers" 1 "$([ "$(grep -oE '\[w[0-9]+\] [0-9.]+:[0-9]+ "GET' "$LOG" | cut -d' ' -f1 | sort -u | wc -l)" -gt 1 ] && echo 1 || echo 0)"
VICTIM=$(pgrep -P $PID | head -n 1)
kill -9 "$VICTIM"
sleep 0.5
check "killed worker is respawned" 4 "$(pgrep -P $PID | wc -l | tr -d ' ')"
check "server still answers after worker crash" 200 "$(code "$BASE/")"
check "respawn is logged" 1 "$(grep -c 'respawned' "$LOG")"

echo "Idle timeout:"
( printf 'GET / HTTP/1.1\r\n'; sleep 8 ) | nc 127.0.0.1 "$PORT" >/dev/null 2>&1 &
NCPID=$!
sleep 7
kill $NCPID 2>/dev/null
check "incomplete request dropped after -T 5 s" 1 "$(grep -c 'reason=timeout' "$LOG")"

kill -TERM $PID
wait $PID 2>/dev/null
trap - EXIT

echo
echo "Log excerpt ($LOG):"
grep -E 'started|\" (403|404|405|400|505) |shutdown|stopped' "$LOG" | head -n 12
echo
echo "passed: $PASS, failed: $FAIL"
[ "$FAIL" -eq 0 ]
