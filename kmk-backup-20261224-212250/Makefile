# GNU Make compatible build description for kmk.
# Use:  kmk -MakeMode -Process 4
CC ?= gcc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -D_WIN32_WINNT=0x0601
SRCS := main.c lang.c compile.c tui.c backend_win32.c
OBJS := $(SRCS:.c=.o)
TARGET := kmk.exe

.PHONY: all clean
all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	-cmd /C del /Q $(OBJS) $(TARGET)
