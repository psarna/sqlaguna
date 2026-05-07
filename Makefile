EXTENSION = sqlaguna.so
SRC = sqlaguna.c

CC ?= cc
CFLAGS ?= -O2 -fPIC
CPPFLAGS += $(shell pkg-config --cflags sqlite3 2>/dev/null)
LDFLAGS += -shared
LDLIBS += $(shell pkg-config --libs sqlite3 2>/dev/null)

.PHONY: all clean

all: $(EXTENSION)

$(EXTENSION): $(SRC)
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(EXTENSION)
