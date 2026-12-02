/* USB-MIDI device input (v1.1 P5): a background reader for Linux usbfs.
 *
 * The device kernel has no snd-usb-audio, so a MIDI interface never becomes
 * an ALSA rawmidi node.  This module does what tools/device/usbmidi_probe.py
 * proved on hardware: scan /sys/bus/usb/devices for a MIDI streaming
 * interface (generic class 01 or Roland vendor class - both carry sub 03),
 * claim it with USBDEVFS_CLAIMINTERFACE and drain its bulk IN endpoint from
 * the moment the device enumerates.  A master whose IN pipe nobody drains
 * fills its buffer and gives up (confirmed on the T-8), so the reader polls
 * for the device and attaches within a fraction of a second.
 *
 * Expanded MIDI bytes feed the P4 MidiClock; the engine consumes it in
 * external-clock mode.  On non-Linux builds the reader is a clean no-op and
 * the app stays on its internal clock.
 */
#ifndef RG808_USBMIDI_H
#define RG808_USBMIDI_H

#include "midi.h"

/* ---- portable pure parts (covered by --test-usbmidi) ---- */

#define USBMIDI_MAX_IF 16
#define USBMIDI_MAX_EP 6

typedef struct UsbMidiEp {
    unsigned char addr;         /* endpoint address, direction in bit 7 */
    unsigned char attr;         /* transfer type: 1 iso, 2 bulk, 3 interrupt */
    int maxpkt;
} UsbMidiEp;

typedef struct UsbMidiIface {
    unsigned char num, alt;
    unsigned char cls, sub;     /* MIDI streaming shows up as sub 0x03 */
    int nep;
    UsbMidiEp eps[USBMIDI_MAX_EP];
} UsbMidiIface;

/* Parse a raw configuration descriptor (sysfs `descriptors`).  Returns the
 * number of interface altsettings written to `out` (<= cap). */
int usbmidi_parse_config(const unsigned char *blob, int len,
                         UsbMidiIface *out, int cap);

/* Pick the best MIDI streaming interface: sub 0x03 with an IN endpoint,
 * bulk preferred over interrupt, alt 0 preferred over others.  Returns the
 * interface index into `ifs` (or -1); the endpoint details come back through
 * the out parameters. */
int usbmidi_pick(const UsbMidiIface *ifs, int n,
                 int *alt, int *ep, int *maxpkt);

/* OUT endpoint of the interface index `usbmidi_pick()` returned (master
 * mode, spec v1.2 FR3).  Bulk preferred over interrupt.  Returns 0 on
 * success, -1 when that interface has no usable OUT endpoint. */
int usbmidi_pick_out(const UsbMidiIface *ifs, int n, int idx,
                     int *ep, int *maxpkt);

/* Build one 4-byte USB-MIDI event packet (cable 0) for the master-mode wire:
 * F8/FA/FB/FC -> CIN 0xF single-byte packets, F2 -> CIN 0x3 with its lo/hi
 * data bytes, unused payload bytes zero-filled.  Returns 0, or -1 for an
 * unsupported status. */
int usbmidi_build_event(unsigned char status, unsigned char d1,
                        unsigned char d2, unsigned char out[4]);

/* ---- master-mode emitter (P1, spec v1.2 FR1/FR2) ----
 *
 * Emits timing clocks at 24 per quarter from the engine's tempo plus
 * START/STOP on the transport edges.  Cadence is scheduled on the wall
 * clock in engine-frame units: the interval for each clock is derived from
 * the tempo at that clock (a mid-play tempo change applies from the next
 * clock - no catch-up burst), anchored at the frame playback started, so
 * clocks stay aligned with the engine's own step grid by construction.  A
 * Bresenham residue keeps the frame cadence exact for fractional
 * frames-per-clock (918.75 at 120 BPM / 44100 Hz).  The usbfs sink arrives
 * in P2; the headless tests drive step() directly through a recorder. */

/* Packet sink: the usbfs writer (P2) or a test recorder.  Returns 0 when
 * the packet went out. */
typedef int (*UsbMidiEmit)(void *ud, const unsigned char pkt[4]);

typedef struct UsbMidiOut {
    /* transport view, wired by the app (P3): */
    const volatile int *playing;        /* engine transport (song end clears it) */
    const volatile int *bpm_x100;       /* engine tempo, bpm * 100 */
    const unsigned long long *now;      /* engine total_pos (P2 phase work) */
    long long rate;                     /* audio frames per second */
    int enabled;                        /* MIDI OUT: MASTER switch (P3) */
    UsbMidiEmit emit;                   /* packet sink */
    void *ud;
    /* emitter state */
    int armed;                          /* START sent, clocks flowing */
    long long start_frame;              /* engine frame playback started */
    long long wall_start_us;            /* wall time (us) playback started */
    long long next_frame;               /* engine frame of the next clock */
    long long wall_next_us;             /* wall time (us) of the next clock */
    long long acc_num;                  /* Bresenham residue, frame units */
    long long last_interval_us;         /* wall length of the last interval */
    long long phase_frames;             /* engine-vs-schedule diagnostic (P2) */
    /* diagnostics (spec 5): what we put on the wire */
    unsigned long long stat_clock, stat_start, stat_stop;
} UsbMidiOut;

void usbmidi_out_init(UsbMidiOut *o, long long rate, UsbMidiEmit emit,
                      void *ud);

/* One poll of the transport + schedule.  `now_frame` is the engine's frame
 * clock, `wall_us` a monotonic wall clock in microseconds.  Returns the
 * number of packets emitted (0..2). */
int usbmidi_out_step(UsbMidiOut *o, unsigned long long now_frame,
                     long long wall_us);

/* Expand 4-byte USB-MIDI event packets into one MIDI byte stream.  Returns
 * the number of MIDI bytes written (<= cap). */
int usbmidi_expand(const unsigned char *pkt, int len,
                   unsigned char *out, int cap);

/* ---- background reader ---- */

typedef struct UsbMidi {
    MidiClock *midi;                /* byte stream target */
    const unsigned long long *now;  /* frame clock source (engine total_pos) */
    volatile int attached;          /* device claimed and being drained */
    volatile int stop;              /* set by usbmidi_stop() */
    char node[48];                  /* current /dev/bus/usb/BBB/DDD, "" = none */
    void *thread;                   /* pthread_t on Linux */
    int started;
    /* master-mode write path (P2).  The device fd is shared with the reader:
     * access fd/gen/ep_out only under out_lock (the coordination scheme is
     * the one designed in P0, below).  `out` is owned by the emitter thread
     * (its step() is called from nowhere else while running). */
    void *out_lock;                 /* pthread_mutex_t* on Linux (heap) */
    volatile int fd;                /* shared device fd, < 0 = detached */
    volatile unsigned gen;          /* bumped on every (re)attach */
    volatile int ep_out, out_maxpkt;/* OUT endpoint of the claimed interface */
    void *out_thread;               /* pthread_t on Linux */
    UsbMidiOut out;                 /* emitter state (P1) */
} UsbMidi;

/* Start the reader thread. `now` is the engine's sample position, used to
 * timestamp incoming events on the engine's clock. */
int usbmidi_start(UsbMidi *u, MidiClock *midi, const unsigned long long *now);

/* Stop the thread, release the interface, close the device. */
void usbmidi_stop(UsbMidi *u);

/* 1 while a device is claimed and being drained. */
int usbmidi_attached(const UsbMidi *u);

/* ---- master-mode write path (P2, USB-MIDI OUT spec v1.2) ----
 *
 * One device fd is shared by two threads - the reader (blocking bulk IN
 * reads) and the master emitter (bulk OUT writes).  usbfs allows concurrent
 * transfers on different endpoints of one claimed interface, but the reader
 * closes the fd the moment a read says the device is gone, and a close while
 * the emitter sits inside USBDEVFS_BULK is undefined.  Coordination, as
 * designed in P0 and implemented here:
 *
 * - `out_lock` guards fd / gen / ep_out / out_maxpkt.
 * - The reader stores the fd and bumps the generation when it (re)attaches;
 *   on device-gone it clears the slot under the mutex BEFORE close(), so a
 *   write in flight finishes on the still-open fd and the next write sees
 *   fd < 0 and skips.
 * - The emitter re-reads (fd, ep) under the mutex before each write; a
 *   generation change or fd < 0 means detached: idle (no clocks) until the
 *   reader attaches again, which also covers replug resume.
 * - usbmidi_stop() sets `stop`, then joins the emitter BEFORE the reader, so
 *   no thread touches the fd after close.
 *
 * Failure handling (FR3): a hard write error (ENODEV/EPIPE/...) is not
 * handled by the emitter at all - the emitter just skips the packet, and the
 * reader's own next read (<= 200 ms) hits the same dead device and rescans.
 * A transient write failure retries once for FA/FC; clocks are skipped (the
 * slave's smoothing tolerates a missing clock).
 */

#endif
