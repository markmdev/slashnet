# slashnet

Another QNX 8.0 machine's devices and files under `/net/<name>`, for programs that don't know the network is there.

A working name. Started from an empty repository on 14 November 2026 for the QNX hackathon.

```
arm$   srv                                          # the machine that owns the devices
brain$ fwd -n arm -a 10.0.0.2 -k /etc/slashnet/arm.key
brain$ stty < /net/arm/dev/ser1                     # a stock program, the other machine's serial port
```

Two small programs and no kernel or network-stack changes:

- `fwd`, the forwarder, runs on the machine that uses the devices. It is a resource manager for everything under `/net/<name>`. It relays each message a program sends (read, write, device control, a program's own message types) whole, with the caller's priority, and interprets none of them.
- `srv`, the server, runs on the machine that owns the devices. It hands each message to the real driver with `MsgSend()` at the caller's priority, and it alone decides who may open what.

## Who may do what: the owning machine decides

The machine that owns the devices has a keys file, `/etc/slashnet/keys`. For each key it says the port the key is served on, the one user its calls run as, and the paths it may open:

```
key brain
  secret 4b1f…                  64 hex digits
  port 7333
  user robot
  allow rw /dev/ser1
  allow ro /dev/qpp
  allow rw /data/shared
  allow ro /data/shared/readonly
```

- **The link** is TLS 1.3 from the OpenSSL that ships with QNX 8.0, with the key as a pre-shared key and no certificates. A machine that doesn't hold a key never gets past the handshake: it is told nothing and can ask for nothing.
- **Paths.** A key opens only the paths listed for it, and what is below them. The longest listed path that covers a file decides. The path is checked after every link and `..` in it has been followed, so a link inside a listed folder doesn't lead out of it.
- **`ro` and `rw`.** Under `ro` a file can't be opened for writing, created or cut short, and the only messages passed to its driver are those that bring data back: read, seek, stat, and device-control calls that take nothing in and only hand data out. So `stty < /net/arm/dev/ser2` prints a read-only port's settings, and `stty baud=9600` on it changes nothing. A program's own message types, which a service registered by name takes, need `rw`.
- **The user.** Every call for a key runs as that key's user, so the machine's own file permissions apply on top of the list: a root-only file inside a listed folder stays closed to a key whose user is not root. Nothing the other machine says about who is calling is used. The one thing it does say is the caller's priority, and the server never runs a call above the priority it was started to wait at (`-c`).
- **One process for each key.** The server starts a process for each key. It becomes the key's user, gives up the right to become anyone else, and from then on holds only that key's secret.

### Make a key

On the machine that owns the devices:

```
srv -K brain
```

prints a new key:

```
key brain
  secret 4b1f…
```

Put those two lines in `/etc/slashnet/keys` and add the key's `port`, `user` and `allow` lines under them. Save the same two lines alone in a file on the machine that will use the key, and give that file to `fwd -k`. Both files should be readable only by the user the program runs as (`chmod 600`). To take a key away, delete its lines and start the server again.

## Running without root

Neither program needs root.

**Under a QNX security policy.** `policy/forwarder.policy` and `policy/server.policy` are the rules for the two programs, to add to each machine's policy:

```
on -T slashnet_fwd_t -u slashnet fwd -n arm -a 10.0.0.2 -k /etc/slashnet/arm.key
on -T slashnet_srv_t -u slashnet srv -c 40
```

- The forwarder may take the places under `/net` that the policy lists. Once it has them it switches itself to a second type that may only talk to the network stack. Which programs may use `/net/<name>` at all is one policy rule for each of their types.
- The server may become the users the policy lists and no others. Each key's process, once it is the key's user, switches itself to a second type that can't change user again and may reach only the drivers and services the policy lists. So the policy says which drivers a key can reach at all, and the keys file says which paths.

**With no security policy**, give each program the one ability it needs at start; it denies and locks it for itself once it is running:

```
on -u slashnet -A nonroot,allow,pathspace fwd -n arm -a 10.0.0.2 -k /etc/slashnet/arm.key
on -u slashnet -A nonroot,allow,setuid:1000 -A nonroot,allow,setgid:1000 srv -c 40
```

where 1000 stands for the user and group numbers of the keys' users.

## Carried priority

Started with `-c <priority>`, the server's threads wait for work at that priority, and each call runs at the priority its caller sent it at, as a local message would. Without it every call runs at the server's own priority.

## Build

With the QNX SDP 8.0 environment set (`source qnxsdp-env.sh`):

```
make                  # x86_64
make ARCH=aarch64le
```

The programs are in `build/<arch>/`, and small test programs in `build/<arch>/tests/`.

## Tried on 14 November 2026

Two QNX 8.0 machines in QEMU, a (the user) and b (the owner), both programs running as an ordinary user under an enforced security policy made from mkqnximage's own plus the two files in `policy/`.

| From a, with a key for user `qnxuser` | Result |
|---|---|
| Read a file in a `rw` folder; create one | Works. The new file belongs to `qnxuser` on b. |
| Read a file in a `ro` folder | Works. |
| Write to it, or create a file beside it | Permission denied. |
| Read a file in a folder that isn't listed | Permission denied. |
| The same file through a link inside a listed folder, or through `..` | Permission denied. |
| Read a root-only file inside a `rw` folder | Permission denied, by b's own file permissions. |
| `stty` on a `rw` serial port; change its speed | Works; the speed changes. |
| `stty` on a `ro` serial port; change its speed | Prints the settings; the speed doesn't change. |
| Read a published value under `ro`; publish to it | Reads; Permission denied. |
| Send a listed named service its own message; open one that isn't listed | Answered; Permission denied. |
| The same paths with a key b doesn't know | Permission denied for all. b logs the address it turned away. |
| A third machine: TLS with a made-up key, TLS with no key, a request with no TLS | Handshake refused; handshake refused; connection closed with nothing sent back. |
| The policy: a place under `/net` it doesn't list; a key whose user it doesn't list | `resmgr_attach: Permission denied`; `can't become user user2: Operation not permitted`. |

Priority, in the same setup: 5,000 small device-control calls from a at priority 30, one every 2 ms, while a priority-5 program copies 20 MB files to b through the same forwarder and b's two processors are busy for 8 seconds at priority 15. Worst call, two runs each: 8.0 s and 7.4 s without `-c`; 4.2 ms and 2.9 ms with `-c 40`. The 20 MB file arrives with the same checksum. These are emulated machines, so the numbers show the direction, not a bound.

## Known gaps

- Opening a file costs a TLS handshake on a new connection: about 3 ms here, against under 1 ms for a call on a file already open. Connections kept ready between opens come next.
- Only `open` is forwarded among path calls: no unlink, rename, mkdir, readlink or mount yet, and a link is always followed.
- Both machines must be the same processor type: fields cross the wire as they sit in memory.
- Memory mapping, calls that carry an address in the caller's memory, and passing a file descriptor can't cross a network this way.
- A program that looks a service up by name alone, with no path, doesn't find one on the other machine.

## Licence

Apache 2.0.
