CC ?= gcc
CFLAGS ?= -Os -Wall -Wextra -std=c99
LDFLAGS ?= -s

TARGET := oppo-bluray
SRC := main.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
