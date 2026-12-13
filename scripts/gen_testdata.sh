#!/bin/sh
set -e
cd "$(dirname "$0")/.."

DIR=www/test
mkdir -p "$DIR" www/nolisting

make_file() {
    name=$1
    mb=$2
    if [ ! -f "$DIR/$name" ] || [ "$(wc -c < "$DIR/$name" | tr -d ' ')" != "$((mb * 1048576))" ]; then
        echo "creating $DIR/$name (${mb} MiB)"
        dd if=/dev/urandom of="$DIR/$name" bs=1048576 count="$mb" 2>/dev/null
    fi
}

head -c 1024 /dev/urandom > "$DIR/1k.bin"
head -c 102400 /dev/urandom > "$DIR/100k.bin"
make_file 1m.bin 1
make_file 10m.bin 10
make_file 128m.bin 128

rm -f "$DIR/forbidden.txt"
echo "top secret" > "$DIR/forbidden.txt"
chmod 000 "$DIR/forbidden.txt"
echo "hidden" > www/.secret
echo "no index here" > www/nolisting/file.txt
ln -sf /etc/passwd www/test/passwd_link

echo "test data ready in $DIR"
