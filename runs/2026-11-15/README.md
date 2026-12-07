# Recordings of 15 November 2026

Terminal recordings from 15 November. Each `.cast` is an asciicast (version 2): every character a QNX console sent, at the time it arrived. Each `.txt` beside it is the same text with the terminal's control codes taken out.

## every-program

`compat/run` on brain against arm's files and devices, three times. The last lines of each are the totals the README and the results page give.

| File | How | Total |
|---|---|---|
| [`net-root.txt`](every-program/net-root.txt) | Through `/net`, as root with a key for arm's root, no security policy | 95 of 97 checks match, 2 don't (`mount`, `umount`) |
| [`net-user.txt`](every-program/net-user.txt) | Through `/net`, as the ordinary user `qnxuser` (`id` is its first command), security policy enforced | 93 of 97 match, 2 don't, 2 are refused to this user on both machines |
| [`nfs-root.txt`](every-program/nfs-root.txt) | Through QNX's network file system, arm's `/dev` and a folder mounted on brain, as root | 89 of 97 match, 8 don't |

These ran on the bench described in [`../2026-11-17/README.md`](../2026-11-17/README.md), where arm is 10.77.0.11. A check is one selected command per program, run on both machines: the README's "Every program in the image" says what a match does and doesn't mean.

## link-cut

A filmed take on three QNX 8.0 machines in QEMU joined by a bridge (brain 10.0.0.1, arm 10.0.0.2), with no security policy. `brain.cast` is brain's console, `arm.cast` arm's server log (`slog2info -W -b srv`), and `monitor.cast` arm's QEMU monitor, which cuts the link with `set_link net0 off` at 6.4 s and puts it back at 19.3 s.

`cat /net/arm/dev/sersensor1` prints readings 80 to 83, then ends at 8.9 s with "Potentially recoverable i/o error", about 2.5 s after the cut. `slashnet status` says "reachable: no: Connection timed out". Once the link is back, a new `cat` works and prints readings 85 onward, which arm's driver kept meanwhile. Reading 84 is lost: arm's server had already read it from the driver when the link went.

## film-pole

The film's three pole takes, on the same three machines: `carried`, `not-carried` and `set-high`. `brain.cast` has the controller's line each second, `arm.cast` has `pidin` and arm's own work's processor-seconds, and `machine.csv` is the simulated machine's state 100 times a second (`clock.txt` says how its clock lines up with the casts').

| Take | The pole | arm's own work kept, of 16 |
|---|---|---|
| carried | Stands for all 22 s, longest wait 14.5 ms | 14.46 |
| not-carried | Past 40 degrees 1.05 s after arm got busy; brain's next line says "longest wait 8005.5 ms" | 15.43 |
| set-high | Stands for all 22 s, longest wait 13.7 ms | 11.06 |

These are one take each on the film's machines. The README's pole numbers (falls 0.8 to 0.9 s after arm gets busy; set high keeps 9.0 to 9.4) are from `demo/pole` on the demo's own machines, a different bench. Neither set is the other's.
