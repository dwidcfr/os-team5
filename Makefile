# Builds the three programs in the root of the repository, with exactly
# these names: ./server ./worker ./client

CC     = gcc
CFLAGS = -Wall -Wextra -O2

all: server worker client

server: src/server.c src/job.c src/job.h src/journal.h src/proto.h src/net.h
	$(CC) $(CFLAGS) -o server src/server.c src/job.c

worker: src/worker.c src/proto.h src/net.h
	$(CC) $(CFLAGS) -o worker src/worker.c

client: src/client.c src/proto.h src/net.h
	$(CC) $(CFLAGS) -o client src/client.c

clean:
	rm -f server worker client

.PHONY: all clean
