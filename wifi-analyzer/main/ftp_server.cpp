#include "ftp_server.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "app_settings.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "sdcard.h"
#include "esp_attr.h"

static const char *TAG = "ftp";

#define MAX_CONN 2
#define CMD_BUF 512
#define PATH_BUF 384
#define XFER_BUF (8 * 1024)
#define PASV_PORT_BASE 55000
#define PASV_PORT_SPAN 32

static TaskHandle_t s_task;
static volatile bool s_run;
static volatile bool s_stopping;    /* true while accept_task is winding down */
static int s_listen_sock = -1;
static uint16_t s_port_in_use;
static std::atomic<uint16_t> s_pasv_seq;

/* stats, written from the connection task and the accept task */
static std::atomic<uint32_t> s_sessions;
static std::atomic<uint8_t> s_active;
static std::atomic<uint64_t> s_bytes_up;
static std::atomic<uint64_t> s_bytes_down;
static char s_last_client[16];

/* ---------- log ring ---------- */

static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static EXT_RAM_BSS_ATTR char s_log[FTP_LOG_MAX][FTP_LOG_LINE];
static uint32_t s_log_ids[FTP_LOG_MAX];
static uint32_t s_log_next = 1;

/* Prefix each line with a wallclock HH:MM:SS so the log reads like a journal. */
static void log_store(const char *line)
{
    char stamped[FTP_LOG_LINE];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    /* only show a time once the clock looks synced (year >= 2024) */
    if (tm.tm_year + 1900 >= 2024)
        snprintf(stamped, sizeof(stamped), "%02d:%02d:%02d  %s", tm.tm_hour, tm.tm_min, tm.tm_sec, line);
    else
        snprintf(stamped, sizeof(stamped), "%s", line);
    portENTER_CRITICAL(&s_log_mux);
    uint32_t id = s_log_next++;
    int slot = id % FTP_LOG_MAX;
    strlcpy(s_log[slot], stamped, FTP_LOG_LINE);
    s_log_ids[slot] = id;
    portEXIT_CRITICAL(&s_log_mux);
    ESP_LOGI(TAG, "%s", line);
}

void ftp_server_log_add(const char *msg)
{
    log_store(msg);
}

static void ftp_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ftp_log(const char *fmt, ...)
{
    char line[FTP_LOG_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    log_store(line);
}

int ftp_server_logs(uint32_t since, char *out, int max_lines, uint32_t *next)
{
    portENTER_CRITICAL(&s_log_mux);
    uint32_t newest = s_log_next - 1;
    uint32_t oldest = s_log_next > FTP_LOG_MAX ? s_log_next - FTP_LOG_MAX : 1;
    if (since < oldest) since = oldest;
    int n = 0;
    for (uint32_t id = since; id <= newest && n < max_lines; id++) {
        int slot = id % FTP_LOG_MAX;
        if (s_log_ids[slot] != id) continue;
        memcpy(out + n * FTP_LOG_LINE, s_log[slot], FTP_LOG_LINE);
        n++;
    }
    if (next) *next = newest + 1;
    portEXIT_CRITICAL(&s_log_mux);
    return n;
}

typedef struct {
    int ctrl;                   /* control socket */
    bool logged_in;
    bool binary;                /* TYPE I */
    char cwd[PATH_BUF];         /* virtual path, starts with "/" */
    char rnfr[PATH_BUF];        /* RNFR target, "" if none pending */
    int data_listen;            /* PASV listen socket; -1 if none open */
    uint16_t data_port;
} session_t;

/* ---------- reply helpers ---------- */

static void send_all(int s, const char *buf, size_t n)
{
    while (n) {
        int w = send(s, buf, n, 0);
        if (w <= 0) return;
        buf += w;
        n -= w;
    }
}

static void reply(session_t *S, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void reply(session_t *S, int code, const char *fmt, ...)
{
    char line[300];
    int n = snprintf(line, sizeof(line), "%d ", code);
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n - 2, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m;
    if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
    line[n++] = '\r';
    line[n++] = '\n';
    send_all(S->ctrl, line, n);
}

/* multi-line reply: start with "code-", then feature lines, then "code End". */
static void reply_feat(session_t *S)
{
    static const char *msg = "211-Features:\r\n SIZE\r\n MDTM\r\n UTF8\r\n REST STREAM\r\n211 End\r\n";
    send_all(S->ctrl, msg, strlen(msg));
}

/* ---------- path helpers ---------- */

/* Joins S->cwd with a user-supplied arg (absolute or relative), normalizes "."
   and ".." and clips to within the virtual root. The result is the on-disk path
   under /sdcard, so it starts with SDCARD_MOUNT. */
static bool resolve(session_t *S, const char *arg, char *out_disk, size_t outlen, char *out_virt, size_t vlen)
{
    char tmp[PATH_BUF];
    if (!arg || !*arg) strlcpy(tmp, S->cwd, sizeof(tmp));
    else if (arg[0] == '/') strlcpy(tmp, arg, sizeof(tmp));
    else {
        /* "<cwd>/<arg>", bounded join (snprintf can warn about truncation when the
           two parts could each fill the buffer; strlcat clips cleanly instead) */
        strlcpy(tmp, S->cwd, sizeof(tmp));
        strlcat(tmp, "/", sizeof(tmp));
        strlcat(tmp, arg, sizeof(tmp));
    }

    /* normalize: split on /, drop empties and ".", pop on ".." */
    const char *parts[48];
    int pn = 0;
    char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        char *start = p;
        while (*p && *p != '/') p++;
        if (p == start) break;
        size_t l = p - start;
        if (*p) *p++ = 0;
        if (l == 1 && start[0] == '.') continue;
        if (l == 2 && start[0] == '.' && start[1] == '.') { if (pn) pn--; continue; }
        if (pn < (int)(sizeof(parts) / sizeof(parts[0]))) parts[pn++] = start;
    }

    /* rebuild */
    if (out_virt) {
        if (pn == 0) strlcpy(out_virt, "/", vlen);
        else {
            out_virt[0] = 0;
            for (int i = 0; i < pn; i++) {
                strlcat(out_virt, "/", vlen);
                strlcat(out_virt, parts[i], vlen);
            }
        }
    }
    strlcpy(out_disk, SDCARD_MOUNT, outlen);
    for (int i = 0; i < pn; i++) {
        strlcat(out_disk, "/", outlen);
        strlcat(out_disk, parts[i], outlen);
    }
    return true;
}

/* ---------- data connection (PASV) ---------- */

static int open_data(session_t *S)
{
    if (S->data_listen < 0) return -1;
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    /* blocking accept with a short timeout, so a client that never connects
       doesn't hang the session forever */
    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(S->data_listen, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int d = accept(S->data_listen, (struct sockaddr *)&peer, &plen);
    close(S->data_listen);
    S->data_listen = -1;
    return d;
}

static bool enter_pasv(session_t *S)
{
    if (S->data_listen >= 0) { close(S->data_listen); S->data_listen = -1; }
    /* Pick a rotating local port in a fixed range so routers/firewalls behave
       predictably. If the pick is busy, try the next. */
    uint16_t port = PASV_PORT_BASE + (s_pasv_seq.fetch_add(1) % PASV_PORT_SPAN);
    int tries = 0;
    int sock = -1;
    while (tries++ < PASV_PORT_SPAN) {
        sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) return false;
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        a.sin_port = htons(port);
        if (bind(sock, (struct sockaddr *)&a, sizeof(a)) == 0 && listen(sock, 1) == 0) break;
        close(sock);
        sock = -1;
        port = PASV_PORT_BASE + (s_pasv_seq.fetch_add(1) % PASV_PORT_SPAN);
    }
    if (sock < 0) return false;
    S->data_listen = sock;
    S->data_port = port;

    /* Our IPv4 from the STA netif (what the client is talking to) */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = {};
    if (netif) esp_netif_get_ip_info(netif, &ip);
    uint32_t ipv4 = ip.ip.addr;
    uint8_t h1 = (port >> 8) & 0xFF, h2 = port & 0xFF;
    reply(S, 227, "Entering Passive Mode (%u,%u,%u,%u,%u,%u).",
          (unsigned)(ipv4 & 0xFF), (unsigned)((ipv4 >> 8) & 0xFF),
          (unsigned)((ipv4 >> 16) & 0xFF), (unsigned)((ipv4 >> 24) & 0xFF), h1, h2);
    return true;
}

/* ---------- LIST ---------- */

static void send_list(session_t *S, const char *arg, bool names_only)
{
    char disk[PATH_BUF];
    char virt[PATH_BUF];
    /* FileZilla sends "LIST -la" and similar flags - drop them. */
    const char *path = arg;
    if (path && *path == '-') {
        while (*path && *path != ' ') path++;
        while (*path == ' ') path++;
    }
    resolve(S, path, disk, sizeof(disk), virt, sizeof(virt));

    DIR *d = opendir(disk);
    if (!d) { reply(S, 550, "Cannot list: %s", strerror(errno)); return; }
    reply(S, 150, "Opening data connection for LIST.");
    int data = open_data(S);
    if (data < 0) { closedir(d); reply(S, 425, "Cannot open data connection."); return; }

    struct dirent *e;
    char buf[256];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (names_only) {
            int n = snprintf(buf, sizeof(buf), "%s\r\n", e->d_name);
            send_all(data, buf, n);
            continue;
        }
        char full[PATH_BUF + 258];
        /* disk is PATH_BUF, d_name up to NAME_MAX: give `full` enough slack
           that the format-truncation diagnostic is satisfied, and clip with
           strlcat as a belt */
        strlcpy(full, disk, sizeof(full));
        strlcat(full, "/", sizeof(full));
        strlcat(full, e->d_name, sizeof(full));
        struct stat st;
        if (stat(full, &st) != 0) continue;
        bool dir = S_ISDIR(st.st_mode);
        struct tm tm;
        time_t now = time(nullptr);
        localtime_r(&st.st_mtime, &tm);
        char datestr[16];
        /* older than 6 months -> year, else HH:MM; what `ls -l` does */
        if (now - st.st_mtime > 180 * 24 * 3600 || now - st.st_mtime < -60)
            strftime(datestr, sizeof(datestr), "%b %d  %Y", &tm);
        else
            strftime(datestr, sizeof(datestr), "%b %d %H:%M", &tm);
        int n = snprintf(buf, sizeof(buf), "%crw%cr--r-- 1 esp esp %10lld %s %s\r\n",
                         dir ? 'd' : '-', dir ? 'x' : '-', (long long)st.st_size, datestr, e->d_name);
        send_all(data, buf, n);
    }
    closedir(d);
    close(data);
    reply(S, 226, "Transfer complete.");
}

/* ---------- RETR / STOR ---------- */

static void do_retr(session_t *S, const char *arg, long rest_offset)
{
    char disk[PATH_BUF];
    resolve(S, arg, disk, sizeof(disk), nullptr, 0);
    FILE *f = fopen(disk, "rb");
    if (!f) { reply(S, 550, "Cannot open: %s", strerror(errno)); return; }
    if (rest_offset > 0) fseek(f, rest_offset, SEEK_SET);
    reply(S, 150, "Opening data connection for %s.", arg ? arg : "");
    int data = open_data(S);
    if (data < 0) { fclose(f); reply(S, 425, "Cannot open data connection."); return; }
    /* internal DMA RAM: lets the SDMMC driver read straight into it instead of
       allocating its own bounce buffer per call (which OOMs under Wi-Fi load) */
    char *buf = (char *)heap_caps_malloc(XFER_BUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) buf = (char *)malloc(XFER_BUF);
    if (!buf) { close(data); fclose(f); reply(S, 451, "Out of memory."); return; }
    size_t r;
    uint64_t sent = 0;
    while ((r = fread(buf, 1, XFER_BUF, f)) > 0) {
        send_all(data, buf, r);
        sent += r;
    }
    free(buf);
    close(data);
    fclose(f);
    s_bytes_down.fetch_add(sent);
    ftp_log("RETR %s (%llu B)", arg ? arg : "", (unsigned long long)sent);
    reply(S, 226, "Transfer complete (%llu bytes).", (unsigned long long)sent);
}

static void do_stor(session_t *S, const char *arg, bool append)
{
    char disk[PATH_BUF];
    resolve(S, arg, disk, sizeof(disk), nullptr, 0);
    FILE *f = fopen(disk, append ? "ab" : "wb");
    if (!f) { reply(S, 550, "Cannot create: %s", strerror(errno)); return; }
    reply(S, 150, "Opening data connection for upload.");
    int data = open_data(S);
    if (data < 0) { fclose(f); reply(S, 425, "Cannot open data connection."); return; }
    char *buf = (char *)heap_caps_malloc(XFER_BUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!buf) buf = (char *)malloc(XFER_BUF);
    if (!buf) { close(data); fclose(f); reply(S, 451, "Out of memory."); return; }
    int r;
    uint64_t rcv = 0;
    while ((r = recv(data, buf, XFER_BUF, 0)) > 0) {
        if (fwrite(buf, 1, r, f) != (size_t)r) { r = -1; break; }
        rcv += r;
    }
    free(buf);
    close(data);
    fclose(f);
    if (r < 0) { reply(S, 451, "Write error."); return; }
    s_bytes_up.fetch_add(rcv);
    ftp_log("STOR %s (%llu B)", arg ? arg : "", (unsigned long long)rcv);
    reply(S, 226, "Transfer complete (%llu bytes).", (unsigned long long)rcv);
}

/* ---------- command dispatch ---------- */

/* trim trailing CR/LF, split "CMD arg" */
static void parse_cmd(char *line, char **cmd, char **arg)
{
    char *end = line + strlen(line);
    while (end > line && (end[-1] == '\r' || end[-1] == '\n')) *--end = 0;
    *cmd = line;
    *arg = strchr(line, ' ');
    if (*arg) { **arg = 0; (*arg)++; while (**arg == ' ') (*arg)++; }
    else *arg = (char *)"";
    for (char *p = *cmd; *p; p++) *p = toupper((unsigned char)*p);
}

static void session_task(void *param)
{
    session_t S = {};
    S.ctrl = (int)(intptr_t)param;
    S.binary = true;
    S.data_listen = -1;
    strlcpy(S.cwd, "/", sizeof(S.cwd));
    s_active.fetch_add(1);

    /* remember the peer IP for the dashboard */
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    if (getpeername(S.ctrl, (struct sockaddr *)&peer, &plen) == 0) {
        inet_ntoa_r(peer.sin_addr, s_last_client, sizeof(s_last_client));
    }

    ftp_log("connect from %s", s_last_client[0] ? s_last_client : "?");
    reply(&S, 220, "WiFi Toolkit FTP ready.");
    char line[CMD_BUF];
    size_t llen = 0;
    long rest = 0;
    char user_tmp[33] = "";

    while (s_run) {
        char ch;
        int n = recv(S.ctrl, &ch, 1, 0);
        if (n <= 0) break;
        if (llen < sizeof(line) - 1) line[llen++] = ch;
        if (ch != '\n') continue;
        line[llen] = 0;
        llen = 0;

        char *cmd, *arg;
        parse_cmd(line, &cmd, &arg);

        if (!strcmp(cmd, "USER")) {
            strlcpy(user_tmp, arg, sizeof(user_tmp));
            reply(&S, 331, "Password required.");
        } else if (!strcmp(cmd, "PASS")) {
            if (strcmp(user_tmp, g_settings.ftp_user) == 0 && strcmp(arg, g_settings.ftp_pass) == 0) {
                S.logged_in = true;
                ftp_log("login OK: %s", user_tmp);
                reply(&S, 230, "Login successful.");
            } else {
                ftp_log("login FAIL: %s", user_tmp);
                reply(&S, 530, "Login incorrect.");
            }
        } else if (!S.logged_in) {
            reply(&S, 530, "Please login with USER and PASS.");
        } else if (!strcmp(cmd, "SYST")) {
            reply(&S, 215, "UNIX Type: L8");
        } else if (!strcmp(cmd, "FEAT")) {
            reply_feat(&S);
        } else if (!strcmp(cmd, "OPTS")) {
            if (!strcasecmp(arg, "UTF8 ON") || !strcasecmp(arg, "UTF8")) reply(&S, 200, "UTF8 on.");
            else reply(&S, 200, "OK.");
        } else if (!strcmp(cmd, "PWD") || !strcmp(cmd, "XPWD")) {
            reply(&S, 257, "\"%s\" is current directory.", S.cwd);
        } else if (!strcmp(cmd, "TYPE")) {
            S.binary = (arg[0] == 'I' || arg[0] == 'i');
            reply(&S, 200, "Type set to %s.", S.binary ? "I" : "A");
        } else if (!strcmp(cmd, "NOOP")) {
            reply(&S, 200, "OK.");
        } else if (!strcmp(cmd, "QUIT")) {
            reply(&S, 221, "Goodbye.");
            break;
        } else if (!strcmp(cmd, "CWD")) {
            char disk[PATH_BUF], virt[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), virt, sizeof(virt));
            struct stat st;
            if (stat(disk, &st) == 0 && S_ISDIR(st.st_mode)) {
                strlcpy(S.cwd, virt, sizeof(S.cwd));
                reply(&S, 250, "Directory changed.");
            } else {
                reply(&S, 550, "No such directory.");
            }
        } else if (!strcmp(cmd, "CDUP")) {
            char disk[PATH_BUF], virt[PATH_BUF];
            resolve(&S, "..", disk, sizeof(disk), virt, sizeof(virt));
            strlcpy(S.cwd, virt, sizeof(S.cwd));
            reply(&S, 250, "Directory changed.");
        } else if (!strcmp(cmd, "PASV")) {
            if (!enter_pasv(&S)) reply(&S, 425, "Cannot enter passive mode.");
        } else if (!strcmp(cmd, "LIST")) {
            send_list(&S, arg, false);
        } else if (!strcmp(cmd, "NLST")) {
            send_list(&S, arg, true);
        } else if (!strcmp(cmd, "RETR")) {
            do_retr(&S, arg, rest);
            rest = 0;
        } else if (!strcmp(cmd, "STOR")) {
            do_stor(&S, arg, false);
        } else if (!strcmp(cmd, "APPE")) {
            do_stor(&S, arg, true);
        } else if (!strcmp(cmd, "REST")) {
            rest = atol(arg);
            reply(&S, 350, "Restart position accepted.");
        } else if (!strcmp(cmd, "DELE")) {
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            if (unlink(disk) == 0) reply(&S, 250, "Deleted.");
            else reply(&S, 550, "Delete failed: %s", strerror(errno));
        } else if (!strcmp(cmd, "MKD") || !strcmp(cmd, "XMKD")) {
            char disk[PATH_BUF], virt[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), virt, sizeof(virt));
            if (mkdir(disk, 0755) == 0) reply(&S, 257, "\"%s\" created.", virt);
            else reply(&S, 550, "Mkdir failed: %s", strerror(errno));
        } else if (!strcmp(cmd, "RMD") || !strcmp(cmd, "XRMD")) {
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            if (rmdir(disk) == 0) reply(&S, 250, "Removed.");
            else reply(&S, 550, "Rmdir failed: %s", strerror(errno));
        } else if (!strcmp(cmd, "RNFR")) {
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            struct stat st;
            if (stat(disk, &st) == 0) { strlcpy(S.rnfr, disk, sizeof(S.rnfr)); reply(&S, 350, "Ready for RNTO."); }
            else reply(&S, 550, "File not found.");
        } else if (!strcmp(cmd, "RNTO")) {
            if (!S.rnfr[0]) { reply(&S, 503, "Need RNFR first."); continue; }
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            if (rename(S.rnfr, disk) == 0) reply(&S, 250, "Renamed.");
            else reply(&S, 550, "Rename failed: %s", strerror(errno));
            S.rnfr[0] = 0;
        } else if (!strcmp(cmd, "SIZE")) {
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            struct stat st;
            if (stat(disk, &st) == 0) reply(&S, 213, "%lld", (long long)st.st_size);
            else reply(&S, 550, "Not found.");
        } else if (!strcmp(cmd, "MDTM")) {
            char disk[PATH_BUF];
            resolve(&S, arg, disk, sizeof(disk), nullptr, 0);
            struct stat st;
            if (stat(disk, &st) == 0) {
                struct tm tm;
                gmtime_r(&st.st_mtime, &tm);
                char ts[20];
                strftime(ts, sizeof(ts), "%Y%m%d%H%M%S", &tm);
                reply(&S, 213, "%s", ts);
            } else reply(&S, 550, "Not found.");
        } else if (!strcmp(cmd, "PORT") || !strcmp(cmd, "EPRT")) {
            reply(&S, 502, "Only passive mode supported.");
        } else {
            reply(&S, 502, "Command not implemented: %s", cmd);
        }
    }

    if (S.data_listen >= 0) close(S.data_listen);
    close(S.ctrl);
    s_active.fetch_sub(1);
    ftp_log("disconnect %s", s_last_client[0] ? s_last_client : "?");
    vTaskDelete(nullptr);
}

/* ---------- accept loop ---------- */

static void accept_task(void *)
{
    while (s_run) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int c = accept(s_listen_sock, (struct sockaddr *)&peer, &plen);
        if (c < 0) {
            if (!s_run) break;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        /* The client socket inherits the listener's 1 s recv timeout, which would
           drop any idle control connection after a second. Clear it so command
           reads block normally. */
        struct timeval none = { 0, 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &none, sizeof(none));
        if (s_active.load() >= MAX_CONN) {
            const char *msg = "421 Too many connections.\r\n";
            send(c, msg, strlen(msg), 0);
            close(c);
            continue;
        }
        s_sessions.fetch_add(1);
        /* one task per session, heap stack so Wi-Fi/sniffer traffic isn't slowed */
        if (xTaskCreate(session_task, "ftp-cli", 6144, (void *)(intptr_t)c, 4, nullptr) != pdPASS) {
            close(c);
        }
    }
    if (s_listen_sock >= 0) close(s_listen_sock);
    s_listen_sock = -1;
    s_task = nullptr;
    s_stopping = false;
    ftp_log("server stopped");
    vTaskDelete(nullptr);
}

/* ---------- lifecycle ---------- */

bool ftp_server_start(void)
{
    if (s_run) return true;
    /* If a previous stop is still unwinding, wait a short while - its
       accept task has to close the listen socket before we can bind. */
    for (int i = 0; i < 40 && s_stopping; i++) vTaskDelay(pdMS_TO_TICKS(50));
    if (s_stopping) {
        ftp_log("start refused: previous stop still in progress");
        return false;
    }
    sd_status_t st;
    sdcard_status(&st);
    if (!st.mounted) {
        /* kick off a probe so the card is ready by the time a client logs in */
        sdcard_probe_async();
        ftp_log("start: SD not mounted yet (probing)");
    }
    uint16_t port = g_settings.ftp_port ? g_settings.ftp_port : 21;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { ftp_log("start: socket() failed (%d)", errno); return false; }
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Avoid lingering TIME_WAIT on the listen port: SO_LINGER = {1, 0}
       issues RST on close, so the port is free for the next bind. */
    struct linger lg = { 1, 0 };
    setsockopt(sock, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    /* A receive timeout makes accept() return every second so the loop can see
       !s_run and wind down. On lwIP shutdown() does NOT reliably wake a blocked
       accept(), so without this the accept task could stay stuck forever,
       leaving s_stopping set and refusing every later start ("port busy"). */
    struct timeval atv = { 1, 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &atv, sizeof(atv));
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = htons(port);
    if (bind(sock, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(sock, 2) != 0) {
        int e = errno;
        ftp_log("start: bind/listen on :%u failed (errno %d)", port, e);
        close(sock);
        return false;
    }
    s_listen_sock = sock;
    s_port_in_use = port;
    s_run = true;
    if (xTaskCreate(accept_task, "ftp", 4096, nullptr, 4, &s_task) != pdPASS) {
        s_run = false;
        close(sock);
        s_listen_sock = -1;
        ftp_log("start: task create failed");
        return false;
    }
    ftp_log("server listening on :%u (user=%s)", port, g_settings.ftp_user);
    return true;
}

void ftp_server_stop(void)
{
    if (!s_run) return;
    s_run = false;
    s_stopping = true;
    if (s_listen_sock >= 0) {
        /* wake the accept() by shutting the socket; the task closes it */
        shutdown(s_listen_sock, SHUT_RDWR);
    }
    ftp_log("server stopping");
    /* best-effort synchronous wait: short and bounded so a stuck task never
       hangs the UI. Enough for a quick restart from the browser/dashboard. */
    for (int i = 0; i < 40 && s_stopping; i++) vTaskDelay(pdMS_TO_TICKS(50));
}

bool ftp_server_running(void)
{
    return s_run;
}

void ftp_server_stats(ftp_stats_t *out)
{
    out->running = s_run;
    out->port = s_port_in_use ? s_port_in_use : (g_settings.ftp_port ? g_settings.ftp_port : 21);
    out->sessions = s_sessions.load();
    out->active = s_active.load();
    out->bytes_up = s_bytes_up.load();
    out->bytes_down = s_bytes_down.load();
    strlcpy(out->last_client, s_last_client, sizeof(out->last_client));
}
