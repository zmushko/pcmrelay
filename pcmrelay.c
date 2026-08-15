/*
 * pcmrelay v1 — gap-filling PCM relay for pipe audio chains.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Andrey Zmushko
 *
 * Invariant: a reader of OUT consuming at or below the nominal stream
 * rate NEVER blocks on read(). Never.
 * (Precondition: this process gets CPU at least once per (P-W)/rate.)
 *
 * Design mantra (Postel): be liberal in what you accept — IN may burst,
 * stall, close, reopen, jitter, no assumptions are made about it; be
 * strict in what you emit — OUT is a continuous, frame-aligned stream
 * whose fill level is actively supervised.
 *
 * v1 design (level-driven, no clocks):
 *   - The OUT fifo itself is the reserve. Its size is set to P via
 *     F_SETPIPE_SZ; the kernel then guarantees non-blocking reads as
 *     long as the pipe is non-empty — the strongest "never" available.
 *   - Main loop is a single poll(IN, tick):
 *       data    -> [fade-in if silence was emitted] -> write OUT
 *       timeout -> if FIONREAD(OUT) < W: [fade-out holdback] ->
 *                  top OUT up to full P with silence
 *     Decisions are made on BYTES (levels), time is only the period
 *     of supervision; the watermark gap (P-W) absorbs any supervision
 *     latency. "Decide by bytes, observe by clock, insure observation
 *     with reserve."
 *   - No grace timers, no deadlines, no gap state machine: source
 *     jitter shorter than W/rate is absorbed by the reserve without
 *     a single silence sample entering the stream.
 *   - IN is opened O_RDWR: we hold our own write end, so the writer
 *     may come and go without ever producing EOF. OUT is O_RDWR too:
 *     opening needs no reader, a reader restart causes no EPIPE.
 *   - Holdback of the last --ramp ms of data allows a fade-out before
 *     silence; the first samples after silence get a fade-in. With
 *     --ramp 0 the relay is bit-perfect passthrough.
 *
 * Format: S16_LE interleaved (v0/v1). Rate/channels configurable.
 * Stats: kill -USR1 <pid> dumps counters to stderr (=> journald).
 *
 * Build: gcc -std=c11 -Wall -Wextra -Werror -O2 -o pcmrelay pcmrelay.c
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stats_req = 0;
static volatile sig_atomic_t g_stop = 0;

static void on_usr1(int sig) { (void)sig; g_stats_req = 1; }
static void on_term(int sig) { (void)sig; g_stop = 1; }

struct stats {
    uint64_t bytes_in;      /* raw bytes read from IN */
    uint64_t data_out;      /* payload bytes written to OUT */
    uint64_t zero_out;      /* silence bytes written to OUT */
    uint64_t refills;       /* silence top-up operations */
    uint64_t gaps;          /* data->silence transitions */
    uint64_t gap_ms_total;  /* total time silence was being emitted */
    uint64_t gap_ms_max;    /* longest such episode */
    int64_t  min_level;     /* lowest OUT fill level observed */
    int64_t  start_ms;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int write_full(int fd, const uint8_t *buf, size_t len)
{
    while (len > 0) {
        ssize_t w = write(fd, buf, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        buf += w;
        len -= (size_t)w;
    }
    return 0;
}

static int64_t out_level(int fd)
{
    int n = 0;
    if (ioctl(fd, FIONREAD, &n) < 0) return -1;
    return n;
}

/* Linear fade over `frames` frames of interleaved S16.
 * dir=+1 fade-in, dir=-1 fade-out. */
static void fade_s16(int16_t *smp, int frames, int channels, int dir)
{
    if (frames <= 0) return;
    for (int f = 0; f < frames; f++) {
        int32_t num = (dir > 0) ? f : (frames - 1 - f);
        for (int c = 0; c < channels; c++) {
            int32_t v = smp[f * channels + c];
            smp[f * channels + c] = (int16_t)(v * num / frames);
        }
    }
}

static void dump_stats(const struct stats *st, int64_t pipe_sz, int64_t wmark)
{
    int64_t up = now_ms() - st->start_ms;
    fprintf(stderr,
        "pcmrelay stats: uptime=%lld.%03llds P=%lld W=%lld "
        "in=%llu B data=%llu B silence=%llu B refills=%llu "
        "gaps=%llu gap_total=%llu ms gap_max=%llu ms min_level=%lld B\n",
        (long long)(up / 1000), (long long)(up % 1000),
        (long long)pipe_sz, (long long)wmark,
        (unsigned long long)st->bytes_in,
        (unsigned long long)st->data_out,
        (unsigned long long)st->zero_out,
        (unsigned long long)st->refills,
        (unsigned long long)st->gaps,
        (unsigned long long)st->gap_ms_total,
        (unsigned long long)st->gap_ms_max,
        (long long)(st->min_level == INT64_MAX ? -1 : st->min_level));
}

static void usage(const char *argv0)
{
    fprintf(stderr,
        "usage: %s -i IN_FIFO -o OUT_FIFO [options]\n"
        "  -r RATE   sample rate, Hz               (default 44100)\n"
        "  -c CH     channels                      (default 2)\n"
        "  -P BYTES  OUT fifo size = reserve       (default 262144)\n"
        "  -W BYTES  low watermark                 (default P/2)\n"
        "  -t MS     supervision period; must be   (default 100)\n"
        "            well below W/rate\n"
        "  -R MS     edge ramp, 0 = bit-perfect    (default 8)\n"
        "Format: S16_LE interleaved.\n", argv0);
}

int main(int argc, char **argv)
{
    const char *in_path = NULL, *out_path = NULL;
    int rate = 44100, channels = 2;
    int tick_ms = 100, ramp_ms = 8;
    int64_t opt_P = 262144, opt_W = -1;

    int opt;
    while ((opt = getopt(argc, argv, "i:o:r:c:P:W:t:R:h")) != -1) {
        switch (opt) {
        case 'i': in_path  = optarg; break;
        case 'o': out_path = optarg; break;
        case 'r': rate = atoi(optarg); break;
        case 'c': channels = atoi(optarg); break;
        case 'P': opt_P = atoll(optarg); break;
        case 'W': opt_W = atoll(optarg); break;
        case 't': tick_ms = atoi(optarg); break;
        case 'R': ramp_ms = atoi(optarg); break;
        default: usage(argv[0]); return 2;
        }
    }
    if (!in_path || !out_path || rate <= 0 || channels <= 0 ||
        tick_ms <= 0 || ramp_ms < 0 || opt_P <= 0) {
        usage(argv[0]);
        return 2;
    }

    const int frame_bytes = 2 * channels;              /* S16 */
    const int hold_max = rate * ramp_ms / 1000;        /* frames held back */

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {0};
    sa.sa_handler = on_usr1; sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = on_term; sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (mkfifo(in_path, 0660) < 0 && errno != EEXIST) {
        perror("mkfifo IN"); return 1;
    }
    if (mkfifo(out_path, 0660) < 0 && errno != EEXIST) {
        perror("mkfifo OUT"); return 1;
    }

    int in_fd = open(in_path, O_RDWR | O_NONBLOCK);
    if (in_fd < 0) { perror("open IN"); return 1; }
    int out_fd = open(out_path, O_RDWR);
    if (out_fd < 0) { perror("open OUT"); return 1; }

    /* The reserve IS the pipe: ask the kernel for P, take what it gives. */
    int64_t pipe_sz = fcntl(out_fd, F_SETPIPE_SZ, (int)opt_P);
    if (pipe_sz < 0) {
        pipe_sz = fcntl(out_fd, F_GETPIPE_SZ);
        if (pipe_sz < 0) pipe_sz = 65536;
        fprintf(stderr, "pcmrelay: F_SETPIPE_SZ(%lld) failed: %s; "
                "using current size %lld\n",
                (long long)opt_P, strerror(errno), (long long)pipe_sz);
    }
    int64_t wmark = (opt_W > 0) ? opt_W : pipe_sz / 2;
    if (wmark >= pipe_sz) {
        fprintf(stderr, "pcmrelay: W (%lld) must be below P (%lld)\n",
                (long long)wmark, (long long)pipe_sz);
        return 2;
    }

    const size_t ZCHUNK = 32768;
    uint8_t *zeros = calloc(1, ZCHUNK);
    uint8_t *rbuf  = malloc(65536 + frame_bytes);      /* + carry room */
    uint8_t *hold  = malloc((size_t)(hold_max > 0 ? hold_max : 1) * frame_bytes);
    if (!zeros || !rbuf || !hold) { fprintf(stderr, "oom\n"); return 1; }

    int hold_frames = 0;
    size_t carry = 0;               /* partial frame bytes carried over */
    int silence_active = 0;         /* silence has been emitted, fade-in due */
    int64_t gap_start = 0;
    struct stats st = {0};
    st.start_ms = now_ms();
    st.min_level = INT64_MAX;

    fprintf(stderr, "pcmrelay: %s -> %s, %d Hz, %d ch, P=%lld B, W=%lld B, "
            "tick=%d ms, ramp=%d ms (%d frames)\n",
            in_path, out_path, rate, channels,
            (long long)pipe_sz, (long long)wmark,
            tick_ms, ramp_ms, hold_max);

    while (!g_stop) {
        if (g_stats_req) { dump_stats(&st, pipe_sz, wmark); g_stats_req = 0; }

        struct pollfd p = { .fd = in_fd, .events = POLLIN };
        int pr = poll(&p, 1, tick_ms);

        int64_t lvl = out_level(out_fd);
        if (lvl >= 0 && lvl < st.min_level) st.min_level = lvl;

        if (pr > 0 && (p.revents & POLLIN)) {
            ssize_t n = read(in_fd, rbuf + carry, 65536);
            if (n <= 0) continue;                  /* EAGAIN/EINTR */
            st.bytes_in += (uint64_t)n;

            size_t avail = carry + (size_t)n;
            size_t usable = avail - (avail % (size_t)frame_bytes);
            int frames = (int)(usable / (size_t)frame_bytes);

            if (frames > 0) {
                if (silence_active) {
                    /* silence episode ends: account, fade the data in */
                    int64_t glen = now_ms() - gap_start;
                    st.gap_ms_total += (uint64_t)glen;
                    if ((uint64_t)glen > st.gap_ms_max)
                        st.gap_ms_max = (uint64_t)glen;
                    int fin = frames < hold_max ? frames : hold_max;
                    fade_s16((int16_t *)rbuf, fin, channels, +1);
                    silence_active = 0;
                }

                /* Holdback: keep the LAST hold_max frames unwritten. */
                int total = hold_frames + frames;
                if (total > hold_max) {
                    int to_write = total - hold_max;
                    int from_hold = hold_frames < to_write
                                  ? hold_frames : to_write;
                    if (from_hold > 0) {
                        if (write_full(out_fd, hold,
                                (size_t)from_hold * frame_bytes) < 0) {
                            perror("write OUT"); return 1;
                        }
                        st.data_out += (uint64_t)from_hold * frame_bytes;
                        hold_frames -= from_hold;
                        if (hold_frames > 0)
                            memmove(hold, hold + from_hold * frame_bytes,
                                    (size_t)hold_frames * frame_bytes);
                    }
                    int from_new = to_write - from_hold;
                    if (from_new > 0) {
                        if (write_full(out_fd, rbuf,
                                (size_t)from_new * frame_bytes) < 0) {
                            perror("write OUT"); return 1;
                        }
                        st.data_out += (uint64_t)from_new * frame_bytes;
                    }
                    int tail = frames - from_new;
                    if (tail > 0) {
                        memcpy(hold + (size_t)hold_frames * frame_bytes,
                               rbuf + (size_t)from_new * frame_bytes,
                               (size_t)tail * frame_bytes);
                        hold_frames += tail;
                    }
                } else {
                    memcpy(hold + (size_t)hold_frames * frame_bytes,
                           rbuf, usable);
                    hold_frames = total;
                }
            }

            carry = avail - usable;
            if (carry > 0)
                memmove(rbuf, rbuf + usable, carry);
            continue;
        }

        /* Supervision tick: source silent right now. Bytes decide. */
        if (pr == 0 && lvl >= 0 && lvl < wmark) {
            if (!silence_active) {
                /* data -> silence transition: flush holdback faded out */
                if (hold_frames > 0) {
                    fade_s16((int16_t *)hold, hold_frames, channels, -1);
                    if (write_full(out_fd, hold,
                            (size_t)hold_frames * frame_bytes) < 0) {
                        perror("write OUT"); return 1;
                    }
                    st.data_out += (uint64_t)hold_frames * frame_bytes;
                    hold_frames = 0;
                    lvl = out_level(out_fd);   /* holdback raised the level */
                    if (lvl < 0) lvl = wmark;  /* be safe, skip this fill */
                }
                silence_active = 1;
                gap_start = now_ms();
                st.gaps++;
            }
            /* Top up to full P, frame-aligned. Concurrent reads only
             * lower the level, so this write cannot block indefinitely. */
            int64_t fill = pipe_sz - lvl;
            fill -= fill % frame_bytes;
            while (fill > 0) {
                size_t chunk = fill > (int64_t)ZCHUNK ? ZCHUNK : (size_t)fill;
                if (write_full(out_fd, zeros, chunk) < 0) {
                    perror("write OUT"); return 1;
                }
                st.zero_out += chunk;
                fill -= (int64_t)chunk;
            }
            st.refills++;
        }
    }

    dump_stats(&st, pipe_sz, wmark);
    close(in_fd);
    close(out_fd);
    free(zeros); free(rbuf); free(hold);
    return 0;
}
