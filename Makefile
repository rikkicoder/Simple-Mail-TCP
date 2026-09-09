CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -O2

all: smserver smclient

smserver: smserver.c
	$(CC) $(CFLAGS) -o smserver smserver.c

smclient: smclient.c
	$(CC) $(CFLAGS) -o smclient smclient.c

clean:
	rm -f smserver smclient
