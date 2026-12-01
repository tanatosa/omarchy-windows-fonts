CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -fwrapv -Wall -Wextra -fPIC
R        = ../engine
ENGINE   = $(R)/dwglyph.c $(R)/ttengine.c $(R)/ttinterp.c $(R)/ttscan.c
FTCFLAGS = $(shell pkg-config --cflags freetype2)

all: libdwft.so

libdwft.so: shim.c $(ENGINE) $(wildcard $(R)/*.h $(R)/*.inc)
	$(CC) $(CFLAGS) -I$(R) $(FTCFLAGS) -shared -fvisibility=hidden -o $@ shim.c $(ENGINE) $(LDFLAGS) -lm -lpthread -ldl

clean:
	rm -f libdwft.so

.PHONY: all clean
