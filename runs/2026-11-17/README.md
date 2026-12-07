# Runs of 17 November 2026

The raw output of the measured runs made again on 17 November, after six small fixes to `driver/devc-sensor.c`. Nothing here was edited: each file is what the run printed.

In these files the two machines are called by their test names: **a** is brain, the machine that uses the devices, and **b** is arm, the machine that owns them. `/net/b` is the README's `/net/arm`.

## The bench

- **Host:** one AWS c8i.2xlarge, an Intel Xeon 6975P-C with 8 virtual processors, Ubuntu 24.04.
- **Guests:** two QNX 8.0.0 machines in QEMU 8.2.2 with KVM, `-cpu Icelake-Server`, two processors and 1 GB each. QEMU was built with the TMP105's model (`CONFIG_I2C_DEVICES=y`, as the README's I2C section shows). b has one more serial port (0x2e8, interrupt 5) with a stand-in writing a numbered line a second to it.
- **Link:** a Linux bridge on the host, each guest on a tap device through `qemu-bridge-helper`: a is 10.77.0.10, b is 10.77.0.11. Unlike `demo/two-machines`, which joins its machines with a UDP socket, this lets `tc` delay b's packets and `ip link` cut b's link.
- **Security policy enforced** on both, made by `mkqnximage` with its own policy plus the files in `policy/`. The forwarder and the server run as an ordinary user under their own policy types; `devc-sensor` and `i2c-piix4` run as an ordinary user under `devc_sensor_t` and `i2c_piix4_t`. The key's calls run on b as `qnxuser`.
- **io-sock at priority 41** on both machines (`qnx.priority="41"` in its config file).

[`bench/`](bench/) holds the scripts these runs were made with, run from the build machine's home folder. They were run one after another by a wrapper that wasn't kept. The bridge and the enforcing images (`~/vm/qa`, `~/vm/qb`) were made by hand before them, and the scripts assume them.

| Script | What it does |
|---|---|
| `vms-sensor up\|down` | Starts or stops the two guests, with b's extra serial port and a stand-in writing a numbered line a second to it, and a TMP105 at 0x48 on b's SMBus when the QEMU in use has the model (`QEMU=<path>` picks another). `vms-sensor temp 31.5` sets the sensor through b's QEMU monitor. `SET=-plain` uses the guests without a security policy. |
| `guest a\|b '<command>'` | Runs a command in a guest as root. |
| `push` | Stops our programs in both guests and copies the built ones in. |
| `sec-setup` | Boots both guests, copies the programs in, starts `devc-sensor` and `i2c-piix4` on b under their policy types and makes the key. The network stacks' priority, 41, is built into the images. |
| `sec-case <carry> <own> <busy> [lat options]` | One priority case: `carry` is what the server carries callers' priorities up to (`-` for none), `own` the server's own priority (`-` for the default, 10), `busy` the priority of b's own work on both processors for 8 seconds (or `none`). From a, 5,000 device-control calls at priority 30 on b's sensor, one every 2 ms, beside a priority-5 copy of 20 MB files to b. `CALL='-s 0x48 /net/b/dev/i2c0'` names another call and device. |
| `three-cases` | Each way of starting the server three times, with b busy at 15 and then 25. Writes `three-cases.log`. |
| `long-run [calls]` | One million (by default) carried calls straight after one another, the copy running throughout, b busy 8 s at 15, idle 4 s, busy 8 s at 25, idle 4 s, again and again. Writes `long-run.log`. |
| `plain-delay` | One million calls from a through `/net/b` with b idle, then four times on b itself. Writes `plain-delay.log`. |
| `late-test` | Packets to b held 5 to 55 ms, reads from a with a 40 ms limit: a file must come back whole, and the sensor's readings in order with none missing. |
| `timeout-test` | A program on a opens b's quiet serial port, b's link is cut, and the program reads four times with a 10 ms limit each. |

The pole runs are different: `demo/pole` from this repository, on the demo's own two machines, which have no security policy and are joined by a UDP socket.

## The files

| File | What it is | Numbers in the README and on the results page |
|---|---|---|
| [`three-cases.log`](three-cases.log) | b's own work alone, then each way of starting b's server three times, with b busy at priority 15 and then at 25: 5,000 device-control calls at priority 30 from a, a priority-5 copy beside them | Set low 8.00 to 8.01 s; set high 2.37 to 3.32 ms with 11.59 to 12.50 processor-seconds kept; carried 2.33 to 3.27 ms with 15.11 to 15.30 kept. Together with the six runs of 15 November, whose raw output isn't in this repository, these make the README's ranges. |
| [`idle.log`](idle.log) | The same calls carried, with b idle, three runs | Worst 2.59 ms, middle 0.57 to 0.61 ms |
| [`long-run.log`](long-run.log) | One million carried calls in ten minutes, the copy running throughout, b busy 48 times | Slowest 3.85 ms, middle 0.55 ms, 99 in 100 within 0.74 ms, 249 copies, the last one's checksum and size matching the file, link never declared dead |
| [`plain-delay.log`](plain-delay.log) | One million calls from a through `/net/b` with b idle, then four times on b itself | 0.73 ms middle from a against 34 µs on b |
| [`timeout.log`](timeout.log) | b's link cut, then four reads of b's serial port with a 10 ms limit each | Back after 10.8 to 11.1 ms with `EINTR` |
| [`late.log`](late.log) | Packets to b held 5 to 55 ms, reads with a 40 ms limit: a file, then the sensor | 1,291 and 473 reads ran into the limit; the file's bytes and the sensor's readings came back whole and in order |
| [`pole-1.tail`](pole-1.tail), [`pole-2.tail`](pole-2.tail), [`pole-3.tail`](pole-3.tail) | The end of `demo/pole`'s output, three runs: arm's threads in round 3, brain's longest waits in rounds 1 and 3, and arm's processor-seconds in all three rounds | Carried 14.42 to 14.46 kept, longest wait 11.1 to 11.6 ms; set low 15.58; set high 9.17 to 9.42, longest wait 12.2 to 13.6 ms |
| `pole-1-arm-console.log` and the other two | arm's console through each `demo/pole` run, with `pidin` in all three rounds | |

The pole's fall time, 0.8 to 0.9 s after arm gets busy, isn't in these files: `demo/pole` draws it live, and only the end of its output was kept. A fresh `demo/pole` leaves the machine's state 100 times a second in `demo/run/pole-*.csv`.

The long run of 15 November, which gave 3.94 ms, and the other runs of that day were summarised in the README the same day; their raw output isn't in this repository.
