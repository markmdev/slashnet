# slashnet

**QNX 8.0 discontinued Qnet. slashnet brings `/net/<machine>` back, in user space.** Open `/net/arm/dev/ser1` on one QNX 8.0 machine and arm's own driver answers, at your priority, if arm gave you a key.

Up to QNX 7.1, Qnet put every machine's devices under `/net/<machine>`, and a program opened another machine's device by its path. QNX 8.0 [removed it](https://www.qnx.com/developers/docs/relnotes8.0/com.qnx.doc.discontinuation_notice/topic/networking.html) with io-pkt, so a team moving a two-computer machine to 8.0 writes a network service for each device and changes every program that used it. slashnet is two small programs outside the kernel and the network stack: a resource manager on the machine that uses the devices, and a server on the machine that owns them. Unchanged programs, `cat`, `stty`, `isendrecv`, reach the other machine's unchanged drivers. Each machine needs a key, used as a TLS 1.3 pre-shared key, and each key opens only the paths the owner listed, as one user the owner chose. Each call carries its caller's priority, so **priority inheritance works across the network**, capped by a ceiling the owning machine sets.

**[Results page](https://markmdev.github.io/slashnet/)** · **[Companion codelab: your first QNX 8.0 driver](https://github.com/markmdev/qnx-first-driver)** · **[Raw runs](runs/)**

**Category: Low-level Software.** `driver/i2c-piix4.c` is a QNX 8.0 I2C driver built with QNX's I2C driver kit (`libi2c-master`) for the PIIX4 SMBus, a chip with no driver in the x86_64 SDP. `driver/devc-sensor.c` is a 16550 serial driver built with the Character I/O kit (`io-char`). slashnet makes any QNX driver, these two or QNX's own, reachable from another machine without changing the driver or the program that calls it.

![Three ways to start arm's server under one load: set low, the urgent call waits 8.0 s; set high, it gets through and arm's own work loses a quarter of its time; carried, it gets through and arm's work keeps 15.1 of 16 processor-seconds](docs/img/priority.png)

Observed on two emulated QNX 8.0 guests in QEMU (KVM) on one host, so these numbers show the direction, not a bound for real hardware:

| | Raw output |
|---|---|
| **3.85 ms**, the slowest of one million priority-30 calls from brain to arm's serial driver, carried across the link while a priority-5 copy shared the link and arm's own work started and stopped 48 times (17 November). | [`runs/2026-11-17/long-run.log`](runs/2026-11-17/long-run.log) |
| **8.0 s / 3.3 ms / 3.3 ms** worst urgent call with arm's server set low / set high / carrying the caller's priority, while arm's own work kept, at worst, **15.7 / 11.6 / 15.1** of its 16 processor-seconds. Set high, a priority-5 copy from brain runs above arm's own work. Carried, it doesn't. (17 November, arm busy at priority 15, worst of three runs each.) | [`runs/2026-11-17/three-cases.log`](runs/2026-11-17/three-cases.log) |
| **93 of 97** selected program checks matched on the other machine's files and devices, as an ordinary user under an enforced security policy (95 as root; 89 through QNX's network file system). | [`runs/2026-11-15/every-program/`](runs/2026-11-15/every-program/) |

The picture above is the worst of twelve runs per case over 15 and 17 November, with arm's work at 15 and at 25. The earlier long run of 15 November gave 3.94 ms; its raw output isn't in this repository. [runs/](runs/) says how each run was made.

## How it uses QNX

| QNX capability | Where |
|---|---|
| Resource managers | `src/fwd.c` `main()`: `resmgr_attach()` takes `/net/<name>` with `connect_funcs` and `io_funcs`; `message_attach()` with `fwd_own()` carries a program's own message types. Both drivers are resource managers through their kits. |
| Native message passing | `src/fwd.c` `relay()` and `forward()` read each I/O message with `resmgr_msgget()`; `src/srv.c` `work()` replays it with `MsgSend()` on the real driver's file descriptor. Unblock requests (`MsgInfo()`, `_NTO_MI_UNBLOCK_REQ`) cancel a call still waiting on arm. |
| Priority inheritance across the network | `src/fwd.c` puts `ctp->info.priority` in every frame. `src/srv.c` `carried()` caps it at the owner's ceiling (`srv -c`), `work()` sets it with `pthread_setschedprio()` before `MsgSend()`, so the driver inherits it; `reply_frame()` sends the end of each answer at the waiting priority. |
| Security policies | `policy/forwarder.policy`, `server.policy`, `sensor.policy`, `i2c.policy`; `src/rights.c` `rights_give_up()` calls `secpol_transition_type()`, or with no policy denies and locks abilities with `procmgr_ability()`. No program needs root. |
| Microkernel architecture | Two user-space processes; no change to the kernel or io-sock. Each driver is its own process and knows nothing of the network. |
| Driver Development Kits | `driver/i2c-piix4.c`: `i2c_master_getfuncs()` fills the `libi2c-master` table; the chip is found with `pci_device_find()`. `driver/devc-sensor.c`: `io-char` through `ttc(TTC_INIT_PROC …)` and `TTC_INIT_ATTACH`, interrupt by `InterruptAttachEvent()`. |
| The link | `src/link.c`: TLS 1.3 only, from QNX 8.0's OpenSSL, the key as a pre-shared key (`server_key()`, `client_key()`), no certificates. |

## Requirements

What the demo was built and run with. QNX's tools don't run on macOS or ARM hosts.

- **Host:** Ubuntu 24.04 on x86_64, with KVM your user can use (`test -w /dev/kvm`).
- **QNX SDP 8.0** (8.0.0, the free non-commercial licence: [Get QNX](https://www.qnx.com/getqnx)), installed with QNX Software Center. The toolchain is the SDP's `qcc -Vgcc_ntox86_64`, which `make` calls; images are made with the SDP's `mkqnximage`.
- **The SDP's two driver kits and `isendrecv`.** Check them after `source qnxsdp-env.sh`:

  ```
  ls $QNX_TARGET/usr/include/sys/io-char.h $QNX_TARGET/x86_64/usr/lib/libio-char.a   # Character I/O and UART DDK
  ls $QNX_TARGET/x86_64/usr/lib/libi2c-master.a                                       # I2C DDK
  ls $QNX_TARGET/x86_64/bin/isendrecv                                                 # QNX's own I2C tool
  ```

  If one is missing, install that kit from QNX Software Center. Without `isendrecv` the demo still runs, and the two `isendrecv` lines below say "not found".
- **QEMU 8.x** for x86_64 (`sudo apt install qemu-system-x86`; measured with 8.2.2), and **python3** for `demo/pole`.
- **Two paths for the I2C bus.** A stock QEMU has memory-module chips on the bus, and the demo writes and reads one: that is the fast path. The TMP105 temperature sensor needs QEMU built with one more config line: [optional, below](#i2c-piix4-an-i2c-bus-the-x86_64-sdp-has-no-driver-for).

## Try it: three commands

On a host that meets the [requirements](#requirements):

```
git clone https://github.com/markmdev/slashnet && cd slashnet
source ~/qnx800/qnxsdp-env.sh          # wherever your SDP is
demo/two-machines
```

The third command builds the programs and two QNX 8.0 disks, starts both machines in QEMU with one virtual link between them, and leaves you at the prompt of the first machine, `brain`. The first run takes a minute or two for the disks. The second machine, `arm`, has a sensor wired to it. Its devices and files are under `/net/arm`:

```
# ls -l /net
drwxr-xr-x  2 root root 10 2026-11-15 10:00 arm
# isendrecv -n /net/arm/dev/i2c0 -a 0x50 0x10 0x2a      arm's I2C bus: write a byte to its memory-module chip
# isendrecv -n /net/arm/dev/i2c0 -a 0x50 -l 1 0x10      and read it back
Data recvd: 2ah
# cat /net/arm/dev/sersensor1              arm's second serial port: a line a second from a stand-in (ctrl-c stops it)
reading 2 from arm's sensor
reading 3 from arm's sensor
# stty < /net/arm/dev/ser1                 arm's console port, answered by arm's own driver
Name:  /dev/ser1
Type:  serial
par=none bits=8 stopb=1 baud=57600 rows=0,0
# cat /net/arm/data/shared/hello
This file is on arm's disk.
# slashnet status
/net/arm is 10.77.7.2 port 7333, with the key demo
reachable: yes
last answered: 2026-11-15 10:00:30
sessions so far: 1
connections: 4, 3 of them idle
open files: 0
calls: 30, with no answer: 0
```

`cat`, `stty`, `ls` and `isendrecv` are QNX's own programs: nothing on brain knows the network is there. Two drivers on arm are ours, written with QNX's driver kits, and know nothing of the network either: `i2c-piix4` for arm's I2C bus, the PIIX4 SMBus, which the x86_64 SDP has no driver for, and `devc-sensor` for the serial port. [More below](#two-drivers-made-with-qnxs-driver-kits), with what each "sensor" really is. Leave with ctrl-a x, which stops both machines.

### A pole that stands or falls by the priority its calls get: one command

```
demo/pole
```

arm's second serial port is wired to a simulated machine: a cart on a track with a pole standing on it, which falls unless the cart keeps moving under it. It is drawn in your terminal. The machine is arithmetic on the host (`demo/pole-machine`, which needs python3), not hardware; the serial line, arm's driver for it, the link and brain are what they are everywhere else here. 100 times a second the machine writes where the cart and the pole are down the serial line, and reads how hard to push the cart.

brain runs the controller, `balance /net/arm/dev/sersensor1`: an ordinary program at priority 30 that reads a line and writes a line, with nothing in it about a network. Beside it brain copies 20 MB files to arm at priority 5. Six seconds in, arm's two processors get 8 seconds of arm's own work at priority 15. This happens three times:

1. **arm's server carries each caller's priority** (`srv -c 40`). The controller's calls run on arm at 30, above arm's work, and the copy's at 5, below it. The pole stands.
2. **arm's server runs every call at its own priority, 10.** The controller's calls wait behind arm's work, the machine gets no commands, and the pole falls.
3. **arm's server runs every call at its own priority, set to 40.** The pole stands again. So does brain's copy: it runs above arm's work too, and arm's work pays for it.

```
  7.8 s   lean  +40.0 degrees   cart -0.29 m   push   +0.0 N   FELL after 6.9 s
last command 1777 ms ago  arm's processors are BUSY with arm's own work

                                     O
                                  / /
                                 /
                                /
                             //
                           /

                        [===]
=============================================================
```

At the end it prints arm's threads as `pidin` showed them while arm was busy, and leaves the machine's state 100 times a second for each round in `demo/run/pole-carried.csv`, `pole-not-carried.csv` and `pole-set-high.csv`. [What it showed here](#tried-on-14-15-and-17-november-2026) is under "The pole". If a machine doesn't start or dies partway, `demo/pole` stops within seconds, prints the end of both consoles and leaves nothing running. `python3 -m unittest tests/pole_test.py` checks this on any host, with stand-ins for the two machines.

Cut the link (`ifconfig vtnet0 down` on brain) and `ls -l /net` says so, without a wait:

```
# ls -l /net
d---------  1 qnxuser qnxuser 0 2026-11-15 10:00 arm      nobody may enter; the date is when arm last answered
# slashnet status
/net/arm is 10.77.7.2 port 7333, with the key demo
reachable: no: No route to host
last answered: 2026-11-15 10:00:41
sessions so far: 1
connections: 0, 0 of them idle
open files: 0
calls: 36, with no answer: 0
# cat /net/arm/data/shared/hello
cat: /net/arm/data/shared/hello: No route to host
```

Bring it back (`ifconfig vtnet0 up`) and the next open works.

The demo asks QEMU for the processor model `Icelake-Server` rather than passing yours through. Where this was made, an Intel Xeon 6975P-C under QEMU 8.2.2 with KVM, QNX 8.0.0's kernel stops with `Shutdown[0] S/C/F=8/1/8` before it prints anything else when QEMU runs with `-cpu host`, and starts with `-cpu Icelake-Server`. `CPU=host demo/two-machines` uses yours as it is.

## On your own machines

1. **Build it.** With the SDP's environment set, `make` (or `make ARCH=aarch64le`). The two programs are `build/<arch>/fwd` and `build/<arch>/srv`.
2. **Put it in the image.** Copy `fwd`, `srv` and the `slashnet` command into each machine's `bin`, and add one line to its start-up: `slashnet start`. For an image made by mkqnximage that is three lines in `local/snippets/system_files.custom` and one in `post_start.custom`; `demo/two-machines` shows them.
3. **Make a key,** on the machine that owns the devices. This one lets the machine that holds it open one serial port and read one folder, as the user `robot`:

   ```
   slashnet key brain 7333 robot rw /dev/ser1 ro /data/shared
   ```

   It writes the key to `/etc/slashnet/brain.key` and adds it to `/etc/slashnet/keys`. Copy `brain.key` to the other machine.
4. **Write the settings file,** `/etc/slashnet.conf`, on each machine, then run `slashnet start`:

   ```
   # on arm, which owns the devices
   serve /etc/slashnet/keys 40                             the keys, and the highest priority a call may carry
   user slashnet                                           neither program runs as root

   # on brain, which uses them
   machine arm 10.77.7.2 7333 /etc/slashnet/brain.key       arm's devices and files appear at /net/arm
   user slashnet
   ```

The highest priority a call may carry stays below the priority the network stack, io-sock, runs at, which is 21 unless its config file says otherwise: [Carried priority](#carried-priority) has the one line that raises it. `slashnet start` says so when the two don't fit.

`slashnet status` on either machine shows every machine it reaches and every key it serves: connections, open files, calls, calls refused. The same text is in the files under `/dev/slashnet/`.

Two small programs and no kernel or network-stack changes:

- `fwd`, the forwarder, runs on the machine that uses the devices. It is a resource manager for everything under `/net/<name>`. It relays each I/O message a program sends (read, write, device control, a program's own message types) without translating it, with the caller's priority. Opens and other path messages go as requests of their own, and a write larger than 8 MB goes in pieces.
- `srv`, the server, runs on the machine that owns the devices. It hands each message to the real driver with `MsgSend()` at the caller's priority, and it alone decides who may open what.

## What works through it

Of the 199 programs in the QNX 8.0 image that mkqnximage builds, 97 work on a file or a device. `compat/run` gives each of them one selected command and runs it on both machines. Through `/net`, 95 of those 97 checks matched on the other machine's files and devices; the two that don't are `mount` and `umount`. Through QNX's own network file system, 89 did. A match is that one command's result, not every way the program can be used.

Five of the 97 use a device and not a file: `stty` reads a serial port's settings, `on` takes its input from one, and `fdisk`, `mount` and `umount` use a disk. The other 92 use files and folders, which a network file system carries too. Of the five, three work through `/net` and none through the network file system.

Those counts were made as root with no security policy. As an ordinary user under an enforced policy, 93 of the 97 checks matched through `/net`, and two more are refused on both machines alike: that user may not read a disk or trace the kernel on its own machine either. [The table](#every-program-in-the-image) is below, with the one command that makes it.

- **Files and devices already open:** read, write, seek, device control, a program's own message types, `select()` and `poll()`, file locks, permissions, owners, times, access lists, truncating.
- **Paths:** open and create, `stat` and `lstat`, remove, rename, make a folder or a FIFO, hard and symbolic links, reading a link. A link is followed on the machine it is on.
- **Folders:** a listing shows what `ls` on the other machine shows, for the top folder too, which many drivers share.
- **Programs stored on the other machine** run from `/net`, and a file can be mapped into memory to read it.
- **Several callers at once:** each call in flight has a connection of its own, and connections are kept ready between calls. One hundred processes creating, writing, reading back, renaming and removing files together lose nothing.

## When the other machine goes away

A forwarder holds one session with its server. When the other machine stops answering for 3 seconds (`fwd -t` sets another time), or its server ends, the session is over:

- A call on an open file still waiting on the other machine comes back at once with `ESTALE`, "Potentially recoverable i/o error". A program waiting in `select()` or `poll()` wakes.
- Every file opened in that session returns `ESTALE` from then on, for every call, until the program closes it and opens it again. Nothing is opened again behind a program's back: a serial port's settings, a file's position or a lock would not be what the program left.
- A new open works as soon as the other machine answers. While it doesn't, an open fails within the same 3 seconds, with the error `connect()` gave: `ETIMEDOUT`, `EHOSTUNREACH`, or `ECONNREFUSED` when the machine is up and its server isn't. A key the server doesn't take is `EACCES`.
- The owning machine closes the files of a forwarder that went away, so a port or a lock is not held for a machine that is gone.

Both ends learn it from TCP's keep-alive on the session's first connection, which the network stack, io-sock, answers by itself. No timer in a thread of ours decides it, so a machine busy with its own work is not mistaken for a dead one, as long as that work runs below io-sock's priority: see [Carried priority](#carried-priority).

**A caller's own time limit.** A program that bounds a call itself, with `TimerTimeout()` before a `read()` or a signal that interrupts one, gets its answer when its limit runs out, whatever the link is doing: `EINTR`, which is what QNX's own serial driver answers on the same machine. The forwarder then interrupts the call on the other machine. If that call had already brought bytes back, a file is put back where it stood, and what a device handed over is kept and is its next read, so a reading isn't lost to a limit that ran out as it arrived. With arm's link cut, a read with a 10 ms limit came back after 11 ms; before this was built it came back when the link was declared dead, up to 3 seconds later. An open, and `select()` and `poll()`, still wait for that: see [Known gaps](#known-gaps).

Both programs write what happens to the system log, and to their own stderr. Read it with `slog2info`:

```
fwd  /net/arm: lost 10.77.7.2: it stopped answering. Files open there (3) return ESTALE until they are opened again
fwd  /net/arm: can't reach 10.77.7.2 port 7333: Connection timed out
fwd  /net/arm: 10.77.7.2 answers again
srv  brain: 10.77.7.1 stopped answering. Closed the files it had open here (3)
srv  brain: turned away 10.77.7.9: it doesn't hold this key
```

## Who may do what: the owning machine decides

The machine that owns the devices has a keys file, `/etc/slashnet/keys`. For each key it says the port the key is served on, the one user its calls run as, and the paths it may open:

```
key brain
  secret 4b1f…                  64 hex digits
  port 7333
  user robot
  allow rw /dev/ser1
  allow ro /dev/sersensor1
  allow rw /data/shared
  allow ro /data/shared/readonly
```

- **The link** is TLS 1.3 from the OpenSSL that ships with QNX 8.0, with the key as a pre-shared key and no certificates. A machine that doesn't hold a key never gets past the handshake: it is told nothing and can ask for nothing.
- **Paths.** A key opens only the paths listed for it, and what is below them. The longest listed path that covers a file decides. List paths as they really are, with no link in them. The path is checked after every link and `..` in it has been followed, so a link inside a listed folder doesn't lead out of it. The file is then opened in a way that fails if any part of its path has become a link since the check. Removing, renaming and linking need `rw` on both names, and a folder with listed paths below it can't be moved. Outside the listed paths the answer is always "Permission denied", whether the name exists or not.
- **The folders above a listed path** can be entered and listed, so `ls /net/arm` and `cd /net/arm/dev` work. They show only the names that lead to listed paths, and `stat` of them is all that reaches their driver.
- **`ro` and `rw`.** Under `ro` a file can't be opened for writing, created or cut short, and the only messages passed to its driver are those that bring data back: read, seek, stat, and device-control calls that take nothing in and only hand data out. So `stty < /net/arm/dev/ser2` prints a read-only port's settings, and `stty baud=9600` on it changes nothing. A program's own message types, which a service registered by name takes, need `rw`.
- **The user.** Every call for a key runs as that key's user, so the machine's own file permissions apply on top of the list: a root-only file inside a listed folder stays closed to a key whose user is not root. Nothing the other machine says about who is calling is used. The one thing it does say is the caller's priority, and the server never runs a call above the priority it was started to wait at (`-c`).
- **One process for each key.** The server starts a process for each key. It becomes the key's user, gives up the right to become anyone else, and from then on holds only that key's secret. If one key's process ends, the others go on serving theirs.

### A key by hand

`slashnet key` runs `srv -K <name>`, which prints a new key:

```
key brain
  secret 4b1f…
```

Those two lines go in `/etc/slashnet/keys` with the key's `port`, `user` and `allow` lines under them, and alone in a file on the machine that uses the key. Both files should be readable only by the user the programs run as.

## Running without root

Neither program needs root. `slashnet start` starts both as the settings file's `user`, in whichever of these two ways the machine calls for; the lines below are what it runs.

**Under a QNX security policy.** `policy/forwarder.policy` and `policy/server.policy` are the rules for the two programs, to add to each machine's policy:

```
on -T slashnet_fwd_t -u slashnet fwd -n arm -a 10.77.7.2 -k /etc/slashnet/brain.key
on -T slashnet_srv_t -u slashnet srv -c 40
```

Each file ends with the rule that whatever runs `slashnet start` and `slashnet stop` needs: to start a program with that type, and to send it the signal that stops it.

- The forwarder may take the places under `/net` that the policy lists. Once it has them it switches itself to a second type that may only talk to the network stack. Which programs may use `/net/<name>` at all is one policy rule for each of their types.
- The server may become the users the policy lists and no others. Each key's process, once it is the key's user, switches itself to a second type that can't change user again and may reach only the drivers and services the policy lists. So the policy says which drivers a key can reach at all, and the keys file says which paths.

**With no security policy**, give each program the one ability it needs at start; it denies and locks it for itself once it is running:

```
on -u slashnet -A nonroot,allow,pathspace fwd -n arm -a 10.77.7.2 -k /etc/slashnet/brain.key
on -u slashnet -A nonroot,allow,setuid:1000 -A nonroot,allow,setgid:1000 srv -c 40
```

where 1000 stands for the user and group numbers of the keys' users.

## Carried priority

Every request that crosses the link carries the priority of the thread that made it: a call on an open file, an open, a `select()` or `poll()`, a close, and the cancel sent when a caller gives up. Started with `-c <priority>`, the server waits for work at that priority and runs each request at the priority it carries, up to that one, as a local message would. Without `-c` every request runs at the server's own priority.

Three things run at a priority no single caller chose:

- **A new connection.** Accepting it and its TLS handshake run at the priority the server itself was started at. A machine that hasn't proven a key gets no more than that. Only once the key is proven does the connection's thread wait at the `-c` priority.
- **A wait in `select()` or `poll()`** on the other machine runs at the highest priority among the callers waiting on that open file.
- **The end of an answer.** A connection carries one request after another, from callers of any priority. The server's thread sends the last bytes of each answer, at most 1 KB, back at the `-c` priority, so it is already waiting there when the forwarder has the whole answer and may send the next request. Without this, a thread that had just answered a priority-5 caller could be pushed aside by the machine's own work before it rose again, with an urgent request unread in its socket: one call in a million waited a whole busy period that way, in the long run below, before this was built.

**The network stack sets the limit.** io-sock's threads run at one priority of their own, 21 unless told otherwise (`sysctl -n qnx.priority`), and don't take a caller's. Work on a machine that keeps its processors at 21 or above keeps io-sock from running, so no request gets in, whatever it carries. Tried: with arm's two processors busy at priority 25 and io-sock at 21, the urgent call waited, and after 3 seconds brain declared the link dead. So the rule is: **io-sock runs above the highest priority a call may carry.** The value can't be changed while io-sock runs, so it is set where io-sock starts:

```
io-sock -o config=/system/etc/io-sock.conf        # the file's one line: qnx.priority="41"
```

In an image made by mkqnximage that is one line, `#define __IOSOCK_OPTIONS__ -o config=/system/etc/io-sock.conf`, in `local/snippets/definitions.custom`; `demo/two-machines` does it for both machines. `slashnet start` checks the rule and says so when `-c` is not below io-sock's priority. The priority numbers under [Tried](#tried-on-14-15-and-17-november-2026) are with io-sock at 41 on both machines.

## Two drivers, made with QNX's driver kits

Neither driver knows of slashnet, and nothing in slashnet knows of them. Once a key lists a driver's device, every machine that holds the key has it under `/net/arm/dev`, and a stock program there reaches the driver as one on arm does.

### `i2c-piix4`: an I2C bus the x86_64 SDP has no driver for

A PC's oldest I2C bus is the SMBus of its Intel PIIX4 chip (82371AB). It is the bus QEMU's PC machine has, and the QNX SDP 8.0 we installed for x86_64 has no driver for it: it has the I2C kit, and no I2C driver for this chip. Board support packages for other boards carry I2C drivers for their own chips. `driver/i2c-piix4.c` is one, written with QNX's I2C driver kit, `libi2c-master` in the SDP. The kit's library is the resource manager: it takes `/dev/i2c0` and answers the I2C device-control calls of `<hw/i2c.h>`. The driver is the part that touches the chip:

- It asks the PCI server where the controller is (the firmware chooses its I/O ports) and whether it is switched on.
- It runs one SMBus transaction for each call: send a byte, write a byte or a word, receive a byte, read a byte or a word, or the address alone. An SMBus controller can't put other shapes on the wire, and the driver answers those with an error.
- It waits for the chip by asking it, not by interrupt: every 20 microseconds for the first millisecond, then once a millisecond, for 50 ms at most. A device that doesn't answer is an I/O error for the caller.

```
i2c-piix4 [the kit's own options, such as --u 1 for /dev/i2c1]
```

**What is on the bus.** Every QEMU PC machine has eight memory-module chips there (small EEPROMs, addresses 0x50 to 0x57), and the demo writes and reads one. For a sensor, QEMU has a model of Texas Instruments' TMP105 temperature sensor, which answers at address 0x48 with its temperature in register 0. Nothing measures anything: the temperature is a number you give QEMU at its console. QEMU leaves that model out of the PC machine's builds, the one Ubuntu ships included, so the sensor needs a QEMU built with one more line:

```
tar xf qemu-8.2.2.tar.xz && cd qemu-8.2.2          # from download.qemu.org
echo 'CONFIG_I2C_DEVICES=y' >> configs/devices/i386-softmmu/default.mak
mkdir build && cd build && ../configure --target-list=x86_64-softmmu --enable-kvm --disable-docs --disable-werror && ninja
```

`QEMU=<that build>/qemu-system-x86_64 demo/two-machines` then puts a TMP105 on arm's bus. On brain, `temperature /net/arm/dev/i2c0` prints it once a second, and `demo/set-temperature 30` on the host changes it:

```
# temperature /net/arm/dev/i2c0
21.5 degrees
21.5 degrees
30.0 degrees
```

**Without root.** `/dev/i2c0` belongs to the user and group the driver runs as, and only they may use it, so run it as the user a key's calls run as, or in a group that user is in. Under a security policy, `policy/i2c.policy` gives the driver a type that may ask the PCI server, use I/O ports and take the bus's name, and nothing else; once it has them the kit switches it to a second type that holds no rights at all. With no policy it gets the same abilities at start:

```
on -T i2c_piix4_t -u i2c i2c-piix4
on -u i2c -A nonroot,allow,pathspace -A nonroot,allow,public_channel -A nonroot,allow,io i2c-piix4
```

Either way the PCI server must let the driver's user read where the chips are. In an image made by mkqnximage that is two lines in the machine's start-up, the ones its own start-up has for the network stack, with the driver's user number:

```
chmod a+r /dev/shmem/pci/pci_db
setfacl -m user:1001:rw /dev/shmem/pci/pci_hw /dev/shmem/pci/pci_sync
```

### `devc-sensor`: a second serial port

`driver/devc-sensor.c` is a 16550 UART driver written with QNX's Character I/O and UART driver kit, `libio-char` in the SDP. QNX's own `devc-ser8250` drives the same chip: this one shows the kit used, not a chip QNX lacks. The kit's library answers the programs: open, read, write, `stty`, `select()` and the terminal's device-control calls. The driver is the part that touches the chip: its registers, its interrupt, and what `stty` asks of it. Its "sensor" is a stand-in: a shell loop on the host that writes a numbered line a second into the emulated port. `make` builds it as `build/<arch>/devc-sensor`.

```
devc-sensor [the kit's own options, such as -b 9600] [port,irq]
```

The port is in hex and the interrupt in decimal, as QNX's own serial drivers take them. The default is `2e8,5`, and the device is `/dev/sersensor1`.

It holds the other side back when its input buffer fills: the kit asks, and the driver lowers RTS. It has no output flow control, since nothing in it watches CTS, so `stty` shows `ohflow` off and it stays off.

The driver needs no root either. Under a security policy, `policy/sensor.policy` gives it a type that may take the port, its interrupt and the device's name, and nothing else. Once it has them the kit switches it to a second type that holds no rights at all. With no policy, it gets the same abilities at start:

```
on -T devc_sensor_t -u sensor devc-sensor
on -u sensor -A nonroot,allow,pathspace -A nonroot,allow,public_channel -A nonroot,allow,rsrcdbmgr -A nonroot,allow,io -A nonroot,allow,interrupt devc-sensor
```

## The two programs

```
srv [-f keys-file] [-c priority] [-v]
srv -K name
fwd -n name -a address -k key-file [-p port] [-t seconds]
```

`make` also builds the two drivers, and the small test programs in `build/<arch>/tests/`.

## Tried on 14, 15 and 17 November 2026

Two QNX 8.0 machines in QEMU, brain (the user) and arm (the owner), both programs running as an ordinary user under an enforced security policy made from mkqnximage's own plus the two files in `policy/`.

On 17 November, after six small fixes to the serial port's driver, every measured run that goes through that driver was made again: the priority cases, the long run, the plain delay and the pole. Their numbers below cover both days. The raw output of 17 November, and the scripts that made it, are in [`runs/2026-11-17/`](runs/2026-11-17/); the program checks, the link cut and the filmed pole of 15 November are in [`runs/2026-11-15/`](runs/2026-11-15/).

<details>
<summary>What a key may and may not do, tried one by one</summary>

| From brain, with a key for user `qnxuser` | Result |
|---|---|
| Read a file in a `rw` folder; create one | Works. The new file belongs to `qnxuser` on arm. |
| Read a file in a `ro` folder | Works. |
| Write to it, create a file beside it, remove it, move it out, or give it a second name in a `rw` folder | Permission denied. |
| Read a file in a folder that isn't listed | Permission denied. |
| The same file through a link inside a listed folder, or through `..` | Permission denied. |
| Create a file through a link that points to a name, not there yet, in a `ro` folder | Permission denied. In a `rw` folder it is created. |
| Give a second name to a link that points outside the list | Permission denied; no file is made. |
| Move a folder that has a `ro` path listed below it | Permission denied. Files beside the `ro` path still move. |
| A name outside the list that exists, and one that doesn't | Permission denied for both. |
| `ls /net/arm` and `ls /net/arm/dev`, folders above the listed paths | Only the names that lead to listed paths. |
| Read a root-only file inside a `rw` folder | Permission denied, by arm's own file permissions. `ls -l` shows it. |
| `stty` on a `rw` serial port; change its speed | Works; the speed changes. |
| `stty` on a `ro` serial port; change its speed | Prints the settings; the speed doesn't change. |
| Send a listed named service its own message; open one that isn't listed | Answered; Permission denied. |
| The same paths with a key arm doesn't know | Permission denied for all. arm logs the address it turned away. |
| A third machine: TLS with a made-up key, TLS with no key, a request with no TLS | Handshake refused; handshake refused; connection closed with nothing sent back. |
| The policy: a place under `/net` it doesn't list; a key whose user it doesn't list | `resmgr_attach: Permission denied`; `can't become user user2: Operation not permitted`. |
| `slashnet start` from the settings file and `slashnet status`, on both machines (15 November) | Both programs start with their types. brain: `reachable: yes`, 13 calls, none without an answer. arm: one machine connected, none refused. |
| 32 processes, 50 files of 30,000 bytes each; 100 processes, 20 files of 4,000 bytes each (`tests/many`) | Every byte read back as written. |
| One `write()` of 20 MB | Arrives whole, in pieces of 8 MB. |

</details>

**Priority**, on 15 and 17 November ([raw, 17 November](runs/2026-11-17/three-cases.log)), in the same setup with the serial port's driver below running and io-sock at 41 on both machines. From brain, 5,000 small device-control calls at priority 30 on arm's sensor, one every 2 ms. Meanwhile a priority-5 program on brain copies 20 MB files to arm through the same forwarder, and for 8 of those seconds arm's two processors are busy with arm's own work (`tests/hog`). The table has the worst of the 5,000 calls, and how much processor time arm's own work got in its 8 seconds: alone, with nothing arriving from brain, it gets 15.8 of 16 processor-seconds. Each case was run three times on each of the two days.

| How arm's server is started | arm's own work runs at | Worst urgent call | arm's own work got, of 16 |
|---|---|---|---|
| At priority 10, no `-c`: every request runs at 10 | 15 | 8.0 s | 15.7 |
| | 25 | 8.0 s | 15.8 |
| At priority 40, no `-c`: every request runs at 40 | 15 | 2.5 to 3.3 ms | 11.6 to 12.0 |
| | 25 | 2.4 to 2.8 ms | 12.4 to 12.5 |
| With `-c 40`: every request runs at its caller's priority | 15 | 2.3 to 3.3 ms | 15.1 to 15.2 |
| | 25 | 2.3 to 3.7 ms | 15.1 to 15.3 |

On the two machines, one case is:

```
arm#   hog 8 15 2                                      8 seconds of work at priority 15 on 2 threads
brain# on -p 5 sh -c 'while :; do cp /data/big /net/arm/data/shared/big.copy; done' &
brain# lat -P 30 -n 5000 -t /net/arm/dev/sersensor1    5,000 calls at priority 30, one every 2 ms
```

Set low, the urgent call waits out arm's whole busy period. Set high, it gets through, and so does brain's priority-5 copy, which takes a quarter of the processor time from arm's own work. Carried, the urgent call gets through and the copy waits its turn: arm's work gives up 0.5 to 0.7 of its 15.8 processor-seconds, and about 4,000 urgent calls are answered in those 8 seconds. With arm idle the worst call was 2.6 ms, and the middle call takes 0.5 to 0.6 ms in every run of every case. No run lost the link.

**The pole** (`demo/pole`), on 15 and 17 November ([raw, 17 November: 1](runs/2026-11-17/pole-1.tail), [2](runs/2026-11-17/pole-2.tail), [3](runs/2026-11-17/pole-3.tail)), on the demo's own two machines, which have no security policy. Three runs on each day gave the same picture.

| | arm carries the caller's priority | arm's server at its own priority, 10 | arm's server at its own priority, set to 40 |
|---|---|---|---|
| The pole | Stood for the 22 seconds of the round, arm's 8 busy seconds among them. | Fell 0.8 to 0.9 s after arm got busy. | Stood for the 22 seconds. |
| Commands from brain's controller | 100 or 101 in every second. The longest wait between two, in any second of any run: 12.0 ms, where 10 ms is the machine's own pace. | None while arm was busy. | 100 or 101 in every second. The longest wait: 13.6 ms. |
| arm's threads while busy (`pidin`) | The server's thread for the controller at 30, or at 40 between two calls; arm's work at 15, running; the server's thread for the copy at 5, ready and waiting. | The server's threads at 10, ready and waiting; arm's work at 15, running. | All the server's threads at 40, the copy's among them; arm's work at 15, ready and waiting. |
| arm's own work got, of 16 processor-seconds | 14.4 to 14.5 | 15.6 | 9.0 to 9.4 |

The third column was run three times more, later on 15 November, with the other two beside it: they came out as before. Set to 40 the pole stands as well as it does carried, and what differs is the bill. Carrying the priority cost arm's own work 1.1 to 1.2 of its processor-seconds. Setting the server high cost it 6.2 to 6.6, because brain's priority-5 copy then runs above arm's work too.

Two more fixed priorities sit on this path, as io-sock does on every path: the serial driver's own, 24 unless its options say otherwise, and the simulated machine's patience, 50 ms without a command before it stops pushing. arm's work at 24 or above would hold the serial driver back whatever the calls carry.

**One long run under load**, with `-c 40`: one million of the same calls, one straight after another, for ten minutes. brain's priority-5 copy runs throughout, and arm's two processors are busy with arm's own work again and again: 8 seconds at priority 15, 4 seconds idle, 8 seconds at priority 25, 4 seconds idle, 48 busy periods in all.

| Of the million calls, 17 November ([raw](runs/2026-11-17/long-run.log)) | |
|---|---|
| Middle call | 0.55 ms |
| 99 in 100 within | 0.74 ms |
| 999 in 1,000 within | 0.91 ms |
| 9,999 in 10,000 within | 2.42 ms |
| 99,999 in 100,000 within | 2.88 ms |
| Slowest | 3.85 ms |

153,845 calls took up to 0.5 ms, 845,484 from 0.5 to 1 ms, 178 from 1 to 2 ms, 493 from 2 to 5 ms, and none longer. The link was never declared dead, and 249 copies of the 20 MB file arrived meanwhile, the last with the same checksum as the file.

An earlier run on 15 November, before the serial driver's fixes, gave: middle call 0.56 ms, 99 in 100 within 0.75 ms, slowest 3.94 ms, none over 5 ms, 250 copies. Its raw output isn't in this repository.

The first run of this kind is what found the hold-up at the end of an answer, described under [Carried priority](#carried-priority): one call of its million took 8.0 s. To be sure of the cause it was made more likely, with busy periods of 1 second, 0.3 seconds apart, and four priority-5 copiers: of 400,000 calls across 182 busy periods, 6 waited a whole busy period. With the end of each answer sent at the waiting priority, the same run across 178 busy periods had none, and its slowest call took 3.6 ms.

```
arm#   while :; do hog 8 15 2; sleep 4; hog 8 25 2; sleep 4; done &
brain# on -p 5 sh -c 'while :; do cp /data/big /net/arm/data/shared/big.copy; done' &
brain# lat -P 30 -n 1000000 -i 0 -d -t /net/arm/dev/sersensor1
```

**The machines.** brain and arm are QEMU 8.2.2 guests with hardware virtualisation (KVM), two processors and 1 GB each, both on one AWS c8i.2xlarge host: an Intel Xeon 6975P-C with 8 virtual processors. The guests share that host with each other, so a worst case here is not a bound for real hardware, where it wants measuring again. Every number in this section was measured with the two joined by a bridge on the host, a tap device each, except the pole's. The demos join their two machines over UDP on the host instead, which needs no root. The same calls timed in the demo, with arm idle, took what they take on the bridge: the middle serial call 0.9 ms when one is sent every 2 ms, and the middle call that reads the temperature 1.0 ms.

<details>
<summary>Each driver, the plain delay, the link cut, a caller's time limit, the network file system, and an ARM machine</summary>

**The serial port's driver**, on 15 November, in the same setup with one more serial port on arm and the stand-in writing a line a second to it. The driver, the server and the forwarder each run as an ordinary user under its own policy type, the driver's from `policy/sensor.policy`.

| From brain, with a key that lists `/dev/sersensor1` as `ro` | Result |
|---|---|
| `ls -l /net/arm/dev` | `sersensor1` beside `ser1`, the only two devices the key lists. |
| `cat /net/arm/dev/sersensor1` | The sensor's lines, one a second. |
| `stty < /net/arm/dev/sersensor1` | `Type: serial`, 9600 baud, 8 bits, no parity: the settings as `devc-sensor` holds them. |
| `echo x > /net/arm/dev/sersensor1` | Permission denied. |

**The I2C driver**, on 15 November, in the same setup on a QEMU 8.2.2 built with the TMP105's model. The driver, the server and the forwarder each run as an ordinary user under its own policy type, the driver's from `policy/i2c.policy`.

| From brain, with a key that lists `/dev/i2c0` as `rw` | Result |
|---|---|
| `isendrecv -n /net/arm/dev/i2c0 -a 0x48 -l 2 0`, QNX's own program | `15h 80h`, with the sensor set to 21.5 degrees: the device-control call reaches arm's driver untranslated and the driver answers it. |
| `temperature /net/arm/dev/i2c0` while the host sets the sensor from 21.5 to 30 | `21.5 degrees`, then `30.0 degrees` at the next reading. |
| Write a byte to the memory-module chip at 0x50 and read it back | The byte written. This one works on any QEMU. |
| Read from an address nothing answers at | Input/output error, as on arm itself. |
| A read of four bytes, which the controller can't do | Input/output error, as on arm itself. |
| The same with a key that lists `/dev/i2c0` as `ro` | Permission denied at the open: the call that reads a sensor is the call that could write to a chip. |
| The priority test above with its 5,000 calls reading the temperature, arm's work at 15, three runs each | Server at 10: worst call 8.0 s, arm's work got 15.7 of 16. Server at 40, no `-c`: 1.4 to 1.7 ms and 11.2 to 11.5. With `-c 40`: 1.6 to 1.9 ms and 14.5. |
| The same call timed with arm idle, 5,000 each | On arm itself the middle call takes 0.28 ms, nearly all of it the emulated chip's ports. From brain 0.9 to 1.0 ms, the slowest 1.5 to 1.7 ms. |

**The plain delay**, on 15 and 17 November ([raw, 17 November](runs/2026-11-17/plain-delay.log)), in the same setup with arm idle and nothing else on the link: one million device-control calls on the sensor's device, one straight after another, at priority 30.

| | Middle call | 99 in 100 within | Slowest |
|---|---|---|---|
| From brain, through `/net/arm/dev/sersensor1` | 0.73 to 0.74 ms | 1.00 to 1.04 ms | 3.36 to 4.43 ms |
| On arm itself, on `/dev/sersensor1` | 0.03 ms | 0.08 to 0.09 ms | 1.78 to 1.91 ms |

So a call across the link costs about 0.7 ms more than the same call at home, on these emulated machines, and no call of any run took 10 ms. On each of the two days the run on arm was made four times and the one from brain once.

More than half of that is not the link. A processor with nothing to do sleeps, and with both machines idle each call first wakes one on each. The same calls, 30,000 each time:

| | Middle call |
|---|---|
| Both machines idle | 0.75 ms |
| arm's processors kept awake by priority-1 work (`hog 40 1 2`) | 0.55 ms |
| Both machines' processors kept awake | 0.29 ms |

That is why the middle call of the long run under load, 0.55 ms, is shorter than the idle one: brain's copy keeps processors awake. How long a sleeping processor takes to wake is the emulator's and the host's here, and a real board's own on real hardware.

**The link cut**, in the same setup: the two machines are emulated, so no cable is pulled, and arm's network link is cut for 8 seconds while three programs on brain hold its files open: one reading a file every half second (`tests/hold`), `cat` waiting on arm's serial port, one waiting in `poll()`.

| Seconds after the link is cut | On brain |
|---|---|
| About 3 | The forwarder logs that arm is lost. `cat` ends with "Potentially recoverable i/o error", `poll()` returns, and the read of the file already open fails with the same error. |
| Until the link is back | A new open fails after 3 seconds: "Connection timed out". |
| 8, the link back | The next new open works. The file opened before still returns the error, to the end of the run. |

arm logged that brain stopped answering in the same second as brain did, and closed the three files. A filmed take of the same cut, with `cat` alone, is in [`runs/2026-11-15/link-cut/`](runs/2026-11-15/link-cut/): `cat` ends about 2.5 s after the cut, and reading 84, which arm's server had already read from the driver, is lost.

**A caller's own time limit**, on 15 and 17 November, in the same setup (`tests/timeout`). With arm's link cut, four reads of arm's serial port with a 10 ms limit each came back after 10.8 to 11.1 ms, with `EINTR` ([raw, 17 November](runs/2026-11-17/timeout.log)). The table below is of 15 November; [its repeat on 17 November](runs/2026-11-17/late.log) gave 1,291 and 473 reads into the limit, with nothing lost, doubled or out of order. Then with the link up and every packet to arm held back 5 to 55 ms, so that a read with a 40 ms limit often runs out while its answer is on the way:

| With a 40 ms limit on each read | Result |
|---|---|
| A file on arm, 1,500 reads of 256 bytes | 1,309 ran into the limit, the slowest back after 41.3 ms. The 48,896 bytes the others read are the file's first 48,896 bytes. |
| The sensor, 500 reads | 472 ran into the limit, the slowest back after 41.2 ms. 88 readings arrived, numbers 5219 to 5306 in order, none missing and none cut. |

**Against QNX's network file system**, on 14 November for the results page's comparison, and on 15 November for [every program in the image](#every-program-in-the-image). An image made by mkqnximage has the client, `fs-nfs3`, and no server. arm's server was `nfsd` and `rpcbind` as they come in the SDP, under `target/qnx/x86_64/usr/sbin`, with `librpc.so.2` and `etc/netconfig` from the same tree, copied onto arm and started by hand with `/dev` in `/etc/exports`, and on 15 November a folder for the programs' files beside it, both with `-root=0`. brain mounted them with `fs-nfs3`.

**An Intel brain and an ARM arm**, on 15 November. arm was a QNX 8.0 image that mkqnximage builds for 64-bit ARM (`--arch=aarch64le`: QEMU's `virt` machine with two Cortex-A57 processors), brain the Intel machine of the runs above. No security policy, root, a key for arm's root. The ARM machine is emulated in software on the same Intel host, so its times say nothing about ARM hardware.

- **Every program**, `compat/run` on brain against arm: 92 of the 97 work unchanged. Besides `mount` and `umount`, the three that differ are `stty`, `on` and `fdisk`, and they are right to: they print arm's own port speed (38400, where brain's port has 57600) and arm's own disk layout, the same bytes the two commands print on arm itself. Five of six runs gave this. In the other one, the first after a run that was cut short, `mkdir -p` and `realpath` also failed, with "Resource busy" for folders on arm, until arm's server was started again. It didn't happen again, with a run cut short on purpose either, and its cause isn't found.
- **Priority.** 2,000 device-control calls at priority 30 on arm's serial port, a priority-5 copy loop through the same forwarder, and arm's two processors busy with arm's own work at priority 15 for 8 seconds. With `-c 40` the slowest call took 5.06 ms. Without it the slowest took 8.00 s. One run each.
- **The other way round**, the ARM machine as the user of an Intel machine's devices: `isendrecv` and `temperature` on the ARM machine read the Intel machine's thermometer through `/net` (`15h 80h` and 21.5 degrees, then 30.0 degrees after it was warmed), `stty` and `cat` read its sensor port, and 300 device-control calls on each device were all answered.

</details>

## Every program in the image

`compat/run` tries every program a machine ships against another machine's files and devices:

```
compat/run /net/arm/data/compat /net/arm/dev/ser1 /net/arm/dev/hd0
compat/run -r /mnt/nfs /mnt/nfs/data/compat /mnt/nfs/dev/ser1 /mnt/nfs/dev/hd0
```

The second line tries the same programs through something else that puts the other machine's root on this one: here QNX's network file system, mounted under `/mnt/nfs`.

`compat/programs` lists, for each program, a command that uses a file, a serial port or a disk. Each command runs twice, each time on a fresh copy of a small folder of files: once on this machine, once on the other. A program works when both runs print the same and end with the same status. When what both print is a refusal, "Permission denied" or "Operation not permitted", the row says "refused on both" and doesn't count as working. A program in the image that the list doesn't name is reported, so the count can't leave one out.

| Of the 97, on the two emulated machines | Work unchanged | Refused on both | Don't |
|---|---|---|---|
| Through `/net`, as root with a key for arm's root, no security policy (14 November, and again on 15 November) | 95 | none | 2: `mount`, `umount` |
| Through `/net`, as the ordinary user `qnxuser`, security policy enforced (15 November) | 93 | 2: `fdisk`, `tracelogger` | 2: `mount`, `umount` |
| Through the network file system, as root, no security policy (15 November) | 89 | none | 8: `stty`, `on`, `fdisk`, `mount`, `umount`, `getfacl`, `setfacl`, `getconf` |

Raw output of the three runs, as recorded on brain's console: [as root](runs/2026-11-15/every-program/net-root.txt), [as `qnxuser` under the policy](runs/2026-11-15/every-program/net-user.txt), [through the network file system](runs/2026-11-15/every-program/nfs-root.txt).

What a match means, and what it doesn't: each program gets the one command `compat/programs` lists for it, so a match says that command behaved the same on both machines, not that every use of the program does. A check also matches when both runs fail the same way for a reason other than permission. `mount` and `umount` are marked as not working in `compat/programs` (`cant`) and not run through `/net`.

- **As an ordinary user under the policy.** `qnxuser` logged in over ssh, under a login type of its own in brain's policy. Its rules are the ones QNX's policy generator wrote after watching one run: it may start programs and reach the system log, the disk's and the serial port's drivers, the random-number and pipe services, the network stack and the forwarder. The key's calls ran on arm as `qnxuser` too. `fdisk` gets "Permission denied" from both machines, because the disk is root's, and `tracelogger` gets "Operation not permitted" from both, because this policy lets nobody trace the kernel. The image with the policy has four more programs, all the policy's own, and they are not tried.
- **Through the network file system.** arm exported `/dev` and a folder, and brain mounted both under `/mnt/nfs`. The five programs that use a device fail: `stty` says "Not a terminal device", and `fdisk` can't ask the disk what it is. `getfacl` and `setfacl` fail because the network file system carries no access lists. `getconf` is told the network file system's own limit on a name's length, 255, where the disk's is 510. In one of three runs the run could not remove its own folder afterwards: `rm -rf` of folders that `mkdir -p` had made a moment before said "Directory not empty".

The table below is the first row's run:

**199 programs. 97 work on a file or a device: 95 work unchanged on the other machine's, 2 don't. 62 take no file or device. 40 were not tried:** drivers, services, start-up scripts, the kernel, programs that need a person at a terminal, and two whose own libraries are missing from the image.

<details>
<summary>The table</summary>

| Program | Result | |
|---|---|---|
| `ability` | nothing to try | takes no file or device |
| `arp` | nothing to try | takes no file or device |
| `ascii` | nothing to try | takes no file or device |
| `awk` | works |  |
| `base64` | works |  |
| `basename` | nothing to try | takes no file or device |
| `bc` | works |  |
| `bsdtar` | not tried | can't start in this image: its library libzstd.so.1 isn't in it |
| `bunzip2` | works |  |
| `bzcat` | works |  |
| `cal` | nothing to try | takes no file or device |
| `cat` | works |  |
| `chgrp` | works |  |
| `chkqnx6fs` | not tried | checks a disk that isn't in use; the test machines' disks all are |
| `chmod` | works |  |
| `chown` | works |  |
| `cksum` | works |  |
| `cleanup_tmp` | not tried | a start-up script of the image |
| `clear` | nothing to try | takes no file or device |
| `cmp` | works |  |
| `comm` | works |  |
| `copy_settings.sh` | not tried | a start-up script of the image |
| `cp` | works |  |
| `cpio` | works |  |
| `crc32` | works |  |
| `curl` | works |  |
| `cut` | works |  |
| `date` | works |  |
| `dd` | works |  |
| `devb-eide` | not tried | a driver |
| `devb-loopback` | not tried | a driver |
| `devb-umass` | not tried | a driver |
| `devc-pty` | not tried | a driver |
| `devc-ser8250` | not tried | a driver |
| `df` | works |  |
| `dhcpcd` | not tried | a network service |
| `diff` | works |  |
| `dirname` | nothing to try | takes no file or device |
| `dos2unix` | works |  |
| `du` | works |  |
| `dumper` | not tried | a system service |
| `echo` | nothing to try | takes no file or device |
| `egrep` | works |  |
| `env` | nothing to try | takes no file or device |
| `expand` | works |  |
| `expr` | nothing to try | takes no file or device |
| `false` | nothing to try | takes no file or device |
| `fdisk` | works |  |
| `fgrep` | works |  |
| `file` | works |  |
| `find` | works |  |
| `fmt` | works |  |
| `fs-nfs3` | not tried | a file system service |
| `fsevmgr` | not tried | a system service |
| `fullpath` | works |  |
| `gawk` | works |  |
| `getconf` | works |  |
| `getfacl` | works |  |
| `grep` | works |  |
| `groups` | nothing to try | takes no file or device |
| `gunzip` | works |  |
| `gzip` | works |  |
| `hd` | works |  |
| `head` | works |  |
| `hexdump` | works |  |
| `hogs` | nothing to try | takes no file or device |
| `hostname` | nothing to try | takes no file or device |
| `id` | nothing to try | takes no file or device |
| `if_up` | nothing to try | takes no file or device |
| `ifconfig` | nothing to try | takes no file or device |
| `ifmcstat` | nothing to try | takes no file or device |
| `ifwatchd` | not tried | a network service |
| `install` | works |  |
| `io-sock` | not tried | a driver |
| `io-usb-otg` | not tried | a driver |
| `iperf2` | nothing to try | takes no file or device |
| `iperf3` | nothing to try | takes no file or device |
| `ksh` | works |  |
| `ldd` | works |  |
| `less` | works |  |
| `link` | works |  |
| `ln` | works |  |
| `login` | not tried | asks for a password at a terminal |
| `logname` | nothing to try | takes no file or device |
| `ls` | works |  |
| `md5sum` | works |  |
| `mkdir` | works |  |
| `mkdosfs` | not tried | formats a disk |
| `mkfifo` | works |  |
| `mktemp` | works |  |
| `more` | works |  |
| `mount` | doesn't work | a file system is mounted by the driver of the disk it is on, and to that driver a path under /net is not a disk. Mount it on the machine that has the disk |
| `mount_fs.sh` | not tried | a start-up script of the image |
| `mqueue` | not tried | a system service |
| `mv` | works |  |
| `ndp` | nothing to try | takes no file or device |
| `netstat` | nothing to try | takes no file or device |
| `nl` | works |  |
| `nohup` | nothing to try | takes no file or device |
| `ntp-keygen` | nothing to try | takes no file or device |
| `ntpd` | not tried | a network service |
| `ntpdate` | nothing to try | takes no file or device |
| `ntpq` | nothing to try | takes no file or device |
| `od` | works |  |
| `on` | works |  |
| `openssl` | works |  |
| `passwd` | not tried | asks for a password at a terminal |
| `paste` | works |  |
| `patch` | works |  |
| `pci-server` | not tried | a system service |
| `pci-tool` | nothing to try | takes no file or device |
| `pdebug` | not tried | a debugger's service |
| `pfctl` | nothing to try | takes no file or device |
| `pidin` | nothing to try | takes no file or device |
| `ping` | nothing to try | takes no file or device |
| `pipe` | not tried | a system service |
| `printenv` | nothing to try | takes no file or device |
| `printf` | nothing to try | takes no file or device |
| `procnto-smp-instr` | not tried | the kernel |
| `pwd` | works |  |
| `qconn` | not tried | a debugger's service |
| `random` | not tried | a system service |
| `readlink` | works |  |
| `realpath` | works |  |
| `rm` | works |  |
| `rmdir` | works |  |
| `route` | nothing to try | takes no file or device |
| `rtc` | nothing to try | takes no file or device |
| `scp` | works |  |
| `secpol` | nothing to try | takes no file or device |
| `secpolmonitor` | nothing to try | takes no file or device |
| `sed` | works |  |
| `seq` | nothing to try | takes no file or device |
| `setconf` | nothing to try | takes no file or device |
| `setfacl` | works |  |
| `setkey` | nothing to try | takes no file or device |
| `sftp-server` | not tried | a network service |
| `sh` | works |  |
| `sha1sum` | works |  |
| `showmount` | nothing to try | takes no file or device |
| `shutdown` | not tried | turns the machine off |
| `slay` | nothing to try | takes no file or device |
| `sleep` | nothing to try | takes no file or device |
| `slog2info` | nothing to try | takes no file or device |
| `slogger2` | not tried | a system service |
| `sntp` | nothing to try | takes no file or device |
| `sockstat` | nothing to try | takes no file or device |
| `sort` | works |  |
| `split` | works |  |
| `sqlite3` | not tried | can't start in this image: its library libsqlite3.so.1 isn't in it |
| `ssh` | nothing to try | takes no file or device |
| `ssh-keygen` | works |  |
| `sshd` | not tried | a network service |
| `sshd-auth` | not tried | a network service |
| `sshd-session` | not tried | a network service |
| `start_net.sh` | not tried | a start-up script of the image |
| `startup.sh` | not tried | a start-up script of the image |
| `stat` | works |  |
| `strings` | works |  |
| `stty` | works |  |
| `su` | not tried | asks for a password at a terminal |
| `sync` | nothing to try | takes no file or device |
| `sysctl` | nothing to try | takes no file or device |
| `tail` | works |  |
| `tar` | works |  |
| `tcpdump` | nothing to try | takes no file or device |
| `tee` | works |  |
| `test` | works |  |
| `time` | nothing to try | takes no file or device |
| `timeout` | nothing to try | takes no file or device |
| `top` | not tried | draws on a terminal |
| `touch` | works |  |
| `toybox` | works |  |
| `tr` | works |  |
| `tracelogger` | works |  |
| `traceroute` | nothing to try | takes no file or device |
| `traceroute6` | nothing to try | takes no file or device |
| `true` | nothing to try | takes no file or device |
| `truncate` | works |  |
| `tty` | nothing to try | takes no file or device |
| `umount` | doesn't work | as mount |
| `uname` | nothing to try | takes no file or device |
| `uniq` | works |  |
| `unix2dos` | works |  |
| `unlink` | works |  |
| `usb` | nothing to try | takes no file or device |
| `use` | works |  |
| `uudecode` | works |  |
| `uuencode` | works |  |
| `uuidgen` | nothing to try | takes no file or device |
| `vi` | not tried | draws on a terminal |
| `waitfor` | works |  |
| `wc` | works |  |
| `which` | nothing to try | takes no file or device |
| `whoami` | nothing to try | takes no file or device |
| `xargs` | works |  |
| `xxd` | works |  |
| `yes` | nothing to try | takes no file or device |
| `zcat` | works |  |

</details>

## Known gaps

- `i2c-piix4` does the SMBus transactions listed above and no block transfers, so a device that wants a longer message than a command and two bytes can't be used through it. It asks the chip whether a transaction is over; it takes no interrupt. It was tried on QEMU's PIIX4 only, never on a real one.
- `mount` doesn't work on a disk under `/net`: a file system is mounted by the driver of the disk it is on. Mount it on the machine that has the disk, and use it through `/net`.
- A mapped file can't be written through the mapping, and two machines don't share memory through one. Calls that carry an address in the caller's memory, and passing a file descriptor, can't cross a network either.
- Fields cross the wire as they sit in memory, so both machines must order their bytes the same way and lay a message out alike. QNX 8.0's two processor types do, and an Intel brain with a 64-bit ARM arm is [tried above](#tried-on-14-15-and-17-november-2026). A machine that orders its bytes the other way would not work.
- A program that looks a service up by name alone, with no path, doesn't find one on the other machine.
- `stat` of a folder above a key's listed paths shows that folder's real owner, permissions and times.
- A call that asks a driver to send the caller an event later (`ionotify()` is carried; a driver's own notify commands are not) doesn't work: the event can't cross.
- A symbolic link can be read and removed through `/net`; its own owner and times can't be changed.
- What a driver handed over in the moment the link was cut is lost: at most one read for each open file. The file is closed with its session, so there is nothing left to hand those bytes to. On a serial port that is one reading.
- A `write()` whose caller gave up waiting may still be carried out on the other machine: the caller gets `EINTR` at its limit, and the bytes may be written or not. A read that came back too late is undone, or kept for the next read; a write can't be.
- With the link dead, an open, `select()` and `poll()` come back when the link is declared dead (3 seconds, or `fwd -t`), not at the caller's own shorter limit. A call on a file that is already open does come back at the caller's limit.
- A session's first connection, and each new connection after it, is answered at the server's own priority, because no caller's priority counts before the key is proven. A machine too busy above that priority to answer within `fwd -t` seconds counts as not there for a new session. Inside a session the forwarder keeps one proven connection ahead of need, so one more program at a time can start calling without waiting for a new one.

## Licence

Apache 2.0.
