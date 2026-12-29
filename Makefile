CC      ?= gcc
PKGS     = x11 cairo pangocairo libcurl libcjson
CFLAGS  ?= -O2
CFLAGS  += -std=gnu11 -Wall -Wextra -pthread $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lm -pthread
SRC      = src/main.c src/face.c src/ai.c src/actions.c src/setup.c src/config.c src/voice.c
BIN      = snowfox-yuki

all: $(BIN)
$(BIN): $(SRC) src/yuki.h
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDLIBS)
clean:
	rm -f $(BIN)
.PHONY: all clean
