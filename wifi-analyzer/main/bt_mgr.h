#pragma once

#include <cstddef>
#include <cstdint>

/* Bluetooth Low Energy (NimBLE) for home/diagnostic use, coexisting with Wi-Fi:
   - Scanner: observe nearby advertisers (name, address, RSSI, vendor, appearance,
     services), classify them and flag randomized (private) addresses.
   - Peripheral: advertise a Nordic UART Service so a phone can connect and exchange
     text both ways.
   - Broadcast: a non-connectable advertising airtime/RF test (authorized use only),
     with a benign payload - not pop-up/pairing spam.
   The ESP32-S3 has BLE only (no Bluetooth Classic). */

#define BT_MAX_DEVS 48
#define BT_RX_BUF 1024

typedef struct {
    uint8_t addr[6];     /* big-endian display order */
    uint8_t addr_type;   /* 0 public, 1 random */
    bool random_private; /* resolvable/non-resolvable private (randomized) address */
    int8_t rssi;
    bool connectable;
    char name[32];
    uint16_t company;    /* manufacturer company id, 0xFFFF if none */
    uint16_t appearance; /* 0 if none */
    uint16_t svc16[4];
    int n_svc16;
    uint8_t adv[62]; /* raw advertising + scan-response data */
    int adv_len;
    int64_t last_seen_us;
} bt_dev_t;

void bt_init(void);
bool bt_ready(void);

/* ---------------- scan (observer) ---------------- */
bool bt_scan_start(void);
void bt_scan_stop(void);
bool bt_scanning(void);
uint32_t bt_scan_gen(void); /* bumps when the device table changes */
int bt_scan_get(bt_dev_t *out, int max);
int bt_scan_count(void);

/* ---------------- peripheral (Nordic UART Service) ---------------- */
bool bt_peripheral_start(const char *name);
void bt_peripheral_stop(void);
bool bt_peripheral_running(void);
bool bt_connected(void);
const char *bt_peripheral_name(void);
/* Notifies `text` to the connected central over the NUS TX characteristic. */
void bt_peripheral_send(const char *text);
/* Console of text received from the central; returns bytes copied. */
int bt_rx_text(char *out, size_t max);
uint32_t bt_rx_gen(void);

/* ---------------- broadcast (RF airtime test) ---------------- */
bool bt_broadcast_start(void);
void bt_broadcast_stop(void);
bool bt_broadcast_running(void);
uint32_t bt_broadcast_count(void);

/* ---------------- advertisement spam (authorized testing only) ---------------- */
/* Rapidly cycles crafted BLE advertisements (random address each time) that make
   nearby phones/PCs pop a pairing/"device nearby" prompt. Many recent iOS/Android
   builds ignore the forgeries, so coverage depends on the target's OS version. */
typedef enum {
    BT_SPAM_APPLE,     /* Apple proximity pairing (iOS popups) */
    BT_SPAM_SWIFTPAIR, /* Microsoft Swift Pair (Windows) */
    BT_SPAM_FASTPAIR,  /* Google Fast Pair (Android) */
    BT_SPAM_ALL,       /* rotate through all three */
    BT_SPAM_MODES,
} bt_spam_mode_t;
extern const char *const BT_SPAM_NAMES[BT_SPAM_MODES];

bool bt_spam_start(int mode);
void bt_spam_stop(void);
bool bt_spam_running(void);
uint32_t bt_spam_count(void);
int bt_spam_mode(void);

/* ---------------- Bad BLE (DuckyScript over BLE HID, authorized testing only) ----
   Advertises as a Bluetooth Low Energy HID keyboard. When a host (phone/PC) pairs
   and subscribes to the input report, the stored DuckyScript payload is typed out.
   Supports: REM, STRING, DELAY, DEFAULTDELAY/DEFAULT_DELAY, ENTER/TAB/ESC/SPACE/
   BACKSPACE/DELETE, arrows, HOME/END/PAGEUP/PAGEDOWN, CAPSLOCK, F1-F12, and the
   GUI/WINDOWS/CTRL/ALT/SHIFT modifier combos (US keymap). Needs no extra hardware;
   whether a target accepts an unattended keyboard depends on its pairing policy. */
typedef enum {
    BADBLE_IDLE,
    BADBLE_ADVERTISING, /* waiting for a host to connect */
    BADBLE_CONNECTED,   /* connected, waiting for the host to subscribe */
    BADBLE_RUNNING,     /* typing the payload */
    BADBLE_DONE,        /* payload finished */
} badble_state_t;

typedef struct {
    bool active;
    int state; /* badble_state_t */
    bool notify_ready;
    uint32_t keys_sent;
    uint32_t total_keys;
    char adv_name[32];
} badble_status_t;

/* ducky = the DuckyScript text (copied, <=1023 bytes); adv_name = advertised
   keyboard name (nullptr -> "BLE Keyboard"). Returns false if BLE isn't ready or
   Bad BLE is already running. */
bool bt_badble_start(const char *ducky, const char *adv_name);
void bt_badble_stop(void);
bool bt_badble_running(void);
void bt_badble_status(badble_status_t *out);
const char *bt_badble_state_str(int state);

/* ---------------- helpers ---------------- */
const char *bt_company_name(uint16_t id);
const char *bt_appearance_name(uint16_t appearance);
/* Human device category from appearance + advertised services, e.g. "Phone". */
const char *bt_classify(const bt_dev_t *d);
