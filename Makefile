CC     = gcc
CFLAGS = -Wall -Wextra -Wpedantic -std=gnu11 -O2
LDLIBS = -pthread

client: client.c
	$(CC) $(CFLAGS) client.c -o client $(LDLIBS)

clean:
	rm -f client

.PHONY: clean
