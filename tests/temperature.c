/*
 * Prints the temperature a TMP105 sensor reads, once a second, through an I2C driver's device-control call:
 *
 *   temperature /dev/i2c0            the sensor on this machine's bus
 *   temperature /net/arm/dev/i2c0    the same call, answered by the driver on another machine
 *
 * The sensor is at address 0x48 unless a second argument names another. Its register 0 holds the temperature as two
 * bytes: whole degrees, then 256ths of a degree.
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    unsigned address = argc > 2 ? (unsigned)strtol(argv[2], NULL, 0) : 0x48;
    int fd, err;

    if (argc < 2) { fprintf(stderr, "usage: %s <an I2C bus, such as /dev/i2c0> [the sensor's address]\n", argv[0]); return 2; }
    if ((fd = open(argv[1], O_RDWR)) == -1) { perror(argv[1]); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (;;) {
        struct { i2c_sendrecv_t ask; uint8_t bytes[2]; } m = { .ask = { .slave = { address, I2C_ADDRFMT_7BIT }, .send_len = 1, .recv_len = 2, .stop = 1 } };

        if ((err = devctl(fd, DCMD_I2C_SENDRECV, &m, sizeof m, NULL))) {
            fprintf(stderr, "%s, address %#x: %s\n", argv[1], address, err == EIO ? "nothing answers there" : strerror(err));
            return 1;
        }
        printf("%.1f degrees\n", (int16_t)(m.bytes[0] << 8 | m.bytes[1]) / 256.0);
        sleep(1);
    }
}
