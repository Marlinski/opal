/*
 * opal_node: an OPAL node driven from a serial console (USB, 115200).
 * Same firmware for ESP32-S3 and ESP32-C6. Type `help` at the `opal>` prompt.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_chip_info.h"
#include "esp_console.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "nvs_flash.h"
#include "opal.h"
#include "opal_esp.h"
#include "host_api.h"

static char g_name[OPAL_NAME_LEN];

const char *api_name(void)
{
    return g_name;
}

static void addr_s(const opal_addr_t *a, char out[18])
{
    opal_addr_str(a, out);
}

static void print_bytes(const uint8_t *d, size_t len)
{
    bool text = true;
    for (size_t i = 0; i < len; i++)
        if (d[i] < 0x20 || d[i] > 0x7e) text = false;
    if (text) {
        printf("\"%.*s\"", (int)len, (const char *)d);
    } else {
        for (size_t i = 0; i < len; i++) printf("%02x", d[i]);
    }
}

/* ---- benchmark counters ---- */

static volatile bool g_quiet;
static volatile uint32_t g_ack_ok, g_ack_fail, g_rx_n, g_rx_bytes;

static inline long long now_us(void)
{
    return (long long)esp_timer_get_time();
}

/* ---- callbacks (run in the OPAL task) ---- */

static const char *EV[] = {"NEW", "UPDATED", "AWAY", "BACK", "LOST"};

static void on_nbr(void *ctx, const opal_nbr_info_t *n, opal_nbr_event_t ev)
{
    (void)ctx;
    api_note_nbr(n, ev);
    if (api_active()) {
        api_ev_nbr(n, ev);
        return;
    }
    char a[18];
    addr_s(&n->addr, a);
    printf("[nbr] %-7s #%d %s rssi %d  t=%" PRIu32 "ms", EV[ev], n->slot, a, n->rssi, esp_log_timestamp());
    if (n->contact_name) printf("  contact '%s'", n->contact_name);
    if (ev == OPAL_NBR_AWAY) printf("  -> ch %u for %" PRIu32 " ms", n->away_channel, n->away_remaining_ms);
    printf("\n");
}

static void on_rx(void *ctx, const opal_addr_t *src, const uint8_t *d, size_t len, int8_t rssi)
{
    (void)ctx;
    g_rx_n++;
    g_rx_bytes += len;
    if (g_quiet) return;
    if (api_active()) {
        api_ev_rx(src, d, len, rssi);
        return;
    }
    char a[18];
    addr_s(src, a);
    printf("[rx] t=%lldus %s (%d dBm, %u B): ", now_us(), a, rssi, (unsigned)len);
    print_bytes(d, len);
    printf("\n");
}

static void on_confirm(void *ctx, uint32_t h, bool ok)
{
    (void)ctx;
    if (ok)
        g_ack_ok++;
    else
        g_ack_fail++;
    if (g_quiet) return;
    if (api_active()) {
        api_ev_ack(h, ok);
        return;
    }
    printf("[ack] t=%lldus #%" PRIu32 " %s\n", now_us(), h, ok ? "delivered" : "NOT acknowledged");
}

static void on_group(void *ctx, const opal_addr_t *src, bool pub, const uint8_t *d, size_t len, int8_t rssi)
{
    (void)ctx;
    g_rx_n++;
    g_rx_bytes += len;
    if (g_quiet) return;
    if (api_active()) {
        api_ev_group(src, pub, d, len, rssi);
        return;
    }
    char a[18];
    addr_s(src, a);
    printf("[group] t=%lldus %s %s (%d dBm): ", now_us(), pub ? "public" : "keyed", a, rssi);
    print_bytes(d, len);
    printf("\n");
}

static void on_attr(void *ctx, const opal_addr_t *src, const opal_attr_t *at)
{
    (void)ctx;
    api_note_attr(src, at);
    if (api_active()) {
        api_ev_attr(src, at);
        return;
    }
    char a[18];
    addr_s(src, a);
    printf("[attr] t=%lldus %s type %u: ", now_us(), a, at->type);
    print_bytes(at->value, at->len);
    printf("\n");
}

static void on_chan(void *ctx, opal_chan_state_t st, uint8_t ch, const opal_addr_t *peer, uint32_t lease)
{
    (void)ctx;
    if (api_active()) {
        api_ev_chan(st, ch, peer, lease);
        return;
    }
    char a[18] = "-";
    if (peer) addr_s(peer, a);
    printf("[chan] t=%lldus ", now_us());
    if (st == OPAL_CHAN_RENDEZVOUS)
        printf("rendezvous with %s on channel %u, lease %" PRIu32 " ms\n", a, ch, lease);
    else
        printf("on the social channel %u\n", ch);
}

static void on_contact(void *ctx, int idx, const char *name, const opal_addr_t *from)
{
    (void)ctx;
    if (api_active()) {
        api_ev_contact(idx, name, from);
        return;
    }
    char a[18];
    addr_s(from, a);
    printf("[contact] #%d '%s' shared its recognition key (from %s)\n", idx, name, a);
}

/* ---- console ---- */

static int parse_dst(opal_t *o, const char *s, opal_addr_t *a)
{
    if (strchr(s, ':')) return opal_addr_parse(s, a);
    char *end;
    long slot = strtol(s, &end, 10);
    if (*end) return OPAL_ERR_ARG;
    return opal_neighbour_by_slot(o, (int)slot, a);
}

static size_t join(int argc, char **argv, int from, char *out, size_t cap)
{
    size_t n = 0;
    out[0] = 0;
    for (int i = from; i < argc; i++) n += snprintf(out + n, n < cap ? cap - n : 0, "%s%s", i > from ? " " : "", argv[i]);
    return n < cap ? n : cap - 1;
}

static int result(int r)
{
    if (r != OPAL_OK) printf("error: %s\n", opal_err_str(r));
    return r == OPAL_OK ? 0 : 1;
}

static int cmd_info(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    opal_t *o = opal_esp_lock();
    opal_addr_t a;
    uint8_t pub[32], ch;
    bool priv;
    uint32_t e;
    opal_self(o, &a, pub, &ch, &priv, &e);
    opal_esp_unlock();
    char s[18];
    addr_s(&a, s);
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    const esp_app_desc_t *app = esp_app_get_description();
    printf("chip     %s rev %d.%d\n", CONFIG_IDF_TARGET, ci.revision / 100, ci.revision % 100);
    printf("firmware %s  idf %s  cpu %dMHz\n", app->version, app->idf_ver, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    printf("address  %s\npublic   ", s);
    for (int i = 0; i < 32; i++) printf("%02x", pub[i]);
    printf("\nchannel  %u\nprivacy  %s", ch, priv ? "on" : "off");
    if (priv) printf(" (epoch %" PRIu32 ")", e);
    unsigned f = opal_features();
    printf("\nbuild    privacy=%d rendezvous=%d seen-filter=%d  rate=%s  txpower=%ddBm  imin=%d imax=%d k=%d delta=%d\n",
           !!(f & OPAL_FEAT_PRIVACY), !!(f & OPAL_FEAT_RENDEZVOUS), !!(f & OPAL_FEAT_SEEN_FILTER),
#if CONFIG_OPAL_PHY_RATE_1M
           "1M",
#elif CONFIG_OPAL_PHY_RATE_2M
           "2M",
#elif CONFIG_OPAL_PHY_RATE_12M
           "12M",
#elif CONFIG_OPAL_PHY_RATE_24M
           "24M",
#else
           "6M",
#endif
           CONFIG_OPAL_TX_POWER_DBM, CONFIG_OPAL_IMIN_MS, CONFIG_OPAL_IMAX_MS, CONFIG_OPAL_TRICKLE_K,
           CONFIG_OPAL_TRICKLE_DELTA);
    return 0;
}

static int cmd_nbrs(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    static opal_nbr_info_t t[OPAL_MAX_NEIGHBOURS];
    opal_t *o = opal_esp_lock();
    int n = opal_neighbours(o, t, OPAL_MAX_NEIGHBOURS);
    opal_esp_unlock();
    printf("%-4s %-17s %5s %8s %5s  %s\n", "slot", "address", "rssi", "heard", "attrv", "notes");
    for (int i = 0; i < n; i++) {
        char a[18];
        addr_s(&t[i].addr, a);
        printf("#%-3d %-17s %5d %6" PRIu32 "ms %5u ", t[i].slot, a, t[i].rssi, t[i].age_ms, t[i].attr_version);
        if (t[i].contact_name) printf(" contact '%s'", t[i].contact_name);
        if (t[i].away) printf(" away on ch %u (%" PRIu32 " ms left)", t[i].away_channel, t[i].away_remaining_ms);
        printf("\n");
    }
    if (!n) printf("(no neighbours)\n");
    return 0;
}

static int cmd_send(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: send <slot|addr> <text>\n");
        return 1;
    }
    char text[OPAL_MAX_PAYLOAD];
    size_t len = join(argc, argv, 2, text, sizeof text);
    opal_t *o = opal_esp_lock();
    opal_addr_t a;
    uint32_t h = 0;
    long long t = 0;
    int r = parse_dst(o, argv[1], &a);
    if (r == OPAL_OK) {
        t = now_us();
        r = opal_send(o, &a, (uint8_t *)text, len, &h);
    }
    opal_esp_unlock();
    if (r == OPAL_OK) printf("queued t=%lldus #%" PRIu32 "\n", t, h);
    return result(r);
}

static int cmd_bcast(int argc, char **argv)
{
    char text[OPAL_MAX_PAYLOAD];
    size_t len = join(argc, argv, 1, text, sizeof text);
    opal_t *o = opal_esp_lock();
    int r = opal_group_send(o, true, (uint8_t *)text, len);
    opal_esp_unlock();
    return result(r);
}

static int cmd_gkey(int argc, char **argv)
{
    uint8_t k[16];
    opal_t *o;
    if (argc == 2 && strcmp(argv[1], "off") == 0) {
        o = opal_esp_lock();
        opal_group_set_key(o, NULL);
        opal_esp_unlock();
        return 0;
    }
    if (argc != 2 || strlen(argv[1]) != 32) {
        printf("usage: gkey <32 hex digits> | off\n");
        return 1;
    }
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (sscanf(argv[1] + 2 * i, "%2x", &v) != 1) return 1;
        k[i] = (uint8_t)v;
    }
    o = opal_esp_lock();
    opal_group_set_key(o, k);
    opal_esp_unlock();
    return 0;
}

static int cmd_gsend(int argc, char **argv)
{
    char text[OPAL_MAX_PAYLOAD];
    size_t len = join(argc, argv, 1, text, sizeof text);
    opal_t *o = opal_esp_lock();
    int r = opal_group_send(o, false, (uint8_t *)text, len);
    opal_esp_unlock();
    return result(r);
}

static int cmd_attr(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: attr <type 0-255> [value]   (no value removes it)\n");
        return 1;
    }
    char text[OPAL_ATTR_MAX_LEN + 1];
    size_t len = join(argc, argv, 2, text, sizeof text);
    opal_t *o = opal_esp_lock();
    int r = opal_attr_publish(o, (uint8_t)atoi(argv[1]), (uint8_t *)text, len);
    opal_esp_unlock();
    return result(r);
}

static int cmd_rdv(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: rdv <slot|addr> [channel=11] [lease_s=10]\n");
        return 1;
    }
    uint8_t ch = argc > 2 ? (uint8_t)atoi(argv[2]) : 11;
    uint32_t lease = (argc > 3 ? (uint32_t)atoi(argv[3]) : 10) * 1000;
    opal_t *o = opal_esp_lock();
    opal_addr_t a;
    int r = parse_dst(o, argv[1], &a);
    if (r == OPAL_OK) r = opal_rendezvous(o, &a, ch, lease);
    opal_esp_unlock();
    return result(r);
}

static int cmd_rdvend(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    opal_t *o = opal_esp_lock();
    int r = opal_rendezvous_end(o);
    opal_esp_unlock();
    return result(r);
}

static int cmd_time(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: time <unix seconds>   (e.g. from a PC: date +%%s)\n");
        return 1;
    }
    opal_t *o = opal_esp_lock();
    int r = opal_set_time(o, strtoull(argv[1], NULL, 10));
    opal_esp_unlock();
    return result(r);
}

static int cmd_privacy(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || (strcmp(argv[1], "on") && strcmp(argv[1], "off"))) {
        printf("usage: privacy on|off [epoch_s, default 900]   (needs `time` first)\n");
        return 1;
    }
    opal_t *o = opal_esp_lock();
    int r = OPAL_OK;
    if (argc == 3) r = opal_set_epoch_length(o, (uint32_t)atoi(argv[2]));
    if (r == OPAL_OK) r = opal_privacy(o, strcmp(argv[1], "on") == 0);
    opal_esp_unlock();
    if (r == OPAL_OK) cmd_info(0, NULL);
    return result(r);
}

static int cmd_share(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: share <slot|addr>   (give that neighbour your recognition key)\n");
        return 1;
    }
    opal_t *o = opal_esp_lock();
    opal_addr_t a;
    int r = parse_dst(o, argv[1], &a);
    if (r == OPAL_OK) r = opal_contact_share(o, &a);
    opal_esp_unlock();
    return result(r);
}

static int cmd_contacts(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    char names[OPAL_MAX_CONTACTS][OPAL_NAME_LEN];
    opal_t *o = opal_esp_lock();
    int n = opal_contacts(o, names, OPAL_MAX_CONTACTS);
    opal_esp_unlock();
    for (int i = 0; i < n; i++) printf("#%d '%s'\n", i, names[i]);
    if (!n) printf("(no contacts)\n");
    return 0;
}

static int cmd_discovery(int argc, char **argv)
{
    if (argc != 5) {
        printf("usage: discovery <imin_ms> <imax_ms> <k> <delta>\n");
        return 1;
    }
    opal_t *o = opal_esp_lock();
    int r = opal_set_discovery(o, atoi(argv[1]), atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
    opal_esp_unlock();
    return result(r);
}

static int cmd_stats(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    opal_stats_t s;
    opal_t *o = opal_esp_lock();
    opal_get_stats(o, &s);
    opal_esp_unlock();
    printf("tx  beacon %" PRIu32 "  data %" PRIu32 "  group %" PRIu32 "  failed %" PRIu32 "  suppressed %" PRIu32 "\n",
           s.tx_beacon, s.tx_data, s.tx_group, s.tx_fail, s.suppressed);
    printf("rx  beacon %" PRIu32 "  data %" PRIu32 "  group %" PRIu32 "\n", s.rx_beacon, s.rx_data, s.rx_group);
    printf("rx  dropped: malformed %" PRIu32 "  auth %" PRIu32 "  replay %" PRIu32 "  no key %" PRIu32
           "  not OPAL %" PRIu32 "\n",
           s.rx_bad, s.rx_auth_fail, s.rx_replay, s.rx_unknown, s.rx_foreign);
    printf("tx  bytes %" PRIu32 "   identity rotations %" PRIu32 "\n", s.tx_bytes, s.rotations);
    return 0;
}

static int cmd_selftest(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    opal_esp_lock(); /* keep the OPAL task off the crypto engine while timing nothing in particular */
    int f = opal_selftest();
    opal_esp_unlock();
    printf("%d failure(s)\n", f);
    return f ? 1 : 0;
}

#if CONFIG_OPAL_NODE_BENCH
/* flood <slot|addr> <count> <size>: send as fast as the radio queue takes them, wait for every confirm */
static int cmd_flood(int argc, char **argv)
{
    if (argc != 4) {
        printf("usage: flood <slot|addr> <count> <payload bytes>\n");
        return 1;
    }
    int count = atoi(argv[2]), size = atoi(argv[3]);
    if (count < 1 || size < 1 || size > OPAL_MAX_PAYLOAD) return 1;
    static uint8_t payload[OPAL_MAX_PAYLOAD];
    for (int i = 0; i < size; i++) payload[i] = (uint8_t)('a' + i % 26);
    opal_addr_t a;
    opal_t *o = opal_esp_lock();
    int r = parse_dst(o, argv[1], &a);
    opal_esp_unlock();
    if (r != OPAL_OK) return result(r);
    bool was_quiet = g_quiet;
    g_quiet = true;
    uint32_t ok0 = g_ack_ok, fail0 = g_ack_fail;
    long long t0 = now_us();
    int sent = 0, errs = 0;
    while (sent < count) {
        o = opal_esp_lock();
        r = opal_send(o, &a, payload, size, NULL);
        opal_esp_unlock();
        if (r == OPAL_OK)
            sent++;
        else if (r == OPAL_ERR_RADIO)
            vTaskDelay(1); /* radio queue full */
        else {
            errs++;
            break;
        }
    }
    while ((int)(g_ack_ok - ok0 + g_ack_fail - fail0) < sent && now_us() - t0 < 10000000) vTaskDelay(1);
    long long dt = now_us() - t0;
    uint32_t ok = g_ack_ok - ok0, fail = g_ack_fail - fail0;
    g_quiet = was_quiet;
    printf("flood count=%d size=%d sent=%d acked=%" PRIu32 " failed=%" PRIu32 " time_us=%lld goodput_kbps=%.1f\n", count,
           size, sent, ok, fail, dt, dt > 0 ? ok * size * 8.0 * 1000.0 / dt : 0.0);
    return errs ? 1 : 0;
}

static int cmd_quiet(int argc, char **argv)
{
    if (argc != 2) {
        printf("usage: quiet on|off   (stop printing received frames and ACKs; they are still counted)\n");
        return 1;
    }
    g_quiet = strcmp(argv[1], "on") == 0;
    return 0;
}

static int cmd_rxcount(int argc, char **argv)
{
    printf("rxcount frames=%" PRIu32 " bytes=%" PRIu32 "\n", g_rx_n, g_rx_bytes);
    if (argc == 2 && strcmp(argv[1], "reset") == 0) g_rx_n = g_rx_bytes = 0;
    return 0;
}
#endif

static int cmd_name(int argc, char **argv)
{
    if (argc != 2 || strlen(argv[1]) >= OPAL_NAME_LEN) {
        printf("usage: name <up to 15 chars>   (applies after `restart`)\n");
        return 1;
    }
    opal_esp_store("nm", argv[1], strlen(argv[1]) + 1);
    printf("name saved; `restart` to apply\n");
    return 0;
}

static int cmd_restart(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    esp_restart();
    return 0;
}

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
/* Console over USB-Serial-JTAG without linenoise. linenoise reads and echoes one character at a time,
 * about 77 us each: a 1200-byte `j send` (2400 hex characters) took 185 ms before OPAL saw it. This task
 * reads in blocks. Machine lines (`j ...`) are not echoed and get no prompt; typed lines keep echo,
 * backspace and the `opal>` prompt. */
#define CON_LINE 3200

static void con_out(const char *s, size_t n)
{
    fwrite(s, 1, n, stdout);
}

static void console_task(void *arg)
{
    (void)arg;
    static char line[CON_LINE];
    static uint8_t buf[512];
    size_t len = 0;
    bool machine = false, held_j = false, overflow = false;
    con_out("opal> ", 6);
    fflush(stdout);
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof buf, portMAX_DELAY);
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\r' || c == '\n') {
                if (held_j) con_out("j", 1);
                if (!machine && (len || held_j)) con_out("\n", 1);
                if (len && !overflow) {
                    line[len] = 0;
                    int ret = 0;
                    esp_err_t e = esp_console_run(line, &ret);
                    if (e == ESP_ERR_NOT_FOUND) printf("unknown command; type help\n");
                    else if (e == ESP_ERR_INVALID_ARG) { /* empty */ }
                } else if (overflow) {
                    printf("line too long (max %d)\n", CON_LINE - 1);
                }
                if (!machine && (len || c == '\r')) con_out("opal> ", 6);
                len = 0;
                machine = held_j = overflow = false;
                fflush(stdout);
                continue;
            }
            if (c == 0x08 || c == 0x7f) { /* backspace, typed lines only */
                if (held_j) {
                    held_j = false;
                    len = 0;
                } else if (len && !machine) {
                    len--;
                    con_out("\b \b", 3);
                }
                continue;
            }
            if ((unsigned char)c < 0x20) continue;
            if (len + 1 >= CON_LINE) {
                overflow = true;
                continue;
            }
            line[len++] = c;
            if (machine) continue;
            if (len == 1 && c == 'j') {
                held_j = true; /* wait for the next character to tell `j <id>` from a typed word */
                continue;
            }
            if (held_j) {
                held_j = false;
                if (c == ' ') {
                    machine = true;
                    continue;
                }
                con_out("j", 1);
            }
            con_out(&c, 1);
        }
        if (!machine) fflush(stdout);
    }
}
#endif

static void reg(const char *name, const char *help, esp_console_cmd_func_t fn)
{
    esp_console_cmd_t c = {.command = name, .help = help, .func = fn};
    ESP_ERROR_CHECK(esp_console_cmd_register(&c));
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    opal_config_t cfg;
    opal_default_config(&cfg);
    /* name given to contacts: saved with `name`, else derived from the factory MAC */
    nvs_handle_t h;
    size_t n = sizeof cfg.name;
    if (nvs_open("opal", NVS_READONLY, &h) != ESP_OK || nvs_get_blob(h, "nm", cfg.name, &n) != ESP_OK) {
        uint8_t m[6];
        esp_efuse_mac_get_default(m);
        snprintf(cfg.name, sizeof cfg.name, "%s-%02x%02x", CONFIG_IDF_TARGET + 5, m[4], m[5]);
    }
    cfg.name[OPAL_NAME_LEN - 1] = 0;
    memcpy(g_name, cfg.name, sizeof g_name);
    static const opal_callbacks_t cb = {NULL, on_nbr, on_rx, on_confirm, on_group, on_attr, on_chan, on_contact};
    ESP_ERROR_CHECK(opal_esp_start(&cfg, &cb));
    printf("name '%s'\n", cfg.name);

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "opal>";
    rc.task_stack_size = 8192;
    rc.max_cmdline_length = 3072; /* `j send` carries up to 1440 bytes in hex */
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    (void)repl;
    (void)rc;
    /* 4 KB buffers: with the default 256 B the receive interrupt drops most of a long `j send` line */
    usb_serial_jtag_driver_config_t ujc = {.rx_buffer_size = 4096, .tx_buffer_size = 4096};
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&ujc));
    usb_serial_jtag_vfs_use_driver();
    esp_console_config_t cc = ESP_CONSOLE_CONFIG_DEFAULT();
    cc.max_cmdline_length = CON_LINE;
    cc.max_cmdline_args = 8;
    ESP_ERROR_CHECK(esp_console_init(&cc));
#elif CONFIG_ESP_CONSOLE_USB_CDC
    esp_console_dev_usb_cdc_config_t hw = ESP_CONSOLE_DEV_CDC_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_usb_cdc(&hw, &rc, &repl));
#else
    esp_console_dev_uart_config_t hw = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&hw, &rc, &repl));
#endif
    esp_console_register_help_command();
    reg("info", "This node: address, key, channel, privacy", cmd_info);
    reg("nbrs", "Neighbour table", cmd_nbrs);
    reg("send", "send <slot|addr> <text>: encrypted unicast", cmd_send);
    reg("bcast", "bcast <text>: public group frame to every neighbour", cmd_bcast);
    reg("gkey", "gkey <32 hex>|off: set the group key", cmd_gkey);
    reg("gsend", "gsend <text>: group frame under the group key", cmd_gsend);
    reg("attr", "attr <type> [value]: publish an attribute in the beacons", cmd_attr);
    reg("rdv", "rdv <slot|addr> [channel] [lease_s]: move a peer and this node to another channel", cmd_rdv);
    reg("rdvend", "End the current rendezvous", cmd_rdvend);
    reg("time", "time <unix s>: set the clock (privacy epochs)", cmd_time);
    reg("privacy", "privacy on|off [epoch_s]: rotating identities", cmd_privacy);
    reg("share", "share <slot|addr>: give a neighbour your recognition key", cmd_share);
    reg("contacts", "List recognised contacts", cmd_contacts);
    reg("discovery", "discovery <imin> <imax> <k> <delta>: Trickle parameters", cmd_discovery);
    reg("stats", "Counters", cmd_stats);
    reg("selftest", "Crypto known-answer tests", cmd_selftest);
    reg("name", "name <name>: name given to contacts", cmd_name);
#if CONFIG_OPAL_NODE_BENCH
    reg("flood", "flood <slot|addr> <count> <size>: throughput test", cmd_flood);
    reg("quiet", "quiet on|off: stop printing received frames", cmd_quiet);
    reg("rxcount", "rxcount [reset]: frames and bytes received", cmd_rxcount);
#endif
    reg("restart", "Reboot", cmd_restart);
    reg("j", "j <id> <op> [args]: machine interface with JSON replies (host_api.c)", api_cmd);
    cmd_info(0, NULL);
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    fflush(stdout);
    xTaskCreate(console_task, "console", 8192, NULL, 5, NULL);
#else
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
#endif
}
