CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -g -std=c11 \
          -D_GNU_SOURCE \
          -D_POSIX_C_SOURCE=200809L \
          -D_DEFAULT_SOURCE
LDFLAGS = -lrdmacm -libverbs

TARGET  = ibtf
SRCS    = ibtf.c conn.c transfer.c
OBJS    = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

%.o: %.c conn.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
