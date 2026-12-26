CC = gcc
CFLAGS = -std=c11 -O2 -Wall -Wextra -pthread
SRCS = main.c lang.c compile.c tui.c backend.c
OBJS = $(SRCS:.c=.o)

.PHONY: all clean
all: kmk

kmk: $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) kmk
