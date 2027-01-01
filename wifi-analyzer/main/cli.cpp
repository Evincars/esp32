#include "cli.h"

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <type_traits>

#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include <algorithm>

#include "esp_heap_caps.h"
#include "flashfs.h"
#include "fsops.h"
#include "ftp_server.h"
#include "netping.h"
#include "oui.h"
#include "portscan.h"
#include "procs.h"
#include "sdcard.h"
#include "sniffer.h"
#include "ssh_server.h"
#include "sysmon.h"
#include "tvcast.h"
#include "web_server.h"
#include "wg_vpn.h"
#include "wifi_mgr.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_attr.h"

/* ---------------- output helpers ---------------- */

typedef void (*cli_out_fn)(const char *text, void *ctx);

static const cli_io_t *s_io;  /* the console the current command talks to */
static volatile bool s_lost;  /* the client went away in the middle of a command */

static bool interactive(void) { return !s_io->read; }
static void owrite(const char *d, size_t n) { s_io->write(d, n, false, s_io->ctx); }

/* Text is written with CRLF; outside of a terminal only the LF is kept. */
static void put_text(const char *t, bool err)
{
    if (interactive()) {
        s_io->write(t, strlen(t), err, s_io->ctx);
        return;
    }
    while (*t) {
        size_t n = strcspn(t, "\r");
        if (n) s_io->write(t, n, err, s_io->ctx);
        t += n;
        if (*t) t++;
    }
}
static void tout(const char *t) { put_text(t, false); }
static void eout(const char *t) { put_text(t, true); }
static void tout_ctx(const char *t, void *) { put_text(t, false); }
#define OUT tout_ctx, nullptr

static void of(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void of(const char *fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    tout(buf);
}
static void ef(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ef(const char *fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    eout(buf);
}

static void pf(cli_out_fn out, void *ctx, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void pf(cli_out_fn out, void *ctx, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out(buf, ctx);
}

static void ip_str(uint32_t ip, char *buf, size_t n)
{
    esp_ip4_addr_t a = {ip};
    snprintf(buf, n, IPSTR, IP2STR(&a));
}

/* ---------------- discovered-TV cache (shared across tv commands) ---------------- */

static tv_device_t s_tv[TV_MAX_DEVICES];
static int s_tv_count;

/* ---------------- commands ---------------- */

static void cmd_sys(cli_out_fn out, void *ctx)
{
    sysmon_t s;
    sysmon_get(&s);
    pf(out, ctx, "CPU   core0 %d%%  core1 %d%%  @ %lu MHz\r\n", (int)s.cpu[0], (int)s.cpu[1],
       (unsigned long)s.cpu_freq_mhz);
    pf(out, ctx, "RAM   internal free %lu KB / %lu KB   PSRAM free %lu KB / %lu KB\r\n",
       (unsigned long)(s.heap_free >> 10), (unsigned long)(s.heap_total >> 10), (unsigned long)(s.psram_free >> 10),
       (unsigned long)(s.psram_total >> 10));
    if (s.temp_ok) pf(out, ctx, "Temp  %d.%d C\r\n", (int)s.temp_c, (int)(s.temp_c * 10) % 10);
    pf(out, ctx, "Up    %lu s   tasks %d\r\n", (unsigned long)s.uptime_s, s.tasks);
}

static void cmd_net(cli_out_fn out, void *ctx)
{
    wifi_conn_info_t info;
    if (!wifi_mgr_conn_info(&info)) {
        out("Not connected to Wi-Fi.\r\n", ctx);
        return;
    }
    char ip[16], gw[16];
    ip_str(info.ip.ip.addr, ip, sizeof(ip));
    ip_str(info.ip.gw.addr, gw, sizeof(gw));
    pf(out, ctx, "SSID  %s   RSSI %d dBm   ch %d\r\n", info.ssid, info.rssi, info.channel);
    pf(out, ctx, "IP    %s   GW %s   host %s\r\n", ip, gw, info.hostname);
}

static void cmd_scan(cli_out_fn out, void *ctx)
{
    out("Scanning...\r\n", ctx);
    uint32_t gen = wifi_mgr_scan_gen();
    wifi_mgr_scan_start();
    for (int i = 0; i < 80 && (wifi_mgr_scanning() || wifi_mgr_scan_gen() == gen); i++)
        vTaskDelay(pdMS_TO_TICKS(100));

    static EXT_RAM_BSS_ATTR wifi_ap_record_t aps[32];
    int n = wifi_mgr_get_aps(aps, 32);
    pf(out, ctx, "%d access points:\r\n", n);
    for (int i = 0; i < n; i++) {
        pf(out, ctx, "  %-28.28s %02x:%02x:%02x:%02x:%02x:%02x  ch%-3d %4d dBm  %s\r\n",
           aps[i].ssid[0] ? (char *)aps[i].ssid : "(hidden)", aps[i].bssid[0], aps[i].bssid[1], aps[i].bssid[2],
           aps[i].bssid[3], aps[i].bssid[4], aps[i].bssid[5], aps[i].primary, aps[i].rssi,
           wifi_auth_str(aps[i].authmode));
    }
}

static void cmd_hosts(cli_out_fn out, void *ctx)
{
    if (wifi_mgr_state() != WIFI_ST_CONNECTED) {
        out("Not connected to Wi-Fi.\r\n", ctx);
        return;
    }
    out("Discovering LAN hosts", ctx);
    wifi_mgr_lan_scan_start();
    int pct = 0;
    for (int i = 0; i < 120 && wifi_mgr_lan_scanning(&pct); i++) {
        if (i % 5 == 0) out(".", ctx);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    out("\r\n", ctx);

    static EXT_RAM_BSS_ATTR lan_host_t hosts[LAN_MAX_HOSTS];
    int n = wifi_mgr_lan_hosts(hosts, LAN_MAX_HOSTS);
    pf(out, ctx, "%d host(s):\r\n", n);
    for (int i = 0; i < n; i++) {
        char ip[16];
        ip_str(hosts[i].ip, ip, sizeof(ip));
        const char *vendor = oui_vendor(hosts[i].mac);
        pf(out, ctx, "  %-15s %02x:%02x:%02x:%02x:%02x:%02x %s%s\r\n", ip, hosts[i].mac[0], hosts[i].mac[1],
           hosts[i].mac[2], hosts[i].mac[3], hosts[i].mac[4], hosts[i].mac[5],
           hosts[i].is_self ? "(this board) " : hosts[i].is_gateway ? "(gateway) " : "", vendor ? vendor : "");
    }
}

static void cmd_ports(cli_out_fn out, void *ctx, const char *ipstr, bool full)
{
    ip4_addr_t a;
    if (!ip4addr_aton(ipstr, &a) || a.addr == 0) {
        out("usage: ports <ip> [full]\r\n", ctx);
        return;
    }
    uint32_t ip = a.addr;
    if (!portscan_start(&ip, 1, full ? PS_PROFILE_1024 : PS_PROFILE_TOP)) {
        out("Could not start scan (busy or offline).\r\n", ctx);
        return;
    }
    pf(out, ctx, "Scanning %s (%s)...\r\n", ipstr, full ? "1-1024" : "top ports");
    ps_status_t st;
    for (int i = 0; i < 600; i++) {
        portscan_status(&st);
        if (!st.running) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    static EXT_RAM_BSS_ATTR ps_open_t open[PS_MAX_OPEN];
    int no = portscan_results(open, PS_MAX_OPEN);
    int shown = 0;
    for (int i = 0; i < no; i++) {
        if (open[i].ip != ip) continue;
        const char *svc = portscan_service(open[i].port);
        pf(out, ctx, "  %5u/tcp  open  %-14s %s\r\n", open[i].port, svc[0] ? svc : "?", open[i].banner);
        shown++;
    }
    pf(out, ctx, "%d open port(s).\r\n", shown);
}

static void cmd_tv_discover(cli_out_fn out, void *ctx)
{
    out("Searching for DIAL devices (SSDP)...\r\n", ctx);
    s_tv_count = tvcast_discover(s_tv, TV_MAX_DEVICES, 3000);
    if (!s_tv_count) {
        out("No DIAL devices found. (Is the TV on and on this network?)\r\n", ctx);
        return;
    }
    for (int i = 0; i < s_tv_count; i++) {
        char ip[16];
        ip_str(s_tv[i].ip, ip, sizeof(ip));
        pf(out, ctx, "  [%d] %-24.24s %s:%u\r\n", i, s_tv[i].name, ip, s_tv[i].port);
    }
    out("Use:  tv <n> youtube [videoId]   |   tv <n> app <Name>\r\n", ctx);
}

static void cmd_tv(cli_out_fn out, void *ctx, int argc, char **argv)
{
    if (argc < 2) {
        cmd_tv_discover(out, ctx);
        return;
    }
    int n = atoi(argv[1]);
    if (n < 0 || n >= s_tv_count) {
        out("No such device. Run 'tv' to list them first.\r\n", ctx);
        return;
    }
    const tv_device_t *d = &s_tv[n];
    const char *verb = argc >= 3 ? argv[2] : "status";

    int st;
    if (strcmp(verb, "youtube") == 0) {
        st = tvcast_youtube(d, argc >= 4 ? argv[3] : "");
        pf(out, ctx, "YouTube launch -> HTTP %d%s\r\n", st, argc >= 4 ? " (playing video)" : "");
    } else if (strcmp(verb, "app") == 0 && argc >= 4) {
        st = tvcast_launch(d, argv[3], nullptr);
        pf(out, ctx, "launch %s -> HTTP %d\r\n", argv[3], st);
    } else if (strcmp(verb, "stop") == 0 && argc >= 4) {
        st = tvcast_stop(d, argv[3]);
        pf(out, ctx, "stop %s -> HTTP %d\r\n", argv[3], st);
    } else {
        char state[24];
        st = tvcast_app_state(d, "YouTube", state, sizeof(state));
        pf(out, ctx, "%s: YouTube is %s (HTTP %d)\r\n", d->name, state[0] ? state : "unknown", st);
    }
}

/* ---------------- processes ---------------- */

static void cmd_ps(cli_out_fn out, void *ctx)
{
    proc_t *ps = (proc_t *)heap_caps_malloc(sizeof(proc_t) * PROC_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ps) ps = (proc_t *)malloc(sizeof(proc_t) * PROC_MAX);
    if (!ps) return;
    int n = procs_list(ps, PROC_MAX, nullptr);
    std::sort(ps, ps + n, [](const proc_t &a, const proc_t &b) {
        if (a.idle != b.idle) return !a.idle;
        return a.cpu > b.cpu;
    });
    sysmon_t s;
    sysmon_get(&s);
    pf(out, ctx, "%d tasks   core0 %.0f%%   core1 %.0f%%   (CPU%% = share of one core)\r\n", n, s.cpu[0], s.cpu[1]);
    out("  PID NAME             %CPU C PRI  STACK STAT      TIME\r\n", ctx);
    for (int i = 0; i < n; i++) {
        const proc_t &p = ps[i];
        uint64_t sec = p.runtime_us / 1000000;
        pf(out, ctx, "%5lu %-16s %3u.%u %c %3u %6lu %c%c %3lu:%02lu:%02lu\r\n", (unsigned long)p.id, p.name, p.cpu / 10,
           p.cpu % 10, p.core < 0 ? '*' : '0' + p.core, p.prio, (unsigned long)p.stack_free, procs_state_letter(&p),
           p.system ? 's' : ' ', (unsigned long)(sec / 3600), (unsigned long)(sec / 60 % 60), (unsigned long)(sec % 60));
    }
    out("STAT: R runnable  S sleeping  T stopped  Z exiting   s = protected system task\r\n", ctx);
    free(ps);
}

static void cmd_kill(cli_out_fn out, void *ctx, int argc, char **argv)
{
    proc_op_t op = PROC_OP_KILL;
    int a = 1;
    if (argc >= 2 && argv[1][0] == '-') {
        const char *sig = argv[1] + 1;
        if (strcasecmp(sig, "STOP") == 0 || strcmp(sig, "19") == 0) op = PROC_OP_STOP;
        else if (strcasecmp(sig, "CONT") == 0 || strcmp(sig, "18") == 0) op = PROC_OP_CONT;
        else if (strcasecmp(sig, "KILL") == 0 || strcmp(sig, "9") == 0 || strcasecmp(sig, "TERM") == 0 ||
                 strcmp(sig, "15") == 0) op = PROC_OP_KILL;
        else {
            pf(out, ctx, "kill: unknown signal %s (use -STOP, -CONT or -9)\r\n", argv[1]);
            return;
        }
        a = 2;
    }
    if (a >= argc) {
        out("usage: kill [-STOP|-CONT|-9] <pid>   (PIDs from 'ps')\r\n", ctx);
        return;
    }
    uint32_t id = strtoul(argv[a], nullptr, 10);
    const char *err = procs_signal(id, op);
    if (err) pf(out, ctx, "kill: %lu: %s\r\n", (unsigned long)id, err);
    else pf(out, ctx, "%lu %s\r\n", (unsigned long)id, op == PROC_OP_STOP ? "stopped" : op == PROC_OP_CONT ? "continued" : "killed");
}

static void cmd_ping(cli_out_fn out, void *ctx, const char *host, int count)
{
    const char *err = netping_start(host, std::clamp(count, 1, 100));
    if (err) {
        pf(out, ctx, "ping: %s\r\n", err);
        return;
    }
    netping_status_t *st = (netping_status_t *)malloc(sizeof(netping_status_t));
    if (!st) return;
    uint32_t shown = 0;
    for (int guard = 0; guard < 1200; guard++) { /* <= 2 min */
        vTaskDelay(pdMS_TO_TICKS(100));
        netping_status(st);
        /* print lines written since last time (the log keeps the newest NETPING_LOG) */
        uint32_t fresh = std::min<uint32_t>(st->total_lines - shown, st->nlines);
        for (int i = st->nlines - (int)fresh; i < st->nlines; i++) pf(out, ctx, "%s\r\n", st->lines[i]);
        shown = st->total_lines;
        if (!st->running && !st->resolving) break;
    }
    free(st);
}

/* ---------------- flash-safe helper task ---------------- */

/* The SSH task has its stack in PSRAM, which is unreachable while the internal
   flash is being read or written. Anything that ends in a flash (or NVS) access
   therefore runs here: a task with an internal stack that lives for one command.
   run() blocks, so what the lambda captures by reference stays valid. */
class IntWorker {
public:
    explicit IntWorker(uint32_t stack = 6144)
    {
        if (!s_go) s_go = xSemaphoreCreateBinary();
        if (!s_done) s_done = xSemaphoreCreateBinary();
        ok_ = s_go && s_done && xTaskCreate(task, "cli-io", stack, nullptr, 4, nullptr) == pdPASS;
        if (!ok_) eout("not enough internal RAM - stop another feature first\r\n");
    }
    ~IntWorker()
    {
        if (!ok_) return;
        s_fn = nullptr;
        xSemaphoreGive(s_go);
        xSemaphoreTake(s_done, portMAX_DELAY);
    }
    IntWorker(const IntWorker &) = delete;
    IntWorker &operator=(const IntWorker &) = delete;
    explicit operator bool() const { return ok_; }

    template <class F> void run(F &&fn)
    {
        using T = std::remove_reference_t<F>;
        s_arg = (void *)&fn;
        s_fn = [](void *a) { (*(T *)a)(); };
        xSemaphoreGive(s_go);
        xSemaphoreTake(s_done, portMAX_DELAY);
    }

private:
    static void task(void *)
    {
        for (;;) {
            xSemaphoreTake(s_go, portMAX_DELAY);
            void (*fn)(void *) = s_fn;
            if (fn) fn(s_arg);
            xSemaphoreGive(s_done);
            if (!fn) break;
        }
        vTaskDelete(nullptr);
    }
    static SemaphoreHandle_t s_go, s_done; /* created once: there is one console */
    static void (*s_fn)(void *);
    static void *s_arg;
    bool ok_;
};
SemaphoreHandle_t IntWorker::s_go, IntWorker::s_done;
void (*IntWorker::s_fn)(void *);
void *IntWorker::s_arg;

/* Text collected on the helper task and printed afterwards by the SSH task (the
   only one allowed to talk to wolfSSH). */
struct Text {
    char *p = nullptr;
    size_t n = 0, cap = 0;
    ~Text() { free(p); }
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        char line[400];
        va_list ap;
        va_start(ap, fmt);
        int l = vsnprintf(line, sizeof(line), fmt, ap);
        va_end(ap);
        if (l <= 0) return;
        l = std::min<int>(l, sizeof(line) - 1);
        if (n + l + 1 > cap) {
            size_t want = std::max<size_t>(cap * 2, n + l + 2048);
            char *q = (char *)heap_caps_realloc(p, want, MALLOC_CAP_SPIRAM);
            if (!q) return;
            p = q;
            cap = want;
        }
        memcpy(p + n, line, l + 1);
        n += l;
    }
};

/* Runs fn(Text &) -> exit status on the helper task and prints what it wrote. */
template <class F> static int buffered(F &&fn, uint32_t stack = 6144)
{
    Text t;
    int rc = 1;
    {
        IntWorker w(stack);
        if (!w) return 1;
        w.run([&] { rc = fn(t); });
    }
    if (t.p) (rc ? eout : tout)(t.p);
    return rc;
}

/* ---------------- files on both drives ---------------- */

/* The console shows one tree: "/" holds the two drives, /flash and /sdcard, the
   same paths the firmware uses. */
static char s_cwd[256] = "/";

typedef enum { V_NONE, V_ROOT, V_FLASH, V_SD } vol_t;

static vol_t vol_of(const char *path)
{
    if (!strcmp(path, "/")) return V_ROOT;
    auto under = [&](const char *m) {
        size_t l = strlen(m);
        return !strncmp(path, m, l) && (!path[l] || path[l] == '/');
    };
    return under(FLASHFS_MOUNT) ? V_FLASH : under(SDCARD_MOUNT) ? V_SD : V_NONE;
}

static bool is_drive(const char *path)
{
    return !strcmp(path, "/") || !strcmp(path, FLASHFS_MOUNT) || !strcmp(path, SDCARD_MOUNT);
}

/* Absolute, normalized path of a user argument (relative to the working dir). */
static bool abs_path(const char *arg, char *out, size_t cap)
{
    char tmp[600];
    if (arg[0] == '/') strlcpy(tmp, arg, sizeof(tmp));
    else snprintf(tmp, sizeof(tmp), "%s/%s", s_cwd, arg);
    size_t n = 0;
    out[0] = 0;
    for (char *save = nullptr, *s = strtok_r(tmp, "/", &save); s; s = strtok_r(nullptr, "/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) {
            char *sl = strrchr(out, '/');
            if (sl) *sl = 0;
            n = strlen(out);
            continue;
        }
        size_t l = strlen(s);
        if (n + l + 2 > cap) return false;
        out[n++] = '/';
        memcpy(out + n, s, l + 1);
        n += l;
    }
    if (!n) strlcpy(out, "/", cap);
    return true;
}

/* Resolves the argument and checks that its drive is there. Prints the reason. */
static bool resolve(const char *cmd, const char *arg, char *out, size_t cap)
{
    if (!abs_path(arg, out, cap)) {
        ef("%s: path too long\r\n", cmd);
        return false;
    }
    switch (vol_of(out)) {
    case V_ROOT: return true;
    case V_FLASH:
        if (flashfs_mounted()) return true;
        ef("%s: the internal flash is not mounted\r\n", cmd);
        return false;
    case V_SD: {
        sd_status_t sd;
        sdcard_status(&sd);
        if (sd.mounted) return true;
        if (sd.state == SD_ST_UNKNOWN) sdcard_probe_async();
        ef("%s: no SD card mounted%s\r\n", cmd, sd.state == SD_ST_UNKNOWN ? " yet - probing it, try again in a moment" : "");
        return false;
    }
    default:
        ef("%s: %s: no such path (the drives are /flash and /sdcard)\r\n", cmd, arg);
        return false;
    }
}

/* Like resolve(), for something that is about to be changed: never a drive itself. */
static bool resolve_w(const char *cmd, const char *arg, char *out, size_t cap)
{
    if (!resolve(cmd, arg, out, cap)) return false;
    if (!is_drive(out)) return true;
    ef("%s: %s is a drive, give a path inside it\r\n", cmd, out);
    return false;
}

static int usage(const char *name)
{
    int n;
    const cli_cmd_t *c = cli_commands(&n);
    for (int i = 0; i < n; i++)
        if (!strcmp(c[i].name, name)) ef("usage: %s %s\r\n", name, c[i].args);
    return 2;
}

/* One open file driven from the SSH task: every call hops to the helper. Card
   traffic takes the shared card lock and DMA buffer, like the web and FTP do. */
class FileIO {
public:
    ~FileIO() { close(); }
    bool open(const char *cmd, const char *path, const char *mode)
    {
        if (!w_) return false;
        int err = 0;
        w_.run([&] {
            sd_ = vol_of(path) == V_SD;
            if (sd_ && !sdcard_io_lock(8000)) {
                sd_ = false;
                err = EBUSY;
                return;
            }
            struct stat st;
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) err = EISDIR;
            else if (!(f_ = fopen(path, mode))) err = errno ? errno : EIO;
            if (!f_ && sd_) {
                sdcard_io_unlock();
                sd_ = false;
            }
        });
        if (f_) return true;
        ef("%s: %s: %s\r\n", cmd, path, err == EBUSY ? "the card is busy with another transfer" : strerror(err));
        return false;
    }
    size_t read(uint8_t *buf, size_t n)
    {
        size_t r = 0;
        w_.run([&] {
            size_t cap = 0;
            void *dma = sd_ ? sdcard_io_buf(&cap) : nullptr;
            r = fread(dma ? dma : buf, 1, dma ? std::min(n, cap) : n, f_);
            if (dma) memcpy(buf, dma, r);
        });
        return r;
    }
    bool write(const uint8_t *buf, size_t n) /* n <= SDCARD_IO_BUF */
    {
        bool ok = false;
        w_.run([&] {
            void *dma = sd_ ? sdcard_io_buf(nullptr) : nullptr;
            if (dma) memcpy(dma, buf, n);
            ok = fwrite(dma ? dma : buf, 1, n, f_) == n;
        });
        return ok;
    }
    bool close(const char *remove_path = nullptr)
    {
        if (!f_) return true;
        bool ok = false;
        w_.run([&] {
            ok = fclose(f_) == 0;
            if (remove_path) unlink(remove_path);
            if (sd_) sdcard_io_unlock();
        });
        f_ = nullptr;
        return ok;
    }

private:
    IntWorker w_;
    FILE *f_ = nullptr;
    bool sd_ = false;
};

#define IO_CHUNK 4096
static EXT_RAM_BSS_ATTR uint8_t s_chunk[IO_CHUNK];

static void ls_line(Text &t, const struct stat &st, const char *name)
{
    bool dir = S_ISDIR(st.st_mode);
    char when[20] = "-";
    struct tm tm;
    if (st.st_mtime > 1000000000 && localtime_r(&st.st_mtime, &tm)) strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
    t.add("%crw-r--r-- %10lld  %-16s  %s%s\r\n", dir ? 'd' : '-', dir ? 0LL : (long long)st.st_size, when, name,
          dir ? "/" : "");
}

static int cmd_ls(int argc, char **argv)
{
    const char *arg = ".";
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') arg = argv[i]; /* -l, -la ... it is always the long form */
    char path[256];
    if (!resolve("ls", arg, path, sizeof(path))) return 1;
    if (vol_of(path) == V_ROOT) {
        tout("drwxr-xr-x  flash/    internal flash (LittleFS)\r\n");
        tout("drwxr-xr-x  sdcard/   microSD card (FAT)\r\n");
        return 0;
    }
    return buffered([&](Text &t) {
        struct stat st;
        DIR *d = opendir(path);
        if (!d) {
            if (stat(path, &st) != 0) {
                t.add("ls: %s: no such file or directory\r\n", path);
                return 1;
            }
            ls_line(t, st, path);
            return 0;
        }
        char full[520];
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (snprintf(full, sizeof(full), "%s/%s", path, e->d_name) >= (int)sizeof(full)) continue;
            if (stat(full, &st) == 0) ls_line(t, st, e->d_name);
        }
        closedir(d);
        return 0;
    });
}

static int cmd_cd(int argc, char **argv)
{
    char path[256];
    if (!resolve("cd", argc >= 2 ? argv[1] : "/", path, sizeof(path))) return 1;
    if (!is_drive(path)) {
        int rc = buffered([&](Text &t) {
            struct stat st;
            if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) return 0;
            t.add("cd: %s: not a directory\r\n", path);
            return 1;
        });
        if (rc) return rc;
    }
    strlcpy(s_cwd, path, sizeof(s_cwd));
    return 0;
}

static int cmd_pwd(int, char **)
{
    of("%s\r\n", s_cwd);
    return 0;
}

static int cmd_df(int, char **)
{
    return buffered([&](Text &t) {
        auto row = [&](const char *name, const char *fs, uint64_t total, uint64_t used) {
            t.add("%-10s %-9s %10.1f %10.1f %10.1f  %3d%%\r\n", name, fs, total / 1048576.0, used / 1048576.0,
                  (total - used) / 1048576.0, total ? (int)(used * 100 / total) : 0);
        };
        t.add("%-10s %-9s %10s %10s %10s  %s\r\n", "Drive", "Type", "Size MB", "Used MB", "Free MB", "Use");
        size_t total = 0, used = 0;
        if (flashfs_info(&total, &used)) row(FLASHFS_MOUNT, "littlefs", total, used);
        sd_status_t sd;
        sdcard_status(&sd);
        if (sd.mounted) row(SDCARD_MOUNT, sd.fs, sd.total, sd.total - sd.free);
        else t.add("%-10s no card mounted\r\n", SDCARD_MOUNT);
        return 0;
    });
}

/* Terminal-safe text: LF -> CRLF, anything unprintable -> '.' (UTF-8 passes). */
static void out_text(const uint8_t *b, size_t n)
{
    char line[256];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (k + 2 > sizeof(line)) {
            owrite(line, k);
            k = 0;
        }
        uint8_t c = b[i];
        if (c == '\r') continue;
        if (c == '\n') line[k++] = '\r';
        line[k++] = c >= 0x20 || c == '\n' || c == '\t' ? (c == 0x7f ? '.' : (char)c) : '.';
    }
    if (k) owrite(line, k);
}

static int cmd_cat(int argc, char **argv)
{
    if (argc < 2) return usage("cat");
    char path[256];
    if (!resolve("cat", argv[1], path, sizeof(path))) return 1;
    FileIO f;
    if (!f.open("cat", path, "rb")) return 1;
    size_t r, shown = 0;
    while (!s_lost && (r = f.read(s_chunk, sizeof(s_chunk))) > 0) {
        if (!interactive()) {
            owrite((const char *)s_chunk, r);
            continue;
        }
        out_text(s_chunk, r);
        shown += r;
        if (shown >= 64 * 1024) { /* a shell cannot be interrupted: do not flood it with a capture */
            tout("\r\n[first 64 KB shown - use 'get' for the whole file]\r\n");
            break;
        }
    }
    if (interactive()) tout("\r\n");
    return 0;
}

static int cmd_tail(int argc, char **argv)
{
    int lines = 10, a = 1;
    if (argc >= 4 && !strcmp(argv[1], "-n")) {
        lines = std::clamp(atoi(argv[2]), 1, 200);
        a = 3;
    }
    if (a >= argc) return usage("tail");
    char path[256];
    if (!resolve("tail", argv[a], path, sizeof(path))) return 1;
    size_t n = 0;
    int rc = buffered([&](Text &t) {
        FILE *f = fopen(path, "rb");
        if (!f) {
            t.add("tail: %s: %s\r\n", path, strerror(errno));
            return 1;
        }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, std::max(0L, size - (long)sizeof(s_chunk)), SEEK_SET);
        n = fread(s_chunk, 1, sizeof(s_chunk), f);
        fclose(f);
        return 0;
    });
    if (rc) return rc;
    size_t from = n;
    for (int seen = 0; from > 0; from--)
        if (s_chunk[from - 1] == '\n' && from != n && ++seen == lines) break;
    out_text(s_chunk + from, n - from);
    if (n && s_chunk[n - 1] != '\n') tout("\r\n");
    return 0;
}

static int cmd_hexdump(int argc, char **argv)
{
    if (argc < 2) return usage("hexdump");
    char path[256];
    if (!resolve("hexdump", argv[1], path, sizeof(path))) return 1;
    size_t want = std::clamp(argc >= 3 ? atoi(argv[2]) : 256, 1, (int)sizeof(s_chunk));
    FileIO f;
    if (!f.open("hexdump", path, "rb")) return 1;
    size_t n = f.read(s_chunk, want);
    for (size_t o = 0; o < n; o += 16) {
        char line[96];
        int k = snprintf(line, sizeof(line), "%06x ", (unsigned)o);
        for (size_t i = 0; i < 16; i++)
            k += o + i < n ? snprintf(line + k, sizeof(line) - k, " %02x", s_chunk[o + i]) : snprintf(line + k, sizeof(line) - k, "   ");
        k += snprintf(line + k, sizeof(line) - k, "  ");
        for (size_t i = 0; i < 16 && o + i < n; i++) line[k++] = s_chunk[o + i] >= 0x20 && s_chunk[o + i] < 0x7f ? s_chunk[o + i] : '.';
        line[k] = 0;
        of("%s\r\n", line);
    }
    return 0;
}

static int cmd_mkdir(int argc, char **argv)
{
    char path[256];
    if (argc < 2) return usage("mkdir");
    if (!resolve_w("mkdir", argv[1], path, sizeof(path))) return 1;
    return buffered([&](Text &t) {
        if (mkdir(path, 0755) == 0) return 0;
        t.add("mkdir: %s: %s\r\n", path, strerror(errno));
        return 1;
    });
}

static int cmd_rm(int argc, char **argv)
{
    bool rec = argc >= 2 && argv[1][0] == '-' && strchr(argv[1], 'r');
    int a = argc >= 2 && argv[1][0] == '-' ? 2 : 1;
    if (a >= argc) return usage("rm");
    int rc = 0;
    for (; a < argc; a++) {
        char path[256];
        if (!resolve_w("rm", argv[a], path, sizeof(path))) return 1;
        rc |= buffered([&](Text &t) {
            struct stat st;
            if (stat(path, &st) != 0) t.add("rm: %s: no such file or directory\r\n", path);
            else if (S_ISDIR(st.st_mode) && !rec) t.add("rm: %s is a directory (use rm -r)\r\n", path);
            else if (fs_remove_tree(path) != 0) t.add("rm: %s: %s\r\n", path, strerror(errno));
            else return 0;
            return 1;
        });
    }
    return rc;
}

static int cmd_rmdir(int argc, char **argv)
{
    char path[256];
    if (argc < 2) return usage("rmdir");
    if (!resolve_w("rmdir", argv[1], path, sizeof(path))) return 1;
    return buffered([&](Text &t) {
        if (rmdir(path) == 0) return 0;
        t.add("rmdir: %s: %s\r\n", path, strerror(errno));
        return 1;
    });
}

/* Runs on the helper. Copies one file; a partial copy is removed. */
static bool copy_file(Text &t, const char *from, const char *to)
{
    bool card = vol_of(from) == V_SD || vol_of(to) == V_SD;
    if (card && !sdcard_io_lock(8000)) {
        t.add("the card is busy with another transfer\r\n");
        return false;
    }
    void *buf = card ? sdcard_io_buf(nullptr) : nullptr;
    size_t cap = buf ? SDCARD_IO_BUF : sizeof(s_chunk);
    if (!buf) buf = s_chunk;
    FILE *in = fopen(from, "rb"), *o = in ? fopen(to, "wb") : nullptr;
    bool ok = in && o;
    if (!ok) t.add("%s: %s\r\n", in ? to : from, strerror(errno));
    size_t r;
    while (ok && (r = fread(buf, 1, cap, in)) > 0)
        if (fwrite(buf, 1, r, o) != r) ok = false;
    if (o && fclose(o) != 0) ok = false;
    if (o && !ok) {
        t.add("%s: write failed (drive full?)\r\n", to);
        unlink(to);
    }
    if (in) fclose(in);
    if (card) sdcard_io_unlock();
    return ok;
}

static int copy_or_move(int argc, char **argv, bool move)
{
    const char *cmd = move ? "mv" : "cp";
    char from[256], to[400];
    if (argc < 3) return usage(cmd);
    if (!resolve_w(cmd, argv[1], from, sizeof(from)) || !resolve(cmd, argv[2], to, 256)) return 1;
    if (vol_of(to) == V_ROOT) {
        ef("%s: files live on /flash or /sdcard\r\n", cmd);
        return 1;
    }
    return buffered([&](Text &t) {
        struct stat st, dst;
        if (stat(from, &st) != 0) {
            t.add("%s: %s: no such file or directory\r\n", cmd, from);
            return 1;
        }
        bool dir = S_ISDIR(st.st_mode);
        if (is_drive(to) || (stat(to, &dst) == 0 && S_ISDIR(dst.st_mode))) strlcat(to, strrchr(from, '/'), sizeof(to));
        if (!strcmp(from, to)) {
            t.add("%s: source and target are the same\r\n", cmd);
            return 1;
        }
        bool same = vol_of(from) == vol_of(to);
        if (move && same) {
            /* FAT refuses to replace an existing file, POSIX (and LittleFS) does it */
            if (!dir && stat(to, &dst) == 0 && !S_ISDIR(dst.st_mode)) unlink(to);
            if (rename(from, to) == 0) return 0;
            t.add("mv: %s\r\n", strerror(errno));
            return 1;
        }
        if (dir) {
            t.add("%s: %s is a directory%s\r\n", cmd, from, move ? " (folders move only within one drive)" : " (only files can be copied)");
            return 1;
        }
        if (!copy_file(t, from, to)) return 1;
        if (move && unlink(from) != 0) {
            t.add("mv: copied, but the original could not be deleted: %s\r\n", strerror(errno));
            return 1;
        }
        return 0;
    });
}
static int cmd_mv(int argc, char **argv) { return copy_or_move(argc, argv, true); }
static int cmd_cp(int argc, char **argv) { return copy_or_move(argc, argv, false); }

static int cmd_write(int argc, char **argv)
{
    bool append = argc >= 2 && !strcmp(argv[1], "-a");
    int a = append ? 2 : 1;
    if (a + 1 >= argc) return usage("write");
    char path[256];
    if (!resolve_w("write", argv[a], path, sizeof(path))) return 1;
    return buffered([&](Text &t) {
        FILE *f = fopen(path, append ? "ab" : "wb");
        if (!f) {
            t.add("write: %s: %s\r\n", path, strerror(errno));
            return 1;
        }
        bool ok = true;
        for (int i = a + 1; i < argc; i++) ok = ok && fprintf(f, "%s%s", argv[i], i + 1 < argc ? " " : "\n") >= 0;
        if (fclose(f) != 0) ok = false;
        if (ok) return 0;
        t.add("write: failed (drive full?)\r\n");
        return 1;
    });
}

/* "user@ip" as the client would type it, for the download / upload hints */
static void ssh_target(char *buf, size_t n)
{
    char user[SSH_USER_MAX], ip[16] = "<board-ip>";
    wifi_conn_info_t info;
    if (wifi_mgr_conn_info(&info)) ip_str(info.ip.ip.addr, ip, sizeof(ip));
    ssh_server_user(user, sizeof(user));
    if (ssh_server_port() != 22) snprintf(buf, n, "-p %u %s@%s", ssh_server_port(), user, ip);
    else snprintf(buf, n, "%s@%s", user, ip);
}

static int cmd_get(int argc, char **argv)
{
    if (argc < 2) return usage("get");
    char path[256];
    if (!resolve("get", argv[1], path, sizeof(path))) return 1;
    if (interactive()) {
        char tgt[64];
        ssh_target(tgt, sizeof(tgt));
        tout("A shell cannot carry a file. Run this in a terminal on your computer instead:\r\n");
        of("  ssh %s \"get '%s'\" > '%s'\r\n", tgt, path, strrchr(path, '/') + 1);
        return 1;
    }
    FileIO f;
    if (!f.open("get", path, "rb")) return 1;
    size_t r;
    while ((r = f.read(s_chunk, sizeof(s_chunk))) > 0 && !s_lost) owrite((const char *)s_chunk, r);
    return s_lost ? 1 : 0;
}

static int cmd_put(int argc, char **argv)
{
    if (argc < 2) return usage("put");
    char path[256];
    if (!resolve_w("put", argv[1], path, sizeof(path))) return 1;
    if (interactive()) {
        char tgt[64];
        ssh_target(tgt, sizeof(tgt));
        tout("A shell cannot carry a file. Run this in a terminal on your computer instead:\r\n");
        of("  ssh %s \"put '%s'\" < localfile\r\n", tgt, path);
        return 1;
    }
    FileIO f;
    if (!f.open("put", path, "wb")) return 1;
    unsigned long long total = 0;
    for (;;) {
        int r = s_io->read(s_chunk, sizeof(s_chunk), s_io->ctx);
        if (r == 0) break;
        if (r < 0 || !f.write(s_chunk, r)) {
            f.close(path); /* drop the partial file */
            ef("put: %s\r\n", r < 0 ? "connection lost" : "write failed (drive full?)");
            return 1;
        }
        total += r;
    }
    if (!f.close()) {
        ef("put: write failed (drive full?)\r\n");
        return 1;
    }
    of("%s: %llu bytes\r\n", path, total);
    return 0;
}

/* ---------------- services ---------------- */

static int cmd_service(int argc, char **argv)
{
    if (argc < 3) {
        return buffered([&](Text &t) {
            pcap_state_t pc;
            sniffer_pcap_state(&pc);
            ftp_stats_t fs;
            ftp_server_stats(&fs);
            auto row = [&](const char *n, bool on, const char *what) { t.add("  %-8s %-8s %s\r\n", n, on ? "running" : "stopped", what); };
            row("http", web_server_running(), "web dashboard, port 80");
            t.add("  %-8s %-8s FTP server, port %u (SD card only)\r\n", "ftp", fs.running ? "running" : "stopped", fs.port);
            row("ssh", true, "this console");
            row("sniffer", sniffer_running(), "packet capture");
            row("pcap", pc.recording, pc.recording ? pc.path : "recording the capture to a file");
            row("vpn", wg_running(), "WireGuard");
            t.add("service <name> start|stop\r\n");
            return 0;
        });
    }
    const char *n = argv[1];
    bool start = !strcmp(argv[2], "start"), stop = !strcmp(argv[2], "stop");
    if (!start && !stop) return usage("service");
    return buffered([&](Text &t) {
        bool ok = true;
        char err[96] = "could not start";
        if (!strcmp(n, "http")) {
            if (stop) web_server_stop();
            else ok = web_server_start();
        } else if (!strcmp(n, "ftp")) {
            if (stop) ftp_server_stop();
            else ok = ftp_server_start();
        } else if (!strcmp(n, "sniffer")) {
            if (stop) sniffer_stop();
            else ok = sniffer_start(SNIFF_MODE_LAN);
        } else if (!strcmp(n, "pcap")) {
            if (stop) sniffer_pcap_stop();
            else if (!sniffer_running()) {
                ok = false;
                strlcpy(err, "start the sniffer first", sizeof(err));
            } else if (!(ok = sniffer_pcap_start())) {
                pcap_state_t pc;
                sniffer_pcap_state(&pc);
                strlcpy(err, pc.last_err, sizeof(err));
            }
        } else if (!strcmp(n, "vpn")) {
            if (stop) wg_stop();
            else ok = wg_start(err, sizeof(err));
        } else if (!strcmp(n, "ssh")) {
            ok = false;
            strlcpy(err, "that is this very session - use the device or the dashboard", sizeof(err));
        } else {
            ok = false;
            strlcpy(err, "unknown service (http, ftp, sniffer, pcap, vpn)", sizeof(err));
        }
        if (ok) t.add("%s %s\r\n", n, start ? "started" : "stopped");
        else t.add("service: %s: %s\r\n", n, err);
        return ok ? 0 : 1;
    }, 8192); /* starting a server needs as much as the web task, which normally does it */
}

/* ---------------- dispatch ---------------- */

static int cmd_reboot(int, char **)
{
    tout("Rebooting...\r\n");
    {
        IntWorker w; /* close a running recording properly */
        if (w) w.run([] { sniffer_pcap_stop(); });
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return 0;
}

static int cmd_help(int argc, char **argv);

/* adapters for the commands that print through (out, ctx) */
#define ADAPT(expr) [](int argc, char **argv) -> int { (void)argc; (void)argv; expr; return 0; }

static const cli_cmd_t CMDS[] = {
    {"Files", "ls", "dir,ll", "[path]", "list a folder (/ shows the two drives)", cmd_ls},
    {"Files", "cd", nullptr, "[path]", "change the current folder", cmd_cd},
    {"Files", "pwd", nullptr, "", "print the current folder", cmd_pwd},
    {"Files", "df", nullptr, "", "used and free space on both drives", cmd_df},
    {"Files", "cat", "less,more", "<file>", "print a text file", cmd_cat},
    {"Files", "tail", nullptr, "[-n lines] <file>", "print the end of a text file", cmd_tail},
    {"Files", "hexdump", "xxd", "<file> [bytes]", "first bytes in hex (default 256, max 4096)", cmd_hexdump},
    {"Files", "write", nullptr, "[-a] <file> <text>", "write a line of text to a file (-a appends)", cmd_write},
    {"Files", "mkdir", nullptr, "<folder>", "create a folder", cmd_mkdir},
    {"Files", "cp", nullptr, "<file> <target>", "copy a file, also between the drives", cmd_cp},
    {"Files", "mv", "rename", "<from> <to>", "move or rename a file or folder", cmd_mv},
    {"Files", "rm", "del", "[-r] <path>...", "delete files; -r also folders with their content", cmd_rm},
    {"Files", "rmdir", nullptr, "<folder>", "delete an empty folder", cmd_rmdir},
    {"Transfer", "get", nullptr, "<file>", "download, run from your computer: ssh user@ip \"get /flash/a.txt\" > a.txt", cmd_get},
    {"Transfer", "put", nullptr, "<file>", "upload, run from your computer: ssh user@ip \"put /flash/a.txt\" < a.txt", cmd_put},
    {"System", "sys", "status,uptime,free", "", "CPU load, frequency, RAM, temperature, uptime", ADAPT(cmd_sys(OUT))},
    {"System", "ps", "top", "", "task list: PID, CPU%, core, priority, stack, state", ADAPT(cmd_ps(OUT))},
    {"System", "kill", nullptr, "[-STOP|-CONT|-9] <pid>", "stop / continue / delete a task", ADAPT(cmd_kill(OUT, argc, argv))},
    {"System", "service", "systemctl", "[<name> start|stop]", "http, ftp, sniffer, pcap, vpn; no arguments = status", cmd_service},
    {"System", "reboot", nullptr, "", "restart the board", cmd_reboot},
    {"Network", "net", "ifconfig,ip", "", "Wi-Fi connection (SSID, IP, RSSI, gateway)", ADAPT(cmd_net(OUT))},
    {"Network", "scan", nullptr, "", "scan for Wi-Fi access points", ADAPT(cmd_scan(OUT))},
    {"Network", "hosts", "lan", "", "discover LAN hosts (ARP sweep of the /24)", ADAPT(cmd_hosts(OUT))},
    {"Network", "ports", nullptr, "<ip> [full]", "TCP port scan of one host (top ports, or 1-1024)",
     [](int argc, char **argv) -> int {
         if (argc < 2) return usage("ports");
         cmd_ports(OUT, argv[1], argc >= 3 && !strcmp(argv[2], "full"));
         return 0;
     }},
    {"Network", "ping", nullptr, "<host> [count]", "ICMP echo (default 4)",
     [](int argc, char **argv) -> int {
         if (argc < 2) return usage("ping");
         cmd_ping(OUT, argv[1], argc >= 3 ? atoi(argv[2]) : 4);
         return 0;
     }},
    {"TV", "tv", nullptr, "[<n> youtube [id] | <n> app|stop <Name>]", "find DIAL cast devices; open or stop an app on one",
     ADAPT(cmd_tv(OUT, argc, argv))},
    {"Console", "help", "?,man", "[command]", "this list", cmd_help},
    {"Console", "clear", nullptr, "", "clear the terminal", ADAPT(tout("\x1b[2J\x1b[H"))},
    {"Console", "exit", "quit,logout", "", "close the session (also Ctrl+D)", ADAPT((void)0)},
};
static const int NCMDS = sizeof(CMDS) / sizeof(CMDS[0]);

const cli_cmd_t *cli_commands(int *count)
{
    *count = NCMDS;
    return CMDS;
}

static const cli_cmd_t *find_cmd(const char *name)
{
    size_t l = strlen(name);
    for (const cli_cmd_t &c : CMDS) {
        if (!strcmp(c.name, name)) return &c;
        for (const char *a = c.alias; a && *a;) {
            const char *e = strchrnul(a, ',');
            if ((size_t)(e - a) == l && !strncmp(a, name, l)) return &c;
            a = *e ? e + 1 : e;
        }
    }
    return nullptr;
}

static int cmd_help(int argc, char **argv)
{
    auto show = [](const cli_cmd_t &c) {
        char head[64];
        snprintf(head, sizeof(head), "%s %s", c.name, c.args);
        of("  %-30s %s\r\n", head, c.desc);
    };
    if (argc >= 2) {
        const cli_cmd_t *c = find_cmd(argv[1]);
        if (!c) {
            ef("help: no command '%s'\r\n", argv[1]);
            return 1;
        }
        show(*c);
        if (c->alias) of("  also: %s\r\n", c->alias);
        return 0;
    }
    const char *group = "";
    for (const cli_cmd_t &c : CMDS) {
        if (strcmp(group, c.group)) of("%s\r\n", c.group);
        group = c.group;
        show(c);
    }
    tout("\r\nThis is the board's own console, not a Linux shell: no pipes, wildcards or scripts,\r\n"
         "and no scp / sftp - use get and put. Quote names with spaces.\r\n");
    return 0;
}

/* Splits in place; "..." and '...' keep spaces, a backslash escapes one character. */
static int split(char *p, char **argv, int max)
{
    int argc = 0;
    while (argc < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        char *w = p, quote = 0;
        argv[argc++] = p;
        for (; *p && (quote || (*p != ' ' && *p != '\t')); p++) {
            if (quote ? *p == quote : *p == '"' || *p == '\'') quote = quote ? 0 : *p;
            else {
                if (*p == '\\' && quote != '\'' && p[1]) p++;
                *w++ = *p;
            }
        }
        bool end = !*p;
        *w = 0;
        if (end) break;
        p++;
    }
    return argc;
}

int cli_execute(const char *line, const cli_io_t *io)
{
    char buf[CLI_LINE_MAX];
    strlcpy(buf, line, sizeof(buf));
    char *argv[16];
    int argc = split(buf, argv, 16);
    if (argc == 0) return 0;
    s_io = io;
    s_lost = false;
    const cli_cmd_t *c = find_cmd(argv[0]);
    if (!c) {
        ef("unknown command '%s' (try 'help')\r\n", argv[0]);
        return 127;
    }
    return c->fn(argc, argv);
}

void cli_connection_lost(void) { s_lost = true; }

void cli_session_begin(void) { strlcpy(s_cwd, "/", sizeof(s_cwd)); }

const char *cli_banner(void)
{
    return "\r\n  WiFi Toolkit - ESP32-S3 remote console\r\n  type 'help' for commands\r\n\r\n";
}

const char *cli_prompt(void)
{
    static char p[sizeof(s_cwd) + 12];
    snprintf(p, sizeof(p), "esp32:%s> ", s_cwd);
    return p;
}
