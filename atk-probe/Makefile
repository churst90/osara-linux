CFLAGS = -O0 -g -Wall $(shell pkg-config --cflags atk atk-bridge-2.0 glib-2.0)
LIBS   = $(shell pkg-config --libs atk atk-bridge-2.0 glib-2.0 gobject-2.0)

probe: probe.c
	$(CC) $(CFLAGS) -o $@ $< $(LIBS)

run: probe
	./probe

clean:
	rm -f probe
