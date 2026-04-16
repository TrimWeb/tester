PROG = blesensor
OBJS = blesensor.o

PKGS = glib-2.0 gio-2.0 gio-unix-2.0
PKG_CFLAGS  := $(shell pkg-config --cflags $(PKGS))
PKG_LDFLAGS := $(shell pkg-config --libs   $(PKGS))

CFLAGS  += -Wall -Wextra -O2 -std=gnu11 $(PKG_CFLAGS)
LDFLAGS += $(PKG_LDFLAGS)

$(PROG): $(OBJS)
	$(CC) $(OBJS) $(LDFLAGS) -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	$(RM) $(PROG) $(OBJS)

.PHONY: clean
