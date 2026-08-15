# pcmrelay

Tiny C relay that turns a bursty, come-and-go PCM pipe into an **endless,
continuous stream**.

**Invariant: the reader of OUT never sees EOF and never starves.** Whatever
happens on IN — the writer pauses, skips a track, closes the FIFO, dies,
comes back — gaps are filled with digital silence, with short fade-out /
fade-in ramps at the edges so there are no step clicks.

Born for this chain on a Raspberry Pi 4 (full from-scratch deployment
guide: [spotbery-setup.md](spotbery-setup.md)):

```
librespot --backend pipe ──> IN fifo ──> pcmrelay ──> OUT fifo ──> SoX (rate 705.6k) ──> ALSA ──> USB DAC
```

Without the relay: on track skip librespot goes silent for ~1 s, SoX stalls
on a partial block, the stale tail of the old track glues to the start of
the new one, and ALSA underruns resync the DAC. On pause librespot closes
the FIFO, SoX gets EOF and has to be restarted. The relay removes the whole
class of problems: SoX sees one infinite PCM stream, opened once, forever.

## How it works

v1 design: *decide by bytes, observe by clock, insure observation with
reserve.* (Postel: be liberal in what you accept on IN — bursts, stalls,
close/reopen, jitter; be strict in what you emit on OUT — a continuous,
frame-aligned, level-supervised stream.)

- **The OUT fifo IS the reserve** — sized to `-P` via `F_SETPIPE_SZ`; the
  kernel guarantees non-blocking reads while the pipe is non-empty, the
  strongest "never starves" available.
- **One loop, no clocks, no state machine** — a single `poll(IN, -t)`:
  data → pass through (blocking write = pacing); timeout → if
  `FIONREAD(OUT)` fell below `-W`, top OUT up to full `P` with silence.
  Source jitter shorter than `W/rate` never puts a single silence sample
  into the stream — the reserve absorbs it. Batch-style consumers (sox
  slurps input in ~0.5 s gulps) always find the reserve full.
- **IN is opened `O_RDWR`** — the relay keeps its own write end, so `read()`
  never returns EOF no matter how many times the real writer reopens the
  FIFO (classic Linux FIFO-daemon trick).
- **Holdback ramps** — the last `-R` ms of payload are held back and written
  only when their future is known: more data follows → written verbatim;
  silence follows → faded out first. First samples after silence are faded
  in. `-R 0` makes the relay bit-perfect passthrough.

Format: S16_LE interleaved. Rate and channels are configurable.

## Build

Native (`gcc -std=c11 -Wall -Wextra -Werror -O2`, single translation unit,
no dependencies beyond libc):

```bash
make
```

Cross for Raspberry Pi 4 (aarch64, static — runs on any distro):

```bash
make cross          # needs aarch64-linux-gnu-gcc
```

or, with Docker (any image with the cross toolchain, e.g. the same one used
to cross-build librespot):

```bash
docker run --rm -v "$PWD":/src -w /src librespot-xbuild make cross
```

## Options

| Flag | Default | Meaning |
|------|---------|---------|
| `-i` | —       | input FIFO (created if missing) |
| `-o` | —       | output FIFO (created if missing) |
| `-r` | 44100   | sample rate, Hz |
| `-c` | 2       | channels |
| `-P` | 262144  | OUT fifo size = the reserve, bytes (`F_SETPIPE_SZ`) |
| `-W` | `P`/2   | low watermark, bytes: a supervision tick below this tops the reserve up to full `P` |
| `-t` | 100     | supervision period, ms; must be well below `W/rate` |
| `-R` | 8       | edge ramp, ms; `0` = bit-perfect |

## Deploy (librespot + SoX example)

The relay takes over the FIFO librespot already writes to; SoX moves to a
new one. Only one path changes in the SoX unit.

`contrib/` holds the units as actually deployed — [pcmrelay.service](contrib/pcmrelay.service),
and, for the consumer side, [spotsox.service](contrib/spotsox.service) plus
its [/etc/default/spotsox](contrib/default-spotsox). A full from-scratch
build of the whole Pi is in [spotbery-setup.md](spotbery-setup.md).

In the SoX unit change the input path:

```
sox ... /run/spotpipe/fifo ...   ->   sox ... /run/spotpipe/out ...
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now pcmrelay
sudo systemctl restart spotsox
```

## Stats

```bash
pkill -USR1 pcmrelay
journalctl -u pcmrelay -n 2
```

```
pcmrelay stats: uptime=3611.042s P=262144 W=131072 in=634058496 B data=634058496 B silence=12902400 B refills=61 gaps=42 gap_total=71301 ms gap_max=1904 ms min_level=88452 B
```

`min_level` is the lowest OUT fill ever observed — the measured safety
margin. If it stays comfortably above zero, the reader never came close
to starving.

A second dump is printed on shutdown.

## Tuning notes

- **One knob matters: `-P`.** It is simultaneously (a) how much source
  jitter is absorbed without a single silence sample (`W/rate`, i.e. half
  of `P`), and (b) the latency floor on pause/skip: whatever sits in OUT
  (payload or queued zeros, up to `P`) plays out before what comes next.
  262144 B ≈ 1.5 s at 44.1 kHz/16/2: very robust, but leisurely track
  skips. 131072 ≈ 0.74 s: snappier, still absorbs any realistic stall.
- Keep `-t` well below `W/rate` (the header's precondition): with the
  defaults that is 100 ms vs 743 ms — an order-of-magnitude margin.
- Watch `min_level` in the stats after a listening session: it is the
  empirical answer to "was the reserve ever close to empty".

## Roadmap

- flush-on-signal (`SIGUSR2`): drop IN fifo + holdback content instantly —
  wire it to `librespot --onevent` pause/seek to cut the stale tail to
  nothing (but NOT on track change, where the tail usefully bridges the
  load gap);
- S24_LE / S32_LE.

## License

GPL-3.0-or-later. Copyright (C) 2026 Andrey Zmushko. See [LICENSE](LICENSE).
