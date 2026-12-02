CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -fwrapv -Wall -Wextra
R        = ../engine
ENGINE   = $(R)/dwglyph.c $(R)/ttengine.c $(R)/ttinterp.c $(R)/ttscan.c

all: libchrome-dwrite.so chrome-dwrite-locate

libchrome-dwrite.so: hook.c fakebold.c fakebold.h $(ENGINE) $(wildcard $(R)/*.h $(R)/*.inc)
	$(CC) $(CFLAGS) -fPIC -I$(R) -shared -fvisibility=hidden -ffp-contract=off -o $@ hook.c fakebold.c $(ENGINE) $(LDFLAGS) -lm -lpthread -ldl

chrome-dwrite-locate: locate.c
	$(CC) $(CFLAGS) -o $@ locate.c $(LDFLAGS)

clean:
	rm -f libchrome-dwrite.so chrome-dwrite-locate

.PHONY: all clean
