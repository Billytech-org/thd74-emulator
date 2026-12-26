/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TH-D74 sub-MPU (IC661) stand-in, attached to UART0 as an internal chardev.
 *
 * IC661 is a small ARM microcontroller that programs the PLL ICs and the
 * band A/B IF ICs for the main CPU ("frequency program transfer to the PLL and
 * IF IC control", service manual 2.1.8; it also reads the PA thermistor FTH,
 * 2.1.4.3). Keys do not go through it (IC730 I/O expander, 2.1.8.4).
 *
 * The main CPU talks to it at 115200 8N1 in CR-terminated ASCII lines, a
 * command letter followed by hex digits, e.g. "J0000" "K0000" "B06EE14"
 * "G;7:3" (digits may be '0'+n for n = 10..15, i.e. ':' ';' '<' '=' '>' '?').
 * The driver (0xC00AA000-0xC00AE000) parses replies line by line (16 bytes
 * max, 0xC00AB1B8) and dispatches on the first byte (table 0xC00AB220):
 *
 *   @abcdefg   a = destination (market) letter, stored at 0xC235DFD8 by
 *              0xC00AB880 and reported by CAT "TY" (E, J, K; anything else
 *              reads as '0'); b.cd.efg = sub-MPU firmware version
 *   Mhl        8-bit reading hl ('0'+nibble): analog source 16 of the ARM's
 *              watcher (0xC0098308), the FTH thermistor
 *   Ufhhll     flag bit f, two 8-bit readings (analog sources 17 and 18,
 *              the second one used as 0x7F - value). The first reading is the
 *              broadcast FM tuner's signal strength (see below).
 *   $x / %x    answers to "P1" / "Q...": anything but '1' means done and
 *              releases task 15 from its states 4 / 5 (timer 0x50 guards them)
 *   "x         transmitter status (0xC00AB808, event 0x22 to task 15's
 *              machine 1, the transmit side): '0' = ready. To key up, the
 *              firmware sends the TX frequency ("N..." "E144000000"), then
 *              the control word "Gxxxx" (0xC00ABB18 sets its bit 0; digits
 *              low nibble first), and task 15 waits in state 8 for this
 *              reply. "0 plus a locked PLL (logical pin 7, GP0[13]) moves it
 *              on (0xC00C3C6A); anything else, or nothing within 90 ticks
 *              (timer 0x52), refuses the transmission (0xC00C2FB8, 0x7F).
 *
 * D75 seek (E2 part 4): the tuner (RTC6226) sits on the sub-MPU's I2C
 * (I2CCKR/I2CDTR are inputs on the control unit side of CN4). [A/B] Seek sends
 * "V50:1=;02:2613" (parameters, not decoded) and then "R" every 33 ms. Reply
 * table 0xC00C1B94 adds '&' (0xC00C23FA: "&1" = failed, else "&0ffff" = found
 * at ffff, digits '0'+nibble high first, like Q) and 'S' (0xC00C2494: "S0ffff"
 * = current frequency; three equal readings in state 3 end the seek). The
 * stand-in steps 100 kHz per R and answers '&' once fm-signal > 0x10.
 *
 * Broadcast FM radio (Menu 700 "FM Radio Mode", 76-108 MHz, tuner IC674): the
 * firmware's receiver index 2. Turning it on sends "P1" (P0 turns it off),
 * then "Q" with the frequency in 10 kHz units as four digits, high nibble
 * first ("Q2256" = 0x2256 = 8790 = 87.90 MHz); every tuning step and every
 * seek step sends a new Q. While the radio plays, task 15 sends "T" every
 * 70 ms (0xC00AC348, only after the P1 and Q replies). The stand-in answers T
 * with a U line. Its first reading drives the WFM signal meter: 0x10 or less
 * is empty, 0x18 one segment, 0x20 seven, 0x40 and up full. Seek ([A/B] on
 * the FM screen) stops on the first step with a signal and otherwise sweeps
 * the band ("Band Scan"). The second U reading at 0x7F (field 0x00) hides the
 * meter and "Tuned"; other values showed no effect. The level is the QOM
 * property "fm-signal" (default 0x80, a station on every step):
 *     qom-set /chardevs/submpu fm-signal 0
 *
 * The destination letter (THD74_DESTINATION=E|J|K, default K, or the QOM
 * property "destination" followed by system_reset) decides which market the
 * radio believes it is: TY answers "K,..." and settings saved to microSD
 * carry it at offset 0x80. "Loading the Data" refuses a file from another
 * destination ("This file is invalid"); with the old placeholder '0' it
 * refused every file a real K radio had saved.
 *
 * No reply is needed for the PLL/IF register writes; the firmware never waits
 * for one. The stand-in logs the traffic (THD74_DEBUG=submpu), announces its
 * version and readings after the first command, repeats the readings every
 * second, answers P1, Q and T, and answers "0 to the first G after an E, or
 * (the D75 order, E2 part 4: J2000 F00 w95 G>0 w95 K0000 a834 K0800 s.. t..
 * E144000000) to the first E after a G. Without the second rule the D75 timed
 * out in 0.9 s and dropped the transmission (FM and DV alike). Which
 * G writes the real sub-MPU answers is not known (the boot sends several,
 * and only task 15's state 8 acts on the reply), so the stand-in answers
 * only the one the transmit path waits for. The reading values are neutral
 * mid-scale placeholders, not measurements from a real radio.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "chardev/char.h"
#include "qapi/visitor.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "system/reset.h"
#include "thd74.h"

typedef struct {
    Chardev parent;
    QEMUTimer *tx_timer, *status_timer;
    char line[64];
    int len;
    bool started;
    bool tx_freq;               /* an E (TX frequency) came; the next G keys up */
    bool tx_ctrl;               /* a G came with no E yet (the D75 order: G, then E) */
    uint8_t fm_signal;          /* first U reading: FM tuner signal strength */
    uint16_t fm_freq;           /* last Q frequency, 10 kHz units */
    bool fm_seek;               /* a V (D75 seek start) came; R polls step it */
    char destination;           /* market letter in the @ reply */
    GString *out;               /* replies not yet delivered to the UART */
} SubMpuChardev;

DECLARE_INSTANCE_CHECKER(SubMpuChardev, SUBMPU_CHARDEV, TYPE_CHARDEV_THD74_SUBMPU)

#define SUBMPU_VERSION  "100000"    /* placeholder: shown as 1.00.000 */
#define SUBMPU_DEST     'K'         /* default destination: K = Americas (TH-D74A) */
#define SUBMPU_FTH      0x80        /* thermistor reading, mid-scale */
#define SUBMPU_U1       0x80        /* default "fm-signal" */
#define SUBMPU_U2       0x7F        /* reported to the ARM as 0x7F - value = 0 */
#define REPLY_NS        (5 * SCALE_MS)
#define STATUS_NS       (1000 * SCALE_MS)

static char nib(unsigned v)
{
    return '0' + (v & 0xF);
}

static void submpu_say(SubMpuChardev *s, const char *line)
{
    thd74_debug("submpu", "sub-MPU -> ARM: %s", line);
    g_string_append(s->out, line);
    g_string_append_c(s->out, '\r');
    if (!timer_pending(s->tx_timer)) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + REPLY_NS);
    }
}

static void submpu_readings(SubMpuChardev *s)
{
    char u[7] = { 'U', '0', nib(s->fm_signal >> 4), nib(s->fm_signal),
                  nib(SUBMPU_U2 >> 4), nib(SUBMPU_U2), 0 };

    submpu_say(s, u);
}

/* "&0ffff" (seek done at ffff) / "S0ffff" (seek at ffff), digits '0'+nibble, high first */
static void submpu_fm_reply(SubMpuChardev *s, char tag)
{
    char r[7] = { tag, '0', nib(s->fm_freq >> 12), nib(s->fm_freq >> 8), nib(s->fm_freq >> 4),
                  nib(s->fm_freq), 0 };

    submpu_say(s, r);
}

static unsigned fm_digits(const char *d)
{
    unsigned v = 0;

    for (int i = 0; i < 4 && d[i]; i++) {
        v = v << 4 | ((d[i] - '0') & 0xF);
    }
    return v;
}

static void submpu_status(SubMpuChardev *s)
{
    char m[4] = { 'M', nib(SUBMPU_FTH >> 4), nib(SUBMPU_FTH), 0 };

    submpu_say(s, m);
    submpu_readings(s);
}

static void submpu_status_tick(void *opaque)
{
    SubMpuChardev *s = opaque;

    submpu_status(s);
    timer_mod(s->status_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + STATUS_NS);
}

/* Deliver pending reply bytes as fast as the UART's receive FIFO takes them */
static void submpu_tx(void *opaque)
{
    SubMpuChardev *s = opaque;
    Chardev *chr = CHARDEV(s);
    int n = MIN(qemu_chr_be_can_write(chr), (int)s->out->len);

    if (n > 0) {
        qemu_chr_be_write(chr, (const uint8_t *)s->out->str, n);
        g_string_erase(s->out, 0, n);
    }
    if (s->out->len) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
    }
}

static void submpu_command(SubMpuChardev *s, const char *cmd)
{
    thd74_debug("submpu", "ARM -> sub-MPU: %s", cmd);
    if (!s->started) {
        s->started = true;
        char ver[] = { '@', s->destination, 0 };
        g_autofree char *line = g_strconcat(ver, SUBMPU_VERSION, NULL);

        submpu_say(s, line);
        submpu_status(s);
        timer_mod(s->status_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + STATUS_NS);
    }
    if (cmd[0] == 'P' && cmd[1] == '1') {
        submpu_say(s, "$0");
    } else if (cmd[0] == 'Q') {
        if (strlen(cmd) >= 5) {
            s->fm_freq = fm_digits(cmd + 1);
        }
        submpu_say(s, "%0");
    } else if (cmd[0] == 'V') {
        s->fm_seek = true;          /* D75 seek ("V50:1=;02:2613" seen) */
    } else if (cmd[0] == 'R' && !cmd[1] && s->fm_seek) {
        /* one 100 kHz step per poll, 76-108 MHz wrap; stop on a station */
        s->fm_freq = s->fm_freq >= 10800 ? 7600 : s->fm_freq + 10;
        if (s->fm_signal > 0x10) {
            s->fm_seek = false;
            submpu_fm_reply(s, '&');
        } else {
            submpu_fm_reply(s, 'S');
        }
    } else if (cmd[0] == 'T' && !cmd[1]) {
        submpu_readings(s);
    } else if (cmd[0] == 'E') {
        if (s->tx_ctrl) {
            /* D75 key-up: J2000 F00 w95 G>0 ... K0800 s.. t.. E144000000 */
            s->tx_ctrl = false;
            submpu_say(s, "\"0");
        } else {
            s->tx_freq = true;
        }
    } else if (cmd[0] == 'G') {
        if (s->tx_freq) {       /* D74 order: N, E, then G */
            s->tx_freq = false;
            submpu_say(s, "\"0");
        } else {
            s->tx_ctrl = true;
        }
    }
}

static int submpu_write(Chardev *chr, const uint8_t *buf, int len)
{
    SubMpuChardev *s = SUBMPU_CHARDEV(chr);

    for (int i = 0; i < len; i++) {
        if (buf[i] == '\r') {
            s->line[s->len] = 0;
            if (s->len) {
                submpu_command(s, s->line);
            }
            s->len = 0;
        } else if (s->len < (int)sizeof(s->line) - 1) {
            s->line[s->len++] = buf[i];
        }
    }
    return len;
}

/* The power key cycles the whole radio (system_reset): the sub-MPU restarts too */
static void submpu_reset(void *opaque)
{
    SubMpuChardev *s = opaque;

    timer_del(s->tx_timer);
    timer_del(s->status_timer);
    g_string_truncate(s->out, 0);
    s->len = 0;
    s->started = false;
    s->tx_freq = false;
    s->tx_ctrl = false;
    s->fm_seek = false;
}

static bool submpu_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    SubMpuChardev *s = SUBMPU_CHARDEV(chr);

    s->out = g_string_new("");
    s->fm_signal = SUBMPU_U1;
    {
        const char *dest = getenv("THD74_DESTINATION");

        s->destination = dest && dest[0] ? dest[0] : SUBMPU_DEST;
    }
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, submpu_tx, s);
    s->status_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, submpu_status_tick, s);
    qemu_register_reset(submpu_reset, s);
    return true;
}

static void submpu_get_fm_signal(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &SUBMPU_CHARDEV(obj)->fm_signal, errp);
}

static void submpu_set_fm_signal(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    visit_type_uint8(v, name, &SUBMPU_CHARDEV(obj)->fm_signal, errp);
}

static char *submpu_get_destination(Object *obj, Error **errp)
{
    return g_strndup(&SUBMPU_CHARDEV(obj)->destination, 1);
}

static void submpu_set_destination(Object *obj, const char *value, Error **errp)
{
    if (strlen(value) != 1) {
        error_setg(errp, "destination is one letter (E, J or K)");
        return;
    }
    SUBMPU_CHARDEV(obj)->destination = value[0];
}

static void submpu_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_open = submpu_open;
    cc->chr_write = submpu_write;
    object_class_property_add(oc, "fm-signal", "uint8", submpu_get_fm_signal,
                              submpu_set_fm_signal, NULL, NULL);
    object_class_property_add_str(oc, "destination", submpu_get_destination,
                                  submpu_set_destination);
}

static const TypeInfo submpu_info = {
    .name = TYPE_CHARDEV_THD74_SUBMPU,
    .parent = TYPE_CHARDEV,
    .instance_size = sizeof(SubMpuChardev),
    .class_init = submpu_class_init,
};

static void submpu_register(void)
{
    type_register_static(&submpu_info);
}

type_init(submpu_register)
