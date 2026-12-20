/*
 * loraspi.c  —  Native SPI LoRa driver for Dire Wolf.
 *
 * Supports SX1276/SX1278 (RFM95W) and SX1262/SX1268 LoRa modules wired
 * directly to a Raspberry Pi via SPI and GPIO.
 *
 * Hardware is selected by the LORAHW directive in direwolf.conf, which
 * maps to a built-in profile table in loraspi.c.
 *
 * RF parameters (LORAFREQ, LORASF, LORABW, LORACR, LORASW, LORATXPOWER)
 * are read from the per-channel config populated by config.c.
 *
 * LoRa APRS air format:
 *   0x3C 0xFF 0x01 <TNC2 text>
 * The 3-byte header is stripped on receive and prepended on transmit.
 *
 * Architecture:
 *   loraspi_init()  —  called once from direwolf.c at startup
 *     for each MEDIUM_LORA channel:
 *       open spidev, export/configure GPIO pins
 *       initialise LoRa chip (reset, configure modem params)
 *       start rx_thread  —  polls for received packets
 *       start tx_thread  —  drains the tx_queue
 *
 *   loraspi_send_packet()  —  called from tq.c
 *     converts AX.25 packet → TNC2 text
 *     pushes to per-channel tx_queue
 *
 * GPIO is accessed with libgpiod.  Legacy sysfs is used only if libgpiod was
 * not found at build time.
 */

#include "direwolf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <time.h>

#include <math.h>
#include "textcolor.h"
#include "audio.h"
#include "ax25_pad.h"
#include "dlq.h"
#include "loraspi.h"

/* =========================================================================
 * Compile guard — Linux SPI/GPIO only
 * ========================================================================= */
#ifndef __linux__
void loraspi_init (struct audio_s *pa) {
    for (int chan = 0; chan < MAX_TOTAL_CHANS; chan++) {
        if (pa->chan_medium[chan] == MEDIUM_LORA) {
            text_color_set(DW_COLOR_ERROR);
            dw_printf ("LCHANNEL %d: the native SPI LoRa driver is available only on Linux.\n", chan);
        }
    }
}
void loraspi_send_packet (int chan, packet_t pp) { (void)chan; (void)pp; }
void loraspi_set_debug (int level) { (void)level; }
/* 0, so a LORAHW line is not reported as unknown here; loraspi_init says that LoRa needs Linux. */
int  loraspi_apply_profile (int chan, const char *name, struct audio_s *pa) { (void)chan; (void)name; (void)pa; return 0; }
#else

/* POSIX and Linux-only headers: kept inside the guard so macOS, BSD and
 * Windows/MinGW builds only see the stubs above. */
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <linux/spi/spidev.h>

/* =========================================================================
 * TX queue
 * ========================================================================= */
#define TX_QUEUE_DEPTH 8

typedef struct {
    uint8_t  data[256];
    int      len;
} tx_item_t;

typedef struct {
    tx_item_t   items[TX_QUEUE_DEPTH];
    int         head, tail, count;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
} tx_queue_t;

static void txq_init  (tx_queue_t *q) {
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init (&q->cond, NULL);
}

static bool txq_push (tx_queue_t *q, const uint8_t *data, int len) {
    pthread_mutex_lock(&q->lock);
    if (q->count >= TX_QUEUE_DEPTH) {
        pthread_mutex_unlock(&q->lock);
        return false;
    }
    tx_item_t *it = &q->items[q->tail];
    memcpy(it->data, data, len);
    it->len = len;
    q->tail = (q->tail + 1) % TX_QUEUE_DEPTH;
    q->count++;
    pthread_cond_signal(&q->cond);
    pthread_mutex_unlock(&q->lock);
    return true;
}

static bool txq_pop (tx_queue_t *q, uint8_t *data, int *len) {
    pthread_mutex_lock(&q->lock);
    while (q->count == 0)
        pthread_cond_wait(&q->cond, &q->lock);
    tx_item_t *it = &q->items[q->head];
    memcpy(data, it->data, it->len);
    *len = it->len;
    q->head = (q->head + 1) % TX_QUEUE_DEPTH;
    q->count--;
    pthread_mutex_unlock(&q->lock);
    return true;
}

/* =========================================================================
 * Per-channel state
 * ========================================================================= */
typedef struct {
    int         chan;           /* Dire Wolf channel number */
    int         chip;           /* LORA_CHIP_SX1276 or LORA_CHIP_SX1262 */
    int         spi_fd;         /* /dev/spidev<bus>.<dev> */
    /* GPIO pin numbers (-1 = not used) */
    int         pin_cs;
    int         pin_reset;
    int         pin_irq;        /* DIO0 (SX1276) or DIO1 (SX1262) */
    int         pin_busy;       /* SX1262 only */
    int         pin_tx_en;
    int         pin_rx_en;
    /* RF config */
    double      freq_mhz;
    int         sf;
    float       bw_khz;
    int         cr;             /* coding rate denominator: 5..8 */
    int         sw;             /* sync word */
    int         txpower;        /* dBm */
    bool        pa_boost;       /* SX1276: PA_BOOST vs RFO */
    bool        tcxo;
    float       tcxo_voltage;
    /* Mutex protecting SPI bus — shared by rx_thread and tx_thread */
    pthread_mutex_t spi_lock;
    /* Threads */
    pthread_t   rx_thread;
    pthread_t   tx_thread;
    tx_queue_t  txq;
    volatile bool running;
} lora_chan_t;

#define MAX_LORA_CHANS 4
static lora_chan_t s_lora[MAX_LORA_CHANS];
static int         s_lora_count = 0;

/* =========================================================================
 * Hardware profile table
 * ========================================================================= */
/* One point of "LORATXPOWER setting -> power at the antenna connector". */
typedef struct { int chip_dbm; float ant_dbm; } pwr_pt_t;

/* E22-400M30S manual: SX1268 setting vs. measured module output. */
static const pwr_pt_t s_ant_e22_400m30s[] = {
    { -5,  9.77f }, { -2, 12.29f }, { 1, 15.02f }, {  4, 18.08f },
    {  7, 21.11f }, { 10, 24.02f }, { 14, 27.25f }, { 18, 29.96f },
};

typedef struct {
    const char *name;
    int  chip;          /* LORA_CHIP_* */
    int  spi_bus;
    int  spi_dev;
    int  pin_cs;
    int  pin_reset;
    int  pin_irq;
    int  pin_busy;
    int  pin_tx_en;
    int  pin_rx_en;
    bool pa_boost;
    bool tcxo;
    float tcxo_voltage;
    int  max_tx_power_dbm;  /* hardware PA limit — user config is clamped to this */
    const pwr_pt_t *ant_pts;   /* optional: antenna power vs. LORATXPOWER, ascending; NULL = unknown */
    int  n_ant_pts;
} hw_profile_t;

static const hw_profile_t s_profiles[] = {
    /* name               chip            bus dev  cs  rst  irq busy txen rxen  pa_boost tcxo  tcxo_v  max_pwr */
    { "meshadv_400m30s",  LORA_CHIP_SX1262, 0, 0, 21,  18,  16,  20,  13,  12,  false, true,  2.2f,  18,
      s_ant_e22_400m30s, (int)(sizeof s_ant_e22_400m30s / sizeof s_ant_e22_400m30s[0]) },
    { "meshadv_400m33s",  LORA_CHIP_SX1262, 0, 0, 21,  18,  16,  20,  13,  12,  false, true,  2.2f,   8 },
    { "lorapi_rfm95w",    LORA_CHIP_SX1276, 0, 1,  7,  22,  -1,  -1,  -1,  -1,  true,  false, 0.0f,  17 },
    { "lorapi_rfm98w",    LORA_CHIP_SX1276, 0, 1,  7,  22,  -1,  -1,  -1,  -1,  true,  false, 0.0f,  17 },
    { "generic_sx1276",   LORA_CHIP_SX1276, 0, 0,  8,  25,  24,  -1,  -1,  -1,  true,  false, 0.0f,  17 },
    { NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, false, false, 0.0f, 0, NULL, 0 }
};

static const hw_profile_t *find_profile (const char *name) {
    for (const hw_profile_t *p = s_profiles; p->name; p++)
        if (strcasecmp(p->name, name) == 0)
            return p;
    return NULL;
}

/* Interpolated antenna power for a LORATXPOWER setting, or false if the profile
 * has no data or the setting is outside the table. */
static bool antenna_power_dbm (const hw_profile_t *p, int chip_dbm, float *ant) {
    if (!p || !p->ant_pts || p->n_ant_pts < 2) return false;
    const pwr_pt_t *t = p->ant_pts;
    int n = p->n_ant_pts;
    if (chip_dbm < t[0].chip_dbm || chip_dbm > t[n-1].chip_dbm) return false;
    for (int i = 1; i < n; i++) {
        if (chip_dbm <= t[i].chip_dbm) {
            float f = (float)(chip_dbm - t[i-1].chip_dbm) / (float)(t[i].chip_dbm - t[i-1].chip_dbm);
            *ant = t[i-1].ant_dbm + f * (t[i].ant_dbm - t[i-1].ant_dbm);
            return true;
        }
    }
    return false;
}

/* =========================================================================
 * GPIO
 *
 * Preferred: libgpiod (USE_GPIOD defined by CMake when libgpiod is present).
 *   Works on Pi Zero 2 W, Pi 3, Pi 4, and Pi 5 with no offset calculation.
 *   libgpiod v1 API: Debian Bullseye / Bookworm (libgpiod 1.x).
 *   libgpiod v2 API: Debian Trixie and later (libgpiod 2.x).
 *
 * Fallback: Linux sysfs (/sys/class/gpio/).
 *   Deprecated since kernel 4.8.  Not available on Raspberry Pi 5.
 *   Used only when libgpiod is not present at build time.
 * ========================================================================= */

#if USE_GPIOD    /* ---- libgpiod ---- */

#include <gpiod.h>

#define GPIOD_MAX_PINS  64
#define GPIOD_CONSUMER  "direwolf"

static char s_chip_path[32];   /* e.g. "/dev/gpiochip0" — found once */

/* Scan /dev/gpiochip0..7 and cache the path of the first chip with
 * >= 28 lines, which is the main GPIO header on all Pi models. */
static void gpio_find_chip (void)
{
    if (s_chip_path[0]) return;
    for (int n = 0; n < 8; n++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/gpiochip%d", n);
        unsigned int nlines = 0;
#if LIBGPIOD_VERSION_MAJOR >= 2
        struct gpiod_chip *c = gpiod_chip_open(path);
        if (!c) continue;
        struct gpiod_chip_info *info = gpiod_chip_get_info(c);
        if (info) {
            nlines = (unsigned int)gpiod_chip_info_get_num_lines(info);
            gpiod_chip_info_free(info);
        }
        gpiod_chip_close(c);
#else
        struct gpiod_chip *c = gpiod_chip_open(path);
        if (!c) continue;
        nlines = gpiod_chip_num_lines(c);
        gpiod_chip_close(c);
#endif
        if (nlines >= 28) {
            strncpy(s_chip_path, path, sizeof(s_chip_path) - 1);
            s_chip_path[sizeof(s_chip_path) - 1] = '\0';
            break;
        }
    }
    text_color_set(s_chip_path[0] ? DW_COLOR_INFO : DW_COLOR_ERROR);
    if (s_chip_path[0])
        dw_printf ("loraspi: GPIO chip: %s (libgpiod %d.%d)\n",
                   s_chip_path, LIBGPIOD_VERSION_MAJOR, LIBGPIOD_VERSION_MINOR);
    else
        dw_printf ("loraspi: no GPIO chip with >= 28 lines found in /dev/gpiochip0..7\n");
}

/* ---- libgpiod v2 (Debian Trixie / libgpiod >= 2.0) ---- */
#if LIBGPIOD_VERSION_MAJOR >= 2

static struct gpiod_line_request *s_gpio_req[GPIOD_MAX_PINS];

static struct gpiod_line_request *gpio_open_line (unsigned int offset,
                                                   bool output, int initial)
{
    gpio_find_chip();
    if (!s_chip_path[0]) return NULL;

    struct gpiod_chip *chip = gpiod_chip_open(s_chip_path);
    if (!chip) return NULL;

    struct gpiod_line_settings *settings = gpiod_line_settings_new();
    if (!settings) { gpiod_chip_close(chip); return NULL; }

    if (output) {
        gpiod_line_settings_set_direction(settings, GPIOD_LINE_DIRECTION_OUTPUT);
        gpiod_line_settings_set_output_value(settings,
            initial ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
    } else {
        gpiod_line_settings_set_direction(settings, GPIOD_LINE_DIRECTION_INPUT);
    }

    struct gpiod_line_config *line_cfg = gpiod_line_config_new();
    if (!line_cfg) {
        gpiod_line_settings_free(settings);
        gpiod_chip_close(chip);
        return NULL;
    }
    gpiod_line_config_add_line_settings(line_cfg, &offset, 1, settings);

    struct gpiod_request_config *req_cfg = gpiod_request_config_new();
    if (req_cfg) gpiod_request_config_set_consumer(req_cfg, GPIOD_CONSUMER);

    struct gpiod_line_request *req =
        gpiod_chip_request_lines(chip, req_cfg, line_cfg);

    if (req_cfg)  gpiod_request_config_free(req_cfg);
    gpiod_line_config_free(line_cfg);
    gpiod_line_settings_free(settings);
    gpiod_chip_close(chip);   /* v2: chip can be closed after request */

    return req;
}

static void gpio_setup_out (int pin, int initial)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS) return;
    s_gpio_req[pin] = gpio_open_line((unsigned int)pin, true, initial);
    if (!s_gpio_req[pin]) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: GPIO setup failed for output pin %d: %s\n",
                   pin, strerror(errno));
    }
}

static void gpio_setup_in (int pin)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS) return;
    s_gpio_req[pin] = gpio_open_line((unsigned int)pin, false, 0);
    if (!s_gpio_req[pin]) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: GPIO setup failed for input pin %d: %s\n",
                   pin, strerror(errno));
    }
}

static void gpio_write (int pin, int val)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS || !s_gpio_req[pin]) return;
    enum gpiod_line_value v =
        val ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE;
    gpiod_line_request_set_value(s_gpio_req[pin], (unsigned int)pin, v);
}

static int gpio_read (int pin)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS || !s_gpio_req[pin]) return 0;
    return gpiod_line_request_get_value(s_gpio_req[pin], (unsigned int)pin)
               == GPIOD_LINE_VALUE_ACTIVE ? 1 : 0;
}

/* ---- libgpiod v1 (Debian Bullseye / Bookworm / libgpiod 1.x) ---- */
#else

static struct gpiod_chip *s_gpiod_chip;    /* kept open; v1 lines reference it */
static struct gpiod_line *s_gpio_line[GPIOD_MAX_PINS];

static struct gpiod_line *gpio_open_line (unsigned int offset,
                                           bool output, int initial)
{
    gpio_find_chip();
    if (!s_chip_path[0]) return NULL;

    if (!s_gpiod_chip) {
        s_gpiod_chip = gpiod_chip_open(s_chip_path);
        if (!s_gpiod_chip) return NULL;
    }

    struct gpiod_line *line = gpiod_chip_get_line(s_gpiod_chip, offset);
    if (!line) return NULL;

    int ret = output
        ? gpiod_line_request_output(line, GPIOD_CONSUMER, initial)
        : gpiod_line_request_input (line, GPIOD_CONSUMER);

    return (ret == 0) ? line : NULL;
}

static void gpio_setup_out (int pin, int initial)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS) return;
    s_gpio_line[pin] = gpio_open_line((unsigned int)pin, true, initial);
    if (!s_gpio_line[pin]) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: GPIO setup failed for output pin %d: %s\n",
                   pin, strerror(errno));
    }
}

static void gpio_setup_in (int pin)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS) return;
    s_gpio_line[pin] = gpio_open_line((unsigned int)pin, false, 0);
    if (!s_gpio_line[pin]) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: GPIO setup failed for input pin %d: %s\n",
                   pin, strerror(errno));
    }
}

static void gpio_write (int pin, int val)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS || !s_gpio_line[pin]) return;
    gpiod_line_set_value(s_gpio_line[pin], val);
}

static int gpio_read (int pin)
{
    if (pin < 0 || pin >= GPIOD_MAX_PINS || !s_gpio_line[pin]) return 0;
    return gpiod_line_get_value(s_gpio_line[pin]);
}

#endif  /* LIBGPIOD_VERSION_MAJOR >= 2 */

#else   /* USE_GPIOD not defined — sysfs fallback (deprecated) */

/* sysfs GPIO is deprecated since kernel 4.8 and not available on Pi 5.
 * This path is kept only for build environments without libgpiod.
 * Install libgpiod-dev to use the modern interface. */
#include <dirent.h>

static int s_gpio_base = -1;

static int gpio_sysfs_num (int bcm_pin)
{
    if (s_gpio_base < 0) {
        int best = 0;
        bool found = false;
        DIR *d = opendir("/sys/class/gpio");
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strncmp(de->d_name, "gpiochip", 8) != 0) continue;
                char p[128];
                snprintf(p, sizeof(p), "/sys/class/gpio/%s/base", de->d_name);
                int fd = open(p, O_RDONLY);
                if (fd < 0) continue;
                char buf[16]; int n = read(fd, buf, sizeof(buf)-1); close(fd);
                if (n <= 0) continue; buf[n] = '\0';
                int base = atoi(buf);
                snprintf(p, sizeof(p), "/sys/class/gpio/%s/ngpio", de->d_name);
                fd = open(p, O_RDONLY);
                if (fd < 0) continue;
                n = read(fd, buf, sizeof(buf)-1); close(fd);
                if (n <= 0) continue; buf[n] = '\0';
                int ngpio = atoi(buf);
                if (ngpio >= 28 && (!found || base < best)) {
                    best = base; found = true;
                }
            }
            closedir(d);
        }
        s_gpio_base = found ? best : 0;
        text_color_set(DW_COLOR_INFO);
        dw_printf ("loraspi: GPIO sysfs base offset = %d (consider installing libgpiod-dev)\n",
                   s_gpio_base);
    }
    return s_gpio_base + bcm_pin;
}

static void gpio_export (int bcm_pin)
{
    int sysfs_pin = gpio_sysfs_num(bcm_pin);
    char path[64];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d", sysfs_pin);
    if (access(path, F_OK) == 0) return;
    int fd = open("/sys/class/gpio/export", O_WRONLY);
    if (fd < 0) return;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", sysfs_pin);
    (void)write(fd, buf, strlen(buf));
    close(fd);
    usleep(50000);
}

static void gpio_direction (int bcm_pin, const char *dir)
{
    int sysfs_pin = gpio_sysfs_num(bcm_pin);
    char path[80];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/direction", sysfs_pin);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    (void)write(fd, dir, strlen(dir));
    close(fd);
}

static void gpio_write (int bcm_pin, int val)
{
    int sysfs_pin = gpio_sysfs_num(bcm_pin);
    char path[80];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", sysfs_pin);
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    (void)write(fd, val ? "1" : "0", 1);
    close(fd);
}

static int gpio_read (int bcm_pin)
{
    int sysfs_pin = gpio_sysfs_num(bcm_pin);
    char path[80];
    snprintf(path, sizeof(path), "/sys/class/gpio/gpio%d/value", sysfs_pin);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    char c = '0';
    (void)read(fd, &c, 1);
    close(fd);
    return c == '1';
}

static void gpio_setup_out (int pin, int initial)
{
    if (pin < 0) return;
    gpio_export(pin);
    gpio_direction(pin, "out");
    gpio_write(pin, initial);
}

static void gpio_setup_in (int pin)
{
    if (pin < 0) return;
    gpio_export(pin);
    gpio_direction(pin, "in");
}

#endif  /* USE_GPIOD */

/* =========================================================================
 * SPI via spidev
 * ========================================================================= */
static int spi_open (int bus, int dev, uint32_t speed_hz) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/spidev%d.%d", bus, dev);
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        text_color_set(DW_COLOR_ERROR);
        int err = errno;
        dw_printf ("loraspi: cannot open %s: %s\n", path, strerror(err));
        if (err == ENOENT)
            dw_printf ("loraspi: SPI is probably not enabled.  Run \"sudo raspi-config\", choose Interface Options, then SPI, and reboot.\n");
        else if (err == EACCES)
            dw_printf ("loraspi: add your user to the spi group (sudo usermod -a -G spi $USER), then log in again.\n");
        return -1;
    }
    uint8_t mode = SPI_MODE_0;
    uint8_t bits = 8;
    ioctl(fd, SPI_IOC_WR_MODE,           &mode);
    ioctl(fd, SPI_IOC_WR_BITS_PER_WORD,  &bits);
    ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ,   &speed_hz);
    return fd;
}

static void spi_transfer (int fd, int cs_pin, const uint8_t *tx, uint8_t *rx, int len) {
    if (cs_pin >= 0) gpio_write(cs_pin, 0);
    struct spi_ioc_transfer t = {
        .tx_buf        = (unsigned long)tx,
        .rx_buf        = (unsigned long)rx,
        .len           = (uint32_t)len,
        .speed_hz      = 0,
        .delay_usecs   = 0,
        .bits_per_word = 8,
    };
    int ret = ioctl(fd, SPI_IOC_MESSAGE(1), &t);
    if (ret < 0) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: spi_transfer ioctl failed: fd=%d ret=%d errno=%d (%s)\n",
                   fd, ret, errno, strerror(errno));
    }
    if (cs_pin >= 0) gpio_write(cs_pin, 1);
}

/* =========================================================================
 * Timing
 * ========================================================================= */

/* Low data rate optimisation is required when a symbol lasts 16.38 ms or more. */
static bool need_ldro (const lora_chan_t *lc) {
    return (double)(1 << lc->sf) / lc->bw_khz >= 16.38;
}

/* How long to wait for a transmission to finish: twice the time on air (8 symbol preamble,
 * explicit header, CRC on) plus a second.  The longest frames take well over 10 seconds at
 * slow settings, so a fixed limit would cut them off. */
static int tx_timeout_ms (const lora_chan_t *lc, int len) {
    double symbol_ms = (double)(1 << lc->sf) / lc->bw_khz;
    int bits = 8 * len - 4 * lc->sf + 28 + 16;
    int bits_per_block = 4 * (lc->sf - (need_ldro(lc) ? 2 : 0));
    int blocks = bits > 0 ? (bits + bits_per_block - 1) / bits_per_block : 0;
    double symbols = 8 + 4.25 + 8 + blocks * lc->cr;
    return (int)(2 * symbols * symbol_ms) + 1000;
}

/* =========================================================================
 * SX1276 register-level driver
 * ========================================================================= */

/* Register addresses */
#define SX1276_REG_FIFO             0x00
#define SX1276_REG_OP_MODE          0x01
#define SX1276_REG_FRF_MSB          0x06
#define SX1276_REG_FRF_MID          0x07
#define SX1276_REG_FRF_LSB          0x08
#define SX1276_REG_PA_CONFIG        0x09
#define SX1276_REG_PA_DAC           0x4D
#define SX1276_REG_LNA              0x0C
#define SX1276_REG_FIFO_ADDR_PTR    0x0D
#define SX1276_REG_FIFO_TX_BASE     0x0E
#define SX1276_REG_FIFO_RX_BASE     0x0F
#define SX1276_REG_FIFO_RX_CURRENT  0x10
#define SX1276_REG_IRQ_FLAGS_MASK   0x11
#define SX1276_REG_IRQ_FLAGS        0x12
#define SX1276_REG_RX_NB_BYTES      0x13
#define SX1276_REG_MODEM_CONFIG1    0x1D
#define SX1276_REG_MODEM_CONFIG2    0x1E
#define SX1276_REG_SYMB_TIMEOUT_LSB 0x1F
#define SX1276_REG_PREAMBLE_MSB     0x20
#define SX1276_REG_PREAMBLE_LSB     0x21
#define SX1276_REG_PAYLOAD_LENGTH   0x22
#define SX1276_REG_MAX_PAYLOAD      0x23
#define SX1276_REG_MODEM_CONFIG3    0x26
#define SX1276_REG_RSSI_VALUE       0x1B
#define SX1276_REG_PKT_SNR          0x19
#define SX1276_REG_PKT_RSSI         0x1A
#define SX1276_REG_DETECT_OPTIMIZE  0x31
#define SX1276_REG_INVERT_IQ        0x33
#define SX1276_REG_DETECT_THRESH    0x37
#define SX1276_REG_SYNC_WORD        0x39
#define SX1276_REG_DIO_MAPPING1     0x40
#define SX1276_REG_VERSION          0x42

/* OP_MODE values (LoRa mode bit 7 set) */
#define SX1276_MODE_SLEEP       0x80
#define SX1276_MODE_STDBY       0x81
#define SX1276_MODE_TX          0x83
#define SX1276_MODE_RX_CONT     0x85
#define SX1276_MODE_RX_SINGLE   0x86

/* IRQ flags */
#define SX1276_IRQ_RX_DONE      0x40
#define SX1276_IRQ_TX_DONE      0x08
#define SX1276_IRQ_CRC_ERR      0x20
#define SX1276_IRQ_VALID_HDR    0x10

static uint8_t sx1276_read_reg (lora_chan_t *lc, uint8_t reg) {
    uint8_t tx[2] = { reg & 0x7F, 0x00 };
    uint8_t rx[2] = { 0, 0 };
    spi_transfer(lc->spi_fd, lc->pin_cs, tx, rx, 2);
    return rx[1];
}

static void sx1276_write_reg (lora_chan_t *lc, uint8_t reg, uint8_t val) {
    uint8_t tx[2] = { reg | 0x80, val };
    uint8_t rx[2];
    spi_transfer(lc->spi_fd, lc->pin_cs, tx, rx, 2);
}

static void sx1276_reset (lora_chan_t *lc) {
    if (lc->pin_reset < 0) return;
    gpio_write(lc->pin_reset, 0);
    usleep(10000);
    gpio_write(lc->pin_reset, 1);
    usleep(10000);
}

static bool sx1276_init (lora_chan_t *lc) {
    sx1276_reset(lc);

    uint8_t ver = sx1276_read_reg(lc, SX1276_REG_VERSION);
    if (ver != 0x12) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: SX1276 not found on channel %d (version=0x%02X, expected 0x12)\n",
                   lc->chan, ver);
        return false;
    }

    /* Switch to LoRa sleep mode */
    sx1276_write_reg(lc, SX1276_REG_OP_MODE, SX1276_MODE_SLEEP);
    usleep(10000);

    /* Set frequency */
    uint64_t frf = (uint64_t)(lc->freq_mhz * 1e6 / 32e6 * (double)(1ULL << 19) + 0.5);        /* rounded, not cut off */
    sx1276_write_reg(lc, SX1276_REG_FRF_MSB, (frf >> 16) & 0xFF);
    sx1276_write_reg(lc, SX1276_REG_FRF_MID, (frf >>  8) & 0xFF);
    sx1276_write_reg(lc, SX1276_REG_FRF_LSB,  frf        & 0xFF);

    /* BW: 7.8=0 10.4=1 15.6=2 20.8=3 31.25=4 41.7=5 62.5=6 125=7 250=8 500=9 */
    int bw_code;
    if      (lc->bw_khz <= 8)   bw_code = 0;
    else if (lc->bw_khz <= 11)  bw_code = 1;
    else if (lc->bw_khz <= 16)  bw_code = 2;
    else if (lc->bw_khz <= 21)  bw_code = 3;
    else if (lc->bw_khz <= 32)  bw_code = 4;
    else if (lc->bw_khz <= 42)  bw_code = 5;
    else if (lc->bw_khz <= 63)  bw_code = 6;
    else if (lc->bw_khz <= 125) bw_code = 7;
    else if (lc->bw_khz <= 250) bw_code = 8;
    else                         bw_code = 9;

    int cr_code = lc->cr - 4;   /* 4/5=1 4/6=2 4/7=3 4/8=4 */
    sx1276_write_reg(lc, SX1276_REG_MODEM_CONFIG1,
        (bw_code << 4) | (cr_code << 1));

    /* SF, CRC on, RX timeout MSB */
    sx1276_write_reg(lc, SX1276_REG_MODEM_CONFIG2,
        (lc->sf << 4) | 0x04);   /* 0x04 = RX payload CRC on */

    bool ldro = need_ldro(lc);
    sx1276_write_reg(lc, SX1276_REG_MODEM_CONFIG3, (ldro ? 0x08 : 0x00) | 0x04);	/* 0x04 = automatic gain */

    /* Preamble length = 8 */
    sx1276_write_reg(lc, SX1276_REG_PREAMBLE_MSB, 0x00);
    sx1276_write_reg(lc, SX1276_REG_PREAMBLE_LSB, 0x08);

    /* Max payload */
    sx1276_write_reg(lc, SX1276_REG_MAX_PAYLOAD, 0xFF);

    /* Sync word */
    sx1276_write_reg(lc, SX1276_REG_SYNC_WORD, (uint8_t)lc->sw);

    /* LoRa detection optimisation */
    sx1276_write_reg(lc, SX1276_REG_DETECT_OPTIMIZE, 0xC3);
    sx1276_write_reg(lc, SX1276_REG_DETECT_THRESH,   0x0A);

    /* Boosted LNA */
    sx1276_write_reg(lc, SX1276_REG_LNA, 0x23);

    /* TX power */
    if (lc->pa_boost) {
        if (lc->txpower > 17) {
            sx1276_write_reg(lc, SX1276_REG_PA_DAC, 0x87);
            sx1276_write_reg(lc, SX1276_REG_PA_CONFIG, 0xFF);
        } else {
            sx1276_write_reg(lc, SX1276_REG_PA_DAC, 0x84);
            sx1276_write_reg(lc, SX1276_REG_PA_CONFIG,
                0x80 | (uint8_t)(lc->txpower < 2 ? 0 : lc->txpower - 2));	/* output = setting + 2 dBm; 2 dBm is the minimum */
        }
    } else {
        /* RFO path: max 14 dBm */
        int pwr = lc->txpower < 0 ? 0 : (lc->txpower > 14 ? 14 : lc->txpower);
        sx1276_write_reg(lc, SX1276_REG_PA_CONFIG, (uint8_t)(0x70 | pwr));
    }

    /* FIFO base addresses */
    sx1276_write_reg(lc, SX1276_REG_FIFO_TX_BASE, 0x00);
    sx1276_write_reg(lc, SX1276_REG_FIFO_RX_BASE, 0x00);

    /* Standby */
    sx1276_write_reg(lc, SX1276_REG_OP_MODE, SX1276_MODE_STDBY);
    usleep(10000);

    /* Read back actual frequency from registers as a sanity check */
    uint32_t frf_check = ((uint32_t)sx1276_read_reg(lc, SX1276_REG_FRF_MSB) << 16) |
                         ((uint32_t)sx1276_read_reg(lc, SX1276_REG_FRF_MID) <<  8) |
                          (uint32_t)sx1276_read_reg(lc, SX1276_REG_FRF_LSB);
    double freq_actual = (double)frf_check * 32e6 / (double)(1ULL << 19);
    if (fabs(freq_actual - lc->freq_mhz * 1e6) > 1000.0) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi ch%d: WARNING frequency mismatch — config %.3f MHz, chip %.3f MHz\n",
                   lc->chan, lc->freq_mhz, freq_actual / 1e6);
    }

    return true;
}

static int sx1276_receive (lora_chan_t *lc, uint8_t *buf, int maxlen,
                           int *rssi_out, float *snr_out) {
    uint8_t irq = sx1276_read_reg(lc, SX1276_REG_IRQ_FLAGS);
    /* Clear only the flags just read, so one that sets in the meantime is seen next time. */
    if (irq) sx1276_write_reg(lc, SX1276_REG_IRQ_FLAGS, irq);

    if (!(irq & SX1276_IRQ_RX_DONE)) return 0;
    if   (irq & SX1276_IRQ_CRC_ERR)  return -1;

    int nb  = sx1276_read_reg(lc, SX1276_REG_RX_NB_BYTES);
    int ptr = sx1276_read_reg(lc, SX1276_REG_FIFO_RX_CURRENT);
    if (nb <= 0 || nb > maxlen) return -1;

    sx1276_write_reg(lc, SX1276_REG_FIFO_ADDR_PTR, (uint8_t)ptr);

    /* Burst-read FIFO */
    uint8_t tx_buf[257];
    uint8_t rx_buf[257];
    tx_buf[0] = SX1276_REG_FIFO & 0x7F;
    memset(tx_buf + 1, 0, nb);
    spi_transfer(lc->spi_fd, lc->pin_cs, tx_buf, rx_buf, nb + 1);
    memcpy(buf, rx_buf + 1, nb);

    /* SNR (signed byte, units = 0.25 dB) */
    int8_t snr_raw = (int8_t)sx1276_read_reg(lc, SX1276_REG_PKT_SNR);
    *snr_out  = snr_raw / 4.0f;

    /* RSSI (HF port 868/915 MHz uses -157, LF port 433 MHz uses -164) */
    int rssi_offset = (lc->freq_mhz < 600.0f) ? -164 : -157;
    *rssi_out = rssi_offset + sx1276_read_reg(lc, SX1276_REG_PKT_RSSI);
    if (snr_raw < 0) *rssi_out += snr_raw / 4;	/* below the noise the register reads high (datasheet 5.5.5) */

    return nb;
}

static bool sx1276_transmit (lora_chan_t *lc, const uint8_t *data, int len) {
    if (len <= 0 || len > 255) return false;	/* the payload length register is one byte */
    sx1276_write_reg(lc, SX1276_REG_OP_MODE, SX1276_MODE_STDBY);
    usleep(1000);

    sx1276_write_reg(lc, SX1276_REG_FIFO_ADDR_PTR, 0x00);
    sx1276_write_reg(lc, SX1276_REG_PAYLOAD_LENGTH, (uint8_t)len);

    /* Burst-write FIFO */
    uint8_t tx_buf[257];
    uint8_t rx_buf[257];
    tx_buf[0] = SX1276_REG_FIFO | 0x80;
    memcpy(tx_buf + 1, data, len);
    spi_transfer(lc->spi_fd, lc->pin_cs, tx_buf, rx_buf, len + 1);

    sx1276_write_reg(lc, SX1276_REG_OP_MODE, SX1276_MODE_TX);

    /* Poll TX_DONE */
    int timeout_ms = tx_timeout_ms(lc, len);
    for (int i = 0; i < timeout_ms; i++) {
        usleep(1000);
        if (sx1276_read_reg(lc, SX1276_REG_IRQ_FLAGS) & SX1276_IRQ_TX_DONE) {
            sx1276_write_reg(lc, SX1276_REG_IRQ_FLAGS, 0xFF);
            return true;
        }
    }
    sx1276_write_reg(lc, SX1276_REG_IRQ_FLAGS, 0xFF);
    return false;
}

static void sx1276_start_rx (lora_chan_t *lc) {
    sx1276_write_reg(lc, SX1276_REG_FIFO_RX_BASE,  0x00);
    sx1276_write_reg(lc, SX1276_REG_FIFO_ADDR_PTR, 0x00);
    sx1276_write_reg(lc, SX1276_REG_IRQ_FLAGS,      0xFF);
    sx1276_write_reg(lc, SX1276_REG_OP_MODE, SX1276_MODE_RX_CONT);
}

/* =========================================================================
 * SX1262 command-level driver
 * ========================================================================= */

/* SX1262 command opcodes */
#define SX1262_CMD_SET_SLEEP             0x84
#define SX1262_CMD_SET_STANDBY           0x80
#define SX1262_CMD_SET_TX                0x83
#define SX1262_CMD_SET_RX                0x82
#define SX1262_CMD_SET_PACKET_TYPE       0x8A
#define SX1262_CMD_SET_RF_FREQUENCY      0x86
#define SX1262_CMD_SET_TX_PARAMS         0x8E
#define SX1262_CMD_SET_PA_CONFIG         0x95
#define SX1262_CMD_SET_MODULATION_PARAMS 0x8B
#define SX1262_CMD_SET_PACKET_PARAMS     0x8C
#define SX1262_CMD_SET_BUFFER_BASE_ADDR  0x8F
#define SX1262_CMD_GET_RX_BUFFER_STATUS  0x13
#define SX1262_CMD_GET_PACKET_STATUS     0x14
#define SX1262_CMD_GET_RSSI_INST         0x15
#define SX1262_CMD_READ_BUFFER           0x1E
#define SX1262_CMD_WRITE_BUFFER          0x0E
#define SX1262_CMD_WRITE_REGISTER        0x0D
#define SX1262_CMD_READ_REGISTER         0x1D
#define SX1262_CMD_SET_DIO2_RF_SWITCH    0x9D
#define SX1262_CMD_SET_DIO3_TCXO         0x97
#define SX1262_CMD_CALIBRATE_IMAGE       0x98
#define SX1262_CMD_CLR_IRQ_STATUS        0x02
#define SX1262_CMD_SET_IRQ_PARAMS        0x08
#define SX1262_CMD_GET_IRQ_STATUS        0x12
#define SX1262_CMD_GET_STATUS            0xC0

#define SX1262_IRQ_RX_DONE  0x0002
#define SX1262_IRQ_TX_DONE  0x0001
#define SX1262_IRQ_CRC_ERR  0x0040

/* GetStatus chipMode field (bits [6:4] of the returned status byte) */
#define SX1262_CHIP_MODE_TX     0x06
#define SX1262_CHIP_MODE_STDBY  0x02

static void sx1262_wait_busy (lora_chan_t *lc) {
    if (lc->pin_busy < 0) return;
    for (int i = 0; i < 10000; i++) {
        if (!gpio_read(lc->pin_busy)) return;
        usleep(100);
    }
    text_color_set(DW_COLOR_ERROR);
    dw_printf ("loraspi: SX1262 BUSY timeout on channel %d\n", lc->chan);
}

static void sx1262_cmd (lora_chan_t *lc, const uint8_t *tx, uint8_t *rx, int len) {
    sx1262_wait_busy(lc);
    spi_transfer(lc->spi_fd, lc->pin_cs, tx, rx, len);
}

static void sx1262_write_reg (lora_chan_t *lc, uint16_t addr, uint8_t val) {
    uint8_t tx[4] = { SX1262_CMD_WRITE_REGISTER,
                      (addr >> 8) & 0xFF, addr & 0xFF, val };
    uint8_t rx[4];
    sx1262_cmd(lc, tx, rx, 4);
}

static uint8_t sx1262_read_reg (lora_chan_t *lc, uint16_t addr) {
    uint8_t tx[5] = { SX1262_CMD_READ_REGISTER,
                      (addr >> 8) & 0xFF, addr & 0xFF, 0, 0 };
    uint8_t rx[5] = { 0 };
    sx1262_cmd(lc, tx, rx, 5);
    return rx[4];		/* one status byte comes before the data */
}

static void sx1262_reset (lora_chan_t *lc) {
    if (lc->pin_reset < 0) return;
    gpio_write(lc->pin_reset, 0);
    usleep(5000);   /* 5 ms low — was 200 µs; longer pulse ensures full reset */
    gpio_write(lc->pin_reset, 1);
    usleep(100000); /* 100 ms — was 10 ms; allows BUSY to settle after reset */
}

static bool sx1262_init (lora_chan_t *lc) {
    sx1262_reset(lc);

    /* Standby XOSC */
    uint8_t cmd[2] = { SX1262_CMD_SET_STANDBY, 0x01 };
    uint8_t rx[2];
    sx1262_cmd(lc, cmd, rx, 2);
    usleep(10000);

    /* TCXO control on DIO3 */
    if (lc->tcxo) {
        /* Voltage codes: 1.6=0 1.7=1 1.8=2 2.2=3 2.4=4 2.7=5 3.0=6 3.3=7 */
        uint8_t vcode = 2;  /* default 1.8 V */
        if      (lc->tcxo_voltage < 1.65f) vcode = 0;
        else if (lc->tcxo_voltage < 1.75f) vcode = 1;
        else if (lc->tcxo_voltage < 2.0f)  vcode = 2;
        else if (lc->tcxo_voltage < 2.3f)  vcode = 3;
        else if (lc->tcxo_voltage < 2.55f) vcode = 4;
        else if (lc->tcxo_voltage < 2.85f) vcode = 5;
        else if (lc->tcxo_voltage < 3.15f) vcode = 6;
        else                                vcode = 7;
        uint8_t tcxo_cmd[5] = { SX1262_CMD_SET_DIO3_TCXO, vcode, 0x00, 0x01, 0x40 }; /* 320 * 15.625 us = 5 ms */
        uint8_t tcxo_rx[5];
        sx1262_cmd(lc, tcxo_cmd, tcxo_rx, 5);
        usleep(10000);
    }

    /* DIO2 as RF switch — only when the hat has no external TX/RX enable GPIO pins.
     * If tx_en/rx_en are wired (e.g. MeshAdv), the GPIO driver controls the PA switch
     * directly and enabling DIO2 RF switch simultaneously causes a conflict. */
    if (lc->pin_tx_en < 0 && lc->pin_rx_en < 0) {
        uint8_t dio2_cmd[2] = { SX1262_CMD_SET_DIO2_RF_SWITCH, 0x01 };
        uint8_t dio2_rx[2];
        sx1262_cmd(lc, dio2_cmd, dio2_rx, 2);
    }

    /* Image calibration for the frequency band */
    uint8_t cal_cmd[3] = { SX1262_CMD_CALIBRATE_IMAGE, 0, 0 };
    if (lc->freq_mhz < 450.0f)       { cal_cmd[1] = 0x6B; cal_cmd[2] = 0x6F; }
    else if (lc->freq_mhz < 900.0f)  { cal_cmd[1] = 0xC1; cal_cmd[2] = 0xC5; }
    else                              { cal_cmd[1] = 0xD7; cal_cmd[2] = 0xDB; }
    uint8_t cal_rx[3];
    sx1262_cmd(lc, cal_cmd, cal_rx, 3);
    usleep(100000);

    /* LoRa packet type */
    uint8_t pt[2] = { SX1262_CMD_SET_PACKET_TYPE, 0x01 };
    uint8_t pt_rx[2];
    sx1262_cmd(lc, pt, pt_rx, 2);

    /* RF frequency */
    uint32_t frf = (uint32_t)(lc->freq_mhz * 1e6 / 0.95367431640625 + 0.5);                  /* rounded, not cut off: 32 MHz / 2^25 per step */
    uint8_t freq_cmd[5] = { SX1262_CMD_SET_RF_FREQUENCY,
        (frf >> 24) & 0xFF, (frf >> 16) & 0xFF,
        (frf >>  8) & 0xFF,  frf        & 0xFF };
    uint8_t freq_rx[5];
    sx1262_cmd(lc, freq_cmd, freq_rx, 5);

    /* PA config for SX1262 (22 dBm max) */
    uint8_t pa_cmd[5] = { SX1262_CMD_SET_PA_CONFIG, 0x04, 0x07, 0x00, 0x01 };
    uint8_t pa_rx[5];
    sx1262_cmd(lc, pa_cmd, pa_rx, 5);

    /* Datasheet 15.2: the PA clamps too early into a mismatched antenna unless bits 4:1 are set. */
    sx1262_write_reg(lc, 0x08D8, sx1262_read_reg(lc, 0x08D8) | 0x1E);

    /* TX params: power, ramp time (40 us = 0x04) */
    int8_t pwr = (int8_t)(lc->txpower > 22 ? 22 : lc->txpower);
    uint8_t tx_params[3] = { SX1262_CMD_SET_TX_PARAMS, (uint8_t)pwr, 0x04 };
    uint8_t tx_rx[3];
    sx1262_cmd(lc, tx_params, tx_rx, 3);

    /* Modulation params: SF, BW, CR, LDRO */
    /* BW codes: 7.81=0x00 10.42=0x08 15.63=0x01 20.83=0x09 31.25=0x02
                 41.67=0x0A 62.5=0x03 125=0x04 250=0x05 500=0x06 */
    uint8_t bw_code;
    if      (lc->bw_khz <= 8)   bw_code = 0x00;
    else if (lc->bw_khz <= 11)  bw_code = 0x08;
    else if (lc->bw_khz <= 16)  bw_code = 0x01;
    else if (lc->bw_khz <= 21)  bw_code = 0x09;
    else if (lc->bw_khz <= 32)  bw_code = 0x02;
    else if (lc->bw_khz <= 42)  bw_code = 0x0A;
    else if (lc->bw_khz <= 63)  bw_code = 0x03;
    else if (lc->bw_khz <= 125) bw_code = 0x04;
    else if (lc->bw_khz <= 250) bw_code = 0x05;
    else                         bw_code = 0x06;

    uint8_t cr_code = (uint8_t)(lc->cr - 4);   /* 4/5=1 4/6=2 4/7=3 4/8=4 */
    bool ldro = need_ldro(lc);
    uint8_t mod[5] = { SX1262_CMD_SET_MODULATION_PARAMS,
        (uint8_t)lc->sf, bw_code, cr_code, ldro ? 0x01 : 0x00 };
    uint8_t mod_rx[5];
    sx1262_cmd(lc, mod, mod_rx, 5);

    /* Packet params: preamble=8, explicit header, max payload=255, CRC on, IQ normal.
     * The payload CRC is on, as in the common LoRa APRS firmware.  A receiver that
     * checks the CRC (RadioLib setCRC(true), as in the common ESP32 iGate firmware)
     * rejects a frame whose header says "no CRC" as a damaged header.  When receiving,
     * the SX1262 follows the CRC flag in each packet's header, so this does not
     * change what is accepted. */
    uint8_t pkt[7] = { SX1262_CMD_SET_PACKET_PARAMS,
        0x00, 0x08,   /* preamble = 8 */
        0x00,         /* explicit header */
        0xFF,         /* max payload */
        0x01,         /* CRC on */
        0x00 };       /* standard IQ */
    uint8_t pkt_rx[7];
    sx1262_cmd(lc, pkt, pkt_rx, 7);

    /* Sync word: SX1262 uses 2 bytes at 0x0740/0x0741.
     * The SX1276-style single byte (e.g. 0x12) maps to SX1262 format by
     * expanding each nibble: e.g. 0x12 (LoRa-APRS) -> 0x1424.
     * Formula: high = (sw >> 4 & 0x0F) << 4 | 0x04
     *          low  = (sw      & 0x0F) << 4 | 0x04  */
    uint8_t sw_hi = (uint8_t)(((lc->sw >> 4) & 0x0F) << 4 | 0x04);
    uint8_t sw_lo = (uint8_t)(( lc->sw       & 0x0F) << 4 | 0x04);
    sx1262_write_reg(lc, 0x0740, sw_hi);
    sx1262_write_reg(lc, 0x0741, sw_lo);

    /* Buffer base addresses: TX=0x00, RX=0x00.  The radio is half duplex and the TX buffer is written before every send, so TX and RX can
     * share the whole 256 byte buffer.  With RX at 0x80 a received frame was limited to 128 bytes (a longer one would wrap into the TX area),
     * but LoRa APRS frames of 130 to 250 bytes are common (weather beacons, long comments, objects).  A LoRa payload is at most 255 bytes,
     * so from 0x00 it never wraps. */
    uint8_t buf_base[3] = { SX1262_CMD_SET_BUFFER_BASE_ADDR, 0x00, 0x00 };
    uint8_t buf_rx[3];
    sx1262_cmd(lc, buf_base, buf_rx, 3);

    /* Enable RX_DONE and TX_DONE IRQs on DIO1 */
    uint8_t irq_cmd[9] = { SX1262_CMD_SET_IRQ_PARAMS,
        0x00, 0x43,   /* IRQ mask: RX_DONE | TX_DONE | CRC_ERR */
        0x00, 0x43,   /* DIO1 mask */
        0x00, 0x00,   /* DIO2 mask */
        0x00, 0x00 }; /* DIO3 mask */
    uint8_t irq_rx[9];
    sx1262_cmd(lc, irq_cmd, irq_rx, 9);

    return true;
}

static int sx1262_receive (lora_chan_t *lc, uint8_t *buf, int maxlen,
                           int *rssi_out, float *snr_out) {
    /* Read and clear IRQ status */
    uint8_t get_irq[4] = { SX1262_CMD_GET_IRQ_STATUS, 0, 0, 0 };
    uint8_t irq_rx[4];
    sx1262_cmd(lc, get_irq, irq_rx, 4);
    /* irq_rx[0]=status, [1]=echoed status, [2]=IRQ[15:8], [3]=IRQ[7:0] */
    uint16_t irq = ((uint16_t)irq_rx[2] << 8) | irq_rx[3];

    /* Clear only the flags just read, so one that sets in the meantime is seen next time. */
    if (irq) {
        uint8_t clr[3] = { SX1262_CMD_CLR_IRQ_STATUS, irq_rx[2], irq_rx[3] };
        uint8_t clr_rx[3];
        sx1262_cmd(lc, clr, clr_rx, 3);
    }

    if (!(irq & SX1262_IRQ_RX_DONE)) return 0;
    if   (irq & SX1262_IRQ_CRC_ERR)  return -1;

    /* Get payload length and buffer offset */
    uint8_t get_buf[4] = { SX1262_CMD_GET_RX_BUFFER_STATUS, 0, 0, 0 };
    uint8_t buf_rx[4];
    sx1262_cmd(lc, get_buf, buf_rx, 4);
    /* SX1262 echoes status on both byte[0] and byte[1]; data starts at byte[2] */
    /* buf_rx[0]=status, [1]=status(echo), [2]=payloadLength, [3]=rxStartBufferPointer */
    int nb     = buf_rx[2];
    int offset = buf_rx[3];
    if (nb <= 0 || nb > maxlen) return -1;       /* RX base is 0x00 (sx1262_init), so even a 255 byte frame sits in the buffer without wrapping */

    /* Read buffer (fixed max 256 bytes payload) */
    uint8_t rd_cmd[256 + 3];
    uint8_t rd_rx[256 + 3];
    rd_cmd[0] = SX1262_CMD_READ_BUFFER;
    rd_cmd[1] = (uint8_t)offset;
    rd_cmd[2] = 0x00;   /* NOP status byte */
    memset(rd_cmd + 3, 0, nb);
    sx1262_cmd(lc, rd_cmd, rd_rx, nb + 3);
    memcpy(buf, rd_rx + 3, nb);

    /* Packet status: RSSI, SNR */
    /* GetPacketStatus: [0]=opcode echo, [1]=status (NOP), [2]=RssiPkt,
     * [3]=SnrPkt (int8, /4), [4]=SignalRssiPkt.  Needs 5 bytes. */
    uint8_t ps_cmd[5] = { SX1262_CMD_GET_PACKET_STATUS, 0, 0, 0, 0 };
    uint8_t ps_rx[5];
    sx1262_cmd(lc, ps_cmd, ps_rx, 5);
    *rssi_out = -(ps_rx[2] / 2);
    *snr_out  = (int8_t)ps_rx[3] / 4.0f;

    return nb;
}

static int s_debug_level = 0;	/* set by "-d L" */

void loraspi_set_debug (int level) {
    s_debug_level = level;
}

static bool sx1262_transmit (lora_chan_t *lc, const uint8_t *data, int len) {
    if (len > 255) return false;                 /* the payload length register is one byte */

    /* Go to STBY_RC before TX */
    uint8_t stby[2] = { SX1262_CMD_SET_STANDBY, 0x00 };   /* STBY_RC */
    uint8_t stby_rx[2];
    sx1262_cmd(lc, stby, stby_rx, 2);
    usleep(50000);  /* 50 ms — let chip settle */

    /* Enable TX path, disable RX path */
    if (lc->pin_tx_en >= 0) gpio_write(lc->pin_tx_en, 1);
    if (lc->pin_rx_en >= 0) gpio_write(lc->pin_rx_en, 0);

    /* Write buffer */
    uint8_t wr_cmd[256 + 2];
    uint8_t wr_rx[256 + 2];
    wr_cmd[0] = SX1262_CMD_WRITE_BUFFER;
    wr_cmd[1] = 0x00;   /* offset */
    memcpy(wr_cmd + 2, data, len);
    sx1262_cmd(lc, wr_cmd, wr_rx, len + 2);

    /* Packet params: set actual payload length; payload CRC on (see sx1262_init) */
    uint8_t pkt[7] = { SX1262_CMD_SET_PACKET_PARAMS,
        0x00, 0x08, 0x00, (uint8_t)len, 0x01, 0x00 };
    uint8_t pkt_rx[7];
    sx1262_cmd(lc, pkt, pkt_rx, 7);

    /* Datasheet 15.1: bit 2 of 0x0889 must be 0 for LoRa at 500 kHz and 1 otherwise, before each transmission. */
    uint8_t sens = sx1262_read_reg(lc, 0x0889);
    sx1262_write_reg(lc, 0x0889, lc->bw_khz == 500.0f ? (sens & ~0x04) : (sens | 0x04));

    /* SetTx: timeout=0 (no timeout) */
    uint8_t tx_cmd[4] = { SX1262_CMD_SET_TX, 0x00, 0x00, 0x00 };
    uint8_t tx_rx[4];
    sx1262_cmd(lc, tx_cmd, tx_rx, 4);

    /* Poll for TX completion, for as long as tx_timeout_ms() allows.
     * Primary:  GetIrqStatus — TX_DONE flag (bit 0) set when packet sent.
     * Fallback: GetStatus    — watch chipMode transition TX(0x06)→STDBY(0x02).
     *
     * seen_tx_mode guards against a false positive: if SetTx never moved the
     * chip into TX mode (e.g. an error), chipMode would already be 0x02 at
     * i=101 and we must NOT declare success prematurely. */
    bool ok = false;
    bool seen_tx_mode = false;
    uint16_t last_irq = 0;
    uint8_t  last_mode = 0;
    int timeout_ms = tx_timeout_ms(lc, len);
    for (int i = 0; i < timeout_ms; i++) {
        usleep(1000);

        /* --- GetIrqStatus check --- */
        uint8_t gi[4] = { SX1262_CMD_GET_IRQ_STATUS, 0, 0, 0 };
        uint8_t gr[4];
        sx1262_cmd(lc, gi, gr, 4);
        /* gr[0]=status, [1]=echoed status, [2]=IRQ[15:8], [3]=IRQ[7:0] */
        last_irq = ((uint16_t)gr[2] << 8) | gr[3];
        if (last_irq & SX1262_IRQ_TX_DONE) {
            uint8_t clr[3] = { SX1262_CMD_CLR_IRQ_STATUS, 0xFF, 0xFF };
            uint8_t clr_rx[3];
            sx1262_cmd(lc, clr, clr_rx, 3);
            ok = true;
            break;
        }

        /* --- GetStatus fallback (start checking after 100 ms) --- */
        if (i > 100) {
            uint8_t gs[2] = { SX1262_CMD_GET_STATUS, 0x00 };
            uint8_t gsr[2];
            sx1262_cmd(lc, gs, gsr, 2);
            /* Status byte in gsr[0] (received during command byte).
             * Bits [6:4] = chipMode: 0x06=TX  0x05=RX  0x02=STDBY_RC */
            last_mode = (gsr[0] >> 4) & 0x07;

            /* One-time diagnostic on first GetStatus read, only with "-d L" */
            if (i == 101 && s_debug_level >= 1) {
                text_color_set(DW_COLOR_DEBUG);
                dw_printf ("loraspi: TX poll: chipMode=0x%02X irq=0x%04X\n",
                           last_mode, last_irq);
            }

            if (last_mode == SX1262_CHIP_MODE_TX) {
                seen_tx_mode = true;
            } else if (seen_tx_mode) {
                /* Was TX, now left TX mode — packet sent, chip back in STDBY */
                uint8_t clr[3] = { SX1262_CMD_CLR_IRQ_STATUS, 0xFF, 0xFF };
                uint8_t clr_rx[3];
                sx1262_cmd(lc, clr, clr_rx, 3);
                ok = true;
                break;
            }
        }
    }

    if (!ok) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: SX1262 TX timeout: seen_tx=%d last_irq=0x%04X chipMode=0x%02X\n",
                   seen_tx_mode, last_irq, last_mode);
    }

    /* Restore RX path */
    if (lc->pin_tx_en >= 0) gpio_write(lc->pin_tx_en, 0);
    if (lc->pin_rx_en >= 0) gpio_write(lc->pin_rx_en, 1);

    return ok;
}

static void sx1262_start_rx (lora_chan_t *lc) {
    /* Enable RX path, disable TX path */
    if (lc->pin_tx_en >= 0) gpio_write(lc->pin_tx_en, 0);
    if (lc->pin_rx_en >= 0) gpio_write(lc->pin_rx_en, 1);

    /* sx1262_transmit sets the payload length to the length of the frame it sent, and in receive mode that field is the largest payload the
     * receiver accepts.  Put it back to 255 (the same parameters as sx1262_init) so a longer frame is not refused after a transmit. */
    uint8_t pkt[7] = { SX1262_CMD_SET_PACKET_PARAMS, 0x00, 0x08, 0x00, 0xFF, 0x01, 0x00 };
    uint8_t pkt_rx[7];
    sx1262_cmd(lc, pkt, pkt_rx, 7);

    uint8_t clr[3] = { SX1262_CMD_CLR_IRQ_STATUS, 0xFF, 0xFF };
    uint8_t clr_rx[3];
    sx1262_cmd(lc, clr, clr_rx, 3);
    /* SetRx: timeout=0xFFFFFF = continuous */
    uint8_t rx_cmd[4] = { SX1262_CMD_SET_RX, 0xFF, 0xFF, 0xFF };
    uint8_t rx_rx[4];
    sx1262_cmd(lc, rx_cmd, rx_rx, 4);
}

/* =========================================================================
 * Chip-agnostic wrappers
 * ========================================================================= */

static bool chip_init (lora_chan_t *lc) {
    if (lc->chip == LORA_CHIP_SX1276) return sx1276_init(lc);
    if (lc->chip == LORA_CHIP_SX1262) return sx1262_init(lc);
    return false;
}

static void chip_start_rx (lora_chan_t *lc) {
    if (lc->chip == LORA_CHIP_SX1276) sx1276_start_rx(lc);
    if (lc->chip == LORA_CHIP_SX1262) sx1262_start_rx(lc);
}

static int chip_receive (lora_chan_t *lc, uint8_t *buf, int maxlen,
                         int *rssi, float *snr) {
    if (lc->chip == LORA_CHIP_SX1276)
        return sx1276_receive(lc, buf, maxlen, rssi, snr);
    if (lc->chip == LORA_CHIP_SX1262)
        return sx1262_receive(lc, buf, maxlen, rssi, snr);
    return 0;
}

static bool chip_transmit (lora_chan_t *lc, const uint8_t *data, int len) {
    bool ok;
    if (lc->chip == LORA_CHIP_SX1276) ok = sx1276_transmit(lc, data, len);
    else if (lc->chip == LORA_CHIP_SX1262) ok = sx1262_transmit(lc, data, len);
    else ok = false;
    /* Return to continuous RX after TX */
    chip_start_rx(lc);
    return ok;
}

/* =========================================================================
 * TNC2 <-> AX.25 helpers
 * =========================================================================
 *
 * LoRa APRS uses TNC2 ASCII text on the air.  Dire Wolf works with binary
 * AX.25 packet objects internally.  These helpers bridge the two.
 *
 * On receive: strip 3-byte header, pass TNC2 text to ax25_from_text().
 * On transmit: ax25_to_text() → prepend header → send over LoRa.
 */

#define LORA_PREAMBLE_LEN 3
static const uint8_t LORA_PREAMBLE[LORA_PREAMBLE_LEN] = { 0x3C, 0xFF, 0x01 };

/* =========================================================================
 * RX thread
 * ========================================================================= */
/* Instantaneous (channel) RSSI while in RX -- used for noise-floor logging */
static int sx1262_rssi_inst (lora_chan_t *lc) {
    uint8_t cmd[3] = { SX1262_CMD_GET_RSSI_INST, 0, 0 };
    uint8_t rx[3];
    sx1262_cmd(lc, cmd, rx, 3);
    return -(rx[2] / 2);
}

static int sx1276_rssi_inst (lora_chan_t *lc) {
    int off = (lc->freq_mhz < 600.0f) ? -164 : -157;
    return off + sx1276_read_reg(lc, SX1276_REG_RSSI_VALUE);
}

static int chip_rssi_inst (lora_chan_t *lc) {
    if (lc->chip == LORA_CHIP_SX1262) return sx1262_rssi_inst(lc);
    return sx1276_rssi_inst(lc);
}

static void *rx_thread (void *arg) {
    lora_chan_t *lc = (lora_chan_t *)arg;
    uint8_t buf[256];

    /* Noise floor: sample idle channel RSSI ~1/s, report every 60 s */
    int nf_tick = 0, nf_n = 0, nf_min = 0, nf_max = -200;
    double nf_pwr = 0.0;
    time_t nf_start = time(NULL);

    pthread_mutex_lock(&lc->spi_lock);
    chip_start_rx(lc);
    pthread_mutex_unlock(&lc->spi_lock);

    while (lc->running) {
        int rssi = 0;
        float snr = 0.0f;
        pthread_mutex_lock(&lc->spi_lock);
        int nb = chip_receive(lc, buf, sizeof(buf), &rssi, &snr);
        pthread_mutex_unlock(&lc->spi_lock);

        if (nb <= 0 && ++nf_tick >= 100) {
            nf_tick = 0;
            pthread_mutex_lock(&lc->spi_lock);
            int r = chip_rssi_inst(lc);
            pthread_mutex_unlock(&lc->spi_lock);
            if (nf_n == 0 || r < nf_min) nf_min = r;
            if (r > nf_max) nf_max = r;
            nf_pwr += pow(10.0, r / 10.0);
            nf_n++;
        }
        if (time(NULL) - nf_start >= 60) {
            if (nf_n > 0) {
                text_color_set(DW_COLOR_INFO);
                dw_printf ("loraspi: noise floor ch%d: avg %.1f dBm  min %d  max %d  (n=%d)\n",
                           lc->chan, 10.0 * log10(nf_pwr / nf_n), nf_min, nf_max, nf_n);
            }
            nf_n = 0; nf_max = -200; nf_pwr = 0.0;
            nf_start = time(NULL);
        }

        if (nb > 0) {
            /* Strip LoRa APRS header (0x3C 0xFF 0x01) if present */
            uint8_t *payload = buf;
            int plen = nb;
            if (plen >= LORA_PREAMBLE_LEN &&
                memcmp(payload, LORA_PREAMBLE, LORA_PREAMBLE_LEN) == 0) {
                payload += LORA_PREAMBLE_LEN;
                plen    -= LORA_PREAMBLE_LEN;
            }
            if (plen <= 0) goto next;

            /* Strip a trailing CR/LF some senders add.  Nothing else is removed:
             * spaces, NULs and any other byte are part of the packet. */
            while (plen > 0 && (payload[plen - 1] == '\r' || payload[plen - 1] == '\n'))
                plen--;

            /* Drop silently if nothing remains after stripping */
            if (plen <= 0) goto next;

            /* Split TNC2 at the first ':' into addresses and information.  Only the
             * address part goes through ax25_from_text (it is text); the information
             * field is set by length, so a NUL does not cut it short and text such
             * as "<0x0d>" is not turned into a byte. */
            uint8_t *colon = memchr(payload, ':', plen);
            int addrs_len = colon ? (int)(colon - payload) : -1;
            char addrs[256];
            packet_t pp = NULL;
            if (addrs_len > 0 && memchr(payload, '\0', addrs_len) == NULL) {
                memcpy(addrs, payload, addrs_len);
                addrs[addrs_len] = ':';
                addrs[addrs_len + 1] = '\0';
                pp = ax25_from_text(addrs, 1);
                if (pp != NULL)
                    ax25_set_info(pp, colon + 1, plen - addrs_len - 1);
            }
            if (pp == NULL) {
                text_color_set(DW_COLOR_ERROR);
                dw_printf ("loraspi: failed to parse: ");
                ax25_safe_print ((char *)payload, plen, 1);
                dw_printf ("  RSSI=%d dBm  SNR=%.1f dB\n", rssi, snr);
                goto next;
            }

            /* Build signal level struct for display */
            alevel_t alevel;
            memset(&alevel, 0, sizeof(alevel));
            alevel.rec = rssi;

            /* Build spectrum string: "LoRa RSSI=-NNNdBm SNR=X.XdB".  Dire Wolf prints
             * it on a line of its own above the packet. */
            char spectrum[48];
            snprintf(spectrum, sizeof(spectrum), "LoRa RSSI=%ddBm SNR=%.1fdB", rssi, snr);

            /* Inject into Dire Wolf frame queue */
            dlq_rec_frame(lc->chan, -3, 0, pp, alevel, fec_type_none, RETRY_NONE, spectrum);
        }

    next:
        /* 10 ms poll interval — low CPU, ~100 Hz check rate */
        usleep(10000);
    }
    return NULL;
}

/* =========================================================================
 * TX thread
 * ========================================================================= */
static void *tx_thread (void *arg) {
    lora_chan_t *lc = (lora_chan_t *)arg;
    uint8_t data[256];
    int len;

    while (lc->running) {
        txq_pop(&lc->txq, data, &len);
        if (!lc->running) break;

        pthread_mutex_lock(&lc->spi_lock);
        bool ok = chip_transmit(lc, data, len);
        pthread_mutex_unlock(&lc->spi_lock);

        text_color_set(ok ? DW_COLOR_XMIT : DW_COLOR_ERROR);
        dw_printf ("loraspi: TX %s (%d bytes)\n", ok ? "OK" : "FAILED", len);
    }
    return NULL;
}

/* =========================================================================
 * Public API
 * ========================================================================= */

void loraspi_init (struct audio_s *pa) {
    for (int chan = 0; chan < MAX_TOTAL_CHANS; chan++) {
        if (pa->chan_medium[chan] != MEDIUM_LORA) continue;

        if (s_lora_count >= MAX_LORA_CHANS) {
            text_color_set(DW_COLOR_ERROR);
            dw_printf ("loraspi: too many LORA channels (max %d)\n", MAX_LORA_CHANS);
            continue;
        }

        lora_chan_t *lc = &s_lora[s_lora_count++];
        memset(lc, 0, sizeof(*lc));
        lc->chan = chan;
        lc->chip = pa->lora_chip[chan];

        /* RF parameters */
        lc->freq_mhz = pa->lora_freq_mhz[chan];
        lc->sf       = pa->lora_sf[chan];
        lc->bw_khz   = pa->lora_bw_khz[chan];
        lc->cr       = pa->lora_cr[chan];
        lc->sw       = pa->lora_sw[chan];
        lc->txpower  = pa->lora_txpower[chan];
        int max_pwr  = pa->lora_max_txpower[chan];
        if (max_pwr > 0 && lc->txpower > max_pwr) {
            /* Complain only if the user asked for this power; the 20 dBm default just follows the hardware. */
            if (pa->lora_txpower_set[chan]) {
                text_color_set(DW_COLOR_ERROR);
                dw_printf ("LoRa channel %d: LORATXPOWER %d dBm exceeds hardware limit of %d dBm — clamping.\n",
                           chan, lc->txpower, max_pwr);
            }
            lc->txpower = max_pwr;
        }

        /* Tell the user what comes out of the antenna connector, if we know. */
        {
            const hw_profile_t *hp = find_profile(pa->lora_hw[chan]);
            float ant;
            text_color_set(DW_COLOR_INFO);
            if (antenna_power_dbm(hp, lc->txpower, &ant)) {
                dw_printf ("LoRa channel %d: LORATXPOWER %d dBm at the chip, about %.1f dBm (%.2f W) at the antenna connector (module manual).\n",
                           chan, lc->txpower, ant, powf(10.0f, ant / 10.0f) / 1000.0f);
            }
            else if (hp && hp->ant_pts) {
                dw_printf ("LoRa channel %d: LORATXPOWER %d dBm at the chip; the module manual gives antenna power only for %d to %d dBm.\n",
                           chan, lc->txpower, hp->ant_pts[0].chip_dbm, hp->ant_pts[hp->n_ant_pts-1].chip_dbm);
            }
        }

        /* Hardware pins */
        lc->pin_cs    = pa->lora_pin_cs[chan];
        lc->pin_reset = pa->lora_pin_reset[chan];
        lc->pin_irq   = pa->lora_pin_irq[chan];
        lc->pin_busy  = pa->lora_pin_busy[chan];
        lc->pin_tx_en = pa->lora_pin_tx_en[chan];
        lc->pin_rx_en = pa->lora_pin_rx_en[chan];
        lc->pa_boost  = pa->lora_pa_boost[chan];
        lc->tcxo      = pa->lora_tcxo[chan];
        lc->tcxo_voltage = pa->lora_tcxo_voltage[chan];

        /* Set up GPIO */
        gpio_setup_out(lc->pin_cs,    1);
        gpio_setup_out(lc->pin_reset, 1);
        gpio_setup_in (lc->pin_irq);
        gpio_setup_in (lc->pin_busy);
        gpio_setup_out(lc->pin_tx_en, 0);
        gpio_setup_out(lc->pin_rx_en, 0);

        /* Open SPI */
        lc->spi_fd = spi_open(pa->lora_spi_bus[chan], pa->lora_spi_dev[chan],
                              pa->lora_spi_speed[chan] > 0 ?
                                  (uint32_t)pa->lora_spi_speed[chan] : 2000000U);
        if (lc->spi_fd < 0) {
            exit (EXIT_FAILURE);	/* Don't run on with a LoRa channel that can't work. */
        }

        /* Initialise chip */
        if (!chip_init(lc)) {
            exit (EXIT_FAILURE);	/* Don't run on with a LoRa channel that can't work. */
        }

        text_color_set(DW_COLOR_INFO);
        dw_printf ("LoRa channel %d: %.3f MHz  SF%d  BW%.1f kHz  CR 4/%d  %s\n",
            chan, lc->freq_mhz, lc->sf, lc->bw_khz, lc->cr,
            lc->chip == LORA_CHIP_SX1276 ? "SX1276" : "SX1262");

        /* Start threads */
        txq_init(&lc->txq);
        pthread_mutex_init(&lc->spi_lock, NULL);
        lc->running = true;
        pthread_create(&lc->rx_thread, NULL, rx_thread, lc);
        pthread_create(&lc->tx_thread, NULL, tx_thread, lc);
    }
}

void loraspi_send_packet (int chan, packet_t pp) {
    /* Find the lora_chan_t for this channel */
    lora_chan_t *lc = NULL;
    for (int i = 0; i < s_lora_count; i++) {
        if (s_lora[i].chan == chan) { lc = &s_lora[i]; break; }
    }
    if (!lc) return;

    /* LoRa APRS carries only APRS: a UI frame with PID F0 (no layer 3).  The TNC2
     * text has no room for the control field or PID, so any other frame (a
     * connected-mode SABM, I frame, RR, ...) would go out looking like an APRS
     * packet.  Refuse it instead. */
    if (!ax25_is_aprs(pp)) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: not an APRS frame (needs UI with PID F0) — not sent on LoRa\n");
        return;
    }

    /* Convert AX.25 packet to TNC2 text: the address part, then the information
     * field copied by length so that a NUL or any other byte goes out as it is. */
    char addrs[AX25_MAX_ADDRS * AX25_MAX_ADDR_LEN + 8];
    ax25_format_addrs(pp, addrs);
    int addrs_len = (int)strlen(addrs);
    unsigned char *pinfo;
    int info_len = ax25_get_info(pp, &pinfo);
    if (info_len < 0) info_len = 0;

    /* Build wire payload: header + TNC2 */
    uint8_t payload[256];
    int total = LORA_PREAMBLE_LEN + addrs_len + info_len;
    if (total > 255) {		/* LoRa payload length is one byte */
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: TX packet too long (%d bytes) — dropped\n", total);
        return;
    }
    memcpy(payload, LORA_PREAMBLE, LORA_PREAMBLE_LEN);
    memcpy(payload + LORA_PREAMBLE_LEN, addrs, addrs_len);
    memcpy(payload + LORA_PREAMBLE_LEN + addrs_len, pinfo, info_len);

    if (!txq_push(&lc->txq, payload, total)) {
        text_color_set(DW_COLOR_ERROR);
        dw_printf ("loraspi: TX queue full — packet dropped\n");
    }
}

/*
 * loraspi_apply_profile  —  copy pin/chip settings from a named hardware
 * profile into pa for the given channel.  Returns 0 on success, -1 if the
 * profile name is unknown.  Called from config.c when the LORAHW directive
 * is parsed.
 */
int loraspi_apply_profile (int chan, const char *name, struct audio_s *pa) {
    const hw_profile_t *p = find_profile(name);
    if (!p) return -1;
    pa->lora_chip[chan]         = p->chip;
    pa->lora_spi_bus[chan]      = p->spi_bus;
    pa->lora_spi_dev[chan]      = p->spi_dev;
    pa->lora_pin_cs[chan]       = p->pin_cs;
    pa->lora_pin_reset[chan]    = p->pin_reset;
    pa->lora_pin_irq[chan]      = p->pin_irq;
    pa->lora_pin_busy[chan]     = p->pin_busy;
    pa->lora_pin_tx_en[chan]    = p->pin_tx_en;
    pa->lora_pin_rx_en[chan]    = p->pin_rx_en;
    pa->lora_pa_boost[chan]     = p->pa_boost ? 1 : 0;
    pa->lora_tcxo[chan]         = p->tcxo     ? 1 : 0;
    pa->lora_tcxo_voltage[chan] = p->tcxo_voltage;
    pa->lora_max_txpower[chan]  = p->max_tx_power_dbm;
    strlcpy (pa->lora_hw[chan], p->name, sizeof(pa->lora_hw[chan]));
    return 0;
}

#endif /* __linux__ */
