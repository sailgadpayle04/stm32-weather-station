/* Desk clock and weather station for the Nucleo-F446RE.
 *   PC       USART2  PA2/PA3 (ST-LINK virtual COM port)          115200 8N1
 *   ESP-01   USART3  PC10 (TX) -> ESP RX, PC11 (RX) <- ESP TX    115200 8N1
 *   Display  3.5" ILI9488 Uno shield, 8-bit parallel
 *
 * Fetches the weather and the time every 10 minutes. Anything the PC sends goes straight to
 * the ESP-01, and automatic fetching pauses until the PC has been quiet for a
 * minute. Lines starting with '!' are commands for this firmware:
 *   !place LAT LON NAME    !refresh
 */
#include <stdint.h>
#include <string.h>

#define REG(a) (*(volatile uint32_t *)(a))

typedef struct { uint8_t w; uint32_t offset; } glyph_t;
typedef struct { uint8_t h; const uint8_t *data; glyph_t glyph[96]; } font_t;
#include "font.h"

#define GPIOA 0x40020000u
#define GPIOB 0x40020400u
#define GPIOC 0x40020800u
#define MODER(p) REG((p) + 0x00)
#define OSPEEDR(p) REG((p) + 0x08)
#define PUPDR(p) REG((p) + 0x0C)
#define IDR(p) REG((p) + 0x10)
#define BSRR(p) REG((p) + 0x18)
#define AFR(p, hi) REG((p) + 0x20 + 4 * (hi))

#define PC_UART 0x40004400u  /* USART2 */
#define ESP_UART 0x40004800u /* USART3 */
#define SR(u) REG((u) + 0x00)
#define DR(u) REG((u) + 0x04)

/* ---------- time and serial ports ---------- */

typedef struct { volatile uint8_t data[2048]; volatile uint32_t in, out; } fifo_t;
static fifo_t pc_rx, esp_rx;
static volatile uint32_t ms;

static void SysTick_Handler(void) { ms++; }
static void receive(uint32_t u, fifo_t *f)
{
    if (SR(u) & ((1u << 5) | (1u << 3))) {          /* data or overrun */
        f->data[f->in % sizeof f->data] = (uint8_t)DR(u);
        f->in++;
    }
}
static void USART2_Handler(void) { receive(PC_UART, &pc_rx); }
static void USART3_Handler(void) { receive(ESP_UART, &esp_rx); }

static int take(fifo_t *f)
{
    if (f->in == f->out) return -1;
    int c = f->data[f->out % sizeof f->data];
    f->out++;
    return c;
}

static void send(uint32_t u, const char *s, uint32_t n)
{
    while (n--) {
        while (!(SR(u) & (1u << 7))) {}
        DR(u) = (uint8_t)*s++;
    }
}
static void send_str(uint32_t u, const char *s) { send(u, s, strlen(s)); }

static void delay_ms(uint32_t n) { uint32_t t = ms; while (ms - t <= n) {} }

static void uart_pin(uint32_t port, uint32_t pin)
{
    AFR(port, pin / 8) |= 7u << (4 * (pin % 8));    /* AF7 */
    PUPDR(port) |= 1u << (2 * pin);
    MODER(port) |= 2u << (2 * pin);
}
static void uart_init(uint32_t u)
{
    REG(u + 0x08) = 139;                                         /* 16 MHz / 115200 */
    REG(u + 0x0C) = (1u << 13) | (1u << 5) | (1u << 3) | (1u << 2); /* on, RX irq, TX, RX */
}

/* ---------- display ---------- */

typedef struct { uint32_t port; uint8_t pin; } pin_t;
/* D0..D7 are the Uno pins D8 D9 D2 D3 D4 D5 D6 D7. */
static const pin_t lcd_data[8] = {{GPIOA, 9}, {GPIOC, 7}, {GPIOA, 10}, {GPIOB, 3},
                                  {GPIOB, 5}, {GPIOB, 4}, {GPIOB, 10}, {GPIOA, 8}};
static const pin_t lcd_rd = {GPIOA, 0}, lcd_wr = {GPIOA, 1}, lcd_rs = {GPIOA, 4},
                   lcd_cs = {GPIOB, 0}, lcd_rst = {GPIOC, 1};

#define LCD_W 480
#define LCD_H 320
#define LCD_ROTATION 0x28   /* use 0xE8 if the picture is upside down */

static uint32_t mask_a[256], mask_b[256], mask_c[256];  /* BSRR words for each data byte */

static void pin_set(pin_t p, int v) { BSRR(p.port) = 1u << (p.pin + (v ? 0 : 16)); }
static void pin_out(pin_t p)
{
    OSPEEDR(p.port) |= 2u << (2 * p.pin);
    MODER(p.port) = (MODER(p.port) & ~(3u << (2 * p.pin))) | (1u << (2 * p.pin));
}

static inline void lcd_byte(uint8_t b)
{
    BSRR(GPIOA) = 1u << (1 + 16);       /* WR low */
    BSRR(GPIOA) = mask_a[b];
    BSRR(GPIOB) = mask_b[b];
    BSRR(GPIOC) = mask_c[b];
    __asm__("nop");
    BSRR(GPIOA) = 1u << 1;              /* WR high: display latches the byte */
}
static void lcd_cmd(uint8_t c) { pin_set(lcd_rs, 0); lcd_byte(c); pin_set(lcd_rs, 1); }
static inline void lcd_pixel(uint16_t c) { lcd_byte((uint8_t)(c >> 8)); lcd_byte((uint8_t)c); }

static void lcd_window(int x, int y, int w, int h)
{
    int x2 = x + w - 1, y2 = y + h - 1;
    lcd_cmd(0x2A); lcd_byte(x >> 8); lcd_byte(x); lcd_byte(x2 >> 8); lcd_byte(x2);
    lcd_cmd(0x2B); lcd_byte(y >> 8); lcd_byte(y); lcd_byte(y2 >> 8); lcd_byte(y2);
    lcd_cmd(0x2C);
}

static void rect(int x, int y, int w, int h, uint16_t c)
{
    if (w <= 0 || h <= 0) return;
    lcd_window(x, y, w, h);
    for (int n = w * h; n; n--) lcd_pixel(c);
}

static void disc(int cx, int cy, int r, uint16_t c)
{
    for (int y = -r, x; y <= r; y++) {
        for (x = r; x * x + y * y > r * r; x--) {}
        rect(cx - x, cy + y, 2 * x + 1, 1, c);
    }
}

static int text_width(const font_t *f, const char *s)
{
    int w = 0;
    while (*s) w += f->glyph[*s++ - 32].w;
    return w;
}

/* Draws s in a box w wide, clearing the rest of the box, so old text never shows. */
static void text(const font_t *f, int x, int y, int w, const char *s, uint16_t fg, uint16_t bg)
{
    uint16_t shade[16];
    for (int i = 0; i < 16; i++) {
        int r = ((fg >> 11) * i + (bg >> 11) * (15 - i)) / 15;
        int g = (((fg >> 5) & 63) * i + ((bg >> 5) & 63) * (15 - i)) / 15;
        int b = ((fg & 31) * i + (bg & 31) * (15 - i)) / 15;
        shade[i] = (uint16_t)((r << 11) | (g << 5) | b);
    }
    for (; *s; s++) {
        const glyph_t *g = &f->glyph[*s - 32];
        if (g->w > w) break;
        if (!g->w) continue;
        lcd_window(x, y, g->w, f->h);
        const uint8_t *p = f->data + g->offset;
        for (int i = 0, n = g->w * f->h; i < n; i++)
            lcd_pixel(shade[i & 1 ? p[i / 2] & 15 : p[i / 2] >> 4]);
        x += g->w;
        w -= g->w;
    }
    rect(x, y, w, f->h, bg);
}

static void lcd_init(void)
{
    static const uint8_t setup[] = {    /* command, argument count, arguments */
        0xC0, 2, 0x17, 0x15,  0xC1, 1, 0x41,  0xC5, 3, 0x00, 0x12, 0x80,    /* power, contrast */
        0x36, 1, LCD_ROTATION,  0x3A, 1, 0x55,                              /* 16-bit colour */
        0xB1, 1, 0xA0,  0xB4, 1, 0x02,  0xB6, 3, 0x02, 0x02, 0x3B,
    };
    for (int b = 0; b < 256; b++)
        for (int i = 0; i < 8; i++) {
            uint32_t *m = lcd_data[i].port == GPIOA ? mask_a : lcd_data[i].port == GPIOB ? mask_b : mask_c;
            m[b] |= 1u << (lcd_data[i].pin + (b >> i & 1 ? 0 : 16));
        }
    const pin_t control[] = {lcd_rd, lcd_wr, lcd_rs, lcd_cs, lcd_rst};
    for (int i = 0; i < 5; i++) { pin_set(control[i], 1); pin_out(control[i]); }
    for (int i = 0; i < 8; i++) pin_out(lcd_data[i]);

    pin_set(lcd_rst, 0); delay_ms(20);
    pin_set(lcd_rst, 1); delay_ms(150);
    pin_set(lcd_cs, 0);                 /* the display is alone on this bus */
    for (uint32_t i = 0; i < sizeof setup; ) {
        lcd_cmd(setup[i++]);
        for (int n = setup[i++]; n; n--) lcd_byte(setup[i++]);
    }
    lcd_cmd(0x11); delay_ms(130);       /* leave sleep */
}

/* ---------- saved location (last flash sector, untouched when reflashing) ---------- */

typedef struct { uint32_t magic; char lat[12], lon[12], name[28]; } place_t;
#define SAVED ((const place_t *)0x08060000)
#define MAGIC 0x57454131u
static place_t place = {MAGIC, "28.6100", "77.2100", "New Delhi"};

static int save_place(const place_t *p)
{
    volatile uint32_t *const cr = &REG(0x40023C10), *const sr = &REG(0x40023C0C);
    REG(0x40023C04) = 0x45670123; REG(0x40023C04) = 0xCDEF89AB;         /* unlock */
    *cr = (2u << 8) | (7u << 3) | (1u << 1);                            /* erase sector 7 */
    *cr |= 1u << 16;
    while (*sr & (1u << 16)) {}
    *cr = (2u << 8) | 1u;                                               /* program words */
    for (uint32_t i = 0; i < sizeof *p / 4; i++) {
        REG((uint32_t)SAVED + 4 * i) = ((const uint32_t *)p)[i];
        while (*sr & (1u << 16)) {}
    }
    *cr = 1u << 31;                                                     /* lock */
    return memcmp(SAVED, p, sizeof *p) == 0;
}

/* ---------- clock ---------- */

/* Local time in seconds since 1970, set from the web server's Date header on every update. */
static uint32_t clock_base, clock_base_ms;
static uint32_t now(void) { return clock_base + (ms - clock_base_ms) / 1000; }

typedef struct { int year, month, day; } date_t;

static uint32_t days_from_date(int y, int m, int d)     /* days since 1970-01-01 */
{
    y -= m <= 2;                                        /* count years from March */
    uint32_t doy = (uint32_t)(153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + (uint32_t)d - 1;
    return (uint32_t)(365 * y + y / 4 - y / 100 + y / 400) + doy - 719468;
}

static date_t date_from_days(uint32_t days)
{
    date_t r = {1970, 1, 1};
    while (days >= days_from_date(r.year + 1, 1, 1)) r.year++;
    while (r.month < 12 && days >= days_from_date(r.year, r.month + 1, 1)) r.month++;
    r.day = (int)(days - days_from_date(r.year, r.month, 1)) + 1;
    return r;
}

static const char weekdays[] = "ThuFriSatSunMonTueWed";     /* 1970-01-01 was a Thursday */
static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

static char *put_name(char *out, const char *names, uint32_t i)
{
    memcpy(out, names + 3 * i, 3);
    return out + 3;
}
static char *put_2(char *out, uint32_t v)
{
    *out++ = (char)('0' + v / 10);
    *out++ = (char)('0' + v % 10);
    return out;
}

/* ---------- screen ---------- */

#define RGB(r, g, b) (uint16_t)(((r) >> 3) << 11 | ((g) >> 2) << 5 | (b) >> 3)
#define BG RGB(12, 20, 38)
#define CARD RGB(28, 42, 70)
#define WHITE RGB(255, 255, 255)
#define GREY RGB(160, 176, 200)
#define SUN RGB(255, 196, 40)
#define MOON RGB(245, 235, 180)
#define CLOUD RGB(200, 210, 225)
#define WATER RGB(80, 170, 255)

#define CARD_Y 198
#define DAY_X(i) (20 + 98 * (i))    /* three forecast cards, 90 wide */
#define AQI_X 314                   /* air quality card, 146 wide */

static uint32_t shown_minute;       /* 0 = redraw the clock */

static void status(const char *s) { text(&font_small, 20, 292, 440, s, GREY, BG); }

static void draw_clock(void)
{
    if (!clock_base) return;
    uint32_t minute = now() / 60, day = minute / 1440;
    if (minute == shown_minute) return;

    char s[16], *p = put_2(s, minute / 60 % 24);
    *p++ = ':';
    *put_2(p, minute % 60) = 0;
    text(&font_big, 14, 30, 270, s, WHITE, BG);

    if (!shown_minute || day != shown_minute / 1440) {
        date_t d = date_from_days(day);
        p = put_name(s, weekdays, day % 7);
        *p++ = ' ';
        p = put_2(p, (uint32_t)d.day);
        *p++ = ' ';
        *put_name(p, months, (uint32_t)d.month - 1) = 0;
        int w = text_width(&font_small, s);
        rect(300, 2, 160 - w, font_small.h, BG);
        text(&font_small, 460 - w, 2, w, s, GREY, BG);
    }
    shown_minute = minute;
}

static void draw_frame(void)
{
    rect(0, 0, LCD_W, LCD_H, BG);
    text(&font_small, 20, 2, 275, place.name, WHITE, BG);
    text(&font_big, 14, 30, 270, "--:--", GREY, BG);
    for (int i = 0; i < 3; i++) rect(DAY_X(i), CARD_Y, 90, 92, CARD);
    rect(AQI_X, CARD_Y, 146, 92, CARD);
    text(&font_small, AQI_X + 8, CARD_Y + 1, 128, "Air quality", GREY, CARD);
    shown_minute = 0;
}

static const char *describe(int code)
{
    if (code == 0) return "Clear";
    if (code == 1) return "Mainly clear";
    if (code == 2) return "Partly cloudy";
    if (code == 3) return "Overcast";
    if (code <= 48) return "Fog";
    if (code <= 57) return "Drizzle";
    if (code <= 67) return "Rain";
    if (code <= 77) return "Snow";
    if (code <= 82) return "Showers";
    if (code <= 86) return "Snow showers";
    return "Thunderstorm";
}

/* Icon in a box 130 x 100 scaled by s/8, with its corner at x, y. */
static void draw_icon(int x, int y, int s, int code, int day, uint16_t bg)
{
#define S(v) ((v) * s / 8)
    rect(x, y, S(130), S(100), bg);
    if (code <= 2) {
        int part = code == 2;
        disc(x + S(part ? 90 : 66), y + S(38), S(part ? 28 : 36), day ? SUN : MOON);
        if (!day) disc(x + S(part ? 76 : 50), y + S(part ? 28 : 26), S(part ? 24 : 32), bg);
        if (!part) return;
    }
    disc(x + S(36), y + S(54), S(18), CLOUD);
    disc(x + S(62), y + S(40), S(26), CLOUD);
    disc(x + S(88), y + S(54), S(18), CLOUD);
    rect(x + S(36), y + S(52), S(53), S(21), CLOUD);
    if (code >= 95) {
        for (int i = 0; i < S(24); i++)
            rect(x + S(i < S(12) ? 68 : 74) - i / 2, y + S(74) + i, S(6), 1, SUN);
    } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        for (int i = 0; i < 3; i++) disc(x + S(40 + 22 * i), y + S(88), S(7), WHITE);
    } else if (code >= 51) {
        for (int i = 0; i < 3; i++) rect(x + S(40 + 22 * i), y + S(78), S(8), S(code <= 57 ? 8 : 18), WATER);
    } else if (code >= 45) {
        for (int i = 0; i < 2; i++) rect(x + S(22), y + S(80 + 10 * i), S(80), S(5), GREY);
    }
#undef S
}

/* ---------- reading the replies ---------- */

static int to_int(const char *s)
{
    int neg = *s == '-', v = 0;
    for (s += neg; *s >= '0' && *s <= '9'; s++) v = v * 10 + *s - '0';
    return neg ? -v : v;
}

static int to_rounded(const char *s)    /* "18.6" -> 19, "-0.4" -> 0 */
{
    const char *dot = strchr(s, '.');
    int v = to_int(s);
    if (dot && dot[1] >= '5') v += *s == '-' ? -1 : 1;
    return v;
}

static char *put_int(char *out, int v)
{
    if (v < 0) { *out++ = '-'; v = -v; }
    if (v >= 100) *out++ = (char)('0' + v / 100 % 10);
    if (v >= 10) *out++ = (char)('0' + v / 10 % 10);
    *out++ = (char)('0' + v % 10);
    return out;
}

/* Copies number `index` after key out of json; 0 if it is missing or null. */
static int number(const char *json, const char *key, int index, char *out, uint32_t size)
{
    const char *p = strstr(json, key);
    if (!p) return 0;
    p += strlen(key);
    for (; index; index--) {
        p += strcspn(p, ",]");
        if (*p++ != ',') return 0;
    }
    uint32_t n = strspn(p, "-.0123456789");
    if (!n || n >= size) return 0;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

/* Sets the clock from "Date: Thu, 17 Dec 2026 16:30:24 GMT". */
static void set_clock(const char *http, int utc_offset)
{
    const char *p = strstr(http, "\nDate: ");
    if (!p || strlen(p) < 36) return;
    p += 12;                                            /* the day of the month */
    uint32_t month = 0;
    while (month < 12 && memcmp(p + 3, months + 3 * month, 3)) month++;
    if (month == 12) return;
    clock_base = days_from_date(to_int(p + 7), (int)month + 1, to_int(p)) * 86400
               + (uint32_t)(to_int(p + 12) * 3600 + to_int(p + 15) * 60 + to_int(p + 18) + utc_offset);
    clock_base_ms = ms;
}

/* ---------- weather ---------- */

static char reply[4096];

/* Collects ESP output until one of two endings. Returns 1, 2, or 0 on timeout. */
static int wait_for(const char *a, const char *b, uint32_t timeout)
{
    uint32_t start = ms, n = strlen(reply);
    while (ms - start < timeout) {
        uint32_t before = n;
        for (int c; n < sizeof reply - 1 && (c = take(&esp_rx)) >= 0; )
            if (c) reply[n++] = (char)c;
        reply[n] = 0;
        if (n == before) { draw_clock(); continue; }
        if (strstr(reply, a)) return 1;
        if (b && strstr(reply, b)) return 2;
    }
    return 0;
}

static int at(const char *cmd, uint32_t timeout)
{
    while (take(&esp_rx) >= 0) {}
    reply[0] = 0;
    send_str(ESP_UART, cmd);
    send_str(ESP_UART, "\r\n");
    return wait_for("\r\nOK\r\n", "\r\nERROR\r\n", timeout) == 1;
}

/* Removes the "+IPD,<len>:" headers the ESP puts in front of each chunk. */
static void strip_ipd(char *s)
{
    char *out = s, *end = s + strlen(s), *p = s;
    while ((p = strstr(p, "+IPD,"))) {
        uint32_t len = 0;
        for (p += 5; *p >= '0' && *p <= '9'; p++) len = len * 10 + (uint32_t)(*p - '0');
        if (*p != ':') break;
        p++;
        if (len > (uint32_t)(end - p)) break;
        memmove(out, p, len);
        out += len;
        p += len;
    }
    *out = 0;
}

/* Leaves the HTTP reply in `reply`. Returns 0 on success, else what went wrong. */
static const char *http_get(const char *host, const char *path, const char *query)
{
    char req[420], cmd[80];

    strcpy(cmd, "AT+CIPSTART=\"TCP\",\"");
    strcat(cmd, host);
    strcat(cmd, "\",80");
    if (!at(cmd, 15000)) return "No internet - retrying";

    strcpy(req, "GET ");
    strcat(req, path);
    strcat(req, "?latitude=");
    strcat(req, place.lat);
    strcat(req, "&longitude=");
    strcat(req, place.lon);
    strcat(req, query);
    /* HTTP/1.0 so the server closes the socket and never uses chunked encoding. */
    strcat(req, " HTTP/1.0\r\nHost: ");
    strcat(req, host);
    strcat(req, "\r\n\r\n");

    uint32_t len = strlen(req);
    strcpy(cmd, "AT+CIPSEND=");
    strcpy(put_int(cmd + 11, (int)len), "\r\n");
    reply[0] = 0;
    send_str(ESP_UART, cmd);
    if (wait_for(">", "ERROR", 5000) != 1) return "No internet - retrying";
    reply[0] = 0;
    send(ESP_UART, req, len);
    if (wait_for("CLOSED\r\n", 0, 15000) != 1) return "Weather server timed out - retrying";
    strip_ipd(reply);
    return strstr(reply, " 200 OK") ? 0 : "Weather server error - retrying";
}

static const char *show_weather(void)
{
    char temp[12], hum[8], wind[12], code[8], day[4], offset[8];
    char hi[3][12], lo[3][12], codes[3][8], line[80], *p;
    const char *current = strstr(reply, "\"current\":{"), *daily = strstr(reply, "\"daily\":{");

    int ok = current && daily
        && number(reply, "\"utc_offset_seconds\":", 0, offset, sizeof offset)
        && number(current, "\"temperature_2m\":", 0, temp, sizeof temp)
        && number(current, "\"relative_humidity_2m\":", 0, hum, sizeof hum)
        && number(current, "\"wind_speed_10m\":", 0, wind, sizeof wind)
        && number(current, "\"weather_code\":", 0, code, sizeof code)
        && number(current, "\"is_day\":", 0, day, sizeof day);
    for (int i = 0; ok && i < 3; i++)           /* entry 0 is today */
        ok = number(daily, "\"weather_code\":[", i + 1, codes[i], sizeof codes[i])
          && number(daily, "\"temperature_2m_max\":[", i + 1, hi[i], sizeof hi[i])
          && number(daily, "\"temperature_2m_min\":[", i + 1, lo[i], sizeof lo[i]);
    if (!ok) return "Bad reply from weather server - retrying";

    set_clock(reply, to_int(offset));
    draw_clock();

    int w = text_width(&font_large, temp);
    text(&font_large, 300, 100, w, temp, WHITE, BG);
    text(&font_medium, 300 + w, 106, 160 - w, "\177C", GREY, BG);
    draw_icon(330, 28, 6, to_int(code), day[0] == '1', BG);

    strcpy(line, describe(to_int(code)));
    strcat(line, "   Humidity "); strcat(line, hum);
    strcat(line, "%   Wind "); strcat(line, wind); strcat(line, " km/h");
    text(&font_small, 20, 168, 440, line, GREY, BG);

    for (int i = 0; i < 3; i++) {
        int x = DAY_X(i);
        *put_name(line, weekdays, (now() / 86400 + 1 + (uint32_t)i) % 7) = 0;
        text(&font_small, x + 8, CARD_Y + 1, 80, line, GREY, CARD);
        draw_icon(x + 20, CARD_Y + 28, 3, to_int(codes[i]), 1, CARD);
        p = put_int(line, to_rounded(hi[i]));
        *p++ = '/';
        p = put_int(p, to_rounded(lo[i]));
        strcpy(p, "\177");
        text(&font_small, x + 8, CARD_Y + 64, 82, line, WHITE, CARD);
    }
    return 0;
}

static void show_air_quality(int known)
{
    static const struct { int max; const char *name; uint16_t colour; } levels[] = {    /* US AQI */
        {50, "Good", RGB(80, 210, 110)}, {100, "Moderate", RGB(250, 215, 70)},
        {150, "Poor for some", RGB(255, 155, 50)}, {200, "Unhealthy", RGB(255, 90, 80)},
        {300, "Very poor", RGB(200, 130, 255)}, {999, "Hazardous", RGB(230, 70, 110)},
    };
    char value[8], *key = strstr(reply, "\"current\":{");
    if (!known || !key || !number(key, "\"us_aqi\":", 0, value, sizeof value)) {
        text(&font_medium, AQI_X + 8, CARD_Y + 28, 128, "--", GREY, CARD);
        text(&font_small, AQI_X + 8, CARD_Y + 64, 138, "Not available", GREY, CARD);
        return;
    }
    int i = 0;
    while (i < 5 && to_int(value) > levels[i].max) i++;
    text(&font_medium, AQI_X + 8, CARD_Y + 28, 128, value, levels[i].colour, CARD);
    text(&font_small, AQI_X + 8, CARD_Y + 64, 138, levels[i].name, GREY, CARD);
}

static const char *fetch(void)      /* returns 0 on success, else what went wrong */
{
    if (!at("AT", 1000) && !at("AT", 1000)) return "ESP-01 not answering - restarting it";
    if (!at("AT+CIPSTATUS", 2000) || strstr(reply, "STATUS:5"))
        return "No Wi-Fi - is the hotspot on?";

    const char *problem = http_get("api.open-meteo.com", "/v1/forecast",
        "&timezone=auto&forecast_days=4"
        "&current=temperature_2m,relative_humidity_2m,wind_speed_10m,weather_code,is_day"
        "&daily=weather_code,temperature_2m_max,temperature_2m_min");
    if (!problem) problem = show_weather();
    if (problem) return problem;

    /* The weather is still worth showing if only the air quality service fails. */
    int known = !http_get("air-quality-api.open-meteo.com", "/v1/air-quality", "&current=us_aqi");
    show_air_quality(known);
    if (!known) at("AT+CIPCLOSE", 1000);

    char line[16] = "Updated ";
    char *p = put_2(line + 8, now() / 3600 % 24);
    *p++ = ':';
    *put_2(p, now() / 60 % 60) = 0;
    status(line);
    return 0;
}

/* ---------- commands from the PC ---------- */

static int is_number(const char *s)
{
    return *s && strlen(s) < sizeof place.lat && strspn(s, "0123456789.-") == strlen(s);
}

static int command(char *s)         /* returns 1 if it was understood */
{
    if (!strcmp(s, "refresh")) return 1;
    if (strncmp(s, "place ", 6)) return 0;
    char *lat = s + 6, *lon = strchr(lat, ' ');
    if (!lon) return 0;
    *lon++ = 0;
    char *name = strchr(lon, ' ');
    if (!name) return 0;
    *name++ = 0;
    if (!is_number(lat) || !is_number(lon) || !*name || strlen(name) >= sizeof place.name) return 0;
    for (const char *p = name; *p; p++) if (*p < 32 || *p > 126) return 0;

    place_t p;
    memset(&p, 0, sizeof p);
    p.magic = MAGIC;
    strcpy(p.lat, lat); strcpy(p.lon, lon); strcpy(p.name, name);
    if (!save_place(&p)) return 0;
    place = p;
    draw_frame();
    return 1;
}

#ifdef SCREENSHOT   /* test build only: send every second pixel of the panel to the PC */
static uint8_t lcd_read(void)
{
    uint8_t v = 0;
    pin_set(lcd_rd, 0);
    for (volatile int i = 0; i < 3; i++) {}
    for (int i = 0; i < 8; i++) v |= (IDR(lcd_data[i].port) >> lcd_data[i].pin & 1) << i;
    pin_set(lcd_rd, 1);
    return v;
}
static int dates_ok(void)    /* every day from 1970 to 2105 converts there and back */
{
    for (uint32_t d = 0; d < 49000; d++) {
        date_t t = date_from_days(d);
        if (days_from_date(t.year, t.month, t.day) != d || t.day < 1 || t.day > 31) return 0;
    }
    date_t leap = date_from_days(19782);                /* 2024-02-29, a Thursday */
    return leap.year == 2024 && leap.month == 2 && leap.day == 29 && 19782 % 7 == 0
        && to_rounded("18.6") == 19 && to_rounded("-0.4") == 0 && to_rounded("-3.5") == -4;
}
static void screenshot(void)
{
    for (int y = 0; y < LCD_H; y += 2) {
        lcd_window(0, y, LCD_W, 1);
        lcd_cmd(0x2E);
        for (int i = 0; i < 8; i++) MODER(lcd_data[i].port) &= ~(3u << (2 * lcd_data[i].pin));
        lcd_read();
        for (int x = 0; x < LCD_W; x++) {
            char px[3];
            for (int i = 0; i < 3; i++) px[i] = (char)lcd_read();
            if (!(x & 1)) send(PC_UART, px, 3);
        }
        for (int i = 0; i < 8; i++) pin_out(lcd_data[i]);
    }
}
#endif

int main(void)
{
    REG(0x40023830) |= 7;                           /* GPIOA, B, C clocks */
    REG(0x40023840) |= (1u << 17) | (1u << 18);     /* USART2, USART3 clocks */
    (void)REG(0x40023840);
    uart_pin(GPIOA, 2); uart_pin(GPIOA, 3);
    uart_pin(GPIOC, 10); uart_pin(GPIOC, 11);
    uart_init(PC_UART); uart_init(ESP_UART);
    REG(0xE000E014) = 16000 - 1;                    /* SysTick: 1 ms */
    REG(0xE000E010) = 7;
    REG(0xE000E104) = (1u << 6) | (1u << 7);        /* USART2, USART3 interrupts */

    if (SAVED->magic == MAGIC) place = *SAVED;
    lcd_init();
    draw_frame();
    status("Connecting...");
    lcd_cmd(0x29);                                  /* display on */

    uint32_t wait_start = ms, wait = 6000, pc_last = 0;
    int pc_active = 0, line_start = 1, in_command = 0;
    uint32_t n = 0;
    char line[64];

    for (;;) {
        draw_clock();
        for (int c; (c = take(&pc_rx)) >= 0; ) {
            if (line_start && c == '!') { in_command = 1; n = 0; line_start = 0; continue; }
            line_start = c == '\n';
            if (!in_command) {
                if (!pc_active) {
                    pc_active = 1;
                    while (take(&esp_rx) >= 0) {}
                    status("Controlled from PC");
                }
                pc_last = ms;
                char b = (char)c;
                send(ESP_UART, &b, 1);
            } else if (c == '\n') {
                in_command = 0;
                line[n] = 0;
#ifdef SCREENSHOT
                if (!strcmp(line, "shot")) { screenshot(); continue; }
                if (!strcmp(line, "icons")) {
                    static const uint8_t codes[] = {45, 51, 61, 71, 95, 2};
                    rect(0, 0, LCD_W, LCD_H, BG);
                    for (int i = 0; i < 6; i++) {
                        draw_icon(10 + 155 * (i % 3), 5 + 160 * (i / 3), 8, codes[i], 1, BG);
                        draw_icon(10 + 155 * (i % 3), 110 + 160 * (i / 3), 3, codes[i], 0, CARD);
                    }
                    screenshot();
                    draw_frame();
                    continue;
                }
                if (!strcmp(line, "dates")) { send_str(PC_UART, dates_ok() ? "\r\nOK\r\n" : "\r\nERROR\r\n"); continue; }
#endif
                if (command(line)) {
                    send_str(PC_UART, "\r\nOK\r\n");
                    pc_active = 0;
                    status("Updating...");
                    wait = 0;
                } else {
                    send_str(PC_UART, "\r\nERROR\r\n");
                }
            } else if (c != '\r' && n < sizeof line - 1) {
                line[n++] = (char)c;
            }
        }
        if (pc_active) {
            for (int c; (c = take(&esp_rx)) >= 0; ) { char b = (char)c; send(PC_UART, &b, 1); }
            if (ms - pc_last < 60000) continue;
            pc_active = 0;
            wait = 0;
        }
        if (ms - wait_start < wait) continue;

        const char *problem = fetch();
        if (!problem) {
            wait = 10 * 60000;
        } else {
            status(problem);
            /* The ESP only looks for its saved hotspot for a short time after starting. */
            if (problem[0] == 'E' || !strncmp(problem, "No Wi-Fi", 8)) at("AT+RST", 1000);
            else at("AT+CIPCLOSE", 1000);
            wait = 20000;
        }
        wait_start = ms;
    }
}

/* ---------- startup ---------- */

extern uint32_t _sdata, _edata, _sidata, _sbss, _ebss, _estack;

void Reset_Handler(void)
{
    const uint32_t *from = &_sidata;
    for (volatile uint32_t *p = &_sdata; p < &_edata; ) *p++ = *from++;
    for (volatile uint32_t *p = &_sbss; p < &_ebss; ) *p++ = 0;
    main();
}

static void fault(void) { for (;;) {} }

__attribute__((section(".vectors"), used))
static const void *const vectors[16 + 97] = {
    [0] = &_estack, [1] = (void *)Reset_Handler,
    [2] = (void *)fault, [3] = (void *)fault, [4] = (void *)fault, [5] = (void *)fault, [6] = (void *)fault,
    [15] = (void *)SysTick_Handler,
    [16 + 38] = (void *)USART2_Handler, [16 + 39] = (void *)USART3_Handler,
};
