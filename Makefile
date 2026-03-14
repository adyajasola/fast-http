CC = gcc
CFLAGS = -O2 -Wall -Wextra -o server

server: server.c
	$(CC) $(CFLAGS) server.c -o server

clean:
	rm -f server
