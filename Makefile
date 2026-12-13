CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11

CFLAGS += -D_DARWIN_UNLIMITED_SELECT -D_DARWIN_C_SOURCE

SRC = src/main.c src/worker.c src/http.c src/log.c
HDR = src/server.h src/worker.h src/http.h src/log.h src/fdset.h

all: httpd bench

httpd: $(SRC) $(HDR)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

bench: tools/bench.c
	$(CC) $(CFLAGS) -pthread -o $@ tools/bench.c $(LDFLAGS) -pthread -lm

testdata:
	./scripts/gen_testdata.sh

test: all testdata
	./scripts/func_test.sh

loadtest: all testdata
	./scripts/loadtest.sh

clean:
	rm -f httpd bench

.PHONY: all clean test testdata loadtest
