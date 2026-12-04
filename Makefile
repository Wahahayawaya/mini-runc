CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11

.PHONY: all clean

all: mini-runc

mini-runc: mini-runc.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f mini-runc
