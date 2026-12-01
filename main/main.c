/*
 * LLDP + CDP Monitor amb ST7789 - ideaspark ESP32 1.14" 135x240
 *
 * Pinout LCD:  DC=GPIO2  RST=GPIO4  CS=GPIO15  SCLK=GPIO18  MOSI=GPIO23  BLK=GPIO32
 * LAN8720:     TXD0=19 TXD1=22 TX_EN=21 RXD0=25 RXD1=26 CRS_DV=27 CLK=0
 *              MDC=14  MDIO=13  PHY_RST=5
 * ⚠️  MDC/MDIO reassignats (14/13) per evitar conflicte amb LCD SCLK/MOSI (18/23)
 *
 * Màquina d'estats:
 *   NO_CABLE   → cable desconnectat: animació "connecta el cable"
 *   ACQUIRING  → cable connectat: animació mentre s'obtenen DHCP + LLDP/CDP
 *   CONNECTED  → totes les dades disponibles: pantalla completa
 *   DISCONNECTED → cable tret: mostra últimes dades + icona sense connexió
 */

#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_vfs_l2tap.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "lwip/inet.h"
#include "lwip/ip_addr.h"
#include "ping/ping_sock.h"
#include "esp_adc/adc_oneshot.h"

static const char *TAG = "lldp_lcd";

// ═══════════════════════════════════════════════════════════════
// GPIO / LCD
// ═══════════════════════════════════════════════════════════════
#define LCD_PIN_MOSI    23
#define LCD_PIN_SCLK    18
#define LCD_PIN_CS      15
#define LCD_PIN_DC       2
#define LCD_PIN_RST      4
#define LCD_PIN_BLK     32
#define LCD_WIDTH      135
#define LCD_HEIGHT     240
#define LCD_SPI_HOST   SPI2_HOST
#define LCD_CMD_BITS     8
#define LCD_PARAM_BITS   8
#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define LCD_X_OFFSET    52
#define LCD_Y_OFFSET    40

// ═══════════════════════════════════════════════════════════════
// GPIO LAN8720
// ═══════════════════════════════════════════════════════════════
#define ETH_MDC_GPIO    14
#define ETH_MDIO_GPIO   13
#define ETH_PHY_ADDR     1
#define ETH_PHY_RST_GPIO -1   // NRST no connectat, LAN8720 usa reset intern

// ═══════════════════════════════════════════════════════════════
// Colors RGB565
// ═══════════════════════════════════════════════════════════════
#define COLOR_BLACK    0x0000
#define COLOR_WHITE    0xFFFF
#define COLOR_CYAN     0x07FF
#define COLOR_YELLOW   0xFFE0
#define COLOR_GREEN    0x07E0
#define COLOR_ORANGE   0xFD20
#define COLOR_RED      0xF800
#define COLOR_GRAY     0x8410
#define COLOR_DGRAY    0x2945
#define COLOR_BG       0x0841

#define SWAP16(x) ((((x) & 0xFF) << 8) | (((x) >> 8) & 0xFF))

// ═══════════════════════════════════════════════════════════════
// Bateria — GPIO34 = ADC1_CH6
// Divisor: J2 (130 kΩ) + 100 kΩ a GND → factor ×2.3
// LiPo: 3300 mV = 0%,  4200 mV = 100%
// ═══════════════════════════════════════════════════════════════
#define BAT_CHAN  ADC_CHANNEL_6   // GPIO34

static adc_oneshot_unit_handle_t g_bat_adc      = NULL;
static volatile int              g_vbat_mv      = 0;

static void init_bat_adc(void) {
    adc_oneshot_unit_init_cfg_t cfg = {
        .unit_id  = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&cfg, &g_bat_adc) != ESP_OK) return;

    adc_oneshot_chan_cfg_t ch = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten    = ADC_ATTEN_DB_12,   // 0..~3.1V → cobreix 1.83V màx
    };
    adc_oneshot_config_channel(g_bat_adc, BAT_CHAN, &ch);

    // Lectures de "warm-up" per estabilitzar l'ADC
    int dummy = 0;
    for (int i = 0; i < 8; i++) adc_oneshot_read(g_bat_adc, BAT_CHAN, &dummy);
}

// Retorna 0-100 (%), -1 si ADC no disponible.
// Refresca cada 100 frames (~10 s) amb mitja de 32 mostres.
static int bat_pct(void) {
    if (!g_bat_adc) return -1;

    static int        cached    = -1;
    static TickType_t last_tick = 0;

    TickType_t now = xTaskGetTickCount();
    if (cached >= 0 && (now - last_tick) < pdMS_TO_TICKS(10000)) return cached;

    int sum = 0;
    for (int i = 0; i < 32; i++) {
        int r = 0;
        adc_oneshot_read(g_bat_adc, BAT_CHAN, &r);
        sum += r;
    }
    int raw = sum / 32;
    int adc_mv  = raw * 3700 / 4095;
    int vbat_mv = adc_mv * 23 / 10;
    g_vbat_mv = vbat_mv;

    int pct = (vbat_mv - 3300) * 100 / (4200 - 3300);
    cached    = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    last_tick = now;
    return cached;
}

// ═══════════════════════════════════════════════════════════════
// Màquina d'estats
// ═══════════════════════════════════════════════════════════════
typedef enum {
    STATE_NO_CABLE,     // Cap cable connectat
    STATE_ACQUIRING,    // Cable OK, esperant DHCP + LLDP/CDP
    STATE_CONNECTED,    // Totes les dades disponibles
    STATE_DISCONNECTED, // Cable tret, es mantenen últimes dades
} app_state_t;

static volatile app_state_t g_state      = STATE_NO_CABLE;
static volatile uint32_t    g_anim_frame = 0;

typedef enum {
    PING_UNKNOWN = 0,   // Encara no s'ha provat
    PING_TESTING,       // Ping en curs
    PING_OK,            // Internet disponible
    PING_FAIL,          // Sense internet
} ping_state_t;

static volatile ping_state_t g_ping_state = PING_UNKNOWN;
static volatile uint32_t     g_ping_ms    = 0;
static TaskHandle_t          g_ping_task   = NULL;


// ═══════════════════════════════════════════════════════════════
// Dades de discovery i xarxa
// ═══════════════════════════════════════════════════════════════
typedef struct {
    char device[64];
    char port[32];
    char port_desc[64];
    char proto[8];      // "LLDP" o "CDP"
    uint16_t vlan_id;   // 0 = no present
    bool valid;
} disc_info_t;

typedef struct {
    char ip[20];
    char gw[20];
    char dns1[20];
    char dns2[20];
    bool valid;
} net_info_t;

static disc_info_t        g_disc   = { .valid = false };
static net_info_t         g_net    = { .valid = false };
static SemaphoreHandle_t  g_mutex  = NULL;
static TaskHandle_t       g_disp_task = NULL;

static esp_lcd_panel_handle_t g_panel   = NULL;
static esp_netif_t           *eth_netif = NULL;
static esp_eth_handle_t       eth_hdl_g = NULL;

// ═══════════════════════════════════════════════════════════════
// Font 8x8 ASCII (32-127)
// ═══════════════════════════════════════════════════════════════
static const uint8_t font8x8[96][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // 32 space
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // 33 !
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // 34 "
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // 35 #
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // 36 $
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // 37 %
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // 38 &
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // 39 '
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // 40 (
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // 41 )
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // 42 *
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // 43 +
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // 44 ,
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // 45 -
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // 46 .
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // 47 /
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // 48 0
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // 49 1
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // 50 2
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // 51 3
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // 52 4
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // 53 5
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // 54 6
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // 55 7
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // 56 8
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // 57 9
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // 58 :
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // 59 ;
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // 60 <
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // 61 =
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // 62 >
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // 63 ?
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // 64 @
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 65 A
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 66 B
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 67 C
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 68 D
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 69 E
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 70 F
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 71 G
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 72 H
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 73 I
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 74 J
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 75 K
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 76 L
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 77 M
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 78 N
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 79 O
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 80 P
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 81 Q
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 82 R
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 83 S
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 84 T
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 85 U
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 86 V
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 87 W
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 88 X
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 89 Y
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 90 Z
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // 91 [
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // 92 backslash
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // 93 ]
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // 94 ^
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // 95 _
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // 96 `
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 97 a
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 98 b
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 99 c
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 100 d
    {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 101 e
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 102 f
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 103 g
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 104 h
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 105 i
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 106 j
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 107 k
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 108 l
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 109 m
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 110 n
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 111 o
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 112 p
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 113 q
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 114 r
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 115 s
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 116 t
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 117 u
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 118 v
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 119 w
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 120 x
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 121 y
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 122 z
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // 123 {
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // 124 |
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // 125 }
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}, // 126 ~
    {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}, // 127 DEL
};

// ═══════════════════════════════════════════════════════════════
// Frame buffer 135x240 RGB565
// ═══════════════════════════════════════════════════════════════
static uint16_t fb[LCD_WIDTH * LCD_HEIGHT];

static inline void fb_fill(uint16_t color) {
    uint16_t c = SWAP16(color);
    for (int i = 0; i < LCD_WIDTH * LCD_HEIGHT; i++) fb[i] = c;
}

static inline void fb_px(int x, int y, uint16_t color) {
    if ((unsigned)x < LCD_WIDTH && (unsigned)y < LCD_HEIGHT)
        fb[y * LCD_WIDTH + x] = SWAP16(color);
}

static void fb_rect(int x, int y, int w, int h, uint16_t color) {
    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            fb_px(i, j, color);
}

static void fb_char(int x, int y, char c, uint16_t fg, uint16_t bg, int sc) {
    if (c < 32 || c > 127) c = '?';
    const uint8_t *g = font8x8[(uint8_t)c - 32];
    for (int row = 0; row < 8; row++) {
        for (int col = 0; col < 8; col++) {
            bool lit = (g[row] & (1 << col)) != 0;
            for (int sy = 0; sy < sc; sy++) {
                for (int sx = 0; sx < sc; sx++) {
                    uint16_t color;
                    if (!lit || sc < 3) {
                        color = lit ? fg : bg;
                    } else {
                        // Retalla les cantonades del bloc per donar efecte arrodonit.
                        // Només retalla si el píxel adjacent en aquella direcció no és actiu.
                        bool tl = (sx == 0)      && (sy == 0);
                        bool tr = (sx == sc - 1) && (sy == 0);
                        bool bl = (sx == 0)      && (sy == sc - 1);
                        bool br = (sx == sc - 1) && (sy == sc - 1);
                        if (tl || tr || bl || br) {
                            int dc = (tr || br) ? 1 : -1;
                            int dr = (bl || br) ? 1 : -1;
                            bool adj_h = (col+dc >= 0 && col+dc < 8) && (g[row]      & (1 << (col+dc)));
                            bool adj_v = (row+dr >= 0 && row+dr < 8) && (g[row+dr]   & (1 << col));
                            color = (adj_h || adj_v) ? fg : bg;
                        } else {
                            color = fg;
                        }
                    }
                    fb_px(x + col*sc + sx, y + row*sc + sy, color);
                }
            }
        }
    }
}

static void fb_str(int x, int y, const char *s, uint16_t fg, uint16_t bg, int sc) {
    for (; *s && x + 8*sc <= LCD_WIDTH; s++, x += 8*sc)
        fb_char(x, y, *s, fg, bg, sc);
}

// Renderitza text amb salt de línia automàtic per paraules.
// Retorna la y final (per saber quant espai ha ocupat).
static int fb_str_wrap(int x0, int y, const char *s, uint16_t fg, uint16_t bg, int sc) {
    int max_chars = (LCD_WIDTH - x0) / (8 * sc);
    int len = (int)strlen(s);
    int start = 0;
    while (start < len) {
        // Troba quants caràcters caben en aquesta línia
        int end = start + max_chars;
        if (end >= len) {
            end = len;
        } else {
            // Retrocedeix fins a l'últim espai
            int cut = end;
            while (cut > start && s[cut] != ' ') cut--;
            if (cut > start) end = cut;
        }
        // Renderitza la línia
        char line[64];
        int llen = end - start;
        if (llen >= (int)sizeof(line)) llen = sizeof(line) - 1;
        memcpy(line, s + start, llen);
        line[llen] = '\0';
        fb_str(x0, y, line, fg, bg, sc);
        y += 8 * sc + 2;
        // Salta l'espai que hi havia al tall
        start = end;
        if (start < len && s[start] == ' ') start++;
    }
    return y;
}

static void fb_flush(void) {
    esp_lcd_panel_draw_bitmap(g_panel, 0, 0, LCD_WIDTH, LCD_HEIGHT, fb);
}

// ═══════════════════════════════════════════════════════════════
// Helpers animació i text
// ═══════════════════════════════════════════════════════════════
static inline bool blink(int period) {   // period en frames (1 frame=100ms)
    return (g_anim_frame % (period * 2)) < (uint32_t)period;
}

// Escala màxima per a un text que cabi a partir de x=2
static int fit_scale(const char *str) {
    int len = (int)strlen(str);
    int avail = LCD_WIDTH - 2;
    for (int sc = 3; sc >= 1; sc--)
        if (len * 8 * sc <= avail) return sc;
    return 1;
}


static char spinner(void) {
    static const char s[] = {'|', '/', '-', '\\'};
    return s[(g_anim_frame / 2) % 4];
}



static inline void notify_display(void) {
    if (g_disp_task) xTaskNotifyGive(g_disp_task);
}

// ═══════════════════════════════════════════════════════════════
// Ping 8.8.8.8 — verificació d'internet
// ═══════════════════════════════════════════════════════════════
static void on_ping_success(esp_ping_handle_t hdl, void *args) {
    uint32_t elapsed_ms;
    esp_ping_get_profile(hdl, ESP_PING_PROF_DURATION, &elapsed_ms, sizeof(elapsed_ms));
    ESP_LOGI(TAG, "Ping 8.8.8.8 OK (%"PRIu32"ms)", elapsed_ms);
    g_ping_ms    = elapsed_ms;
    g_ping_state = PING_OK;
    esp_ping_stop(hdl);
    notify_display();
}

static void on_ping_end(esp_ping_handle_t hdl, void *args) {
    if (g_ping_state == PING_TESTING) {
        ESP_LOGI(TAG, "Ping 8.8.8.8 FAIL (sense resposta)");
        g_ping_state = PING_FAIL;
        notify_display();
    }
    esp_ping_delete_session(hdl);
}

static void do_ping(void) {
    g_ping_state = PING_TESTING;
    notify_display();

    ip_addr_t target;
    IP4_ADDR(ip_2_ip4(&target), 8, 8, 8, 8);
    IP_SET_TYPE_VAL(target, IPADDR_TYPE_V4);

    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr     = target;
    cfg.count           = 4;
    cfg.interval_ms     = 1000;
    cfg.timeout_ms      = 2000;
    cfg.task_stack_size = 4096;

    esp_ping_callbacks_t cbs = {
        .on_ping_success = on_ping_success,
        .on_ping_timeout = NULL,
        .on_ping_end     = on_ping_end,
        .cb_args         = NULL,
    };

    esp_ping_handle_t ping;
    if (esp_ping_new_session(&cfg, &cbs, &ping) == ESP_OK) {
        esp_ping_start(ping);
    } else {
        g_ping_state = PING_FAIL;
        notify_display();
    }
}

static void ping_task(void *arg) {
    while (1) {
        // Espera fins tenir IP. ulTaskNotifyTake es desperta immediatament
        // quan ip_event_handler envia una notificació (nova IP obtinguda).
        while (!g_net.valid || g_state == STATE_NO_CABLE || g_state == STATE_DISCONNECTED)
            ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(2000));

        do_ping();

        // Dorm 30 s però es pot despertar de seguida si arriba nova IP
        ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(30000));
    }
}



// ═══════════════════════════════════════════════════════════════
// render_no_cable — animació "connecta el cable"
// ═══════════════════════════════════════════════════════════════
// Dibuixa el contorn d'un rectangle (sense omplir)
static void fb_rect_border(int x, int y, int w, int h, uint16_t color) {
    fb_rect(x,         y,         w, 2, color); // top
    fb_rect(x,         y + h - 2, w, 2, color); // bottom
    fb_rect(x,         y,         2, h, color); // left
    fb_rect(x + w - 2, y,         2, h, color); // right
}

static void render_no_cable(void) {
    uint32_t f = g_anim_frame;
    int cx = LCD_WIDTH / 2;  // 67

    // ── Capçalera prima ──────────────────────────────────────
    fb_rect(0, 0, LCD_WIDTH, 16, COLOR_DGRAY);
    fb_str(3, 4, "LLDP / CDP Monitor", COLOR_GRAY, COLOR_DGRAY, 1);

    // ── Presa RJ45 gran i neta (centrada, y=28) ─────────────
    // Cos exterior blanc amb detalls
    fb_rect(cx - 42, 28, 84, 30, COLOR_WHITE);           // cos
    fb_rect(cx - 39, 30, 78, 22, COLOR_DGRAY);           // interior fosc
    for (int i = 0; i < 8; i++)                          // 8 contactes
        fb_rect(cx - 37 + i*9, 31, 7, 15, COLOR_BG);
    fb_rect(cx - 42, 28,  84,  2, 0xEF7D);              // vora superior lluminosa
    fb_rect(cx - 42, 56,  84,  2, COLOR_GRAY);           // vora inferior
    fb_rect(cx - 24, 58,  48,  5, COLOR_WHITE);          // tab bloqueig
    fb_rect(cx - 22, 59,  44,  3, COLOR_GRAY);           // detall tab

    // ── Dos anells sonar lents i elegants (cyan) ─────────────
    // Cada anell: 20 frames visible, 20 invisible. Desfase de 20 frames.
    for (int r = 0; r < 2; r++) {
        int t = (int)(f + r * 20) % 40;
        if (t >= 20) continue;
        int d = t;  // creix de 0 a 19
        uint16_t rc = d < 7  ? 0x0518 :   // cyan viu
                      d < 13 ? 0x0310 :   // cyan mig
                                0x0108;   // cyan molt fosc
        int rx = cx - 42 - d;
        int ry = 28 - d / 2;
        int rw = 84 + d * 2;
        int rh = 35 + d;
        if (rx >= 1 && rx + rw <= LCD_WIDTH - 1)
            fb_rect_border(rx, ry, rw, rh, rc);
    }

    // ── Text principal — gran i centrat ─────────────────────
    // "No cable" x2 = 8 chars × 16px = 128px → start x=3 (centrat)
    fb_str(3,  95, "No cable", COLOR_WHITE, COLOR_BG, 2);
    fb_str(3, 115, "detected", COLOR_GRAY,  COLOR_BG, 2);

    // ── Instrucció petita centrada ───────────────────────────
    // "Connecta cable" = 14 chars × 8px = 112px → start x=11 (centrat)
    fb_str(11, 142, "Connecta cable", COLOR_GRAY,  COLOR_BG, 1);
    fb_str(35, 154, "de xarxa", COLOR_DGRAY, COLOR_BG, 1);

    // ── Indicador de cerca ───────────────────────────────────────
    int scan = (int)(f * 3) % (LCD_WIDTH + 32);
    fb_rect(0, 175, LCD_WIDTH, 2, 0x1082);
    uint16_t tail_colors[4] = {COLOR_CYAN, 0x0310, 0x0208, 0x0104};
    for (int i = 0; i < 4; i++) {
        int tx = scan - i * 6;
        int tw = 6;
        if (tx < 0)              tx = 0;
        if (tx >= LCD_WIDTH)     continue;
        if (tx + tw > LCD_WIDTH) tw = LCD_WIDTH - tx;
        fb_rect(tx, 174, tw, 4, tail_colors[i]);
    }

    // ── Indicador de bateria ─────────────────────────────────────
    int pct = bat_pct();

    if (pct >= 0) {
        int bx = (LCD_WIDTH - 39) / 2;
        int by = 186;

        fb_rect_border(bx, by, 36, 12, COLOR_GRAY);
        fb_rect(bx + 36, by + 3, 3, 6, COLOR_GRAY);

        int fill = 32 * pct / 100;
        uint16_t bc = pct > 50 ? COLOR_GREEN :
                      pct > 20 ? COLOR_YELLOW : COLOR_RED;
        if (fill > 0) fb_rect(bx + 2, by + 2, fill, 8, bc);

        char pbuf[12];
        snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
        int px = bx + (36 - (int)strlen(pbuf) * 8) / 2;
        fb_str(px, by + 14, pbuf, COLOR_GRAY, COLOR_BG, 1);
    }
}

// Dibuixa una cometa horitzontal (igual que render_no_cable)
static void draw_comet(uint32_t f, int y, int h, int speed, int phase) {
    static const uint16_t T[5] = {COLOR_CYAN, COLOR_CYAN, 0x0518, 0x0310, 0x0108};
    int pos = (int)(f * speed + phase) % (LCD_WIDTH + 36);
    fb_rect(0, y, LCD_WIDTH, h, 0x1082);
    for (int i = 0; i < 5; i++) {
        int tx = pos - i * 7;
        if (tx < 0 || tx >= LCD_WIDTH) continue;
        int tw = (tx + 7 > LCD_WIDTH) ? LCD_WIDTH - tx : 7;
        fb_rect(tx, y, tw, h, T[i]);
    }
}

// Abreuja noms d'interfície Cisco (GigabitEthernet1/0/1 → Gi1/0/1)
static void abbrev_port(const char *in, char *out, int outlen) {
    static const struct { const char *full; const char *abbr; } map[] = {
        {"TenGigabitEthernet",   "Te"},
        {"TwentyFiveGigE",       "Twe"},
        {"HundredGigE",          "Hu"},
        {"FortyGigabitEthernet", "Fo"},
        {"GigabitEthernet",      "Gi"},
        {"FastEthernet",         "Fa"},
        {"Ethernet",             "Et"},
    };
    for (int i = 0; i < (int)(sizeof(map)/sizeof(map[0])); i++) {
        size_t flen = strlen(map[i].full);
        if (strncasecmp(in, map[i].full, flen) == 0) {
            snprintf(out, outlen, "%s%s", map[i].abbr, in + flen);
            return;
        }
    }
    snprintf(out, outlen, "%s", in);
}

// ═══════════════════════════════════════════════════════════════
// render_acquiring
// Switch i Port: cometes mentre espera → dades quan detecta
// Xarxa + Internet: sota, sempre visible
// ═══════════════════════════════════════════════════════════════
static void render_acquiring(void) {
    uint32_t f = g_anim_frame;

    xSemaphoreTake(g_mutex, portMAX_DELAY);
    disc_info_t disc = g_disc;
    net_info_t  net  = g_net;
    xSemaphoreGive(g_mutex);

    // ── Capçalera cyan ───────────────────────────────────────
    fb_rect(0, 0, LCD_WIDTH, 18, COLOR_CYAN);
    fb_str(3, 5, "LLDP/CDP Monitor", COLOR_BLACK, COLOR_CYAN, 1);

    int y = 20;

    // ── Bloc Switch ──────────────────────────────────────────
    fb_str(2, y, "Switch", COLOR_GRAY, COLOR_BG, 1); y += 10;
    if (disc.valid) {
        int sc = strlen(disc.device) <= 5 ? 3 : 2;
        fb_str(2, y, disc.device, COLOR_WHITE, COLOR_BG, sc);
        y += sc * 8 + 4;
    } else {
        draw_comet(f, y,     5, 3,  0); // cometa 1
        draw_comet(f, y + 7, 5, 4, 85); // cometa 2 (fase i velocitat diferent)
        y += 18;
    }

    fb_rect(0, y, LCD_WIDTH, 1, COLOR_DGRAY); y += 4;

    // ── Bloc Port ────────────────────────────────────────────
    fb_str(2, y, "Port", COLOR_GRAY, COLOR_BG, 1); y += 10;
    if (disc.valid) {
        char port_abbr[32];
        abbrev_port(disc.port, port_abbr, sizeof(port_abbr));
        int sc = strlen(port_abbr) <= 5 ? 3 : (strlen(port_abbr) <= 8 ? 2 : 1);
        fb_str(2, y, port_abbr, COLOR_YELLOW, COLOR_BG, sc);
        y += sc * 8 + 3;
        fb_str(2, y, disc.port_desc, COLOR_GRAY, COLOR_BG, 1); y += 10;
        if (disc.vlan_id > 0) {
            char vbuf[12];
            snprintf(vbuf, sizeof(vbuf), "VLAN: %u", disc.vlan_id);
            fb_str(2, y, vbuf, COLOR_CYAN, COLOR_BG, 1); y += 10;
        }
    } else {
        draw_comet(f, y,     5, 4, 55);
        draw_comet(f, y + 7, 5, 3, 30);
        y += 18;
    }

    fb_rect(0, y, LCD_WIDTH, 1, COLOR_DGRAY); y += 4;

    // ── Xarxa ────────────────────────────────────────────────
    fb_str(2, y, "IP:",  COLOR_GRAY, COLOR_BG, 1); y += 10;
    { const char *v = net.valid ? net.ip : "---";
      int sc = net.valid ? fit_scale(v) : 1;
      fb_str(2, y, v, net.valid ? COLOR_GREEN : COLOR_DGRAY, COLOR_BG, sc);
      y += sc * 8 + 3; }

    fb_str(2, y, "GW:",  COLOR_GRAY, COLOR_BG, 1); y += 10;
    { const char *v = net.valid ? net.gw   : "---";
      int sc = net.valid ? fit_scale(v) : 1;
      fb_str(2, y, v, net.valid ? COLOR_WHITE : COLOR_DGRAY, COLOR_BG, sc);
      y += sc * 8 + 3; }

    fb_str(2, y, "DNS:", COLOR_GRAY, COLOR_BG, 1); y += 10;
    { const char *v = net.valid ? net.dns1 : "---";
      int sc = net.valid ? fit_scale(v) : 1;
      fb_str(2, y, v, net.valid ? COLOR_WHITE : COLOR_DGRAY, COLOR_BG, sc);
      y += sc * 8 + 3; }

    fb_rect(0, y, LCD_WIDTH, 1, COLOR_DGRAY); y += 4;

    // ── Internet ─────────────────────────────────────────────
    fb_str(2, y, "Internet:", COLOR_GRAY, COLOR_BG, 1); y += 10;
    switch (g_ping_state) {
        case PING_OK:
            { char pbuf[20];
              snprintf(pbuf, sizeof(pbuf), "OK %"PRIu32"ms", g_ping_ms);
              fb_str(2, y, pbuf, COLOR_GREEN, COLOR_BG, 1); } break;
        case PING_FAIL:
            fb_str(2, y, "Error",        COLOR_RED,    COLOR_BG, 1); break;
        case PING_TESTING:
            fb_char(2, y, spinner(),     COLOR_YELLOW, COLOR_BG, 1);
            fb_str(12, y, "8.8.8.8...", COLOR_GRAY,   COLOR_BG, 1); break;
        default:
            fb_str(2, y, "---",         COLOR_DGRAY,  COLOR_BG, 1); break;
    }
}

// ═══════════════════════════════════════════════════════════════
// render_info — layout unificat per CONNECTED i DISCONNECTED
//
// Escala adaptativa per device i port:
//   ≤ 5 cars → x3 (24px alt, molt llegible)
//   6-8 cars → x2 (16px alt)
//   > 8 cars → x1 (8px alt)
//
// disconnected=true: capçalera taronja + colors esvaïts
// ═══════════════════════════════════════════════════════════════
static void render_info(bool disconnected) {
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    disc_info_t disc = g_disc;
    net_info_t  net  = g_net;
    xSemaphoreGive(g_mutex);

    // Abreuja el nom del port (GigabitEthernet1/0/1 → Gi1/0/1)
    char port_abbr[32];
    abbrev_port(disc.port, port_abbr, sizeof(port_abbr));

    // Escales adaptatives
    int dev_sc  = strlen(disc.device)  <= 5 ? 3 : (strlen(disc.device)  <= 8 ? 2 : 1);
    int port_sc = strlen(port_abbr)    <= 5 ? 3 : (strlen(port_abbr)    <= 8 ? 2 : 1);

    // Colors: sempre plens; capçalera taronja indica desconnexió
    uint16_t hdr_bg    = disconnected ? COLOR_ORANGE : COLOR_CYAN;
    uint16_t sep_c     = COLOR_GRAY;
    uint16_t lbl_c     = COLOR_GRAY;
    uint16_t dev_c     = COLOR_WHITE;
    uint16_t port_c    = COLOR_YELLOW;
    uint16_t ip_c      = COLOR_GREEN;
    uint16_t net_c     = COLOR_WHITE;

    // ── Capçalera ────────────────────────────────────────────
    fb_rect(0, 0, LCD_WIDTH, 20, hdr_bg);
    if (disconnected) {
        fb_str(2, 6, "! DESCONNECTAT !", COLOR_BLACK, hdr_bg, 1);
    } else {
        fb_str(3, 6, "LLDP/CDP Monitor", COLOR_BLACK, hdr_bg, 1);
    }
    fb_rect(0, 20, LCD_WIDTH, 1, sep_c);

    // Badge protocol + label "Switch" a la mateixa línia
    uint16_t proto_color = strcmp(disc.proto, "CDP") == 0 ? COLOR_ORANGE : COLOR_CYAN;
    char badge[10];
    snprintf(badge, sizeof(badge), "[%s]", disc.proto);
    fb_str(2, 23, badge, proto_color, COLOR_BG, 1);
    fb_str(40, 23, "Switch", lbl_c, COLOR_BG, 1);

    // ── Device (nom switch) ───────────────────────────────────
    fb_str(2, 33, disc.device, dev_c, COLOR_BG, dev_sc);
    int y = 33 + dev_sc * 8 + 4;

    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 4;

    // ── Port ─────────────────────────────────────────────────
    fb_str(2, y, "Port", lbl_c, COLOR_BG, 1); y += 10;
    fb_str(2, y, port_abbr, port_c, COLOR_BG, port_sc);
    y += port_sc * 8 + 4;

    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 4;

    // ── PortDescription ───────────────────────────────────────
    y = fb_str_wrap(2, y, disc.port_desc, COLOR_WHITE, COLOR_BG, 1);

    // ── VLAN ID ───────────────────────────────────────────────
    if (disc.vlan_id > 0) {
        char vlan_buf[16];
        snprintf(vlan_buf, sizeof(vlan_buf), "VLAN: %u", disc.vlan_id);
        uint16_t vlan_c = COLOR_CYAN;
        fb_str(2, y, vlan_buf, vlan_c, COLOR_BG, 1);
    }
    y += 11;

    // ── Secció xarxa ─────────────────────────────────────────
    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 3;

    fb_str(2, y, "IP:", lbl_c, COLOR_BG, 1); y += 10;
    { int sc = fit_scale(net.ip);
      fb_str(2, y, net.ip, ip_c, COLOR_BG, sc); y += sc * 8 + 4; }

    fb_str(2, y, "GW:", lbl_c, COLOR_BG, 1); y += 10;
    { int sc = fit_scale(net.gw);
      fb_str(2, y, net.gw,   net_c, COLOR_BG, sc); y += sc * 8 + 4; }

    fb_str(2, y, "DNS:", lbl_c, COLOR_BG, 1); y += 10;
    { int sc = fit_scale(net.dns1);
      fb_str(2, y, net.dns1, net_c, COLOR_BG, sc); y += sc * 8 + 4; }

    if (strlen(net.dns2) > 0 && strcmp(net.dns1, net.dns2) != 0) {
        fb_str(2, y, net.dns2, sep_c, COLOR_BG, 1);
        y += 10;
    }

    // Ping 8.8.8.8
    switch (g_ping_state) {
        case PING_OK:
            { char pbuf[20];
              snprintf(pbuf, sizeof(pbuf), "OK %"PRIu32"ms", g_ping_ms);
              fb_str(2, y, pbuf, COLOR_GREEN, COLOR_BG, 1); }
            break;
        case PING_FAIL:
            fb_str(2, y, "Error", COLOR_RED, COLOR_BG, 1);
            break;
        case PING_TESTING:
            fb_char(2, y, spinner(), COLOR_YELLOW, COLOR_BG, 1);
            fb_str(12, y, "8.8.8.8...", COLOR_GRAY, COLOR_BG, 1);
            break;
        default:
            fb_str(2, y, "---", COLOR_DGRAY, COLOR_BG, 1);
            break;
    }
}

static void render_connected(void)    { render_info(false); }
static void render_disconnected(void) { render_info(true);  }

// ═══════════════════════════════════════════════════════════════
// render_screen — dispatcher per estat
// ═══════════════════════════════════════════════════════════════
static void render_screen(void) {
    if (!g_panel) return;
    fb_fill(COLOR_BG);

    switch (g_state) {
        case STATE_NO_CABLE:    render_no_cable();    break;
        case STATE_ACQUIRING:   render_acquiring();   break;
        case STATE_CONNECTED:   render_connected();   break;
        case STATE_DISCONNECTED:render_disconnected();break;
    }

    fb_flush();
}

// ═══════════════════════════════════════════════════════════════
// Task de display — 10 fps, animació fluida
// S'activa immediatament quan canvia l'estat (notify) o cada 100ms
// ═══════════════════════════════════════════════════════════════
static void display_task(void *arg) {
    while (1) {
        ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(100));
        g_anim_frame++;
        render_screen();
    }
}


// ═══════════════════════════════════════════════════════════════
// Parsejar TLVs LLDP (IEEE 802.1AB)
// ═══════════════════════════════════════════════════════════════
static void parse_lldp(const uint8_t *payload, int len) {
    disc_info_t info = {0};
    strlcpy(info.proto, "LLDP", sizeof(info.proto));
    int pos = 0;

    while (pos + 2 <= len) {
        uint8_t  type   = (payload[pos] >> 1) & 0x7F;
        uint16_t length = ((payload[pos] & 0x01) << 8) | payload[pos + 1];
        pos += 2;
        if (pos + length > len) break;

        switch (type) {
            case 0: goto lldp_done;
            case 1: {   // Chassis ID — fallback per Device si no hi ha System Name
                if (length < 1) break;
                uint8_t sub = payload[pos];
                const uint8_t *v = payload + pos + 1;
                int vl = (int)length - 1;
                if (sub == 3 && vl == 6) {
                    // MAC address binari → format llegible com a fallback
                    snprintf(info.device, sizeof(info.device),
                             "%02X:%02X:%02X:%02X:%02X:%02X",
                             v[0], v[1], v[2], v[3], v[4], v[5]);
                } else {
                    int l = vl < (int)sizeof(info.device)-1 ? vl : (int)sizeof(info.device)-1;
                    memcpy(info.device, v, l);
                    info.device[l] = '\0';
                }
                break;
            }
            case 2: {   // Port ID (byte 0 = subtype)
                if (length < 1) break;
                uint8_t sub = payload[pos];
                const uint8_t *v = payload + pos + 1;
                int vl = (int)length - 1;
                if (sub == 3 && vl == 6) {
                    // MAC address binari → format XX:XX:XX:XX:XX:XX
                    snprintf(info.port, sizeof(info.port),
                             "%02X:%02X:%02X:%02X:%02X:%02X",
                             v[0], v[1], v[2], v[3], v[4], v[5]);
                } else {
                    int l = vl < (int)sizeof(info.port)-1 ? vl : (int)sizeof(info.port)-1;
                    memcpy(info.port, v, l);
                    info.port[l] = '\0';
                }
                break;
            }
            case 4: {   // Port Description
                int l = (int)length < (int)sizeof(info.port_desc)-1
                        ? (int)length : (int)sizeof(info.port_desc)-1;
                memcpy(info.port_desc, payload + pos, l);
                info.port_desc[l] = '\0';
                break;
            }
            case 5: {   // System Name — sobreescriu el Chassis ID si present
                int l = (int)length < (int)sizeof(info.device)-1
                        ? (int)length : (int)sizeof(info.device)-1;
                memcpy(info.device, payload + pos, l);
                info.device[l] = '\0';
                break;
            }
            case 127: { // TLV organitzacional (IEEE 802.1, 802.3, etc.)
                // Format: OUI(3) + Subtype(1) + Dades
                if (length < 4) break;
                bool is_8021 = (payload[pos]   == 0x00 &&
                                payload[pos+1] == 0x80 &&
                                payload[pos+2] == 0xC2);
                uint8_t subtype = payload[pos+3];
                if (is_8021 && subtype == 0x03 && length >= 6) {
                    // Port VLAN ID (PVID) — IEEE 802.1 subtype 3
                    info.vlan_id = ((uint16_t)payload[pos+4] << 8) | payload[pos+5];
                }
                break;
            }
        }
        pos += length;
    }
lldp_done:
    if (!strlen(info.device))    strlcpy(info.device,    "Unknown", sizeof(info.device));
    if (!strlen(info.port))      strlcpy(info.port,      "---",     sizeof(info.port));
    if (!strlen(info.port_desc)) strlcpy(info.port_desc, "---",     sizeof(info.port_desc));
    info.valid = true;

    ESP_LOGI(TAG, "LLDP -> Device:%s Port:%s Desc:%s VLAN:%u",
             info.device, info.port, info.port_desc, info.vlan_id);

    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_disc = info;
    bool net_ok = g_net.valid;
    xSemaphoreGive(g_mutex);

    g_state = net_ok ? STATE_CONNECTED : STATE_ACQUIRING;
    notify_display();
}

// ═══════════════════════════════════════════════════════════════
// Parsejar TLVs CDP (Cisco Discovery Protocol)
// data: desprès del header ETH (14B) + LLC/SNAP (8B)
// Estructura: Version(1) + TTL(1) + Checksum(2) + TLVs
// TLV: Type(2) + Length(2, inclou 4B header) + Value
// ═══════════════════════════════════════════════════════════════
static void parse_cdp(const uint8_t *data, int len) {
    if (len < 4) return;
    data += 4; len -= 4;    // salta Version, TTL, Checksum

    disc_info_t info = {0};
    strlcpy(info.proto, "CDP", sizeof(info.proto));

    for (int pos = 0; pos + 4 <= len; ) {
        uint16_t type    = ((uint16_t)data[pos]   << 8) | data[pos+1];
        uint16_t tlv_len = ((uint16_t)data[pos+2] << 8) | data[pos+3];
        if (tlv_len < 4 || pos + tlv_len > len) break;

        const uint8_t *val = data + pos + 4;
        int val_len = (int)tlv_len - 4;

        switch (type) {
            case 0x0001: {  // Device ID
                int l = val_len < (int)sizeof(info.device)-1
                        ? val_len : (int)sizeof(info.device)-1;
                memcpy(info.device, val, l); info.device[l] = '\0';
                break;
            }
            case 0x0003: {  // Port ID
                int l = val_len < (int)sizeof(info.port)-1
                        ? val_len : (int)sizeof(info.port)-1;
                memcpy(info.port, val, l); info.port[l] = '\0';
                break;
            }
            case 0x0006: {  // Platform (equivalent a PortDescription)
                int l = val_len < (int)sizeof(info.port_desc)-1
                        ? val_len : (int)sizeof(info.port_desc)-1;
                memcpy(info.port_desc, val, l); info.port_desc[l] = '\0';
                break;
            }
            case 0x000A: {  // Native VLAN
                if (val_len >= 2)
                    info.vlan_id = ((uint16_t)val[0] << 8) | val[1];
                break;
            }
        }
        pos += tlv_len;
    }

    if (!strlen(info.device))    strlcpy(info.device,    "Unknown", sizeof(info.device));
    if (!strlen(info.port))      strlcpy(info.port,      "---",     sizeof(info.port));
    if (!strlen(info.port_desc)) strlcpy(info.port_desc, "---",     sizeof(info.port_desc));
    info.valid = true;

    ESP_LOGI(TAG, "CDP -> Device:%s Port:%s Platform:%s VLAN:%u",
             info.device, info.port, info.port_desc, info.vlan_id);

    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_disc = info;
    bool net_ok = g_net.valid;
    xSemaphoreGive(g_mutex);

    g_state = net_ok ? STATE_CONNECTED : STATE_ACQUIRING;
    notify_display();
}

// ═══════════════════════════════════════════════════════════════
// Detecció i dispatching LLDP / CDP
// ═══════════════════════════════════════════════════════════════
static const uint8_t CDP_MCAST[6] = {0x01, 0x00, 0x0C, 0xCC, 0xCC, 0xCC};

static void process_frame(const uint8_t *buf, int n) {
    if (n < 14) return;
    uint16_t ethertype = ((uint16_t)buf[12] << 8) | buf[13];

    if (ethertype == 0x88CC) {
        parse_lldp(buf + 14, n - 14);
        return;
    }
    // CDP: 802.3 + LLC/SNAP (AA AA 03 / 00 00 0C / 20 00)
    if (memcmp(buf, CDP_MCAST, 6) == 0 && ethertype < 0x0600 && n >= 22
        && buf[14]==0xAA && buf[15]==0xAA && buf[16]==0x03
        && buf[17]==0x00 && buf[18]==0x00 && buf[19]==0x0C
        && buf[20]==0x20 && buf[21]==0x00) {
        parse_cdp(buf + 22, n - 22);
    }
}

// ═══════════════════════════════════════════════════════════════
// Task captura LLDP/CDP via L2TAP
// fd_lldp: filtre 0x88CC (Ethernet II) → rep LLDP
// fd_cdp:  filtre 0x0000 (802.3)       → rep CDP i altres 802.3
// ═══════════════════════════════════════════════════════════════
static int open_l2tap(uint16_t ethtype) {
    int fd = open("/dev/net/tap", O_RDWR | O_NONBLOCK);
    if (fd < 0) return -1;
    if (ioctl(fd, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0) { close(fd); return -1; }
    ioctl(fd, L2TAP_S_RCV_FILTER, &ethtype);
    return fd;
}

static void lldp_task(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(4000));    // Esperar Ethernet up

    int fd_lldp = open_l2tap(0x88CC);  // LLDP Ethernet II
    int fd_cdp  = open_l2tap(0x0000);  // CDP 802.3

    if (fd_lldp < 0 || fd_cdp < 0) {
        ESP_LOGE(TAG, "L2TAP error. Activa CONFIG_ESP_NETIF_L2_TAP=y");
        if (fd_lldp >= 0) close(fd_lldp);
        if (fd_cdp  >= 0) close(fd_cdp);
        vTaskDelete(NULL); return;
    }

    ESP_LOGI(TAG, "Escoltant LLDP+CDP...");
    static uint8_t buf[1518];

    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd_lldp, &rfds);
        FD_SET(fd_cdp,  &rfds);
        int maxfd = (fd_lldp > fd_cdp ? fd_lldp : fd_cdp) + 1;

        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        if (select(maxfd, &rfds, NULL, NULL, &tv) <= 0) continue;

        if (FD_ISSET(fd_lldp, &rfds)) {
            int n = read(fd_lldp, buf, sizeof(buf));
            if (n >= 14) process_frame(buf, n);
        }
        if (FD_ISSET(fd_cdp, &rfds)) {
            int n = read(fd_cdp, buf, sizeof(buf));
            if (n >= 14) process_frame(buf, n);
        }
    }
}

// ═══════════════════════════════════════════════════════════════
// Inicialitzar LCD ST7789
// ═══════════════════════════════════════════════════════════════
static void init_lcd(void) {
    gpio_config_t blk_cfg = {
        .pin_bit_mask = (1ULL << LCD_PIN_BLK),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&blk_cfg);
    gpio_set_level(LCD_PIN_BLK, 1);

    spi_bus_config_t buscfg = {
        .mosi_io_num     = LCD_PIN_MOSI,
        .miso_io_num     = -1,
        .sclk_io_num     = LCD_PIN_SCLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_HEIGHT * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num       = LCD_PIN_DC,
        .cs_gpio_num       = LCD_PIN_CS,
        .pclk_hz           = LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits      = LCD_CMD_BITS,
        .lcd_param_bits    = LCD_PARAM_BITS,
        .spi_mode          = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_cfg, &io));

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_PIN_RST,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_cfg, &g_panel));

    esp_lcd_panel_reset(g_panel);
    esp_lcd_panel_init(g_panel);
    esp_lcd_panel_invert_color(g_panel, true);
    esp_lcd_panel_set_gap(g_panel, LCD_X_OFFSET, LCD_Y_OFFSET);
    esp_lcd_panel_swap_xy(g_panel, false);
    esp_lcd_panel_mirror(g_panel, false, false);
    esp_lcd_panel_disp_on_off(g_panel, true);
    ESP_LOGI(TAG, "LCD ST7789 OK");
}

// ═══════════════════════════════════════════════════════════════
// Event handlers + transicions d'estat
// ═══════════════════════════════════════════════════════════════
static void eth_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data) {
    if (id == ETHERNET_EVENT_CONNECTED) {
        ESP_LOGI(TAG, "Ethernet CONNECTAT → ACQUIRING");
        // Mode promiscu activat ARA (el MAC ja ha inicialitzat el filtre).
        // Si s'activa abans de esp_eth_start, el MAC reinicia i l'esborra.
        bool prom = true;
        esp_eth_ioctl(eth_hdl_g, ETH_CMD_S_PROMISCUOUS, &prom);
        xSemaphoreTake(g_mutex, portMAX_DELAY);
        g_disc.valid = false;
        g_net.valid  = false;
        xSemaphoreGive(g_mutex);
        g_state = STATE_ACQUIRING;
        notify_display();

    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGI(TAG, "Ethernet DESCONNECTAT");
        // No resetegem g_ping_state: mantenim l'últim resultat visible
        if (g_state == STATE_CONNECTED || g_state == STATE_ACQUIRING) {
            // Si teníem dades → DISCONNECTED (les mantenim per referència)
            g_state = (g_disc.valid || g_net.valid)
                      ? STATE_DISCONNECTED : STATE_NO_CABLE;
        } else {
            g_state = STATE_NO_CABLE;
        }
        notify_display();
    }
}

static void ip_event_handler(void *arg, esp_event_base_t base,
                              int32_t id, void *data) {
    if (id != IP_EVENT_ETH_GOT_IP) return;

    ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
    net_info_t net = {0};

    snprintf(net.ip, sizeof(net.ip), IPSTR, IP2STR(&ev->ip_info.ip));
    if (ev->ip_info.gw.addr != 0)
        snprintf(net.gw, sizeof(net.gw), IPSTR, IP2STR(&ev->ip_info.gw));

    esp_netif_dns_info_t dns;
    if (esp_netif_get_dns_info(eth_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK)
        snprintf(net.dns1, sizeof(net.dns1), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
    if (esp_netif_get_dns_info(eth_netif, ESP_NETIF_DNS_BACKUP, &dns) == ESP_OK)
        snprintf(net.dns2, sizeof(net.dns2), IPSTR, IP2STR(&dns.ip.u_addr.ip4));

    net.valid = true;
    ESP_LOGI(TAG, "IP:%s GW:%s DNS1:%s DNS2:%s",
             net.ip, net.gw, net.dns1, net.dns2);

    xSemaphoreTake(g_mutex, portMAX_DELAY);
    g_net = net;
    bool disc_ok = g_disc.valid;
    xSemaphoreGive(g_mutex);

    g_state = disc_ok ? STATE_CONNECTED : STATE_ACQUIRING;
    notify_display();
    // Desperta ping_task immediatament per fer el ping amb la nova IP
    if (g_ping_task) xTaskNotifyGive(g_ping_task);
}

// ═══════════════════════════════════════════════════════════════
// Inicialitzar Ethernet LAN8720 (RMII intern ESP32)
// Mode promiscu: necessari per rebre multicast LLDP i CDP
// ═══════════════════════════════════════════════════════════════
static void init_ethernet(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_vfs_l2tap_intf_register(NULL));

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    eth_netif = esp_netif_new(&netif_cfg);
    esp_netif_set_hostname(eth_netif, "lldp-monitor");

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num  = ETH_MDC_GPIO;
    emac_cfg.smi_gpio.mdio_num = ETH_MDIO_GPIO;
    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr       = ETH_PHY_ADDR;
    phy_cfg.reset_gpio_num = ETH_PHY_RST_GPIO;
    esp_eth_phy_t *phy = esp_eth_phy_new_lan87xx(&phy_cfg);

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_hdl_g));
    ESP_ERROR_CHECK(esp_netif_attach(eth_netif,
                                     esp_eth_new_netif_glue(eth_hdl_g)));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                                eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                                ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_eth_start(eth_hdl_g));
    ESP_LOGI(TAG, "LAN8720 OK (promiscu activat)");
}

// ═══════════════════════════════════════════════════════════════
// net_monitor_task — polling de la IP cada segon
// Soluciona el cas on el DHCP mínim (sense GW/DNS) no dispara
// IP_EVENT_ETH_GOT_IP, o on volem mostrar la IP immediatament.
// ═══════════════════════════════════════════════════════════════
static void net_monitor_task(void *arg) {
    uint32_t last_ip = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        // Fora de rang o sense interfície: reseta i espera
        if (g_state == STATE_NO_CABLE || g_state == STATE_DISCONNECTED || !eth_netif) {
            last_ip = 0;
            continue;
        }

        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(eth_netif, &ip_info) != ESP_OK) continue;
        if (ip_info.ip.addr == 0 || ip_info.ip.addr == last_ip) continue;

        last_ip = ip_info.ip.addr;

        // Construeix net_info_t amb el que tinguem disponible
        net_info_t net = {0};
        snprintf(net.ip, sizeof(net.ip), IPSTR, IP2STR(&ip_info.ip));
        if (ip_info.gw.addr != 0)
            snprintf(net.gw, sizeof(net.gw), IPSTR, IP2STR(&ip_info.gw));

        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(eth_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK
            && dns.ip.u_addr.ip4.addr != 0)
            snprintf(net.dns1, sizeof(net.dns1), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        if (esp_netif_get_dns_info(eth_netif, ESP_NETIF_DNS_BACKUP, &dns) == ESP_OK
            && dns.ip.u_addr.ip4.addr != 0)
            snprintf(net.dns2, sizeof(net.dns2), IPSTR, IP2STR(&dns.ip.u_addr.ip4));
        net.valid = true;

        ESP_LOGI(TAG, "IP detectada: %s GW:%s DNS:%s", net.ip, net.gw, net.dns1);

        xSemaphoreTake(g_mutex, portMAX_DELAY);
        g_net = net;
        bool disc_ok = g_disc.valid;
        xSemaphoreGive(g_mutex);

        g_state = disc_ok ? STATE_CONNECTED : STATE_ACQUIRING;
        notify_display();
        if (g_ping_task) xTaskNotifyGive(g_ping_task);
    }
}

// ═══════════════════════════════════════════════════════════════
// app_main
// ═══════════════════════════════════════════════════════════════
void app_main(void) {
    ESP_LOGI(TAG, "=== LLDP/CDP Monitor ST7789 ===");


    g_mutex = xSemaphoreCreateMutex();

    init_bat_adc();
    bat_pct();   // primera lectura abans que arrenqui el display task
    init_lcd();

    // Display task: 10fps, s'activa immediament en canvi d'estat
    xTaskCreate(display_task, "display", 4096, NULL, 6, &g_disp_task);
    notify_display();   // primer render: pantalla NO_CABLE

    init_ethernet();
    xTaskCreate(lldp_task,        "lldp",   8192, NULL, 5, NULL);
    xTaskCreate(ping_task,        "ping",   4096, NULL, 4, &g_ping_task);
    xTaskCreate(net_monitor_task, "netmon", 4096, NULL, 4, NULL);
}
