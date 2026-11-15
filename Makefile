# Builds with the QNX SDP 8.0 tools: source qnxsdp-env.sh first. ARCH is x86_64 or aarch64le.
ARCH ?= x86_64
CC = qcc -Vgcc_nto$(ARCH)
CFLAGS = -O2 -Wall -Wextra
OUT = build/$(ARCH)
TESTS = serial_devctl wait_data lat hog name_srv name_cli hold many timeout temperature balance

all: $(OUT)/fwd $(OUT)/srv $(OUT)/devc-sensor $(OUT)/i2c-piix4 $(TESTS:%=$(OUT)/tests/%)

SHARED = src/link.c src/keys.c src/rights.c src/log.c src/status.c
LIBS = -lssl -lcrypto -lsocket -lsecpol -lslog2

$(OUT)/fwd: src/fwd.c $(SHARED) src/*.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ src/fwd.c $(SHARED) $(LIBS)

$(OUT)/srv: src/srv.c $(SHARED) src/*.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ src/srv.c $(SHARED) $(LIBS)

# The sensor's driver is built on QNX's Character I/O and UART driver kit, libio-char.
$(OUT)/devc-sensor: driver/devc-sensor.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ $< -lio-char -lsmmu -lsecpol

# The SMBus controller's driver is built on QNX's I2C driver kit, libi2c-master. The chip is an Intel PC's.
$(OUT)/i2c-piix4: driver/i2c-piix4.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ $< -li2c-master -lpci -lsecpol

$(OUT)/tests/%: tests/%.c tests/name_msg.h
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -rf build
