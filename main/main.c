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
#include <ctype.h>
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
#include "esp_eth_phy_lan87xx.h"   // ESP-IDF v6: driver al Component Registry (espressif/lan87xx)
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
#include "lwip/sockets.h"
#include "esp_random.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_timer.h"
#include "fonts_aa.h"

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
#define COLOR_CDP      0xFE4A   // groc ataronjat clar (255,200,80): capçalera i etiqueta CDP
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
static volatile ping_state_t g_dns_state  = PING_UNKNOWN;   // resolució de google.com
static volatile uint32_t     g_dns_ms     = 0;
// S'incrementa cada cop que es connecta el cable: un test (ping/DNS) començat
// en una connexió anterior no pot escriure el resultat sobre la nova.
static volatile uint32_t     g_link_gen   = 0;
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

// Semàfor que dona el DMA de l'LCD quan acaba d'enviar el framebuffer:
// no es pot tornar a dibuixar a fb[] mentre s'està transmetent.
static SemaphoreHandle_t g_flush_sem = NULL;

static bool IRAM_ATTR lcd_flush_done(esp_lcd_panel_io_handle_t io,
                                     esp_lcd_panel_io_event_data_t *edata, void *ctx) {
    BaseType_t hp = pdFALSE;
    xSemaphoreGiveFromISR(g_flush_sem, &hp);
    return hp == pdTRUE;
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

// ─── Text amb antialiasing ─────────────────────────────────────
// Fonts a fonts_aa.h, generades amb tools/gen_fonts.py:
//   font_ip[]  → adreces IP i MAC (dígits d'amplada fixa)
//   font_txt[] → nom del switch i port (ASCII proporcional)
// Cada píxel es barreja amb el que ja hi ha al framebuffer, de manera
// que el text queda bé sobre qualsevol fons.

// Barreja dos colors RGB565 segons cobertura a (0-255)
static uint16_t mix565(uint16_t fg, uint16_t bg, uint8_t a) {
    if (a == 0)   return bg;
    if (a == 255) return fg;
    int r = (((fg >> 11) & 0x1F) * a + ((bg >> 11) & 0x1F) * (255 - a) + 127) / 255;
    int g = (((fg >> 5)  & 0x3F) * a + ((bg >> 5)  & 0x3F) * (255 - a) + 127) / 255;
    int b = (( fg        & 0x1F) * a + ( bg        & 0x1F) * (255 - a) + 127) / 255;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static const aaglyph_t *aa_glyph(const aafont_t *f, char c) {
    const char *p = c ? strchr(f->chars, c) : NULL;
    return p ? &f->g[p - f->chars] : NULL;
}

static int aa_text_w(const aafont_t *f, const char *s) {
    int w = 0;
    for (; *s; s++) {
        const aaglyph_t *g = aa_glyph(f, *s);
        w += g ? g->adv : f->g[0].adv;
    }
    return w;
}

// Dibuixa s a (x, y) amb la font f. Talla el text a la vora dreta.
// Retorna l'alçada ocupada.
static int aa_draw(int x, int y, const char *s, uint16_t fg, const aafont_t *f) {
    for (; *s; s++) {
        const aaglyph_t *g = aa_glyph(f, *s);
        if (!g) { x += f->g[0].adv; continue; }
        if (x + g->adv > LCD_WIDTH) break;
        const uint8_t *a = f->a + g->off;
        int gx = x + g->xoff;
        for (int dy = 0; dy < f->h; dy++) {
            int py = y + dy;
            if ((unsigned)py >= LCD_HEIGHT) break;
            for (int dx = 0; dx < g->w; dx++) {
                uint8_t cov = a[dy * g->w + dx];
                int px = gx + dx;
                if (cov == 0 || (unsigned)px >= LCD_WIDTH) continue;
                uint16_t *d = &fb[py * LCD_WIDTH + px];
                *d = SWAP16(mix565(fg, SWAP16(*d), cov));
            }
        }
        x += g->adv;
    }
    return f->h;
}

// Índex de la font més gran de fonts[] amb què TOTS els textos caben a partir
// de x=2. Per a IP/GW/DNS fa que les tres adreces surtin a la mateixa mida.
static int aa_fit(const aafont_t *fonts, int nfonts, const char *const *strs, int n) {
    int avail = LCD_WIDTH - 2;
    for (int i = 0; i < nfonts; i++) {
        bool ok = true;
        for (int k = 0; k < n && ok; k++)
            if (aa_text_w(&fonts[i], strs[k]) > avail) ok = false;
        if (ok) return i;
    }
    return nfonts - 1;
}

static int ip_block_q(const char *const *strs, int n) {
    return aa_fit(font_ip, FONT_IP_N, strs, n);
}

// Dibuixa una adreça amb la font font_ip[q]. Retorna l'alçada ocupada.
static int fb_ip(int x, int y, const char *s, uint16_t fg, int q) {
    return aa_draw(x, y, s, fg, &font_ip[q]);
}

// Cert si s és una MAC en format XX:XX:XX:XX:XX:XX
static bool is_mac_str(const char *s) {
    if (strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (s[i] != ':') return false; }
        else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

// Dibuixa un nom de switch/port amb la font més gran on hi càpiga.
// Les MAC (p. ex. Windows envia la MAC com a Port ID) van amb font_ip,
// que és més estreta i hi cap sencera amb els ':'. Retorna l'alçada.
static int fb_name(int x, int y, const char *s, uint16_t fg) {
    const char *one[1];
    if (is_mac_str(s)) {
        char up[18];
        for (int i = 0; i < 18; i++) up[i] = (char)toupper((unsigned char)s[i]);
        one[0] = up;
        return fb_ip(x, y, up, fg, ip_block_q(one, 1));
    }
    one[0] = s;
    return aa_draw(x, y, s, fg, &font_txt[aa_fit(font_txt, FONT_TXT_N, one, 1)]);
}

// ─── Títol de la capçalera ─────────────────────────────────────
// Mostra el protocol detectat ("LLDP" o "CDP") centrat amb la font
// suavitzada; si encara no s'ha rebut res, "LLDP/CDP Monitor".
static void draw_header_title(int hdr_h, uint16_t hdr_bg, const disc_info_t *disc) {
    if (!disc->valid || !disc->proto[0]) {
        fb_str(3, (hdr_h - 8) / 2, "LLDP/CDP Monitor", COLOR_BLACK, hdr_bg, 1);
        return;
    }
    const aafont_t *f = &font_txt[FONT_TXT_N - 1];
    // Centra verticalment la tinta de les majúscules (no tota la franja de la font)
    const aaglyph_t *g = aa_glyph(f, 'H');
    int top = 0, bot = f->h;
    if (g && g->w) {
        const uint8_t *a = f->a + g->off;
        while (top < f->h - 1) { bool ink = false; for (int x = 0; x < g->w; x++) ink |= a[top * g->w + x] > 64; if (ink) break; top++; }
        while (bot > top + 1)  { bool ink = false; for (int x = 0; x < g->w; x++) ink |= a[(bot - 1) * g->w + x] > 64; if (ink) break; bot--; }
    }
    int w = aa_text_w(f, disc->proto);
    aa_draw((LCD_WIDTH - w) / 2, (hdr_h - (bot - top)) / 2 - top, disc->proto, COLOR_BLACK, f);
}

// ─── Text amb desplaçament suau (marquee) ──────────────────────
#define MARQ_SPEED_PX_S  30     // velocitat de desplaçament
#define MARQ_PAUSE_MS    1500   // pausa amb el text a l'inici
#define MARQ_GAP_PX      40     // espai entre el final i la repetició
#define MARQ_FADE_PX     10     // amplada del difuminat a les vores

static bool g_scroll_active = false;   // algun text s'està desplaçant (→ més fps)

// Com aa_draw però retallat a la finestra [cx0, cx1) i amb difuminat opcional
// a les vores. x pot ser negatiu.
static void aa_draw_clip(int x, int y, const char *s, uint16_t fg, const aafont_t *f,
                         int cx0, int cx1, bool fade_l, bool fade_r) {
    for (; *s && x < cx1; s++) {
        const aaglyph_t *g = aa_glyph(f, *s);
        if (!g) { x += f->g[0].adv; continue; }
        if (x + g->adv + 2 > cx0) {
            const uint8_t *a = f->a + g->off;
            for (int dy = 0; dy < f->h; dy++) {
                int py = y + dy;
                if ((unsigned)py >= LCD_HEIGHT) break;
                for (int dx = 0; dx < g->w; dx++) {
                    int px = x + g->xoff + dx;
                    if (px < cx0 || px >= cx1) continue;
                    int cov = a[dy * g->w + dx];
                    if (cov == 0) continue;
                    if (fade_l && px < cx0 + MARQ_FADE_PX)
                        cov = cov * (px - cx0 + 1) / (MARQ_FADE_PX + 1);
                    if (fade_r && px >= cx1 - MARQ_FADE_PX)
                        cov = cov * (cx1 - px) / (MARQ_FADE_PX + 1);
                    uint16_t *d = &fb[py * LCD_WIDTH + px];
                    *d = SWAP16(mix565(fg, SWAP16(*d), (uint8_t)cov));
                }
            }
        }
        x += g->adv;
    }
}

// Una línia de text a la finestra [x0, x0+w). Si no hi cap, es desplaça
// en bucle cap a l'esquerra amb una pausa a l'inici. Retorna l'alçada.
static int fb_marquee(int x0, int y, int w, const char *s, uint16_t fg, const aafont_t *f) {
    int tw = aa_text_w(f, s);
    if (tw <= w) {
        aa_draw_clip(x0, y, s, fg, f, x0, x0 + w, false, false);
        return f->h;
    }
    g_scroll_active = true;
    int period   = tw + MARQ_GAP_PX;                         // px d'un cicle
    int cycle_ms = MARQ_PAUSE_MS + period * 1000 / MARQ_SPEED_PX_S;
    int ph       = (int)((esp_timer_get_time() / 1000) % cycle_ms);
    int off      = ph < MARQ_PAUSE_MS ? 0 : (ph - MARQ_PAUSE_MS) * MARQ_SPEED_PX_S / 1000;
    aa_draw_clip(x0 - off,          y, s, fg, f, x0, x0 + w, off > 0, true);
    aa_draw_clip(x0 - off + period, y, s, fg, f, x0, x0 + w, off > 0, true);
    return f->h;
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
    if ((uint32_t)(uintptr_t)args == g_link_gen) {     // encara la mateixa connexió
        g_ping_ms    = elapsed_ms;
        g_ping_state = PING_OK;
    }
    esp_ping_stop(hdl);
    notify_display();
}

static void on_ping_end(esp_ping_handle_t hdl, void *args) {
    if (g_ping_state == PING_TESTING && (uint32_t)(uintptr_t)args == g_link_gen) {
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
        .cb_args         = (void *)(uintptr_t)g_link_gen,
    };

    esp_ping_handle_t ping;
    if (esp_ping_new_session(&cfg, &cbs, &ping) == ESP_OK) {
        esp_ping_start(ping);
    } else {
        g_ping_state = PING_FAIL;
        notify_display();
    }
}

// ═══════════════════════════════════════════════════════════════
// Test DNS — resol google.com (registre A) contra el DNS primari del DHCP
// La consulta es construeix a mà i s'envia directament al servidor:
// el resolutor de lwIP té memòria cau i a partir de la 2a vegada
// tornaria 0 ms sense preguntar res al servidor.
// ═══════════════════════════════════════════════════════════════
#define DNS_TEST_NAME     "google.com"
#define DNS_TEST_TIMEOUT  2000   // ms per intent
#define DNS_TEST_TRIES    2

// Una consulta. Retorna el temps en ms, o -1 si no hi ha resposta vàlida.
static int dns_query_once(const struct sockaddr_in *srv) {
    static uint8_t buf[512];
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return -1;
    struct timeval tv = { .tv_sec = DNS_TEST_TIMEOUT / 1000, .tv_usec = (DNS_TEST_TIMEOUT % 1000) * 1000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // Capçalera: id, flags (RD), 1 pregunta
    uint16_t id = (uint16_t)esp_random();
    int n = 0;
    buf[n++] = id >> 8; buf[n++] = id & 0xFF;
    buf[n++] = 0x01;    buf[n++] = 0x00;
    buf[n++] = 0; buf[n++] = 1;  buf[n++] = 0; buf[n++] = 0;
    buf[n++] = 0; buf[n++] = 0;  buf[n++] = 0; buf[n++] = 0;
    // QNAME: google.com → 6 google 3 com 0
    const char *p = DNS_TEST_NAME;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        buf[n++] = (uint8_t)len;
        memcpy(&buf[n], p, len); n += len;
        p += len + (dot ? 1 : 0);
    }
    buf[n++] = 0;
    buf[n++] = 0; buf[n++] = 1;   // QTYPE A
    buf[n++] = 0; buf[n++] = 1;   // QCLASS IN

    int64_t t0 = esp_timer_get_time();
    int ms = -1;
    if (sendto(s, buf, n, 0, (const struct sockaddr *)srv, sizeof(*srv)) == n) {
        while (1) {
            int r = recv(s, buf, sizeof(buf), 0);
            if (r < 0) break;                                   // timeout
            if (r < 12 || buf[0] != (id >> 8) || buf[1] != (id & 0xFF)) continue;
            bool is_resp = buf[2] & 0x80;
            int  rcode   = buf[3] & 0x0F;
            int  ancount = (buf[6] << 8) | buf[7];
            if (is_resp && rcode == 0 && ancount > 0)
                ms = (int)((esp_timer_get_time() - t0) / 1000);
            break;
        }
    }
    close(s);
    return ms;
}

static void do_dns_test(void) {
    char server[20];
    xSemaphoreTake(g_mutex, portMAX_DELAY);
    strlcpy(server, g_net.dns1, sizeof(server));
    xSemaphoreGive(g_mutex);

    struct sockaddr_in srv = { .sin_family = AF_INET, .sin_port = htons(53) };
    if (!server[0] || inet_aton(server, &srv.sin_addr) == 0) {
        g_dns_state = PING_FAIL;
        notify_display();
        return;
    }
    uint32_t gen = g_link_gen;
    g_dns_state = PING_TESTING;
    notify_display();

    int ms = -1;
    for (int i = 0; i < DNS_TEST_TRIES && ms < 0; i++)
        ms = dns_query_once(&srv);

    if (gen != g_link_gen) return;                      // el cable s'ha canviat mentrestant

    if (ms >= 0) {
        ESP_LOGI(TAG, "DNS %s -> %s OK (%dms)", server, DNS_TEST_NAME, ms);
        g_dns_ms    = (uint32_t)ms;
        g_dns_state = PING_OK;
    } else {
        ESP_LOGI(TAG, "DNS %s -> %s FAIL", server, DNS_TEST_NAME);
        g_dns_state = PING_FAIL;
    }
    notify_display();
}

// Estat d'un test (ping / DNS) en una línia: "OK 23ms", "Error", spinner...
static void draw_test_status(int x, int y, ping_state_t st, uint32_t ms, const char *testing_txt,
                             bool show_unknown) {
    switch (st) {
        case PING_OK: {
            char b[20];
            snprintf(b, sizeof(b), "OK %"PRIu32"ms", ms);
            fb_str(x, y, b, COLOR_GREEN, COLOR_BG, 1);
            break;
        }
        case PING_FAIL:
            fb_str(x, y, "Error", COLOR_RED, COLOR_BG, 1);
            break;
        case PING_TESTING:
            fb_char(x, y, spinner(), COLOR_YELLOW, COLOR_BG, 1);
            if (testing_txt) fb_str(x + 10, y, testing_txt, COLOR_YELLOW, COLOR_BG, 1);
            break;
        default:
            if (show_unknown) fb_str(x, y, "---", COLOR_DGRAY, COLOR_BG, 1);
            break;
    }
}

static void ping_task(void *arg) {
    while (1) {
        // Espera fins tenir IP. ulTaskNotifyTake es desperta immediatament
        // quan ip_event_handler envia una notificació (nova IP obtinguda).
        while (!g_net.valid || g_state == STATE_NO_CABLE || g_state == STATE_DISCONNECTED)
            ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(2000));

        do_ping();
        do_dns_test();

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

// ─── Presa + connector RJ45 animats ────────────────────────────
#define C_HOUSING   0xC618   // plàstic gris clar de la presa
#define C_HOUSE_HI  0xE73C
#define C_HOUSE_LO  0x7BEF
#define C_GOLD      0xFEA0   // contactes
#define C_PLUG      0xB5B6   // plàstic transparent del connector
#define C_PLUG_HI   0xDEFB
#define C_PLUG_LO   0x8C51
#define C_BOOT      0x447E   // funda blava
#define C_CABLE     0x2B7B
#define C_LED_OFF   0x3186

static float smoothstep01(float t) {
    if (t <= 0) return 0;
    if (t >= 1) return 1;
    return t * t * (3 - 2 * t);
}

static void draw_rj45_anim(int cx) {
    // Cicle de 2,6 s: puja (0,9 s), toca la presa (0,6 s), baixa (0,8 s), pausa
    int ms = (int)((esp_timer_get_time() / 1000) % 2600);
    float e;                                   // 0 = lluny, 1 = tocant la presa
    if      (ms <  900) e = smoothstep01(ms / 900.0f);
    else if (ms < 1500) e = 1;
    else if (ms < 2300) e = 1 - smoothstep01((ms - 1500) / 800.0f);
    else                e = 0;
    bool touching = ms >= 900 && ms < 1500;

    // ── Presa (femella) ──
    const int hx = cx - 30, hy = 20, hw = 60, hh = 27;
    fb_rect(hx, hy, hw, hh, C_HOUSING);
    fb_rect(hx, hy, hw, 1, C_HOUSE_HI);                 // vora superior
    fb_rect(hx, hy + hh - 1, hw, 1, C_HOUSE_LO);        // vora inferior
    fb_rect(hx, hy, 1, hh, C_HOUSE_LO);
    fb_rect(hx + hw - 1, hy, 1, hh, C_HOUSE_LO);
    fb_rect(cx - 22, 25, 44, 16, COLOR_BLACK);          // obertura
    fb_rect(cx - 7, 41, 14, 3, COLOR_BLACK);            // ranura de la pestanya
    for (int i = 0; i < 8; i++)                         // 8 contactes daurats
        fb_rect(cx - 19 + i * 5, 26, 3, 6, C_GOLD);
    // LEDs: el verd parpelleja quan el connector toca la presa
    bool led_on = touching && ((ms / 150) % 2 == 0);
    fb_rect(hx + 3, hy + 1, 5, 3, led_on ? COLOR_GREEN : C_LED_OFF);
    fb_rect(hx + hw - 8, hy + 1, 5, 3, C_LED_OFF);

    // ── Connector (mascle) amb funda i cable ──
    int py = 62 - (int)(e * 14 + 0.5f);                 // 62 (lluny) → 48 (tocant)
    fb_rect(cx - 4, py + 21, 8, 86 - (py + 21), C_CABLE);     // cable
    fb_rect(cx - 8, py + 17, 16, 4, C_BOOT);                  // funda
    fb_rect(cx - 12, py + 13, 24, 4, C_BOOT);
    fb_rect(cx - 20, py, 40, 13, C_PLUG);                     // cos
    fb_rect(cx - 20, py, 40, 1, C_PLUG_HI);
    fb_rect(cx - 20, py, 1, 13, C_PLUG_LO);
    fb_rect(cx + 19, py, 1, 13, C_PLUG_LO);
    for (int i = 0; i < 8; i++)                               // contactes
        fb_rect(cx - 19 + i * 5, py + 1, 3, 4, C_GOLD);
}

static void render_no_cable(void) {
    int cx = LCD_WIDTH / 2;  // 67

    // ── Animació: connector RJ45 que s'acosta a la presa ───────
    draw_rj45_anim(cx);
    g_scroll_active = true;      // animació fluida (~30 fps) en aquesta pantalla

    // ── Text principal — gran i centrat ─────────────────────
    // Font suavitzada gran, centrada. Les majúscules de font_txt[0] tenen
    // la tinta entre les files 4 i 20 de la franja → y=89 les situa a 93-109.
    {
        const aafont_t *f = &font_txt[0];
        const char *l1 = "Cable NO", *l2 = "detectat";
        aa_draw((LCD_WIDTH - aa_text_w(f, l1)) / 2,  89, l1, COLOR_WHITE, f);
        aa_draw((LCD_WIDTH - aa_text_w(f, l2)) / 2, 113, l2, COLOR_GRAY,  f);
    }

    // ── Instrucció petita centrada ───────────────────────────
    // "Connecta cable" = 14 chars × 8px = 112px → start x=11 (centrat)
    fb_str(11, 142, "Connecta cable", COLOR_GRAY,  COLOR_BG, 1);
    fb_str(35, 154, "de xarxa", COLOR_DGRAY, COLOR_BG, 1);

    // ── Indicador de cerca ───────────────────────────────────────
    int scan = (int)((esp_timer_get_time() / 1000) * 30 / 1000 % (LCD_WIDTH + 32));  // 30 px/s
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
        int by = 212;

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
    uint16_t hdr_bg = strcmp(disc.proto, "CDP") == 0 ? COLOR_CDP : COLOR_CYAN;
    fb_rect(0, 0, LCD_WIDTH, 18, hdr_bg);
    draw_header_title(18, hdr_bg, &disc);

    int y = 20;

    // ── Bloc Switch ──────────────────────────────────────────
    fb_str(2, y, "Switch", COLOR_GRAY, COLOR_BG, 1); y += 10;
    if (disc.valid) {
        y += fb_name(2, y, disc.device, COLOR_WHITE) + 4;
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
        y += fb_name(2, y, port_abbr, COLOR_YELLOW) + 3;
        y += fb_marquee(2, y, LCD_WIDTH - 4, disc.port_desc, COLOR_GRAY,
                        &font_txt[FONT_TXT_N - 1]) + 2;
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
    const char *addrs[] = { net.ip, net.gw, net.dns1 };
    int q = net.valid ? ip_block_q(addrs, 3) : (int)FONT_IP_N - 1;

    fb_str(2, y, "IP:",  COLOR_GRAY, COLOR_BG, 1); y += 10;
    y += fb_ip(2, y, net.valid ? net.ip   : "---",
               net.valid ? COLOR_GREEN : COLOR_DGRAY, q) + 3;

    fb_str(2, y, "GW:",  COLOR_GRAY, COLOR_BG, 1); y += 10;
    y += fb_ip(2, y, net.valid ? net.gw   : "---",
               net.valid ? COLOR_WHITE : COLOR_DGRAY, q) + 3;

    fb_str(2, y, "DNS:", COLOR_GRAY, COLOR_BG, 1);
    if (net.valid) draw_test_status(42, y, g_dns_state, g_dns_ms, NULL, false);
    y += 10;
    y += fb_ip(2, y, net.valid ? net.dns1 : "---",
               net.valid ? COLOR_WHITE : COLOR_DGRAY, q) + 3;

    fb_rect(0, y, LCD_WIDTH, 1, COLOR_DGRAY); y += 4;

    // ── Internet ─────────────────────────────────────────────
    fb_str(2, y, "Internet:", COLOR_GRAY, COLOR_BG, 1); y += 10;
    draw_test_status(2, y, g_ping_state, g_ping_ms, "Connectant...", true);
}

// ═══════════════════════════════════════════════════════════════
// render_info — layout unificat per CONNECTED i DISCONNECTED
//
// Device i port: font suavitzada, la mida més gran on hi càpiguen
// (majúscula de 16/13/10 px). Les MAC van amb la font d'adreces.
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

    // Colors: sempre plens; capçalera vermella indica desconnexió
    bool     is_cdp    = strcmp(disc.proto, "CDP") == 0;
    uint16_t proto_color = is_cdp ? COLOR_CDP : COLOR_CYAN;
    uint16_t hdr_bg    = disconnected ? COLOR_RED : proto_color;
    uint16_t sep_c     = COLOR_GRAY;
    uint16_t lbl_c     = COLOR_GRAY;
    uint16_t dev_c     = COLOR_WHITE;
    uint16_t port_c    = COLOR_YELLOW;
    uint16_t ip_c      = COLOR_GREEN;
    uint16_t net_c     = COLOR_WHITE;

    // ── Capçalera ────────────────────────────────────────────
    fb_rect(0, 0, LCD_WIDTH, 20, hdr_bg);
    if (disconnected) {
        fb_str(2, 6, "! DESCONNECTAT !", COLOR_WHITE, hdr_bg, 1);
    } else {
        draw_header_title(20, hdr_bg, &disc);
    }
    fb_rect(0, 20, LCD_WIDTH, 1, sep_c);

    // Badge protocol + label "Switch" a la mateixa línia
    char badge[10];
    snprintf(badge, sizeof(badge), "%s", disc.proto);
    fb_str(2, 23, badge, proto_color, COLOR_BG, 1);
    fb_str(2 + (int)strlen(badge) * 8 + 6, 23, "Switch", lbl_c, COLOR_BG, 1);  // després del badge

    // ── Device (nom switch) ───────────────────────────────────
    int y = 33 + fb_name(2, 33, disc.device, dev_c) + 4;

    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 4;

    // ── Port ─────────────────────────────────────────────────
    fb_str(2, y, "Port", lbl_c, COLOR_BG, 1); y += 10;
    y += fb_name(2, y, port_abbr, port_c) + 4;

    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 4;

    // ── PortDescription ───────────────────────────────────────
    y += fb_marquee(2, y, LCD_WIDTH - 4, disc.port_desc, COLOR_WHITE,
                    &font_txt[FONT_TXT_N - 1]) + 1;

    // ── VLAN ID ───────────────────────────────────────────────
    if (disc.vlan_id > 0) {
        char vlan_buf[16];
        snprintf(vlan_buf, sizeof(vlan_buf), "VLAN: %u", disc.vlan_id);
        uint16_t vlan_c = COLOR_CYAN;
        fb_str(2, y, vlan_buf, vlan_c, COLOR_BG, 1);
    }
    y += 10;

    // ── Secció xarxa ─────────────────────────────────────────
    fb_rect(0, y, LCD_WIDTH, 1, sep_c); y += 3;

    const char *addrs[] = { net.ip, net.gw, net.dns1 };
    int q = ip_block_q(addrs, 3);

    // Espaiat ajustat perquè, amb nom de switch i port a mida màxima (26 px
    // cadascun), DNS secundari i línia d'internet, tot càpiga als 240 px.
    // Sense IP en aquesta boca (p. ex. connectat a un PC): "---"
    const char *ip_s   = net.valid ? net.ip   : "---";
    const char *gw_s   = net.valid ? net.gw   : "---";
    const char *dns1_s = net.valid ? net.dns1 : "---";
    if (!net.valid) q = FONT_IP_N - 1;

    fb_str(2, y, "IP:", lbl_c, COLOR_BG, 1); y += 9;
    y += fb_ip(2, y, ip_s,   net.valid ? ip_c  : COLOR_DGRAY, q) + 2;

    fb_str(2, y, "GW:", lbl_c, COLOR_BG, 1); y += 9;
    y += fb_ip(2, y, gw_s,   net.valid ? net_c : COLOR_DGRAY, q) + 2;

    fb_str(2, y, "DNS:", lbl_c, COLOR_BG, 1);
    if (net.valid) draw_test_status(42, y, g_dns_state, g_dns_ms, NULL, false);
    y += 9;
    y += fb_ip(2, y, dns1_s, net.valid ? net_c : COLOR_DGRAY, q) + 2;

    // DNS secundari (petit, en gris) si n'hi ha i és diferent del primari
    if (net.valid && net.dns2[0] && strcmp(net.dns1, net.dns2) != 0)
        y += fb_ip(2, y, net.dns2, sep_c, FONT_IP_N - 1) + 2;

    // Internet (ping 8.8.8.8)
    fb_str(2, y, "Internet:", lbl_c, COLOR_BG, 1); y += 9;
    draw_test_status(2, y, g_ping_state, g_ping_ms, "Connectant...", true);
}

static void render_connected(void)    { render_info(false); }
static void render_disconnected(void) { render_info(true);  }

// ═══════════════════════════════════════════════════════════════
// render_screen — dispatcher per estat
// ═══════════════════════════════════════════════════════════════
static void render_screen(void) {
    if (!g_panel) return;
    // Espera que el DMA hagi acabat d'enviar el fotograma anterior
    xSemaphoreTake(g_flush_sem, pdMS_TO_TICKS(100));
    g_scroll_active = false;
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
// Task de display — 10 fps, o ~30 fps mentre hi ha text desplaçant-se
// S'activa immediatament quan canvia l'estat (notify).
// g_anim_frame compta períodes de 100 ms de temps real, de manera que
// les animacions van a la mateixa velocitat sigui quin sigui el fps.
// ═══════════════════════════════════════════════════════════════
static void display_task(void *arg) {
    while (1) {
        ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(g_scroll_active ? 33 : 100));
        g_anim_frame = (uint32_t)(esp_timer_get_time() / 100000);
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

    g_flush_sem = xSemaphoreCreateBinary();
    xSemaphoreGive(g_flush_sem);   // cap transferència pendent

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num       = LCD_PIN_DC,
        .cs_gpio_num       = LCD_PIN_CS,
        .pclk_hz           = LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits      = LCD_CMD_BITS,
        .lcd_param_bits    = LCD_PARAM_BITS,
        .spi_mode          = 0,
        .trans_queue_depth = 10,
        .on_color_trans_done = lcd_flush_done,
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
        // Boca nova: esborra TOTES les dades i resultats de la connexió anterior
        xSemaphoreTake(g_mutex, portMAX_DELAY);
        memset(&g_disc, 0, sizeof(g_disc));
        memset(&g_net,  0, sizeof(g_net));
        g_link_gen++;
        g_ping_state = PING_UNKNOWN;  g_ping_ms = 0;
        g_dns_state  = PING_UNKNOWN;  g_dns_ms  = 0;
        xSemaphoreGive(g_mutex);
        g_state = STATE_ACQUIRING;
        notify_display();

    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGI(TAG, "Ethernet DESCONNECTAT");
        // Mantenim l'últim resultat acabat dels tests, però descartem el que
        // estigui en curs (fallaria pel cable tret, no per la xarxa).
        g_link_gen++;
        if (g_ping_state == PING_TESTING) g_ping_state = PING_UNKNOWN;
        if (g_dns_state  == PING_TESTING) g_dns_state  = PING_UNKNOWN;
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
