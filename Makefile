CC ?= cc
CFLAGS ?= -O2
WARNINGS = -Wall -Wextra
LDLIBS = -lssl -lcrypto

.PHONY: all clean

all: tlscheck

tlscheck: tlscheck.c
	$(CC) $(CFLAGS) $(WARNINGS) -std=c11 -o $@ $< $(LDLIBS)

clean:
	rm -f tlscheck
