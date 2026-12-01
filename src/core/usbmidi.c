#include "usbmidi.h"

#include <stdio.h>
#include <string.h>

/* ---------------------------------------------------------- descriptors */

int usbmidi_parse_config(const unsigned char *blob, int len,
                         UsbMidiIface *out, int cap)
{
    int n = 0, i = 0;
    while (i + 2 <= len) {
        int blen = blob[i];
        int btype = blob[i + 1];
        if (blen < 2 || i + blen > len) break;
        if (btype == 4 && blen >= 9) {                  /* INTERFACE */
            if (n < cap) {
                UsbMidiIface *f = &out[n];
                memset(f, 0, sizeof *f);
                f->num = blob[i + 2];
                f->alt = blob[i + 3];
                f->nep = blob[i + 4];
                f->cls = blob[i + 5];
                f->sub = blob[i + 6];
                if (f->nep > USBMIDI_MAX_EP) f->nep = USBMIDI_MAX_EP;
                n++;
            }
        } else if (btype == 5 && blen >= 7 && n > 0) {  /* ENDPOINT */
            UsbMidiIface *f = &out[n - 1];
            for (int k = 0; k < f->nep && k < USBMIDI_MAX_EP; k++) {
                if (f->eps[k].addr == 0) {
                    f->eps[k].addr = blob[i + 2];
                    f->eps[k].attr = blob[i + 3];
                    f->eps[k].maxpkt = blob[i + 4] | (blob[i + 5] << 8);
                    break;
                }
            }
        }
        i += blen;
    }
    return n;
}

static int ep_is_in(const UsbMidiEp *ep)
{
    return (ep->addr & 0x80) && ((ep->attr & 3) == 2 || (ep->attr & 3) == 3);
}

int usbmidi_pick(const UsbMidiIface *ifs, int n,
                 int *alt, int *ep, int *maxpkt)
{
    int best = -1, best_alt = 0, best_ep = 0, best_mp = 0, best_bulk = 0;
    for (int i = 0; i < n; i++) {
        if (ifs[i].sub != 3) continue;
        for (int k = 0; k < ifs[i].nep && k < USBMIDI_MAX_EP; k++) {
            const UsbMidiEp *e = &ifs[i].eps[k];
            if (!e->maxpkt || !ep_is_in(e)) continue;
            int bulk = ((e->attr & 3) == 2);
            int pref = (bulk ? 2 : 1) - (ifs[i].alt == 0 ? 0 : 1);
            int cur = best < 0 ? -99
                               : (best_bulk ? 2 : 1) - (best_alt == 0 ? 0 : 1);
            if (best < 0 || pref > cur) {
                best = i;
                best_alt = ifs[i].alt;
                best_ep = e->addr;
                best_mp = e->maxpkt;
                best_bulk = bulk;
            }
        }
    }
    if (best < 0) return -1;
    *alt = best_alt;
    *ep = best_ep;
    *maxpkt = best_mp;
    return best;
}

/* OUT endpoint of the interface usbmidi_pick() chose (spec v1.2 FR3): the
 * descriptor parse already stores every endpoint, so this only selects the
 * first bulk/interrupt endpoint with the direction bit clear, bulk
 * preferred.  Returns 0 on success, -1 when the interface has no usable OUT
 * endpoint (a device that can only send - master mode is unavailable). */
int usbmidi_pick_out(const UsbMidiIface *ifs, int n, int idx,
                     int *ep, int *maxpkt)
{
    if (idx < 0 || idx >= n) return -1;
    const UsbMidiIface *f = &ifs[idx];
    int best = -1, best_bulk = 0;
    for (int k = 0; k < f->nep && k < USBMIDI_MAX_EP; k++) {
        const UsbMidiEp *e = &f->eps[k];
        if (!e->maxpkt) continue;
        if (e->addr & 0x80) continue;               /* IN endpoint */
        int attr = e->attr & 3;
        if (attr != 2 && attr != 3) continue;       /* bulk or interrupt */
        int bulk = attr == 2;
        if (best < 0 || (bulk && !best_bulk)) {
            best = k;
            best_bulk = bulk;
        }
    }
    if (best < 0) return -1;
    *ep = f->eps[best].addr;
    *maxpkt = f->eps[best].maxpkt;
    return 0;
}

/* USB-MIDI event packet: byte 0 = (cable << 4) | code index, then up to
 * three MIDI bytes.  The payload length follows from the code index. */
static const unsigned char CIN_LEN[16] = {
    0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 1
};

/* Build one 4-byte USB-MIDI event packet (cable 0) for a system real-time
 * or system common status byte - the master-mode wire format (spec v1.2
 * FR3).  F8/FA/FB/FC encode as CIN 0xF (single-byte system real-time,
 * zero-filled); F2 (song position, unit = 16ths) carries its lo/hi data
 * bytes as CIN 0x3.  Returns 0 on success, -1 for an unsupported status. */
int usbmidi_build_event(unsigned char status, unsigned char d1,
                        unsigned char d2, unsigned char out[4])
{
    unsigned char cin;
    switch (status) {
    case 0xF8: case 0xFA: case 0xFB: case 0xFC:
        cin = 0x0F;
        break;
    case 0xF2:
        cin = 0x03;
        break;
    default:
        return -1;                  /* notes/CC out are out of scope for v1 */
    }
    out[0] = cin;                   /* cable 0 << 4 | CIN */
    out[1] = status;
    out[2] = cin == 0x03 ? d1 : 0;  /* zero-fill unused payload bytes */
    out[3] = cin == 0x03 ? d2 : 0;
    return 0;
}

/* -------------------------------------------------- master-mode emitter */

static long long out_bpm_clamp(int bpm_x100)
{
    if (bpm_x100 < 2000) return 2000;       /* 20 BPM: one clock >= 6250 us */
    if (bpm_x100 > 40000) return 40000;     /* 400 BPM */
    return bpm_x100;
}

void usbmidi_out_init(UsbMidiOut *o, long long rate, UsbMidiEmit emit,
                      void *ud)
{
    memset(o, 0, sizeof *o);
    o->rate = rate;
    o->emit = emit;
    o->ud = ud;
}

/* Advance the schedule by one clock: the interval comes from the tempo at
 * this clock (a mid-play tempo change applies from the next clock - no
 * catch-up burst), and a Bresenham residue keeps the frame cadence exact
 * even when frames-per-clock is fractional (918.75 at 120 BPM / 44100). */
static void out_advance(UsbMidiOut *o, int bpm_x100)
{
    int bpm = (int)out_bpm_clamp(bpm_x100);
    o->acc_num += o->rate * 250;            /* frames-per-clock numerator */
    long long interval = o->acc_num / bpm;
    o->acc_num -= interval * bpm;
    o->next_frame += interval;
    o->last_interval_us = interval * 1000000LL / o->rate;
    /* wall deadline derived from the absolute frame delta, so per-clock
     * rounding never accumulates on the wall side either */
    o->wall_next_us = o->wall_start_us +
        (o->next_frame - o->start_frame) * 1000000LL / o->rate;
}

/* One poll of the transport + schedule.  `now_frame` is the engine's frame
 * clock, `wall_us` a monotonic wall clock in microseconds.  Returns the
 * number of packets emitted (0..2).  The app calls this from its own
 * emitter thread (P2); the headless tests drive it directly. */
int usbmidi_out_step(UsbMidiOut *o, unsigned long long now_frame,
                     long long wall_us)
{
    if (!o->emit) return 0;
    if (!o->enabled) {
        if (o->armed) {                     /* master switched off mid-play:
                                               stop the slave cleanly */
            unsigned char pkt[4];
            if (usbmidi_build_event(0xFC, 0, 0, pkt) == 0) o->emit(o->ud, pkt);
            o->stat_stop++;
            o->armed = 0;
        }
        return 0;
    }
    int playing = o->playing ? *o->playing : 0;
    int bpm = o->bpm_x100 ? (int)*o->bpm_x100 : 12000;
    unsigned char pkt[4];
    int emitted = 0;

    if (playing && !o->armed) {
        /* play edge (user play, or the engine restarted for a song):
         * START, then clock 0 right away - the slave fires its first step
         * on the first clock after START.  The schedule anchors here, so
         * clocks stay aligned with the engine's step grid by construction. */
        if (usbmidi_build_event(0xFA, 0, 0, pkt) == 0 && o->emit(o->ud, pkt) == 0)
            o->stat_start++;
        if (usbmidi_build_event(0xF8, 0, 0, pkt) == 0 && o->emit(o->ud, pkt) == 0)
            o->stat_clock++;
        o->armed = 1;
        o->start_frame = (long long)now_frame;
        o->wall_start_us = wall_us;
        o->acc_num = 0;
        o->next_frame = o->start_frame;
        out_advance(o, bpm);
        emitted += 2;
    } else if (!playing && o->armed) {
        /* stop edge (user stop, or a non-looping song ran out): STOP, then
         * silence until the next play */
        if (usbmidi_build_event(0xFC, 0, 0, pkt) == 0 && o->emit(o->ud, pkt) == 0)
            o->stat_stop++;
        o->armed = 0;
        emitted++;
    } else if (o->armed && wall_us >= o->wall_next_us) {
        if (usbmidi_build_event(0xF8, 0, 0, pkt) == 0 && o->emit(o->ud, pkt) == 0)
            o->stat_clock++;
        emitted++;
        if (wall_us - o->wall_next_us > 2 * o->last_interval_us) {
            /* stalled or suspended for more than a couple of clocks:
             * emit the one due clock, then re-anchor instead of bursting */
            o->start_frame = (long long)now_frame;
            o->wall_start_us = wall_us;
            o->acc_num = 0;
            o->next_frame = o->start_frame;
        }
        out_advance(o, bpm);
    }
    /* phase diagnostic for the P2 drift correction: how far the engine has
     * moved past the frame this clock was scheduled for */
    if (o->armed)
        o->phase_frames = (long long)now_frame - o->next_frame;
    return emitted;
}

int usbmidi_expand(const unsigned char *pkt, int len,
                   unsigned char *out, int cap)
{
    int n = 0;
    for (int i = 0; i + 4 <= len; i += 4) {
        int cin = pkt[i] & 0x0F;
        int k = CIN_LEN[cin];
        if (!k) continue;
        for (int j = 0; j < k && n < cap; j++)
            out[n++] = pkt[i + 1 + j];
    }
    return n;
}

/* -------------------------------------------------------- Linux reader */

#ifdef __linux__

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/usbdevice_fs.h>

#define USBMIDI_POLL_MS 150         /* rescan cadence while detached */
#define USBMIDI_READ_MS 200         /* bulk read timeout while attached */

static void nap(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static int read_text(const char *path, char *out, int cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int n = 0;
    int c;
    while (n < cap - 1 && (c = fgetc(f)) != EOF) {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') break;
        out[n++] = (char)c;
    }
    out[n] = 0;
    fclose(f);
    return n;
}

/* Find a USB device with a MIDI streaming interface.  On success the device
 * node, interface number, altsetting and IN endpoint are returned. */
static int usbmidi_scan(char *node, int cap, int *ifnum, int *alt,
                        int *ep, int *maxpkt)
{
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    char names[64][16];
    int nn = 0;
    while ((de = readdir(d)) && nn < 64) {
        if (de->d_name[0] == '.') continue;
        snprintf(names[nn], sizeof names[nn], "%s", de->d_name);
        nn++;
    }
    closedir(d);

    for (int i = 0; i < nn && found < 0; i++) {
        char path[128];
        snprintf(path, sizeof path, "/sys/bus/usb/devices/%s/idVendor",
                 names[i]);
        char vid[8];
        if (read_text(path, vid, sizeof vid) < 0) continue;   /* hubs etc. */

        snprintf(path, sizeof path, "/sys/bus/usb/devices/%s/descriptors",
                 names[i]);
        unsigned char blob[4096];
        int len = 0;
        FILE *f = fopen(path, "rb");
        if (!f) continue;
        len = (int)fread(blob, 1, sizeof blob, f);
        fclose(f);

        UsbMidiIface ifs[USBMIDI_MAX_IF];
        int n = usbmidi_parse_config(blob, len, ifs, USBMIDI_MAX_IF);
        int ialt, iep, imp;
        int pick = usbmidi_pick(ifs, n, &ialt, &iep, &imp);
        if (pick < 0) continue;

        char bus[8], dev[8];
        snprintf(path, sizeof path, "/sys/bus/usb/devices/%s/busnum", names[i]);
        if (read_text(path, bus, sizeof bus) < 0) continue;
        snprintf(path, sizeof path, "/sys/bus/usb/devices/%s/devnum", names[i]);
        if (read_text(path, dev, sizeof dev) < 0) continue;
        snprintf(node, cap, "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(dev));
        struct stat stt;
        if (stat(node, &stt) != 0) continue;

        *ifnum = ifs[pick].num;
        *alt = ialt;
        *ep = iep;
        *maxpkt = imp;
        found = 0;
    }
    return found;
}

/* Frame clock: the engine's 64-bit total_pos.  On 32-bit builds a torn read
 * could land far in the future, which would stall queued events, so a jump
 * much larger than any real progress is clamped to the previous value. */
static unsigned long long usbmidi_now(const UsbMidi *u)
{
    static unsigned long long last;
    unsigned long long now = *u->now;
    if (last && now > last && now - last > (1ull << 24)) now = last;
    last = now;
    return now;
}

static void *usbmidi_thread(void *arg)
{
    UsbMidi *u = arg;

    while (!u->stop) {
        char node[48];
        int ifnum, alt, ep, maxpkt;
        if (usbmidi_scan(node, sizeof node, &ifnum, &alt, &ep, &maxpkt) != 0) {
            u->attached = 0;
            u->node[0] = 0;
            nap(USBMIDI_POLL_MS);
            continue;
        }

        int fd = open(node, O_RDWR);
        if (fd < 0) {
            nap(USBMIDI_POLL_MS);
            continue;
        }
        if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &ifnum) < 0) {
            close(fd);                  /* something else owns it: try later */
            nap(USBMIDI_POLL_MS);
            continue;
        }
        if (alt != 0) {
            struct usbdevfs_setinterface si = { (unsigned)ifnum,
                                                (unsigned)alt };
            ioctl(fd, USBDEVFS_SETINTERFACE, &si);
        }

        snprintf(u->node, sizeof u->node, "%s", node);
        u->attached = 1;

        unsigned char pkt[512], bytes[384];
        int rlen = maxpkt > (int)sizeof pkt ? (int)sizeof pkt : maxpkt;
        while (!u->stop) {
            struct usbdevfs_bulktransfer req;
            memset(&req, 0, sizeof req);
            req.ep = (unsigned)ep;
            req.len = (unsigned)rlen;
            req.timeout = USBMIDI_READ_MS;
            req.data = pkt;
            int got = ioctl(fd, USBDEVFS_BULK, &req);
            if (got > 0) {
                int n = usbmidi_expand(pkt, got, bytes, (int)sizeof bytes);
                if (n > 0 && u->midi)
                    midi_feed(u->midi, bytes, n, usbmidi_now(u));
            } else if (got < 0 && errno != ETIMEDOUT && errno != EAGAIN &&
                       errno != EINTR) {
                break;                  /* device gone: rescan */
            }
        }

        u->attached = 0;
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &ifnum);
        close(fd);
        u->node[0] = 0;
        if (!u->stop) nap(USBMIDI_POLL_MS);
    }
    return NULL;
}

int usbmidi_start(UsbMidi *u, MidiClock *midi, const unsigned long long *now)
{
    memset(u, 0, sizeof *u);
    u->midi = midi;
    u->now = now;
    u->node[0] = 0;
    if (pthread_create((pthread_t *)&u->thread, NULL, usbmidi_thread, u) != 0)
        return -1;
    u->started = 1;
    return 0;
}

void usbmidi_stop(UsbMidi *u)
{
    if (!u->started) return;
    u->stop = 1;
    pthread_join(*(pthread_t *)u->thread, NULL);
    u->thread = NULL;
    u->started = 0;
    u->attached = 0;
}

int usbmidi_attached(const UsbMidi *u)
{
    return u->attached;
}

#else /* !__linux__ */

int usbmidi_start(UsbMidi *u, MidiClock *midi, const unsigned long long *now)
{
    (void)midi; (void)now;
    memset(u, 0, sizeof *u);
    return 0;                               /* no usbfs here: stays detached */
}

void usbmidi_stop(UsbMidi *u)
{
    (void)u;
}

int usbmidi_attached(const UsbMidi *u)
{
    (void)u;
    return 0;
}

#endif
