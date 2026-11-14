CC = qcc -Vgcc_ntox86_64
CFLAGS = -O2 -Wall -Wextra
ALL = fwd srv tests/serial_devctl tests/wait_data tests/lat tests/hog tests/name_srv tests/name_cli

all: $(ALL)

fwd: src/fwd.c src/proto.h
	$(CC) $(CFLAGS) -o $@ src/fwd.c -lsocket

srv: src/srv.c src/proto.h
	$(CC) $(CFLAGS) -o $@ src/srv.c -lsocket

tests/%: tests/%.c tests/name_msg.h
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(ALL)
