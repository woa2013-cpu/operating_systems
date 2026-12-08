CC = gcc
CFLAGS = -Wall -Wextra

# Phase 1 shell engine, shared by myshell and the server
SHELL_OBJS = pipeline.o parser.o execute.o redirection.o

# Phase 1: local shell
MYSHELL_OBJS = myshell.o $(SHELL_OBJS)

# Phase 4 server: client threads (server.c), the scheduler thread (scheduler.c) and the task
# processes it controls (runner.c), which run shell commands with the Phase 1 engine
SERVER_OBJS = server.o scheduler.o runner.o protocol.o $(SHELL_OBJS)

# The client only talks over the socket
CLIENT_OBJS = client.o protocol.o

all: myshell server client demo

myshell: $(MYSHELL_OBJS)
	$(CC) $(CFLAGS) $(MYSHELL_OBJS) -o myshell

# -pthread: the server uses POSIX threads (compiles with thread support and links libpthread)
server: $(SERVER_OBJS)
	$(CC) $(CFLAGS) -pthread $(SERVER_OBJS) -o server

client: $(CLIENT_OBJS)
	$(CC) $(CFLAGS) $(CLIENT_OBJS) -o client

# Test program for the scheduler: "./demo N" prints one line per second for N seconds
demo: demo.c
	$(CC) $(CFLAGS) demo.c -o demo

# Phase 1 objects
myshell.o: myshell.c pipeline.h
	$(CC) $(CFLAGS) -c myshell.c

pipeline.o: pipeline.c pipeline.h parser.h execute.h redirection.h
	$(CC) $(CFLAGS) -c pipeline.c

parser.o: parser.c parser.h redirection.h
	$(CC) $(CFLAGS) -c parser.c

execute.o: execute.c execute.h parser.h redirection.h
	$(CC) $(CFLAGS) -c execute.c

redirection.o: redirection.c redirection.h
	$(CC) $(CFLAGS) -c redirection.c

# Phase 2-4 objects
protocol.o: protocol.c protocol.h
	$(CC) $(CFLAGS) -c protocol.c

client.o: client.c protocol.h
	$(CC) $(CFLAGS) -c client.c

server.o: server.c protocol.h task.h scheduler.h
	$(CC) $(CFLAGS) -pthread -c server.c

scheduler.o: scheduler.c scheduler.h task.h runner.h protocol.h
	$(CC) $(CFLAGS) -pthread -c scheduler.c

runner.o: runner.c runner.h task.h pipeline.h parser.h protocol.h
	$(CC) $(CFLAGS) -pthread -c runner.c

clean:
	rm -f *.o myshell server client demo

.PHONY: all clean
