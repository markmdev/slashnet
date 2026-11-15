/*
 * i2c-piix4: the SMBus host controller of Intel's PIIX4 (82371AB), as an I2C master for QNX's I2C driver kit.
 *
 * The PIIX4 is the chip QEMU's PC machine has, and QNX 8.0 comes with no driver for its SMBus. The kit's library,
 * libi2c-master, is the resource manager: it takes /dev/i2c0 and answers the I2C device-control calls of <hw/i2c.h>.
 * This file is the part that touches the chip: it finds it on the PCI bus, and runs one SMBus transaction for each
 * call the library makes.
 *
 * An SMBus controller does whole transactions, not single bytes on the wire. So what a program may ask for is:
 *
 *   send 1 byte                  "send byte": the byte is the command
 *   send 2 or 3 bytes            "write byte" or "write word": a command, then its data
 *   receive 1 byte               "receive byte"
 *   send 1, then receive 1 or 2  "read byte" or "read word": a command, then the device's answer
 *   send or receive nothing      "quick": only the address
 *
 * Anything else is answered with an error. The controller always ends a transaction with a stop, which is what
 * I2C_CAPS_FORCE_STOP tells the library.
 *
 *   i2c-piix4 [the kit's own options, such as --u 1 for /dev/i2c1]
 */
#include <errno.h>
#include <hw/i2c.h>
#include <hw/inout.h>
#include <pci/pci.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <unistd.h>

#define INTEL 0x8086
#define PIIX4_POWER 0x7113      /* the PIIX4's power management function, which the SMBus controller is part of */
#define PCI_COMMAND 0x04        /* PCI configuration: bit 0 lets the function answer at its I/O ports */
#define SMBBA 0x90              /* PCI configuration: where the controller's registers are, in I/O space */
#define SMBHSTCFG 0xd2          /* PCI configuration: bit 0 switches the controller on */

/* The controller's registers, from its base. */
#define STATUS 0
#define CONTROL 2
#define COMMAND 3
#define ADDRESS 4
#define DATA0 5
#define DATA1 6

#define BUSY 0x01               /* status: a transaction is running */
#define DONE 0x02               /* the last one completed */
#define DEVICE_ERROR 0x04       /* no device took the address, or it took too long, or the command isn't allowed:
                                   the chip doesn't say which */
#define COLLISION 0x08          /* something else drove the bus */
#define FAILED 0x10             /* it was killed */
#define ENDED (DONE | DEVICE_ERROR | COLLISION | FAILED)

#define KILL 0x02               /* control: stop the transaction that is running */
#define START 0x40
enum { QUICK, BYTE, BYTE_DATA, WORD_DATA };     /* control, bits 2 to 4: the kind of transaction */

#define QUICK_LOOKS 50
#define PATIENCE_MS 50          /* SMBus lets a device hold the clock for 35 ms at most */
#define CLOCK_HZ 16000          /* the chip makes its own clock: 10 to 16 kHz, by Intel's datasheet */

struct bus {
    uintptr_t port;
    uint8_t slave;
};

/* Ends the transaction that is running, waits until the chip has let go of the bus, and clears what it left. */
static void let_go(struct bus *b)
{
    int ms;

    out8(b->port + CONTROL, KILL);
    for (ms = 0; ms < PATIENCE_MS && (in8(b->port + STATUS) & BUSY); ms++) delay(1);
    out8(b->port + CONTROL, 0);
    out8(b->port + STATUS, ENDED);
}

static i2c_status_t transact(struct bus *b, int kind, int read, uint8_t command, uint8_t *data)
{
    uint8_t status;
    int looks;

    out8(b->port + STATUS, ENDED);      /* writing a status bit clears it */
    if (in8(b->port + STATUS) & BUSY) return I2C_STATUS_BUSY;
    out8(b->port + ADDRESS, (uint8_t)(b->slave << 1 | read));
    out8(b->port + COMMAND, command);
    if (!read) {
        out8(b->port + DATA0, data[0]);
        out8(b->port + DATA1, data[1]);
    }
    out8(b->port + CONTROL, (uint8_t)(kind << 2 | START));

    /* The chip says when it is done. It is asked every 20 microseconds for the first millisecond, then once a
       millisecond. */
    for (looks = 0; ((status = in8(b->port + STATUS)) & BUSY) || !(status & ENDED); looks++) {
        if (looks == QUICK_LOOKS + PATIENCE_MS) {
            let_go(b);
            return I2C_STATUS_BUSY;
        }
        if (looks < QUICK_LOOKS) nanospin_ns(20000);
        else delay(1);
    }
    out8(b->port + STATUS, ENDED);
    if (status & DEVICE_ERROR) return I2C_STATUS_DONE | I2C_STATUS_NACK;
    if (status & COLLISION) return I2C_STATUS_DONE | I2C_STATUS_ARBL;
    if (status & FAILED) return I2C_STATUS_DONE | I2C_STATUS_ABORT;
    if (read) {
        data[0] = in8(b->port + DATA0);
        data[1] = in8(b->port + DATA1);
    }
    return I2C_STATUS_DONE;
}

static i2c_status_t piix4_xfer(void *const hdl, void *const send_buf, const uint32_t send_len, void *const recv_buf, const uint32_t recv_len)
{
    uint8_t *out = send_buf, *in = recv_buf, data[2] = { 0, 0 };
    i2c_status_t status;

    if (!recv_len) {
        if (send_len > 3) return I2C_STATUS_ERROR;
        if (send_len > 1) data[0] = out[1];
        if (send_len > 2) data[1] = out[2];
        return transact(hdl, send_len, 0, send_len ? out[0] : 0, data);
    }
    if (recv_len > 2 || send_len > 1 || (recv_len == 2 && !send_len)) return I2C_STATUS_ERROR;
    status = transact(hdl, send_len ? recv_len + 1 : BYTE, 1, send_len ? out[0] : 0, data);
    if (status == I2C_STATUS_DONE) {
        in[0] = data[0];
        if (recv_len == 2) in[1] = data[1];
    }
    return status;
}

static i2c_status_t piix4_send(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    (void)stop;
    return piix4_xfer(hdl, buf, len, NULL, 0);
}

static i2c_status_t piix4_recv(void *hdl, void *buf, unsigned int len, unsigned int stop)
{
    (void)stop;
    if (!len) return transact(hdl, QUICK, 1, 0, (uint8_t[2]){ 0, 0 });
    return piix4_xfer(hdl, NULL, 0, buf, len);
}

static int piix4_set_slave_addr(void *hdl, unsigned int addr, i2c_addrfmt_t fmt)
{
    struct bus *b = hdl;

    if (fmt != I2C_ADDRFMT_7BIT || addr > 0x7f) { errno = EINVAL; return -1; }
    b->slave = (uint8_t)addr;
    return 0;
}

/* There is nothing to set: the bus runs at the chip's own clock. A caller that asks for less can't have it. */
static int piix4_set_bus_speed(void *hdl, unsigned int speed, unsigned int *ospeed)
{
    (void)hdl;
    if (speed < CLOCK_HZ) { errno = EINVAL; return -1; }
    if (ospeed) *ospeed = CLOCK_HZ;
    return 0;
}

static int piix4_abort(void *hdl, int rcvid)
{
    (void)rcvid;
    let_go(hdl);
    return 0;
}

static int piix4_driver_info(void *hdl, i2c_driver_info_t *info)
{
    (void)hdl;
    info->speed_mode = I2C_SPEED_STANDARD;
    info->addr_mode = I2C_ADDRFMT_7BIT;
    info->verbosity = 0;
    info->caps = I2C_CAPS_FORCE_STOP;
    return 0;
}

static int piix4_version_info(i2c_libversion_t *version)
{
    version->major = I2CLIB_VERSION_MAJOR;
    version->minor = I2CLIB_VERSION_MINOR;
    version->revision = I2CLIB_REVISION;
    return 0;
}

static void *piix4_init(int argc, char *argv[])
{
    struct bus *b = calloc(1, sizeof *b);
    pci_bdf_t chip;
    uint32_t base = 0;
    uint16_t command = 0;
    uint8_t config = 0;

    (void)argc;
    (void)argv;
    if (!b) return NULL;
    /* Port access comes first: QNX's PCI library reads a chip's configuration through ports too. */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)(_NTO_IO_LEVEL_1 | _NTO_TCTL_IO_LEVEL_INHERIT)) == -1) {
        perror("i2c-piix4: may not use I/O ports");
    } else if ((chip = pci_device_find(0, INTEL, PIIX4_POWER, PCI_CCODE_ANY)) == PCI_BDF_NONE) {
        fprintf(stderr, "i2c-piix4: no PIIX4 on this machine's PCI bus\n");
    } else if (pci_device_cfg_rd16(chip, PCI_COMMAND, &command) != PCI_ERR_OK || pci_device_cfg_rd32(chip, SMBBA, &base) != PCI_ERR_OK
               || pci_device_cfg_rd8(chip, SMBHSTCFG, &config) != PCI_ERR_OK) {
        fprintf(stderr, "i2c-piix4: can't read the PIIX4's configuration\n");
    } else if (!(command & 1) || !(config & 1) || !(base & 0xfff0)) {
        fprintf(stderr, "i2c-piix4: the machine's firmware left the PIIX4's SMBus controller switched off\n");
    } else if ((b->port = mmap_device_io(16, base & 0xfff0)) == (uintptr_t)MAP_FAILED) {
        perror("i2c-piix4: can't map the controller's ports");
    } else {
        return b;
    }
    free(b);
    return NULL;
}

static void piix4_fini(void *hdl)
{
    struct bus *b = hdl;

    munmap_device_io(b->port, 16);
    free(b);
}

int i2c_master_getfuncs(i2c_master_funcs_t *funcs, int tabsize)
{
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, version_info, piix4_version_info, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, init, piix4_init, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, fini, piix4_fini, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, send, piix4_send, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, recv, piix4_recv, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, abort, piix4_abort, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, set_slave_addr, piix4_set_slave_addr, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, set_bus_speed, piix4_set_bus_speed, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, driver_info, piix4_driver_info, tabsize);
    I2C_ADD_FUNC(i2c_master_funcs_t, funcs, xfer, piix4_xfer, tabsize);
    return 0;
}
