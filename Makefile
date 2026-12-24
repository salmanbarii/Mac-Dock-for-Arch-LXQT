CC      ?= cc
PKG_CONFIG ?= pkg-config

CFLAGS  ?= -O2 -g
WARN    := -std=c11 -Wall -Wextra -Wshadow -Wno-unused-parameter
PKGS    := cairo x11 xext
PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS))
PKG_LIBS   := $(shell $(PKG_CONFIG) --libs $(PKGS))

TARGET  := macdock
SRC     := src/main.c src/config.c src/desktop.c src/icons.c src/render.c
OBJ     := $(SRC:src/%.c=build/%.o)

.PHONY: all clean run install uninstall

all: $(TARGET)

$(TARGET): $(OBJ)
	$(CC) $(CFLAGS) $(OBJ) -o $@ $(PKG_LIBS) -lm

build/%.o: src/%.c src/macdock.h | build
	$(CC) $(CFLAGS) $(WARN) $(PKG_CFLAGS) -c $< -o $@

build:
	mkdir -p build

run: $(TARGET)
	./$(TARGET)

install: $(TARGET)
	./install.sh

uninstall:
	./uninstall.sh

clean:
	rm -rf build $(TARGET)
