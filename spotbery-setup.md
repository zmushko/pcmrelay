# spotbery — Spotify Connect → SoX upsampler → USB DAC on a Raspberry Pi 4

A from-scratch deployment guide. The chain:

```
Spotify Connect → librespot (pipe, S16, 44.1 kHz)
    → pcmrelay   (gap-filling relay: OUT never runs dry)
    → sox        (rate -v -L -b 99.7 → 705600 Hz)
    → ALSA hw    → USB DAC
```

Hardware: RPi4 4GB, SMSL SU-1 (AK4493S / XMOS XU-316), Topping L30II,
Grado SR80x.

Last verified against the running deployment on 2026-08-15:

| Component | Version |
|---|---|
| OS | Raspberry Pi OS Lite 64-bit, Debian 13 (trixie) |
| Kernel | 6.18.34+rpt-rpi-v8 |
| raspotify | 0.48.2~librespot.v0.8.0 (librespot 0.8.0) |
| sox | 14.4.2 |
| pcmrelay | static aarch64 build of this repo |

Originally built on Bookworm; everything below still applies unchanged on
trixie except where noted.

---

## 0. What you need

- An RPi4 (a 3B+ works too, but there is no headroom for x16 upsampling),
  a **decent SD card** (see §1 — a dying card was the root cause of half
  of my problems);
- a USB DAC that accepts 705.6 kHz / S32 (or lower the target to
  176400 / 352800);
- an Ethernet connection (see §2 — WiFi on brcmfmac has latency holes);
- Spotify **Premium** (Connect and 320 kbps are Premium-only).

---

## 1. Check the SD card (do not skip)

```bash
dmesg | grep -i mmc0
```

Bad signs:

```
mmc0: Problem switching card into high-speed mode!
mmcblk0: mmc0:0001 AS 3.70 GiB (quirks 0x00004000)
```

A card like this produces write stalls of hundreds of milliseconds →
under-runs → audible crackle. Replace it with an A1-class card from a
known vendor (16–32 GB).

```bash
vcgencmd get_throttled     # expect 0x0: no undervoltage, no throttling
```

---

## 2. Network

Bad network = the player's buffer runs dry = crackle. Two mandatory items.

**2.1. Ethernet instead of WiFi.** The onboard brcmfmac with power save
produces multi-second latency spikes. If the router is far away, use a
Keenetic (or any other) in **Extender/Adapter** mode (NOT WISP! — that
gives you a second subnet and Spotify Connect will not find the device:
mDNS does not cross NAT) plus a cable to the Pi.

```bash
sudo nmcli radio wifi off          # avoid two legs in the same subnet
ip route                           # default must go via eth0
```

**2.2. Check PMTUD.** With some residential ISPs (mine included) full-size
packets from the CDN are silently dropped:

```bash
ping -c 3 -M do -s 1472 8.8.8.8    # MTU 1500
ping -c 3 -M do -s 1372 8.8.8.8    # MTU 1400
```

If 1472 fails and 1372 passes, pin the MTU:

```bash
nmcli con show                     # find the connection name
sudo nmcli con mod "netplan-eth0" 802-3-ethernet.mtu 1400
sudo nmcli con up "netplan-eth0"
```

The symptom before the fix (in `journalctl -u raspotify`):

```
WARN librespot_audio::fetch::receive] Time to first byte 7074 ms exceeds maximum 1500
WARN librespot_audio::fetch::receive] Throughput 0 kbps lower than minimum 8
```

After: TTFB 25–35 ms, throughput in the Mbit/s range.

---

## 3. System: a "digitally quiet" configuration

`/boot/firmware/config.txt` — strip everything unnecessary:

```ini
# --- RPi4 headless audio streamer ---
arm_64bit=1
auto_initramfs=1
gpu_mem=16
camera_auto_detect=0
display_auto_detect=0
dtoverlay=disable-wifi
dtoverlay=disable-bt
```

Removed: `dtparam=audio=on` (no need for onboard audio — the USB DAC
stays the only sound card), `dtoverlay=vc4-kms-v3d`, `max_framebuffers`,
`disable_fw_kms_setup`, the `[cm4]/[cm5]/[pi5]` sections.

Unneeded services:

```bash
sudo systemctl disable --now bluetooth hciuart wpa_supplicant
sudo systemctl disable --now triggerhappy triggerhappy.socket ModemManager 2>/dev/null
```

**Do not touch:** `avahi-daemon` (Spotify Connect discovery runs on it),
`systemd-timesyncd` (TLS dies without correct time), `NetworkManager`.

### 3.1. CPU governor

Ondemand causes sporadic under-runs under bursty DSP load. The
`cpufreq.default_governor=performance` parameter in cmdline.txt **does not
work** on Raspberry Pi OS (the kernel is built with ondemand as default).
A unit does work:

```bash
sudo tee /etc/systemd/system/cpufreq-performance.service > /dev/null <<'EOF'
[Unit]
Description=Set CPU governor to performance
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'echo performance | tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor'
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl enable --now cpufreq-performance
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor   # performance
```

### 3.2. IRQ affinity (optional)

xhci (USB audio) on the BCM2711 **cannot be moved** — the BRCM-PCI-MSI
controller does not support set_affinity, writes return EPERM. So instead
we move everything else off CPU0, leaving xhci its sole tenant:

```bash
sudo tee /etc/systemd/system/irq-affinity.service > /dev/null <<'EOF'
[Unit]
Description=IRQ affinity: eth0 to CPU1 (xhci fixed on CPU0 by platform)
After=multi-user.target

[Service]
Type=oneshot
ExecStart=/bin/bash -c 'for irq in $(grep eth0 /proc/interrupts | cut -d: -f1); do echo 1 > /proc/irq/$irq/smp_affinity_list; done'
RemainAfterExit=yes

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl enable --now irq-affinity
grep eth0 /proc/interrupts     # counters should now grow in the CPU1 column
```

---

## 4. Software installation

```bash
# Raspotify (librespot)
curl -sL https://dtcooper.github.io/raspotify/install.sh | sh

# SoX
sudo apt install -y sox

# building pcmrelay
sudo apt install -y build-essential
make && sudo make install          # -> /usr/local/bin/pcmrelay
```

The deployed binary is actually the **static aarch64 cross-build** (`make
cross` on the workstation, then `scp`) — it does not care which Debian
release the Pi runs. Building natively on the Pi works equally well.

Find your card's name and make sure it accepts the target format:

```bash
aplay -l
aplay -D hw:CARD=AUDIO,DEV=0 --dump-hw-params /dev/zero   # with the player stopped
```

A user for the DSP services:

```bash
sudo useradd -r -s /usr/sbin/nologin -G audio spotsox
```

---

## 5. pcmrelay

**Why it exists.** librespot in pipe mode stops writing to the fifo for
~0.6 s on a track switch (Next). Consequences: (1) ALSA under-runs and
ragged edges; (2) sox reads blocking until a full block — the unfinished
remainder of the old track gets stuck in its buffer and plays out **after**
the pause ("old track → silence → a scrap of the old one → new track");
(3) on pause librespot may close the fifo, and sox gets EOF and dies.

pcmrelay sits between them and holds one invariant: **a reader of OUT
consuming at or below the nominal rate never blocks on read**. Source gaps
are filled with silence; the OUT fifo is enlarged to 256 KiB (≈1.49 s at
44.1/S16/stereo) and serves as the reserve; whenever it dips below the
watermark (128 KiB) it is topped back up to full with silence. IN is
opened O_RDWR — the writer may come and go, EOF never happens.

```bash
sudo tee /etc/systemd/system/pcmrelay.service > /dev/null <<'EOF'
[Unit]
Description=pcmrelay (gap-filling PCM relay: librespot -> SoX)
# Ordering is cosmetic: O_RDWR fifo handling makes any start order safe.
Before=spotsox.service raspotify.service

[Service]
User=spotsox
Group=audio
# mkfifo(0660) in C is masked by umask; keep group write for raspotify.
UMask=0007
# Shared with spotsox.service; Preserve avoids cleanup races between the two.
RuntimeDirectory=spotpipe
RuntimeDirectoryPreserve=yes
ExecStart=/usr/local/bin/pcmrelay \
    -i /run/spotpipe/fifo \
    -o /run/spotpipe/out \
    -r 44100 -c 2 -P 262144 -R 0
Restart=always
RestartSec=1
CPUSchedulingPolicy=fifo
CPUSchedulingPriority=44
CPUAffinity=3

[Install]
WantedBy=multi-user.target
EOF
```

Also in [contrib/pcmrelay.service](contrib/pcmrelay.service).

Notes on the values:

- **`-i /run/spotpipe/fifo`** — the relay takes over the path librespot
  already writes to (`LIBRESPOT_DEVICE`, §7); sox is the one that moves,
  to `/run/spotpipe/out`. The two names must agree in three places: this
  unit, `/etc/raspotify/conf`, and the sox command line.
- **`-R 0`** — no edge ramps, i.e. bit-perfect passthrough. This is what
  runs here: the fade in/out is a de-clicking nicety, and with `-P 262144`
  the reserve is deep enough that the seams land in silence anyway. Use
  `-R 8` if you do hear steps at the gap edges.
- **CPU 3, priority 44** — one core below sox (CPU 2, priority 45), so the
  consumer always preempts the producer, and neither shares a core with
  xhci on CPU 0 or eth0 on CPU 1 (§3.2).
- **`UMask=0007`** — the fifos are created 0660 through the umask, which
  is what lets a non-root librespot reach IN via the `audio` group. Keep
  it: current raspotify happens to run librespot as root (§9), but that
  is its packaging decision, not a guarantee.

Telemetry:

```bash
sudo kill -USR1 $(systemctl show -p MainPID --value pcmrelay)
journalctl -u pcmrelay -n 2 --no-pager
# ... in=... data=... silence=... refills=... gaps=... gap_max=... min_level=...
```

`min_level` is the lowest observed OUT fill level: the invariant's
measured safety margin.

---

## 6. SoX

```bash
The filter arguments live in a separate file, so that switching phase /
bandwidth / target rate is one edit plus a restart, with the alternatives
parked as comments:

```bash
sudo tee /etc/default/spotsox > /dev/null <<'EOF'
# rate args: phase (-L/-M/-I), bandwidth (-b 74..99.7), target rate
# see README for the theory
SOX_RATE_ARGS="-v -L -b 99.7 705600"
#SOX_RATE_ARGS="-v -M -b 99.0 705600"
#SOX_RATE_ARGS="-v -I -b 99.5 705600"
EOF
```

**The quoting is not optional** — see §9. A value with spaces and no
quotes silently becomes empty, and sox then starts with a bare `rate` and
no target, which fails in a way that does not obviously point back here.

```bash
sudo tee /etc/systemd/system/spotsox.service > /dev/null <<'EOF'
[Unit]
Description=SoX upsampler (librespot pipe -> SU-1)
Before=raspotify.service

[Service]
User=spotsox
Group=audio
EnvironmentFile=/etc/default/spotsox
RuntimeDirectory=spotpipe
RuntimeDirectoryPreserve=yes
CPUSchedulingPolicy=fifo
CPUSchedulingPriority=45
CPUAffinity=2
ExecStartPre=/bin/sh -c 'test -p /run/spotpipe/out || mkfifo -m 660 /run/spotpipe/out'
ExecStart=/bin/sh -c 'exec sox -q --input-buffer 16384 --buffer 65536 -t raw -r 44100 -b 16 -c 2 -e signed -L /run/spotpipe/out -t alsa hw:CARD=AUDIO,DEV=0 rate $SOX_RATE_ARGS'
Restart=always
RestartSec=1

[Install]
WantedBy=multi-user.target
EOF
```

Also in [contrib/spotsox.service](contrib/spotsox.service) and
[contrib/default-spotsox](contrib/default-spotsox).

Notes on the values:

- **`sh -c` + `exec`** is what makes `$SOX_RATE_ARGS` split into separate
  words at all — systemd does not word-split variables inside `ExecStart`.
  `exec` keeps the pid, so `Restart=` still tracks sox itself and
  `/proc/PID/cmdline` still shows the real arguments.
- **`ExecStartPre` creating OUT** is belt-and-braces: pcmrelay creates
  both fifos itself, but this makes spotsox independent of start order.
- **`--input-buffer 16384`** (≈93 ms at 44.1/S16/stereo). Smaller than
  the earlier 32768/65536 — sox slurps input in gulps, and a smaller gulp
  means a shorter minimum reaction to whatever pcmrelay just wrote. The
  65536 variant is parked as a comment in the deployed unit.
- **No `Requires=pcmrelay.service`** — deliberately. pcmrelay opens both
  fifos `O_RDWR`, so no component can EOF another one, and every ordering
  edge here is cosmetic.

### About the filter

`rate -v -L -b 99.7 705600`: `-v` — very high quality; `-b` — bandwidth
as % of Nyquist; `-L/-I/-M` — phase (linear / intermediate / minimum).

Measured thresholds on an RPi4 @1500 MHz for x16 (44.1 → 705.6):

| Phase | Highest `-b` that still keeps up with real time |
|---|---|
| `-L` linear | 99.7 |
| `-I` intermediate | 99.5 |
| `-M` minimum | 99.0 |

Above the threshold sox cannot keep up: it consumes input at roughly 13%
of nominal, ALSA runs dry, there is effectively no sound. The reason:
non-linear phase requires rebuilding the kernel through a Hilbert
transform, and the cost grows non-linearly in the last fractions of a
percent of bandwidth.

If you run out of CPU (check `top -p $(pgrep -x sox)`, expect ~15–20%):
drop the target to 352800 — four times cheaper.

---

## 7. Raspotify

`/etc/raspotify/conf` — the lines that matter (edit them **in place**, do
not prepend copies at the top of the file: with duplicate keys the last
occurrence wins):

```bash
LIBRESPOT_NAME="Rega"                     # the name in Spotify Connect
LIBRESPOT_BITRATE=320
LIBRESPOT_BACKEND=pipe
LIBRESPOT_DEVICE=/run/spotpipe/fifo      # must match pcmrelay -i
LIBRESPOT_FORMAT=S16
LIBRESPOT_VOLUME_CTRL=fixed
LIBRESPOT_INITIAL_VOLUME=100
LIBRESPOT_DISABLE_AUDIO_CACHE=
LIBRESPOT_DISABLE_CREDENTIAL_CACHE=
LIBRESPOT_QUIET=
#TMPDIR=/tmp                              # keep commented: track goes to tmpfs, not the SD
```

The `S16` format must match `-b 16` in the sox command line. No login
needed: the device is discovered via zeroconf and the Spotify client
brings the token.

Access to the fifo directory through raspotify's sandbox:

```bash
sudo systemctl edit raspotify
```

```ini
[Unit]
Requires=spotsox.service
After=spotsox.service

[Service]
ReadWritePaths=/run/spotpipe
```

`ReadWritePaths` is the load-bearing line: the stock unit ships
`ProtectSystem=strict`, so without it librespot cannot open the fifo no
matter who owns it. The `Requires=spotsox.service` edge pulls the whole
chain up when Spotify Connect wakes the player.

---

## 8. Start and verify

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now pcmrelay spotsox
sudo systemctl restart raspotify
systemctl status pcmrelay spotsox raspotify     # all active
```

The device appears in Spotify Connect. Start a track and check:

```bash
cat /proc/asound/AUDIO/pcm0p/sub0/hw_params
top -p $(pgrep -x sox)                          # ~15–20% of one core
journalctl -u spotsox -f                        # silence = no under-runs
```

What a healthy chain looks like here:

```
access: RW_INTERLEAVED
format: S32_LE
channels: 2
rate: 705600 (705600/1)
period_size: 8192
buffer_size: 65536
```

Check that the three processes really landed on the cores you assigned —
`CPUAffinity` is silently ignored if the unit failed to apply it:

```bash
ps -o user,pid,psr,pri,comm -p $(pgrep -x librespot) $(pgrep -x sox) $(pgrep -x pcmrelay)
# sox on psr 2, pcmrelay on psr 3
```

Track switching should be seamless: the old track plays out the reserve
and gives way to the new one with no pauses and no clicks.

---

## 9. Rakes I have stepped on

- **`ps -o args=` truncates the command line to the terminal width.** An
  hour of debugging "the filter doesn't work" chased a ghost: the
  arguments were there, they just weren't shown. Use
  `tr '\0' ' ' < /proc/$(pgrep -x sox)/cmdline`.
- **`EnvironmentFile` is not a shell script.** Values with spaces need
  quotes, and quotes/apostrophes **inside comments** break the file's
  parsing — the variable silently becomes empty and the service starts
  with a truncated command line. Worse, systemd does **not** word-split a
  variable used in `ExecStart`, so `rate $SOX_RATE_ARGS` arrives as one
  giant argv entry; that is the reason spotsox goes through
  `/bin/sh -c 'exec sox … '` (§6). If you do not need runtime-switchable
  arguments, skip the whole mechanism and write them into `ExecStart`
  literally, as pcmrelay does.
- **Duplicate keys in `/etc/raspotify/conf`:** the last occurrence wins.
  Prepending "your" lines at the top does not override the defaults below.
- **`PrivateTmp=yes` in raspotify:** its `/tmp` is private — files written
  by onevent scripts disappear into it. Use `/run/spotpipe`.
- **Do not assume who librespot runs as.** Older raspotify used
  `DynamicUser=yes` — no permanent user in the system, fifo access solved
  with the `audio` group plus `UMask=0007`. 0.48.2 ships `DynamicUser=no`
  and librespot runs as **root**, which papers over any permission
  mistake. Check with `ps -o user= -p $(pgrep -x librespot)` before
  concluding that your permissions are correct — they may simply not be
  being tested.
- **The governor via cmdline.txt does not work** on RPi OS (see §3.1).
- **`-G` (guard) is a global sox option, not an option of the `rate`
  effect:** it belongs before `-t raw`; inside `rate` it triggers a usage
  error and a crash.
- **`min_level=0` right after a pcmrelay restart is not a starvation.**
  The relay samples `FIONREAD(OUT)` once per loop, and the very first
  sample happens before it has written anything — on a cold start the
  pipe is legitimately empty. The number only becomes meaningful once
  music has been playing for a while; if pcmrelay is restarted *under* a
  running sox, the pipe survives and the first sample is already non-zero.

---

## 10. What this gives you — and what it does not

**Gives:** a continuous bit-perfect chain with no under-runs, seamless
track switching, resilience to player pauses/reconnects, your choice of
interpolation filter (SoX instead of the DAC's built-in one), measurable
telemetry of the seams.

**Does not give:** upsampling adds no information to a 44.1/16 source;
the differences between filters and ratios sit below the threshold of
audibility and, as a rule, do not survive blind testing. The only things
that were genuinely audible were the defects that got fixed: the SD card,
the network, the under-runs, the seams on track switching. If you want to
test yourself — switch variants blind, level-matched, and keep score.
