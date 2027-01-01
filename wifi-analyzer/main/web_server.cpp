#include "web_server.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "app_settings.h"
#include "bt_mgr.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_http_server.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#include "esp_bootloader_desc.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "flashfs.h"
#include "flashmap.h"
#include "fsops.h"
#include "cli.h"
#include "acinfo.h"
#include "flights.h"
#include "maptiles.h"
#include "ftp_server.h"
#include "netid.h"
#include "sdcard.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "netping.h"
#include "resman.h"
#include "sats.h"
#include "oui.h"
#include "pkt_decode.h"
#include "portscan.h"
#include "procs.h"
#include "repeater.h"
#include "wg_vpn.h"
#include "lvgl.h"
#include "libs/qrcode/qrcodegen.h"
#include "rogue_ap.h"
#include "sdkconfig.h"
#include "sniffer.h"
#include "spectrum.h"
#include "ssh_server.h"
#include "wifi_attack.h"
#include "wifi_arp.h"
#include "wifi_hs.h"
#include "wifi_pwn.h"
#include "sysmon.h"
#include "time_sync.h"
#include "ui/ui.h"
#include "wifi_csi.h"
#include "wifi_mgr.h"

static const char *TAG = "web";

/* files moved through the dashboard itself (HTTP) - independent of the FTP server */
static uint64_t s_http_up, s_http_down;
static uint32_t s_http_files;

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

/* Response scratch space, in PSRAM: httpd serves one request at a time. */
typedef struct {
    float c0[SYSMON_HISTORY], c1[SYSMON_HISTORY], tc[SYSMON_HISTORY];
    wifi_ap_record_t aps[WIFI_MAX_APS];
    lan_host_t hosts[LAN_MAX_HOSTS];
    ps_open_t open[PS_MAX_OPEN];
    ps_host_t ps_hosts[PS_MAX_TARGETS];
    sniff_pkt_t pkt;
    pkt_layer_t layers[PKT_MAX_LAYERS];
    char payload[3072];
    proc_t procs[PROC_MAX];
    uint8_t hist[PROC_HIST];
    netping_status_t ping;
    sniff_msg_t msg;
    spec_status_t spec;
    csi_status_t csi;
    flight_t flights[FL_MAX];
    sat_pos_t sats[SAT_MAX];
    sat_track_t sat_trk[SAT_TRACK_MAX];
    sat_pass_t sat_pass[SAT_PASS_MAX];
} scratch_t;

static scratch_t *W;
static httpd_handle_t s_server;
static volatile uint32_t s_requests;
static char s_last_client[16];

/* ---------------- JSON streaming ---------------- */

/* Buffers output and sends it as HTTP chunks, so responses of any size need
   no more than this small buffer. */
class Json {
public:
    explicit Json(httpd_req_t *req) : req_(req)
    {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    }

    void raw(const char *s) { put(s, strlen(s)); }

    void fmt(const char *f, ...) __attribute__((format(printf, 2, 3)))
    {
        char tmp[160];
        va_list ap;
        va_start(ap, f);
        int n = vsnprintf(tmp, sizeof(tmp), f, ap);
        va_end(ap);
        put(tmp, std::min<int>(n, sizeof(tmp) - 1));
    }

    void str(const char *s)
    {
        put("\"", 1);
        for (; *s; s++) {
            unsigned char c = *s;
            if (c == '"' || c == '\\') {
                char e[2] = {'\\', (char)c};
                put(e, 2);
            } else if (c < 0x20) {
                char e[8];
                snprintf(e, sizeof(e), "\\u%04x", c);
                put(e, 6);
            } else {
                put((const char *)&c, 1);
            }
        }
        put("\"", 1);
    }

    /* string of known length; NULs and control bytes are escaped, so binary-ish
       bodies still produce valid JSON */
    void str_n(const char *s, size_t n)
    {
        put("\"", 1);
        size_t run = 0; /* plain bytes are copied in runs */
        for (size_t i = 0; i < n; i++) {
            unsigned char c = s[i];
            if (c >= 0x20 && c != '"' && c != '\\') {
                run++;
                continue;
            }
            if (run) put(s + i - run, run);
            run = 0;
            char e[8];
            if (c == '"' || c == '\\') {
                e[0] = '\\';
                e[1] = (char)c;
                put(e, 2);
            } else if (c == '\n') {
                put("\\n", 2);
            } else {
                snprintf(e, sizeof(e), "\\u%04x", c);
                put(e, 6);
            }
        }
        if (run) put(s + n - run, run);
        put("\"", 1);
    }

    /* "key": */
    void key(const char *k)
    {
        str(k);
        put(":", 1);
    }

    void kv_str(const char *k, const char *v)
    {
        key(k);
        str(v);
    }

    /* string in a fixed-size buffer that might not be NUL-terminated (CID / SD /
       network fields): read at most `cap` bytes so str() can't run off the end
       into adjacent memory and emit bytes that break the JSON. */
    void str_z(const char *s, size_t cap)
    {
        put("\"", 1);
        for (size_t i = 0; i < cap && s[i]; i++) {
            unsigned char c = s[i];
            if (c == '"' || c == '\\') {
                char e[2] = {'\\', (char)c};
                put(e, 2);
            } else if (c < 0x20) {
                char e[8];
                snprintf(e, sizeof(e), "\\u%04x", c);
                put(e, 6);
            } else {
                put((const char *)&c, 1);
            }
        }
        put("\"", 1);
    }
    void kv_strz(const char *k, const char *v, size_t cap)
    {
        key(k);
        str_z(v, cap);
    }

    esp_err_t finish()
    {
        flush();
        return httpd_resp_send_chunk(req_, nullptr, 0);
    }

private:
    void put(const char *s, size_t n)
    {
        while (n) {
            size_t take = std::min(n, sizeof(buf_) - len_);
            memcpy(buf_ + len_, s, take);
            len_ += take;
            s += take;
            n -= take;
            if (len_ == sizeof(buf_)) flush();
        }
    }

    void flush()
    {
        if (len_) httpd_resp_send_chunk(req_, buf_, len_);
        len_ = 0;
    }

    httpd_req_t *req_;
    char buf_[1024];
    size_t len_ = 0;
};

static void note_client(httpd_req_t *req)
{
    s_requests = s_requests + 1;
    struct sockaddr_storage addr;
    socklen_t len = sizeof(addr);
    if (getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&addr, &len) != 0) return;
    const uint8_t *a = nullptr;
    if (addr.ss_family == AF_INET) {
        a = (const uint8_t *)&((struct sockaddr_in *)&addr)->sin_addr.s_addr;
    } else if (addr.ss_family == AF_INET6) {
        a = ((struct sockaddr_in6 *)&addr)->sin6_addr.s6_addr + 12; /* IPv4-mapped */
    }
    if (a) snprintf(s_last_client, sizeof(s_last_client), "%u.%u.%u.%u", a[0], a[1], a[2], a[3]);
}

static void mac_str(char *buf, size_t len, const uint8_t *m)
{
    snprintf(buf, len, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void ip_str(char *buf, size_t len, uint32_t ip)
{
    esp_ip4_addr_t a = {ip};
    snprintf(buf, len, IPSTR, IP2STR(&a));
}

/* ---------------- handlers ---------------- */

static esp_err_t h_index(httpd_req_t *req)
{
    note_client(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static void json_floats(Json &j, const float *v, int n)
{
    j.raw("[");
    for (int i = 0; i < n; i++) j.fmt("%s%.1f", i ? "," : "", v[i]);
    j.raw("]");
}

static esp_err_t h_status(httpd_req_t *req)
{
    note_client(req);
    Json j(req);
    char buf[48];

    const esp_app_desc_t *app = esp_app_get_description();
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    j.raw("{\"device\":{");
    j.kv_str("app", app->project_name);
    j.raw(",");
    j.kv_str("version", app->version);
    j.raw(",");
    j.kv_str("idf", esp_get_idf_version());
    j.fmt(",\"chip\":\"%s\",\"rev\":%d,\"cores\":%d,\"mhz\":%d},", CONFIG_IDF_TARGET, chip.revision, chip.cores,
          CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);

    const ui_palette_t *p = g_pal;
    j.fmt("\"theme\":{\"name\":\"%s\",\"bg\":\"#%06lx\",\"surface\":\"#%06lx\",\"border\":\"#%06lx\",", p->name,
          (unsigned long)p->bg, (unsigned long)p->surface, (unsigned long)p->border);
    j.fmt("\"text\":\"#%06lx\",\"dim\":\"#%06lx\",\"accent\":\"#%06lx\",\"good\":\"#%06lx\",\"bad\":\"#%06lx\"},",
          (unsigned long)p->text, (unsigned long)p->text_dim, (unsigned long)p->accent, (unsigned long)p->good,
          (unsigned long)p->bad);

    sysmon_t s;
    sysmon_get(&s);
    j.fmt("\"sys\":{\"cpu\":[%.1f,%.1f],\"temp\":%.1f,\"temp_min\":%.1f,\"temp_max\":%.1f,", s.cpu[0], s.cpu[1],
          s.temp_c, s.temp_min, s.temp_max);
    j.fmt("\"heap_free\":%lu,\"heap_total\":%lu,\"heap_min\":%lu,", (unsigned long)s.heap_free,
          (unsigned long)s.heap_total, (unsigned long)s.heap_min);
    j.fmt("\"psram_free\":%lu,\"psram_total\":%lu,", (unsigned long)s.psram_free, (unsigned long)s.psram_total);
    j.fmt("\"flash\":%lu,\"app_size\":%lu,\"app_part\":%lu,", (unsigned long)s.flash_size, (unsigned long)s.app_size,
          (unsigned long)s.app_part_size);
    j.fmt("\"batt_mv\":%d,\"batt_pct\":%d,\"usb\":%s,\"uptime\":%lu,\"tasks\":%d},", s.batt_mv, s.batt_pct,
          s.on_usb ? "true" : "false", (unsigned long)s.uptime_s, s.tasks);

    int n = sysmon_history(W->c0, W->c1, W->tc, SYSMON_HISTORY);
    j.raw("\"hist\":{\"cpu0\":");
    json_floats(j, W->c0, n);
    j.raw(",\"cpu1\":");
    json_floats(j, W->c1, n);
    j.raw(",\"temp\":");
    json_floats(j, W->tc, n);
    j.raw("},");

    wifi_conn_info_t w;
    bool up = wifi_mgr_conn_info(&w);
    static const char *STATES[] = {"idle", "connecting", "connected", "failed"};
    j.fmt("\"wifi\":{\"state\":\"%s\",", STATES[wifi_mgr_state()]);
    j.kv_str("text", wifi_mgr_state_text());
    mac_str(buf, sizeof(buf), w.mac);
    j.raw(",");
    j.kv_str("mac", buf);
    j.raw(",");
    j.kv_str("hostname", w.hostname);
    if (up) {
        j.raw(",");
        j.kv_str("ssid", w.ssid);
        mac_str(buf, sizeof(buf), w.bssid);
        j.raw(",");
        j.kv_str("bssid", buf);
        j.fmt(",\"rssi\":%d,\"channel\":%d,\"auth\":\"%s\"", w.rssi, w.channel, wifi_auth_str(w.authmode));
        ip_str(buf, sizeof(buf), w.ip.ip.addr);
        j.fmt(",\"ip\":\"%s\"", buf);
        ip_str(buf, sizeof(buf), w.ip.netmask.addr);
        j.fmt(",\"mask\":\"%s\"", buf);
        ip_str(buf, sizeof(buf), w.ip.gw.addr);
        j.fmt(",\"gw\":\"%s\"", buf);
        ip_str(buf, sizeof(buf), w.dns[0].addr);
        j.fmt(",\"dns\":\"%s\"", buf);
    }
    j.raw("},");

    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    j.fmt("\"time\":{\"valid\":%s,\"local\":\"%s\",\"zone\":\"%s\"},", time_sync_valid() ? "true" : "false", buf,
          time_sync_zone_name(g_settings.timezone));
    repeater_status_t rep;
    repeater_status(&rep);
    j.fmt("\"repeater\":{\"running\":%s,", rep.running ? "true" : "false");
    j.kv_str("ssid", rep.ssid);
    j.fmt(",\"open\":%s,\"upstream\":%s,", rep.open ? "true" : "false", rep.upstream_up ? "true" : "false");
    j.kv_str("upstream_ssid", rep.upstream_ssid);
    ip_str(buf, sizeof(buf), rep.ap_ip);
    j.fmt(",\"gw\":\"%s\",\"clients\":%d,\"wan_rx\":%llu,\"wan_tx\":%llu,\"lan_rx\":%llu,\"lan_tx\":%llu,\"peers\":[",
          buf, rep.clients, (unsigned long long)rep.wan_rx, (unsigned long long)rep.wan_tx,
          (unsigned long long)rep.lan_rx, (unsigned long long)rep.lan_tx);
    repeater_client_t peers[REP_MAX_CLIENTS];
    int np = repeater_clients(peers, REP_MAX_CLIENTS);
    for (int i = 0; i < np; i++) {
        ip_str(buf, sizeof(buf), peers[i].ip);
        j.fmt("%s{\"ip\":\"%s\"", i ? "," : "", buf);
        mac_str(buf, sizeof(buf), peers[i].mac);
        j.fmt(",\"mac\":\"%s\"", buf);
        const char *v = oui_vendor(peers[i].mac);
        j.raw(",");
        j.kv_str("vendor", v ? v : "");
        j.fmt(",\"rssi\":%d}", peers[i].rssi);
    }
    j.raw("]},");

    char sshuser[SSH_USER_MAX];
    ssh_server_user(sshuser, sizeof(sshuser));
    j.fmt("\"ssh\":{\"running\":%s,\"enabled\":%s,\"port\":%u,\"clients\":%d,",
          ssh_server_running() ? "true" : "false", ssh_server_enabled() ? "true" : "false", ssh_server_port(),
          ssh_server_clients());
    j.kv_str("user", sshuser);
    j.raw("},");

    /* FTP summary so the dashboard's FTP tile stays live on every tab, not
       only while the Files tab is polling /api/sd */
    ftp_stats_t fs;
    ftp_server_stats(&fs);
    j.fmt("\"ftp\":{\"running\":%s,\"port\":%u,\"active\":%u,\"sessions\":%lu,\"up\":%llu,\"down\":%llu,",
          fs.running ? "true" : "false", fs.port, fs.active, (unsigned long)fs.sessions,
          (unsigned long long)fs.bytes_up, (unsigned long long)fs.bytes_down);
    j.kv_str("user", g_settings.ftp_user);
    j.raw(",");
    j.kv_str("last_client", fs.last_client);
    j.raw("},");

    /* feature states for the dashboard tiles */
    j.fmt("\"netid\":{\"spoofed\":%s},", netid_spoofed() ? "true" : "false");
    attack_status_t bcn;
    wifi_attack_beacon_status(&bcn);
    j.fmt("\"beacon\":{\"running\":%s,\"pps\":%lu,\"frames\":%lu},", bcn.running ? "true" : "false",
          (unsigned long)bcn.pps, (unsigned long)bcn.frames);
    rogue_status_t rg;
    rogue_ap_status(&rg);
    j.fmt("\"rogue\":{\"running\":%s,\"clients\":%d,\"creds\":%d,\"dns\":%lu,\"http\":%lu,",
          rg.running ? "true" : "false", rg.clients, rg.cred_count,
          (unsigned long)rg.dns_hits, (unsigned long)rg.http_hits);
    j.raw("\"portal\":"); j.str(g_settings.rogue_portal_dir);          /* the configured source */
    j.raw(",\"active\":"); j.str(rg.portal);                           /* what it actually serves */
    j.raw(",\"items\":[");
    rogue_cred_t creds[ROGUE_MAX_CREDS];
    int ncreds = rogue_ap_creds(creds, ROGUE_MAX_CREDS);
    for (int i = 0; i < ncreds; i++) {
        if (i) j.raw(",");
        j.raw("{"); j.kv_str("user", creds[i].user);
        j.raw(","); j.kv_str("pass", creds[i].pass);
        j.fmt(",\"t\":%lu}", (unsigned long)creds[i].t_ms);
    }
    j.raw("]},");
    j.fmt("\"bt\":{\"scanning\":%s,\"scan\":%d,\"periph\":%s,\"broadcast\":%s,\"connected\":%s},",
          bt_scanning() ? "true" : "false", bt_scan_count(), bt_peripheral_running() ? "true" : "false",
          bt_broadcast_running() ? "true" : "false", bt_connected() ? "true" : "false");
    /* RF / attacks added to the web: deauth (single + flood-all), probe/karma,
       handshake capture and BLE advert spam */
    attack_status_t dth;
    wifi_attack_deauth_status(&dth);
    j.fmt("\"deauth\":{\"running\":%s,\"pps\":%lu,\"frames\":%lu,\"channel\":%d,\"all\":%d},",
          dth.running ? "true" : "false", (unsigned long)dth.pps, (unsigned long)dth.frames,
          dth.channel, wifi_attack_deauth_target_count());
    attack_status_t krm, prb;
    wifi_attack_karma_status(&krm);
    wifi_attack_probe_status(&prb);
    j.fmt("\"karma\":{\"running\":%s,\"ssids\":%d,\"frames\":%lu},",
          krm.running ? "true" : "false", wifi_attack_karma_ssids(), (unsigned long)krm.frames);
    j.fmt("\"probe\":{\"running\":%s,\"pps\":%lu,\"frames\":%lu},",
          prb.running ? "true" : "false", (unsigned long)prb.pps, (unsigned long)prb.frames);
    wifi_hs_status_t hss;
    wifi_hs_status(&hss);
    j.fmt("\"handshake\":{\"running\":%s,\"channel\":%d,\"eapol\":%lu,\"bursts\":%lu,\"deauth\":%s,\"bytes\":%llu,",
          hss.running ? "true" : "false", hss.channel, (unsigned long)hss.eapol,
          (unsigned long)hss.bursts, hss.auto_deauth ? "true" : "false", (unsigned long long)hss.pcap_bytes);
    j.raw("\"ssid\":"); j.str(hss.ssid);
    j.raw(",\"file\":"); j.str(hss.pcap_path);
    j.raw("},");
    j.fmt("\"blespam\":{\"running\":%s,\"mode\":%d,\"ads\":%lu},",
          bt_spam_running() ? "true" : "false", bt_spam_mode(), (unsigned long)bt_spam_count());
    wifi_pwn_status_t pwn;
    wifi_pwn_status(&pwn);
    j.fmt("\"pwn\":{\"running\":%s,\"channel\":%d,\"eapol\":%lu,\"uptime\":%lu,\"mood\":%d,\"bytes\":%llu,",
          pwn.running ? "true" : "false", pwn.channel, (unsigned long)pwn.eapol,
          (unsigned long)pwn.uptime_s, pwn.mood, (unsigned long long)pwn.pcap_bytes);
    j.raw("\"face\":"); j.str(wifi_pwn_face(pwn.mood));
    j.raw(",\"file\":"); j.str(pwn.pcap_path);
    j.raw("},");
    wifi_arp_status_t arp;
    wifi_arp_status(&arp);
    j.fmt("\"arp\":{\"running\":%s,\"two_way\":%s,\"packets\":%lu,", arp.running ? "true" : "false",
          arp.two_way ? "true" : "false", (unsigned long)arp.packets);
    j.fmt("\"victim\":\"%lu.%lu.%lu.%lu\",", (unsigned long)(arp.victim_ip & 0xff),
          (unsigned long)((arp.victim_ip >> 8) & 0xff), (unsigned long)((arp.victim_ip >> 16) & 0xff),
          (unsigned long)((arp.victim_ip >> 24) & 0xff));
    j.fmt("\"gateway\":\"%lu.%lu.%lu.%lu\"},", (unsigned long)(arp.gateway_ip & 0xff),
          (unsigned long)((arp.gateway_ip >> 8) & 0xff), (unsigned long)((arp.gateway_ip >> 16) & 0xff),
          (unsigned long)((arp.gateway_ip >> 24) & 0xff));
    badble_status_t bad;
    bt_badble_status(&bad);
    j.fmt("\"badble\":{\"active\":%s,\"state\":%d,\"notify\":%s,\"keys\":%lu,\"total\":%lu,",
          bad.active ? "true" : "false", bad.state, bad.notify_ready ? "true" : "false",
          (unsigned long)bad.keys_sent, (unsigned long)bad.total_keys);
    j.raw("\"statestr\":"); j.str(bt_badble_state_str(bad.state));
    j.raw(",\"name\":"); j.str(bad.adv_name);
    j.raw("},");
    sniff_stats_t sns;
    sniffer_stats(&sns);
    j.fmt("\"sniffer\":{\"running\":%s,\"total\":%lu,\"paused\":%s},", sniffer_running() ? "true" : "false",
          (unsigned long)sns.total, sns.paused ? "true" : "false");

    j.fmt("\"web\":{\"requests\":%lu,\"port\":80,\"running\":true,\"autostart\":%s,\"up\":%llu,\"down\":%llu,\"files\":%lu}}",
          (unsigned long)s_requests, g_settings.web_autostart ? "true" : "false", (unsigned long long)s_http_up,
          (unsigned long long)s_http_down, (unsigned long)s_http_files);
    return j.finish();
}

static esp_err_t h_aps(httpd_req_t *req)
{
    note_client(req);
    wifi_ap_record_t *aps = W->aps;
    int n = wifi_mgr_get_aps(aps, WIFI_MAX_APS);
    Json j(req);
    char buf[20];
    j.fmt("{\"scanning\":%s,\"aps\":[", wifi_mgr_scanning() ? "true" : "false");
    for (int i = 0; i < n; i++) {
        const wifi_ap_record_t &a = aps[i];
        j.raw(i ? ",{" : "{");
        j.kv_str("ssid", (const char *)a.ssid);
        mac_str(buf, sizeof(buf), a.bssid);
        j.raw(",");
        j.kv_str("bssid", buf);
        const char *v = oui_vendor(a.bssid);
        j.raw(",");
        j.kv_str("vendor", v ? v : "");
        j.fmt(",\"ch\":%d,\"bw\":%d,\"rssi\":%d,\"auth\":\"%s\",\"wps\":%s}", a.primary, wifi_ap_bandwidth_mhz(&a),
              a.rssi, wifi_auth_str(a.authmode), a.wps ? "true" : "false");
    }
    j.raw("]}");
    return j.finish();
}

static esp_err_t h_hosts(httpd_req_t *req)
{
    note_client(req);
    lan_host_t *hosts = W->hosts;
    int n = wifi_mgr_lan_hosts(hosts, LAN_MAX_HOSTS);
    int pct = 0;
    bool busy = wifi_mgr_lan_scanning(&pct);
    Json j(req);
    char buf[20];
    j.fmt("{\"scanning\":%s,\"progress\":%d,\"hosts\":[", busy ? "true" : "false", pct);
    for (int i = 0; i < n; i++) {
        ip_str(buf, sizeof(buf), hosts[i].ip);
        j.fmt("%s{\"ip\":\"%s\"", i ? "," : "", buf);
        mac_str(buf, sizeof(buf), hosts[i].mac);
        j.fmt(",\"mac\":\"%s\"", buf);
        const char *v = oui_vendor(hosts[i].mac);
        j.raw(",");
        j.kv_str("vendor", v ? v : "");
        j.fmt(",\"self\":%s,\"gw\":%s}", hosts[i].is_self ? "true" : "false", hosts[i].is_gateway ? "true" : "false");
    }
    j.raw("]}");
    return j.finish();
}

static esp_err_t h_ports(httpd_req_t *req)
{
    note_client(req);
    ps_open_t *open = W->open;
    ps_host_t *hosts = W->ps_hosts;
    ps_status_t st;
    portscan_status(&st);
    int no = portscan_results(open, PS_MAX_OPEN);
    int nh = portscan_hosts(hosts, PS_MAX_TARGETS);
    Json j(req);
    char buf[20];
    j.fmt("{\"running\":%s,\"hosts_done\":%d,\"hosts_total\":%d,\"ports_done\":%d,\"ports_total\":%d,\"elapsed_ms\":%lu,",
          st.running ? "true" : "false", st.hosts_done, st.hosts_total, st.ports_done, st.ports_total,
          (unsigned long)st.elapsed_ms);
    j.fmt("\"waiting_lan\":%s,\"profile\":\"%s\",", st.waiting_lan ? "true" : "false",
          portscan_profile_name((ps_profile_t)st.profile));
    j.raw("\"hosts\":[");
    for (int i = 0; i < nh; i++) {
        ip_str(buf, sizeof(buf), hosts[i].ip);
        j.fmt("%s{\"ip\":\"%s\",\"open\":%d,\"closed\":%d,\"filtered\":%d,\"done\":%s}", i ? "," : "", buf,
              hosts[i].open, hosts[i].closed, hosts[i].filtered, hosts[i].done ? "true" : "false");
    }
    j.raw("],\"open\":[");
    for (int i = 0; i < no; i++) {
        ip_str(buf, sizeof(buf), open[i].ip);
        j.fmt("%s{\"ip\":\"%s\",\"port\":%u,\"service\":\"%s\",\"rtt\":%u,", i ? "," : "", buf, open[i].port,
              portscan_service(open[i].port), open[i].rtt_ms);
        j.kv_str("banner", open[i].banner);
        j.raw("}");
    }
    j.raw("]}");
    return j.finish();
}

static uint32_t query_u32(httpd_req_t *req, const char *key, uint32_t def)
{
    char q[64], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return def;
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return def;
    return strtoul(v, nullptr, 10);
}

/* String query parameter, %XX- and '+'-decoded. False if missing. */
static bool query_str(httpd_req_t *req, const char *key, char *out, size_t len)
{
    char q[192], v[128];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return false;
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return false;
    size_t k = 0;
    for (const char *s = v; *s && k + 1 < len; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = {s[1], s[2], 0};
            out[k++] = (char)strtol(hex, nullptr, 16);
            s += 2;
        } else {
            out[k++] = *s == '+' ? ' ' : *s;
        }
    }
    out[k] = 0;
    return true;
}

static esp_err_t send_json(httpd_req_t *req, const char *status, const char *body)
{
    if (status) httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t h_packets(httpd_req_t *req)
{
    note_client(req);
    uint32_t since = query_u32(req, "since", 0);
    sniff_pkt_t &pkt = W->pkt;
    pkt_summary_t sum;
    sniff_stats_t st;
    sniffer_stats(&st);

    Json j(req);
    j.fmt("{\"running\":%s,\"mode\":\"%s\",\"filter\":\"%s\",\"channel\":%d,\"last\":%lu,",
          sniffer_running() ? "true" : "false", sniffer_mode() == SNIFF_MODE_LAN ? "lan" : "air",
          sniffer_filter_name(sniffer_filter()), sniffer_channel(), (unsigned long)sniffer_last_seq());
    j.fmt("\"stats\":{\"total\":%lu,\"stored\":%lu,\"bytes\":%llu,\"arp\":%lu,\"icmp\":%lu,\"tcp\":%lu,\"udp\":%lu,",
          (unsigned long)st.total, (unsigned long)st.stored, (unsigned long long)st.bytes, (unsigned long)st.arp,
          (unsigned long)st.icmp, (unsigned long)st.tcp, (unsigned long)st.udp);
    j.fmt("\"dns\":%lu,\"dhcp\":%lu,\"web\":%lu,\"http\":%lu,\"json\":%lu,", (unsigned long)st.dns,
          (unsigned long)st.dhcp, (unsigned long)st.web, (unsigned long)st.http, (unsigned long)st.json);
    j.fmt("\"mgmt\":%lu,\"data\":%lu,\"eapol\":%lu,\"other\":%lu,", (unsigned long)st.mgmt,
          (unsigned long)st.data, (unsigned long)st.eapol, (unsigned long)st.other);
    j.fmt("\"dropped\":%lu,\"msgs\":%lu,\"capacity\":%lu,\"oldest\":%lu,\"store_kb\":%lu,\"queue\":%lu,"
          "\"paused\":%s,\"free_internal\":%lu},",
          (unsigned long)st.dropped, (unsigned long)st.msgs, (unsigned long)st.capacity, (unsigned long)st.oldest,
          (unsigned long)st.store_kb, (unsigned long)st.queue_pct,
          st.paused ? "true" : "false", (unsigned long)st.free_internal);

    /* live PCAP-recorder state so the Capture tab (which polls this every ~1 s)
       can show a recording banner with the growing file size, on any tab */
    pcap_state_t ps;
    sniffer_pcap_state(&ps);
    j.fmt("\"pcap\":{\"recording\":%s,\"bytes\":%llu,\"frames\":%lu,\"dropped\":%lu,",
          ps.recording ? "true" : "false", (unsigned long long)ps.bytes,
          (unsigned long)ps.frames, (unsigned long)ps.dropped);
    j.kv_strz("path", ps.path, sizeof(ps.path));
    j.raw("},");

    /* oldest first, at most 100 frames newer than `since` */
    uint32_t last = sniffer_last_seq();
    uint32_t first = std::max<uint32_t>({since + 1, last > 99 ? last - 99 : 1, sniffer_first_seq()});
    j.raw("\"packets\":[");
    bool comma = false;
    for (uint32_t seq = first; seq <= last && seq != 0; seq++) {
        if (!sniffer_get(seq, &pkt)) continue;
        pkt_summarize(&pkt, &sum);
        j.fmt("%s{\"seq\":%lu,\"t\":%lu,\"len\":%u,\"dir\":\"%s\",\"osi\":%d,\"c\":%lu,\"rssi\":%d,",
              comma ? "," : "", (unsigned long)seq, (unsigned long)pkt.t_ms, pkt.len,
              pkt.src == SNIFF_SRC_TX ? "tx" : pkt.src == SNIFF_SRC_RX ? "rx" : "air", sum.top_osi,
              (unsigned long)sum.cls, pkt.rssi);
        j.kv_str("proto", sum.proto);
        j.raw(",");
        j.kv_str("src", sum.src);
        j.raw(",");
        j.kv_str("dst", sum.dst);
        j.raw(",");
        j.kv_str("info", sum.info);
        if (pkt.note[0]) {
            j.raw(",");
            j.kv_str("note", pkt.note);
        }
        if (pkt.msg) {
            j.fmt(",\"msg\":%lu,\"x\":%u,\"part\":%u", (unsigned long)pkt.msg, pkt.xflags, pkt.part);
            sniff_msg_t &m = W->msg;
            if ((pkt.xflags & SNIFF_X_HEAD) && sniffer_msg_info(pkt.msg, &m)) {
                j.fmt(",\"mbody\":%lu,\"mdone\":%s,\"mseg\":%u", (unsigned long)(m.raw_len > m.hdr_len ? m.raw_len - m.hdr_len : 0),
                      m.complete ? "true" : "false", m.segments);
                j.raw(",");
                j.kv_str("mtype", m.ctype);
            }
        }
        j.raw("}");
        comma = true;
    }
    j.raw("]}");
    return j.finish();
}

static void json_msg_meta(Json &j, const sniff_msg_t &m)
{
    j.fmt("\"id\":%lu,\"response\":%s,\"status\":%u,\"complete\":%s,\"truncated\":%s,\"gap\":%s,\"chunked\":%s,",
          (unsigned long)m.id, m.response ? "true" : "false", m.status, m.complete ? "true" : "false",
          m.truncated ? "true" : "false", m.gap ? "true" : "false", m.chunked ? "true" : "false");
    j.fmt("\"segments\":%u,\"head_seq\":%lu,\"last_seq\":%lu,\"req_id\":%lu,\"hdr_len\":%lu,\"raw_len\":%lu,\"content_length\":%ld,\"t\":%lu,",
          m.segments, (unsigned long)m.head_seq, (unsigned long)m.last_seq, (unsigned long)m.req_id,
          (unsigned long)m.hdr_len, (unsigned long)m.raw_len, (long)m.content_length, (unsigned long)m.t_ms);
    j.kv_str("method", m.method);
    j.raw(",");
    j.kv_str("path", m.path);
    j.raw(",");
    j.kv_str("host", m.host);
    j.raw(",");
    j.kv_str("ctype", m.ctype);
    j.raw(",");
    j.kv_str("encoding", m.encoding);
}

#define HTTPMSG_INFLATE_MAX (1024 * 1024)

/* GET /api/httpmsg?id=N: one reassembled HTTP message - headers plus the decoded
   (de-chunked, decompressed) body. &raw=1 returns just the body with its own
   Content-Type, so a browser tab can show it as-is. */
static esp_err_t h_httpmsg(httpd_req_t *req)
{
    note_client(req);
    uint32_t id = query_u32(req, "id", 0);
    sniff_msg_t &m = W->msg;
    if (!sniffer_msg_info(id, &m)) return send_json(req, "404 Not Found", "{\"error\":\"message no longer kept\"}");
    if (m.raw_len == 0) return send_json(req, "410 Gone", "{\"error\":\"the message data was dropped to make room\"}");
    if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < m.raw_len + 768 * 1024)
        return send_json(req, "503 Service Unavailable", "{\"error\":\"not enough free PSRAM right now\"}");
    uint8_t *raw = (uint8_t *)heap_caps_malloc(m.raw_len, MALLOC_CAP_SPIRAM);
    if (!raw) return send_json(req, "503 Service Unavailable", "{\"error\":\"out of memory\"}");
    int n = sniffer_msg_data(id, raw, m.raw_len);
    int hlen = 0, blen = 0;
    const char *note = nullptr;
    uint8_t *body = n > 0 ? pkt_http_body(raw, n, HTTPMSG_INFLATE_MAX, &hlen, &blen, &note) : nullptr;
    if (n > 0 && hlen > n) hlen = n;

    esp_err_t r;
    if (query_u32(req, "raw", 0)) {
        char ct[64];
        strlcpy(ct, m.ctype[0] ? m.ctype : "text/plain", sizeof(ct));
        char *paren = strstr(ct, " (JSON)");
        if (paren) strlcpy(ct, "application/json", sizeof(ct));
        httpd_resp_set_type(req, ct);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "Content-Security-Policy", "sandbox"); /* captured HTML must not run scripts here */
        r = httpd_resp_send(req, body ? (const char *)body : "", body ? blen : 0);
    } else {
        Json j(req);
        j.raw("{");
        json_msg_meta(j, m);
        j.fmt(",\"body_len\":%d,", blen);
        j.kv_str("note", note ? note : "");
        j.raw(",\"headers\":");
        j.str_n((const char *)raw, n > 0 ? hlen : 0);
        j.raw(",\"body\":");
        j.str_n(body ? (const char *)body : "", body ? blen : 0);
        j.raw("}");
        r = j.finish();
    }
    if (body) heap_caps_free(body);
    heap_caps_free(raw);
    return r;
}

static esp_err_t h_packet(httpd_req_t *req)
{
    note_client(req);
    sniff_pkt_t &pkt = W->pkt;
    pkt_layer_t *layers = W->layers;
    uint32_t seq = query_u32(req, "seq", 0);
    if (!sniffer_get(seq, &pkt)) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"error\":\"packet no longer in the buffer\"}");
    }
    int n = pkt_dissect(&pkt, layers, PKT_MAX_LAYERS);
    pkt_summary_t sum;
    pkt_summarize(&pkt, &sum);
    Json j(req);
    j.fmt("{\"seq\":%lu,\"len\":%u,\"caplen\":%u,\"cap_limit\":%d,\"t\":%lu,\"c\":%lu,\"dir\":\"%s\",",
          (unsigned long)seq, pkt.len, pkt.caplen, SNIFF_CAP, (unsigned long)pkt.t_ms, (unsigned long)sum.cls,
          pkt.src == SNIFF_SRC_TX ? "tx" : pkt.src == SNIFF_SRC_RX ? "rx" : "air");
    j.kv_str("proto", sum.proto);
    j.raw(",");
    j.kv_str("src", sum.src);
    j.raw(",");
    j.kv_str("dst", sum.dst);
    j.raw(",");
    j.kv_str("info", sum.info);
    j.raw(",");
    j.kv_str("note", pkt.note);
    j.fmt(",\"x\":%u,\"part\":%u,", pkt.xflags, pkt.part);
    sniff_msg_t &m = W->msg;
    if (pkt.msg && sniffer_msg_info(pkt.msg, &m)) {
        j.raw("\"msg\":{");
        json_msg_meta(j, m);
        j.raw("},");
    } else {
        j.raw("\"msg\":null,");
    }
    j.raw("\"layers\":[");
    for (int i = 0; i < n; i++) {
        const pkt_layer_t &l = layers[i];
        j.fmt("%s{\"osi\":%d,\"osi_name\":\"%s\",\"off\":%u,\"len\":%u,", i ? "," : "", l.osi, pkt_osi_name(l.osi),
              l.off, l.len);
        j.kv_str("name", l.name);
        j.raw(",\"fields\":[");
        for (int f = 0; f < l.nfields; f++) {
            j.raw(f ? ",[" : "[");
            j.str(l.f[f].k);
            j.raw(",");
            j.str(l.f[f].v);
            j.raw("]");
        }
        j.raw("]}");
    }
    j.raw("],");
    const char *kind = nullptr;
    int pl = pkt_payload(&pkt, W->payload, sizeof(W->payload), &kind);
    j.raw("\"payload_kind\":");
    j.str(kind);
    j.raw(",\"payload\":");
    j.str(pl > 0 ? W->payload : "");
    j.raw(",\"hex\":\"");
    for (int i = 0; i < pkt.caplen; i++) j.fmt("%02x", pkt.data[i]);
    j.raw("\"}");
    return j.finish();
}

/* ---------------- processes ---------------- */

static void json_proc(Json &j, const proc_t &p)
{
    j.fmt("{\"id\":%lu,", (unsigned long)p.id);
    j.kv_str("name", p.name);
    j.fmt(",\"cpu\":%u,\"st\":\"%s\",\"stat\":\"%c\",\"core\":%d,\"prio\":%u,\"base\":%u,", p.cpu,
          procs_state_name(&p), procs_state_letter(&p), p.core, p.prio, p.base_prio);
    j.fmt("\"stack\":%lu,\"ssz\":%lu,\"psram\":%s,\"rt\":%llu,\"idle\":%s,\"sys\":%s,\"stopped\":%s}",
          (unsigned long)p.stack_free, (unsigned long)p.stack_size, p.stack_psram ? "true" : "false",
          (unsigned long long)p.runtime_us, p.idle ? "true" : "false", p.system ? "true" : "false",
          p.stopped ? "true" : "false");
}

/* GET /api/tasks[?id=N]: the process table; with id, also that task's details + CPU history */
static esp_err_t h_tasks(httpd_req_t *req)
{
    note_client(req);
    uint32_t interval = 0;
    int n = procs_list(W->procs, PROC_MAX, &interval);
    uint32_t id = query_u32(req, "id", 0);
    sysmon_t s;
    sysmon_get(&s);
    Json j(req);
    j.fmt("{\"interval_us\":%lu,\"uptime\":%lu,\"cpu\":[%.1f,%.1f],\"mhz\":%lu,\"tasks\":[", (unsigned long)interval,
          (unsigned long)s.uptime_s, s.cpu[0], s.cpu[1], (unsigned long)s.cpu_freq_mhz);
    for (int i = 0; i < n; i++) {
        if (i) j.raw(",");
        json_proc(j, W->procs[i]);
    }
    j.raw("]");
    if (id) {
        const proc_t *p = nullptr;
        for (int i = 0; i < n; i++)
            if (W->procs[i].id == id) p = &W->procs[i];
        if (p) {
            j.raw(",\"task\":");
            json_proc(j, *p);
            j.fmt(",\"handle\":\"0x%08lx\",\"stack_base\":\"0x%08lx\",\"hist\":[", (unsigned long)p->handle,
                  (unsigned long)p->stack_base);
            int h = procs_history(id, W->hist, PROC_HIST);
            for (int i = 0; i < h; i++) j.fmt("%s%u", i ? "," : "", W->hist[i]);
            j.raw("]");
        } else {
            j.raw(",\"task\":null");
        }
    }
    j.raw("}");
    return j.finish();
}

/* POST /api/task?id=N&op=stop|cont|kill */
static esp_err_t h_task_op(httpd_req_t *req)
{
    note_client(req);
    char op[8] = "";
    uint32_t id = query_u32(req, "id", 0);
    query_str(req, "op", op, sizeof(op));
    proc_op_t o;
    if (strcmp(op, "stop") == 0) o = PROC_OP_STOP;
    else if (strcmp(op, "cont") == 0) o = PROC_OP_CONT;
    else if (strcmp(op, "kill") == 0) o = PROC_OP_KILL;
    else return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"op must be stop, cont or kill\"}");
    const char *err = procs_signal(id, o);
    if (!err) return send_json(req, nullptr, "{\"ok\":true}");
    char body[96];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
    return send_json(req, "409 Conflict", body);
}

/* ---------------- ping ---------------- */

static esp_err_t h_ping(httpd_req_t *req)
{
    note_client(req);
    netping_status_t &p = W->ping;
    netping_status(&p);
    Json j(req);
    j.fmt("{\"running\":%s,\"resolving\":%s,", p.running ? "true" : "false", p.resolving ? "true" : "false");
    j.kv_str("target", p.target);
    j.raw(",");
    j.kv_str("ip", p.ip);
    j.raw(",");
    j.kv_str("error", p.error);
    j.fmt(",\"count\":%d,\"sent\":%lu,\"received\":%lu,\"last\":%lu,\"min\":%lu,\"max\":%lu,\"avg\":%lu,\"ttl\":%d,",
          p.count, (unsigned long)p.sent, (unsigned long)p.received, (unsigned long)p.last_ms,
          (unsigned long)p.min_ms, (unsigned long)p.max_ms, p.received ? (unsigned long)(p.sum_ms / p.received) : 0UL,
          p.last_ttl);
    j.raw("\"hist\":[");
    for (int i = 0; i < p.nhist; i++) j.fmt("%s%d", i ? "," : "", p.hist[i]);
    j.raw("],\"lines\":[");
    for (int i = 0; i < p.nlines; i++) {
        if (i) j.raw(",");
        j.str(p.lines[i]);
    }
    j.raw("]}");
    return j.finish();
}

/* POST /api/ping?host=H[&count=N] starts, POST /api/ping?stop=1 stops */
static esp_err_t h_ping_op(httpd_req_t *req)
{
    note_client(req);
    if (query_u32(req, "stop", 0)) {
        netping_stop();
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    char host[64];
    if (!query_str(req, "host", host, sizeof(host))) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"host missing\"}");
    int count = (int)std::min<uint32_t>(query_u32(req, "count", 4), 1000);
    const char *err = netping_start(host, count);
    if (!err) return send_json(req, nullptr, "{\"ok\":true}");
    char body[160];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err);
    return send_json(req, "409 Conflict", body);
}

/* GET /api/resman lists the heavy features and current internal RAM; POST with
   ?stop=<key> stops one. Lets the dashboard offer to free memory when a feature
   will not start. */
static esp_err_t h_resman(httpd_req_t *req)
{
    note_client(req);
    if (req->method == HTTP_POST) {
        char key[16] = "";
        query_str(req, "stop", key, sizeof(key));
        for (int i = 0; i < RES_COUNT; i++) {
            const res_item_t *it = resman_item((res_id_t)i);
            if (it && strcmp(it->key, key) == 0) {
                resman_stop((res_id_t)i);
                return send_json(req, nullptr, "{\"ok\":true}");
            }
        }
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"unknown feature\"}");
    }
    Json j(req);
    j.fmt("{\"free\":%u,\"block\":%u,\"features\":[",
          (unsigned)resman_free_internal(), (unsigned)resman_largest_internal());
    for (int i = 0; i < RES_COUNT; i++) {
        const res_item_t *it = resman_item((res_id_t)i);
        j.fmt("%s{\"key\":\"%s\",", i ? "," : "", it->key);
        j.kv_str("name", it->name);
        j.fmt(",\"running\":%s}", resman_is_running((res_id_t)i) ? "true" : "false");
    }
    j.raw("]}");
    return j.finish();
}

/* ---------------- spectrum + CSI ---------------- */

static esp_err_t h_spectrum(httpd_req_t *req)
{
    note_client(req);
    spec_status_t &s = W->spec;
    spectrum_status(&s);
    Json j(req);
    j.fmt("{\"running\":%s,\"scan_mode\":%s,\"sweeps\":%lu,\"sweep_ms\":%lu,\"home\":%d,\"ch\":[",
          s.running ? "true" : "false", s.scan_mode ? "true" : "false", (unsigned long)s.sweeps,
          (unsigned long)s.sweep_ms, s.home_ch);
    for (int i = 0; i < SPEC_CH; i++) {
        const spec_ch_t &c = s.ch[i];
        j.fmt("%s{\"frames\":%lu,\"bad\":%lu,\"bytes\":%lu,\"dwell\":%u,", i ? "," : "", (unsigned long)c.frames,
              (unsigned long)c.bad, (unsigned long)c.bytes, c.dwell_ms);
        j.fmt("\"rssi\":%d,\"avg\":%d,\"noise\":%d,\"busy\":%u,\"aps\":%u,\"interf\":%u,\"peak\":%u}", c.rssi_max,
              c.rssi_avg, c.noise, c.busy, c.aps, c.interf, s.peak[i]);
    }
    /* waterfall rows, newest first, each 13 values */
    j.raw("],\"busy\":[");
    for (int r = 0; r < s.nhist; r++) {
        int idx = (s.head - 1 - r + SPEC_HIST * 2) % SPEC_HIST;
        j.raw(r ? ",[" : "[");
        for (int c = 0; c < SPEC_CH; c++) j.fmt("%s%u", c ? "," : "", s.busy_hist[idx][c]);
        j.raw("]");
    }
    j.raw("],\"rssi\":[");
    for (int r = 0; r < s.nhist; r++) {
        int idx = (s.head - 1 - r + SPEC_HIST * 2) % SPEC_HIST;
        j.raw(r ? ",[" : "[");
        for (int c = 0; c < SPEC_CH; c++) j.fmt("%s%d", c ? "," : "", s.rssi_hist[idx][c]);
        j.raw("]");
    }
    j.raw("],\"interf\":[");
    for (int r = 0; r < s.nhist; r++) {
        int idx = (s.head - 1 - r + SPEC_HIST * 2) % SPEC_HIST;
        j.raw(r ? ",[" : "[");
        for (int c = 0; c < SPEC_CH; c++) j.fmt("%s%u", c ? "," : "", s.interf_hist[idx][c]);
        j.raw("]");
    }
    j.raw("]}");
    return j.finish();
}

/* POST /api/spectrum?op=start|stop */
static esp_err_t h_spectrum_op(httpd_req_t *req)
{
    note_client(req);
    char op[12] = "";
    query_str(req, "op", op, sizeof(op));
    if (!strcmp(op, "stop")) {
        spectrum_stop();
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    if (!strcmp(op, "start")) {
        bool ok = spectrum_start();
        return send_json(req, ok ? nullptr : "409 Conflict", ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"could not start\"}");
    }
    return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"op must be start or stop\"}");
}

static esp_err_t h_csi(httpd_req_t *req)
{
    note_client(req);
    csi_status_t &c = W->csi;
    wifi_csi_status(&c);
    Json j(req);
    j.fmt("{\"running\":%s,\"connected\":%s,\"calibrating\":%s,\"calibrated\":%s,\"calib_pct\":%d,",
          c.running ? "true" : "false", c.connected ? "true" : "false", c.calibrating ? "true" : "false",
          c.calibrated ? "true" : "false", c.calib_pct);
    j.fmt("\"packets\":%lu,\"ignored\":%lu,\"rate\":%d,\"sc\":%d,\"rssi\":%d,\"traffic\":%d,\"traffic_set\":%d,",
          (unsigned long)c.packets, (unsigned long)c.ignored, c.rate_hz, c.subcarriers, c.rssi, c.traffic_hz,
          wifi_csi_traffic());
    j.fmt("\"pings\":%lu,\"pings_ok\":%lu,\"motion\":%d,\"presence\":%d,\"threshold\":%d,\"sens\":%d,",
          (unsigned long)c.pings_sent, (unsigned long)c.pings_ok, c.motion, c.presence, c.threshold,
          wifi_csi_sensitivity());
    j.fmt("\"moving\":%s,\"present\":%s,\"wave\":[", c.moving ? "true" : "false", c.present ? "true" : "false");
    for (int i = 0; i < CSI_WAVE_LEN; i++) j.fmt("%s%d", i ? "," : "", c.wave[(c.wave_head + i) % CSI_WAVE_LEN]);
    j.raw("],\"pwave\":[");
    for (int i = 0; i < CSI_WAVE_LEN; i++) j.fmt("%s%d", i ? "," : "", c.pwave[(c.wave_head + i) % CSI_WAVE_LEN]);
    /* heat map, oldest row first, each row 52 bytes as hex */
    j.raw("],\"heat\":[");
    for (int t = 0; t < CSI_HEAT_LEN; t++) {
        const uint8_t *row = c.heat[(c.heat_head + t) % CSI_HEAT_LEN];
        char hex[CSI_SC * 2 + 1];
        for (int i = 0; i < CSI_SC; i++) snprintf(hex + i * 2, 3, "%02x", row[i]);
        j.raw(t ? ",\"" : "\"");
        j.raw(hex);
        j.raw("\"");
    }
    j.raw("]}");
    return j.finish();
}

/* POST /api/csi?op=start|stop|calibrate[&rate=Hz][&sens=0..100] */
static esp_err_t h_csi_op(httpd_req_t *req)
{
    note_client(req);
    char op[12] = "", v[8];
    query_str(req, "op", op, sizeof(op));
    if (query_str(req, "rate", v, sizeof(v))) wifi_csi_set_traffic(atoi(v));
    if (query_str(req, "sens", v, sizeof(v))) wifi_csi_set_sensitivity(atoi(v));
    bool ok = true;
    if (!strcmp(op, "start")) ok = wifi_csi_start();
    else if (!strcmp(op, "stop")) wifi_csi_stop();
    else if (!strcmp(op, "calibrate")) wifi_csi_calibrate();
    return send_json(req, ok ? nullptr : "409 Conflict", ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"could not start CSI\"}");
}

static esp_err_t h_scan(httpd_req_t *req)
{
    note_client(req);
    bool ok = wifi_mgr_scan_start();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

/* ---------------- SD file browser ---------------- */

/* Normalize a user-supplied /virtual path and produce the absolute path under
   /sdcard. Rejects "../" escapes by resolving them inside the virtual root. */
static bool vol_resolve(const char *mount, const char *virt, char *out, size_t outlen, char *virt_norm, size_t vlen)
{
    char tmp[256];
    strlcpy(tmp, virt && *virt ? virt : "/", sizeof(tmp));
    if (tmp[0] != '/') { memmove(tmp + 1, tmp, strlen(tmp) + 1); tmp[0] = '/'; }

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
    if (virt_norm) {
        if (pn == 0) strlcpy(virt_norm, "/", vlen);
        else {
            virt_norm[0] = 0;
            for (int i = 0; i < pn; i++) { strlcat(virt_norm, "/", vlen); strlcat(virt_norm, parts[i], vlen); }
        }
    }
    strlcpy(out, mount, outlen);
    for (int i = 0; i < pn; i++) { strlcat(out, "/", outlen); strlcat(out, parts[i], outlen); }
    return true;
}

static bool sd_resolve(const char *virt, char *out, size_t outlen, char *virt_norm, size_t vlen)
{
    return vol_resolve(SDCARD_MOUNT, virt, out, outlen, virt_norm, vlen);
}

/* Log an SD/HTTP file event into the shared server log so the dashboard's
   one log panel shows web uploads/downloads too, not only FTP. */
static void sd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void sd_log(const char *fmt, ...)
{
    char line[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ftp_server_log_add(line);
}

static bool sd_check_mounted(httpd_req_t *req)
{
    sd_status_t st;
    sdcard_status(&st);
    if (!st.mounted) {
        /* Not probed yet? Kick off a probe so the next poll finds it. The user
           most often lands on the Files tab before ever opening the SD screen
           on the device, so without this the first upload always fails. */
        if (st.state == SD_ST_UNKNOWN) sdcard_probe_async();
        send_json(req, "503 Service Unavailable",
                  st.state == SD_ST_NO_CARD ? "{\"ok\":false,\"error\":\"No SD card in the slot\"}"
                  : st.state == SD_ST_PROBING ? "{\"ok\":false,\"error\":\"Still probing the card, try again in a second\"}"
                  : st.state == SD_ST_FORMATTING ? "{\"ok\":false,\"error\":\"Card is being formatted\"}"
                  : "{\"ok\":false,\"error\":\"SD card not mounted (open the SD card screen on the device once to probe it)\"}");
        return false;
    }
    return true;
}

static esp_err_t h_sd_status(httpd_req_t *req)
{
    note_client(req);
    sd_status_t st;
    sdcard_status(&st);
    Json j(req);
    const char *states[] = {"unknown","probing","no_card","ready","formatting","error"};
    j.fmt("{\"state\":\"%s\",\"mounted\":%s,", states[st.state <= 5 ? st.state : 0], st.mounted ? "true" : "false");
    j.kv_strz("name", st.name, sizeof(st.name)); j.raw(",");
    j.kv_strz("type", st.type, sizeof(st.type)); j.raw(",");
    j.kv_strz("fs", st.fs, sizeof(st.fs));
    j.fmt(",\"capacity\":%llu,\"total\":%llu,\"free\":%llu,\"mfg\":%d,",
          (unsigned long long)st.capacity, (unsigned long long)st.total, (unsigned long long)st.free, st.mfg_id);
    const char *vendor = sdcard_vendor(st.mfg_id);
    j.kv_str("vendor", vendor ? vendor : "");
    ftp_stats_t f;
    ftp_server_stats(&f);
    j.fmt(",\"ftp\":{\"running\":%s,\"port\":%u,\"sessions\":%lu,\"active\":%u,\"up\":%llu,\"down\":%llu,",
          f.running ? "true" : "false", f.port, (unsigned long)f.sessions, f.active,
          (unsigned long long)f.bytes_up, (unsigned long long)f.bytes_down);
    j.fmt("\"autostart\":%s,", g_settings.ftp_autostart ? "true" : "false");
    j.kv_strz("last_client", f.last_client, sizeof(f.last_client));
    j.raw(",");
    j.kv_strz("user", g_settings.ftp_user, sizeof(g_settings.ftp_user));
    j.raw(",");
    /* password sent to the local dashboard so the user can copy it into
       Filezilla; the page lives on the private Wi-Fi only */
    j.kv_strz("pass", g_settings.ftp_pass, sizeof(g_settings.ftp_pass));
    j.raw("},");
    /* PCAP recorder status */
    pcap_state_t pc;
    sniffer_pcap_state(&pc);
    j.fmt("\"pcap\":{\"recording\":%s,\"bytes\":%llu,\"frames\":%lu,\"dropped\":%lu,",
          pc.recording ? "true" : "false", (unsigned long long)pc.bytes, (unsigned long)pc.frames,
          (unsigned long)pc.dropped);
    j.kv_strz("path", pc.path, sizeof(pc.path));
    j.raw(",");
    j.kv_strz("err", pc.last_err, sizeof(pc.last_err));
    j.fmt(",\"target\":\"%s\"", g_settings.capture_target == CAPTURE_TO_FLASH ? "flash" : "sd");
    j.raw("}}");
    return j.finish();
}

/* POST /api/sd/pcap/op?op=start|stop */
static esp_err_t h_pcap_op(httpd_req_t *req)
{
    note_client(req);
    char op[16] = "";
    query_str(req, "op", op, sizeof(op));
    if (!strcmp(op, "target")) {
        char to[8] = "";
        query_str(req, "to", to, sizeof(to));
        g_settings.capture_target = !strcmp(to, "flash") ? CAPTURE_TO_FLASH : CAPTURE_TO_SD;
        app_settings_save();
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    if (!strcmp(op, "start")) {
        if (!sniffer_running())
            return send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"start the sniffer first\"}");
        /* flash target does not need the SD card mounted */
        if (g_settings.capture_target == CAPTURE_TO_SD && !sd_check_mounted(req)) return ESP_OK;
        bool ok = sniffer_pcap_start();
        sd_log("PCAP recording %s (%s)", ok ? "started" : "FAILED to start",
               g_settings.capture_target == CAPTURE_TO_FLASH ? "flash" : "SD");
        return send_json(req, ok ? nullptr : "500 Internal Server Error",
                         ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"could not open pcap file\"}");
    }
    if (!strcmp(op, "stop")) {
        sniffer_pcap_stop();
        sd_log("PCAP recording stopped");
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"op must be start, stop or target\"}");
}

static esp_err_t h_sd_list(httpd_req_t *req)
{
    note_client(req);
    if (!sd_check_mounted(req)) return ESP_OK;
    char path[256] = "/";
    query_str(req, "path", path, sizeof(path));
    char disk[300], virt[256];
    sd_resolve(path, disk, sizeof(disk), virt, sizeof(virt));
    DIR *d = opendir(disk);
    if (!d) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"cannot open directory\"}");
    Json j(req);
    j.raw("{\"path\":");
    j.str(virt);
    j.raw(",\"items\":[");
    struct dirent *e;
    bool first = true;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[700];
        /* disk is up to 300, d_name up to 256; give the join buffer ample
           room so -Werror=format-truncation is satisfied */
        strlcpy(full, disk, sizeof(full));
        strlcat(full, "/", sizeof(full));
        strlcat(full, e->d_name, sizeof(full));
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (!first) j.raw(",");
        first = false;
        j.raw("{");
        j.kv_str("name", e->d_name);
        j.fmt(",\"dir\":%s,\"size\":%lld,\"mtime\":%lld}",
              S_ISDIR(st.st_mode) ? "true" : "false",
              (long long)st.st_size, (long long)st.st_mtime);
    }
    closedir(d);
    j.raw("]}");
    return j.finish();
}

static esp_err_t h_sd_download(httpd_req_t *req)
{
    note_client(req);
    if (!sd_check_mounted(req)) return ESP_OK;
    char path[256] = "";
    if (!query_str(req, "path", path, sizeof(path)))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"path missing\"}");
    char disk[300];
    sd_resolve(path, disk, sizeof(disk), nullptr, 0);
    /* Serialize with other card traffic and borrow the shared internal DMA
       buffer, so a download never competes with an upload or a pcap flush for
       internal RAM. Short wait: if the card is busy, tell the client to retry. */
    if (!sdcard_io_lock(8000))
        return send_json(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"card busy, try again\"}");
    FILE *f = fopen(disk, "rb");
    if (!f) { sdcard_io_unlock(); return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not found\"}"); }
    httpd_resp_set_type(req, "application/octet-stream");
    /* keep the filename in Content-Disposition so "Save as" offers the right name */
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char cd[320];
    snprintf(cd, sizeof(cd), "attachment; filename=\"%s\"", name);
    httpd_resp_set_hdr(req, "Content-Disposition", cd);
    size_t bufsz = 0;
    char *buf = (char *)sdcard_io_buf(&bufsz);
    if (!buf) { fclose(f); sdcard_io_unlock(); return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"no io buffer\"}"); }
    size_t r;
    while ((r = fread(buf, 1, bufsz, f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, r) != ESP_OK) break; /* client closed */
        s_http_down += r;
    }
    fclose(f);
    sdcard_io_unlock();
    httpd_resp_send_chunk(req, nullptr, 0);
    return ESP_OK;
}

/* Raw body upload. The browser sends one file at a time as the request body,
   path is given by ?path=/dir/filename.ext. A matching POST /api/sd/cancel
   aborts the transfer in progress and removes the partial file. */
static volatile bool s_upload_cancel;
static char s_upload_path[300];   /* disk path of the upload in flight, "" if none */

static esp_err_t h_sd_upload(httpd_req_t *req)
{
    note_client(req);
    if (!sd_check_mounted(req)) return ESP_OK;
    char path[256] = "";
    if (!query_str(req, "path", path, sizeof(path)))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"path missing\"}");
    char disk[300];
    sd_resolve(path, disk, sizeof(disk), nullptr, 0);
    /* Only one upload at a time, and serialized against downloads/pcap so the
       SDMMC driver never needs a second large internal DMA buffer. */
    if (!sdcard_io_lock(8000))
        return send_json(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"card busy (another transfer running)\"}");
    s_upload_cancel = false;
    strlcpy(s_upload_path, disk, sizeof(s_upload_path));
    FILE *f = fopen(disk, "wb");
    if (!f) { s_upload_path[0] = 0; sdcard_io_unlock(); return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"cannot create file\"}"); }
    size_t cap = 0;
    char *buf = (char *)sdcard_io_buf(&cap);
    if (!buf) { fclose(f); unlink(disk); s_upload_path[0] = 0; sdcard_io_unlock(); return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"no io buffer\"}"); }
    size_t remaining = req->content_len;   /* size_t: a multi-GB upload isn't truncated */
    size_t total = remaining;
    int timeouts = 0;
    const char *err_status = nullptr, *err_body = nullptr;
    while (remaining > 0) {
        if (s_upload_cancel) { err_status = "499 Client Closed"; err_body = "{\"ok\":false,\"error\":\"cancelled\"}"; break; }
        int r = httpd_req_recv(req, buf, remaining > cap ? cap : remaining);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 60) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
            err_status = "400 Bad Request"; err_body = "{\"ok\":false,\"error\":\"recv failed or timed out\"}"; break;
        }
        timeouts = 0;
        if (fwrite(buf, 1, r, f) != (size_t)r) {
            err_status = "507 Insufficient Storage"; err_body = "{\"ok\":false,\"error\":\"write failed (card full?)\"}"; break;
        }
        remaining -= r;
        s_http_up += r;
    }
    if (err_status) {
        fclose(f);
        unlink(disk);         /* drop the partial file */
        s_upload_path[0] = 0;
        sdcard_io_unlock();
        const char *name = strrchr(path, '/'); name = name ? name + 1 : path;
        sd_log("HTTP upload FAILED: %s [%s]", name, err_status);
        return send_json(req, err_status, err_body);
    }
    /* flush + fsync so the file is durably on the card before the 200 OK */
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    s_upload_path[0] = 0;
    sdcard_io_unlock();
    {
        const char *name = strrchr(path, '/'); name = name ? name + 1 : path;
        s_http_files++;
        sd_log("HTTP upload OK: %s (%llu B)", name, (unsigned long long)total);
    }
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":true,\"bytes\":%llu}", (unsigned long long)total);
    return send_json(req, nullptr, body);
}

/* POST /api/sd/cancel aborts the upload in flight (the handler deletes the
   partial file and releases the lock itself). */
static esp_err_t h_sd_cancel(httpd_req_t *req)
{
    note_client(req);
    s_upload_cancel = true;
    sd_log("HTTP upload cancelled by user");
    return send_json(req, nullptr, "{\"ok\":true}");
}

/* delete / mkdir / rename, the same for both drives:
   ?op=delete&path=X[&rec=1]  |  ?op=mkdir&path=X  |  ?op=rename&path=X&to=Y
   A folder that is not empty is only deleted with rec=1. */
static esp_err_t vol_op(httpd_req_t *req, const char *mount)
{
    char op[16] = "", path[256] = "", path2[256] = "";
    query_str(req, "op", op, sizeof(op));
    query_str(req, "path", path, sizeof(path));
    query_str(req, "to", path2, sizeof(path2));
    char disk[300], virt[256];
    vol_resolve(mount, path, disk, sizeof(disk), virt, sizeof(virt));
    const char *drive = !strcmp(mount, FLASHFS_MOUNT) ? "flash" : "SD";
    const char *nm = strrchr(virt, '/') + 1;
    if (!nm[0]) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"that is the drive itself\"}");
    int rc;
    const char *err;
    if (!strcmp(op, "delete")) {
        struct stat st;
        if (stat(disk, &st) != 0) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not found\"}");
        bool dir = S_ISDIR(st.st_mode);
        rc = dir ? (query_u32(req, "rec", 0) ? fs_remove_tree(disk) : rmdir(disk)) : unlink(disk);
        err = dir ? "{\"ok\":false,\"error\":\"folder not deleted (not empty, or a file in it is open)\"}"
                  : "{\"ok\":false,\"error\":\"delete failed (is the file open?)\"}";
    } else if (!strcmp(op, "mkdir")) {
        rc = mkdir(disk, 0755);
        err = "{\"ok\":false,\"error\":\"mkdir failed (exists already?)\"}";
    } else if (!strcmp(op, "rename")) {
        char disk2[300];
        vol_resolve(mount, path2, disk2, sizeof(disk2), nullptr, 0);
        rc = rename(disk, disk2);
        err = "{\"ok\":false,\"error\":\"rename failed\"}";
    } else {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"op must be delete, mkdir or rename\"}");
    }
    sd_log("%s %s %s: %s", drive, op, nm, rc == 0 ? "ok" : "failed");
    return send_json(req, rc == 0 ? nullptr : "409 Conflict", rc == 0 ? "{\"ok\":true}" : err);
}

static esp_err_t h_sd_op(httpd_req_t *req)
{
    note_client(req);
    if (!sd_check_mounted(req)) return ESP_OK;
    return vol_op(req, SDCARD_MOUNT);
}

/* GET /api/ftp/log?since=N returns the recent server events, newest first.
   Uses the ftp_server ring buffer so the browser sees the same lines the
   on-device Web screen shows. */
static esp_err_t h_ftp_log(httpd_req_t *req)
{
    note_client(req);
    uint32_t since = query_u32(req, "since", 0);
    char *buf = (char *)heap_caps_malloc(FTP_LOG_MAX * FTP_LOG_LINE, MALLOC_CAP_DEFAULT);
    if (!buf) return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"oom\"}");
    uint32_t next = 0;
    int n = ftp_server_logs(since, buf, FTP_LOG_MAX, &next);
    Json j(req);
    j.fmt("{\"next\":%lu,\"lines\":[", (unsigned long)next);
    for (int i = 0; i < n; i++) {
        if (i) j.raw(",");
        j.str(buf + i * FTP_LOG_LINE);
    }
    j.raw("]}");
    free(buf);
    return j.finish();
}

/* POST /api/ftp?op=start|stop|creds[&user=X&pass=Y&port=N&autostart=0|1] */
static esp_err_t h_ftp_op(httpd_req_t *req)
{
    note_client(req);
    char op[16] = "";
    query_str(req, "op", op, sizeof(op));
    if (!strcmp(op, "start")) {
        bool ok = ftp_server_start();
        return send_json(req, ok ? nullptr : "409 Conflict",
                         ok ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"could not start\"}");
    }
    if (!strcmp(op, "stop")) {
        ftp_server_stop();
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    if (!strcmp(op, "creds")) {
        char u[33] = "", p[65] = "", port[8] = "", as[4] = "";
        if (query_str(req, "user", u, sizeof(u)) && u[0]) strlcpy(g_settings.ftp_user, u, sizeof(g_settings.ftp_user));
        if (query_str(req, "pass", p, sizeof(p))) strlcpy(g_settings.ftp_pass, p, sizeof(g_settings.ftp_pass));
        if (query_str(req, "port", port, sizeof(port))) {
            int v = atoi(port);
            if (v > 0 && v < 65536) g_settings.ftp_port = (uint16_t)v;
        }
        if (query_str(req, "autostart", as, sizeof(as))) {
            g_settings.ftp_autostart = (as[0] == '1' || as[0] == 't');
        }
        app_settings_save();
        return send_json(req, nullptr, "{\"ok\":true}");
    }
    return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"op must be start, stop or creds\"}");
}

/* ---------------- internal-flash (LittleFS) file browser ---------------- */

/* content type from extension, so the file viewer renders text/HTML/images inline */
static const char *web_mime(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot) return "text/plain; charset=utf-8";
    if (!strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm")) return "text/html; charset=utf-8";
    if (!strcasecmp(dot, ".css")) return "text/css; charset=utf-8";
    if (!strcasecmp(dot, ".js") || !strcasecmp(dot, ".mjs")) return "application/javascript; charset=utf-8";
    if (!strcasecmp(dot, ".json")) return "application/json; charset=utf-8";
    if (!strcasecmp(dot, ".csv")) return "text/csv; charset=utf-8";
    if (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".log") || !strcasecmp(dot, ".md"))
        return "text/plain; charset=utf-8";
    if (!strcasecmp(dot, ".png")) return "image/png";
    if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) return "image/jpeg";
    if (!strcasecmp(dot, ".gif")) return "image/gif";
    if (!strcasecmp(dot, ".svg")) return "image/svg+xml";
    if (!strcasecmp(dot, ".ico")) return "image/x-icon";
    if (!strcasecmp(dot, ".pcap")) return "application/vnd.tcpdump.pcap";
    return "application/octet-stream";
}

static bool flash_check(httpd_req_t *req)
{
    if (flashfs_mount()) return true;
    send_json(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"internal flash storage not available\"}");
    return false;
}

static esp_err_t h_flash_list(httpd_req_t *req)
{
    note_client(req);
    if (!flash_check(req)) return ESP_OK;
    char path[256] = "/";
    query_str(req, "path", path, sizeof(path));
    char disk[300], virt[256];
    vol_resolve(FLASHFS_MOUNT, path, disk, sizeof(disk), virt, sizeof(virt));
    DIR *d = opendir(disk);
    if (!d) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"cannot open directory\"}");
    Json j(req);
    size_t total = 0, used = 0;
    flashfs_info(&total, &used);
    j.raw("{\"path\":");
    j.str(virt);
    j.fmt(",\"total\":%llu,\"used\":%llu,\"items\":[", (unsigned long long)total, (unsigned long long)used);
    struct dirent *e;
    bool first = true;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[700];
        strlcpy(full, disk, sizeof(full));
        strlcat(full, "/", sizeof(full));
        strlcat(full, e->d_name, sizeof(full));
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (!first) j.raw(",");
        first = false;
        j.raw("{");
        j.kv_str("name", e->d_name);
        j.fmt(",\"dir\":%s,\"size\":%lld,\"mtime\":%lld}",
              S_ISDIR(st.st_mode) ? "true" : "false",
              (long long)st.st_size, (long long)st.st_mtime);
    }
    closedir(d);
    j.raw("]}");
    return j.finish();
}

static esp_err_t h_flash_file(httpd_req_t *req)
{
    note_client(req);
    if (!flash_check(req)) return ESP_OK;
    char path[256] = "";
    if (!query_str(req, "path", path, sizeof(path)))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"path missing\"}");
    char disk[300];
    vol_resolve(FLASHFS_MOUNT, path, disk, sizeof(disk), nullptr, 0);
    FILE *f = fopen(disk, "rb");
    if (!f) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not found\"}");
    bool dl = query_u32(req, "dl", 0) != 0;
    httpd_resp_set_type(req, dl ? "application/octet-stream" : web_mime(path));
    const char *name = strrchr(path, '/'); name = name ? name + 1 : path;
    if (dl) {
        char cd[320];
        snprintf(cd, sizeof(cd), "attachment; filename=\"%s\"", name);
        httpd_resp_set_hdr(req, "Content-Disposition", cd);
    }
    char *buf = (char *)malloc(2048);
    if (!buf) { fclose(f); return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"oom\"}"); }
    size_t r;
    while ((r = fread(buf, 1, 2048, f)) > 0) {
        if (httpd_resp_send_chunk(req, buf, r) != ESP_OK) break;
        s_http_down += r;
    }
    free(buf);
    fclose(f);
    httpd_resp_send_chunk(req, nullptr, 0);
    return ESP_OK;
}

static esp_err_t h_flash_upload(httpd_req_t *req)
{
    note_client(req);
    if (!flash_check(req)) return ESP_OK;
    char path[256] = "";
    if (!query_str(req, "path", path, sizeof(path)))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"path missing\"}");
    char disk[300];
    vol_resolve(FLASHFS_MOUNT, path, disk, sizeof(disk), nullptr, 0);
    FILE *f = fopen(disk, "wb");
    if (!f) return send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"cannot create file (does the folder exist? is the flash full?)\"}");
    char *buf = (char *)malloc(2048);
    if (!buf) { fclose(f); unlink(disk); return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"oom\"}"); }
    size_t remaining = req->content_len, total = remaining;
    const char *err_status = nullptr, *err_body = nullptr;
    int timeouts = 0;
    while (remaining > 0) {
        int r = httpd_req_recv(req, buf, remaining > 2048 ? 2048 : remaining);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 60) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
            err_status = "400 Bad Request"; err_body = "{\"ok\":false,\"error\":\"recv failed or timed out\"}"; break;
        }
        timeouts = 0;
        if (fwrite(buf, 1, r, f) != (size_t)r) {
            err_status = "507 Insufficient Storage"; err_body = "{\"ok\":false,\"error\":\"write failed (flash full?)\"}"; break;
        }
        remaining -= r;
        s_http_up += r;
    }
    free(buf);
    const char *name = strrchr(path, '/'); name = name ? name + 1 : path;
    if (err_status) {
        fclose(f); unlink(disk);
        sd_log("HTTP upload FAILED (flash): %s [%s]", name, err_status);
        return send_json(req, err_status, err_body);
    }
    fflush(f); fsync(fileno(f)); fclose(f);
    s_http_files++;
    sd_log("HTTP upload OK (flash): %s (%llu B)", name, (unsigned long long)total);
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":true,\"bytes\":%llu}", (unsigned long long)total);
    return send_json(req, nullptr, body);
}

static esp_err_t h_flash_op(httpd_req_t *req)
{
    note_client(req);
    if (!flash_check(req)) return ESP_OK;
    return vol_op(req, FLASHFS_MOUNT);
}

/* GET /api/flash/parts - the whole flash chip region by region: bootloader,
   partition table and every partition, with the occupied bytes where known
   ("used" is -1 otherwise). */
static esp_err_t h_flash_parts(httpd_req_t *req)
{
    note_client(req);
    flash_region_t r[FLASHMAP_MAX];
    uint32_t chip = 0;
    int n = flashmap_list(r, FLASHMAP_MAX, &chip, true);
    const esp_partition_t *running = esp_ota_get_running_partition();
    Json j(req);
    j.fmt("{\"chip\":%lu,\"parts\":[", (unsigned long)chip);
    for (int i = 0; i < n; i++) {
        j.raw(i ? ",{" : "{");
        j.kv_strz("label", r[i].label, sizeof(r[i].label));
        j.fmt(",\"type\":\"%s\",\"sub\":\"%s\",\"size\":%lu,\"addr\":%lu", r[i].type, r[i].sub,
              (unsigned long)r[i].size, (unsigned long)r[i].addr);
        j.fmt(",\"used\":%lld,\"running\":%s}", (long long)r[i].used, r[i].p && r[i].p == running ? "true" : "false");
    }
    j.raw("]}");
    return j.finish();
}

/* GET /api/flash/part/read?label=X&off=N&len=M - a READ-ONLY hex preview of a
   partition's raw bytes (max 512 B per call). Lets NVS / phy_init / coredump /
   factory etc. be inspected from the browser; reading never changes anything. */
static esp_err_t h_flash_part_read(httpd_req_t *req)
{
    note_client(req);
    char label[24] = "";
    query_str(req, "label", label, sizeof(label));
    flash_region_t rg;
    if (!flashmap_find(label, &rg)) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"no such partition\"}");
    uint32_t off = query_u32(req, "off", 0);
    uint32_t len = query_u32(req, "len", 256);
    if (off >= rg.size) off = 0;
    if (len < 1) len = 1;
    if (len > 512) len = 512;
    if (off + len > rg.size) len = rg.size - off;
    static uint8_t buf[512];
    /* the bootloader and the partition table lie outside every partition */
    esp_err_t re = rg.p ? esp_partition_read(rg.p, off, buf, len) : esp_flash_read(nullptr, buf, rg.addr + off, len);
    if (re != ESP_OK)
        return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"partition read failed\"}");
    static const char HEX[] = "0123456789abcdef";
    static char line[512 * 2 + 1];
    for (uint32_t i = 0; i < len; i++) { line[i * 2] = HEX[buf[i] >> 4]; line[i * 2 + 1] = HEX[buf[i] & 0xf]; }
    line[len * 2] = 0;
    Json j(req);
    j.fmt("{\"ok\":true,\"off\":%lu,\"len\":%lu,\"size\":%lu,\"hex\":\"",
          (unsigned long)off, (unsigned long)len, (unsigned long)rg.size);
    j.raw(line);
    j.raw("\"}");
    return j.finish();
}

/* POST /api/flash/part/erase?label=X - format / erase a DATA partition. App
   (firmware) partitions and the running partition are refused. The live settings
   store 'nvs' is refused too, because wiping it under the running firmware would
   destabilise it (use a factory reset / re-flash for that). The bootloader and the
   partition table are not partitions, so they are refused too. "storage" is cleanly
   reformatted; everything else is raw-erased (read only at boot, so this is safe
   live - phy_init recalibrates, otadata re-selects the factory app, next boot). */
static esp_err_t h_flash_part_erase(httpd_req_t *req)
{
    note_client(req);
    char label[24] = "";
    query_str(req, "label", label, sizeof(label));
    flash_region_t rg;
    if (flashmap_find(label, &rg) && !rg.p)
        return send_json(req, "403 Forbidden", "{\"ok\":false,\"error\":\"refusing: without the bootloader and the partition table the board cannot start\"}");
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, label);
    if (!p) return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"no such partition\"}");
    if (p->type == ESP_PARTITION_TYPE_APP)
        return send_json(req, "403 Forbidden", "{\"ok\":false,\"error\":\"refusing to erase a firmware (app) partition - that is the program itself\"}");
    if (p == esp_ota_get_running_partition())
        return send_json(req, "403 Forbidden", "{\"ok\":false,\"error\":\"refusing to erase the running partition\"}");
    if (p->subtype == ESP_PARTITION_SUBTYPE_DATA_NVS && !strcmp(p->label, "nvs"))
        return send_json(req, "403 Forbidden",
                         "{\"ok\":false,\"error\":\"the 'nvs' settings store is in use by the running firmware; wiping it live would break it. Use a factory reset or re-flash to clear settings.\"}");
    esp_err_t e;
    const char *note = "erased";
    if (!strcmp(p->label, FLASHFS_LABEL)) {
        pcap_state_t pc;
        sniffer_pcap_state(&pc);
        if (pc.recording && !strncmp(pc.path, FLASHFS_MOUNT "/", strlen(FLASHFS_MOUNT) + 1))
            return send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"a capture is being recorded there - stop it first\"}");
        e = flashfs_format() ? ESP_OK : ESP_FAIL;
        note = "formatted - the drive is now empty";
    } else {
        e = esp_partition_erase_range(p, 0, p->size);
        if (p->subtype == ESP_PARTITION_SUBTYPE_DATA_PHY) note = "erased - the radio recalibrates on the next boot";
    }
    Json j(req);
    j.fmt("{\"ok\":%s,", e == ESP_OK ? "true" : "false");
    j.key("label"); j.str(p->label); j.raw(",");
    j.key(e == ESP_OK ? "msg" : "error"); j.str(e == ESP_OK ? note : esp_err_to_name(e));
    j.raw("}");
    if (e != ESP_OK) httpd_resp_set_status(req, "500 Internal Server Error");
    return j.finish();
}

static const char *nvs_type_name(nvs_type_t t)
{
    switch (t) {
    case NVS_TYPE_U8: return "u8";
    case NVS_TYPE_I8: return "i8";
    case NVS_TYPE_U16: return "u16";
    case NVS_TYPE_I16: return "i16";
    case NVS_TYPE_U32: return "u32";
    case NVS_TYPE_I32: return "i32";
    case NVS_TYPE_U64: return "u64";
    case NVS_TYPE_I64: return "i64";
    case NVS_TYPE_STR: return "str";
    case NVS_TYPE_BLOB: return "blob";
    default: return "?";
    }
}

/* GET /api/flash/nvs - the 'nvs' settings partition shown the natural way: as a
   key-value store (namespace / key / type / value), not raw bytes. Read-only. */
static esp_err_t h_flash_nvs(httpd_req_t *req)
{
    note_client(req);
    Json j(req);
    j.raw("{\"ok\":true,\"entries\":[");
    nvs_iterator_t it = nullptr;
    esp_err_t err = nvs_entry_find("nvs", nullptr, NVS_TYPE_ANY, &it);
    bool first = true;
    int count = 0;
    while (err == ESP_OK && count < 400) {
        nvs_entry_info_t info;
        nvs_entry_info(it, &info);
        if (!first) j.raw(",");
        first = false;
        count++;
        j.raw("{");
        j.kv_strz("ns", info.namespace_name, sizeof(info.namespace_name)); j.raw(",");
        j.kv_strz("key", info.key, sizeof(info.key)); j.raw(",");
        j.key("type"); j.str(nvs_type_name(info.type)); j.raw(",");
        /* read the value for simple types; show a size for blobs */
        char val[160];
        val[0] = 0;
        bool have = false;
        nvs_handle_t h;
        if (nvs_open(info.namespace_name, NVS_READONLY, &h) == ESP_OK) {
            switch (info.type) {
            case NVS_TYPE_U8:  { uint8_t v;  if (nvs_get_u8(h, info.key, &v)  == ESP_OK) { snprintf(val, sizeof(val), "%u", v); have = true; } break; }
            case NVS_TYPE_I8:  { int8_t v;   if (nvs_get_i8(h, info.key, &v)  == ESP_OK) { snprintf(val, sizeof(val), "%d", v); have = true; } break; }
            case NVS_TYPE_U16: { uint16_t v; if (nvs_get_u16(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%u", v); have = true; } break; }
            case NVS_TYPE_I16: { int16_t v;  if (nvs_get_i16(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%d", v); have = true; } break; }
            case NVS_TYPE_U32: { uint32_t v; if (nvs_get_u32(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%lu", (unsigned long)v); have = true; } break; }
            case NVS_TYPE_I32: { int32_t v;  if (nvs_get_i32(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%ld", (long)v); have = true; } break; }
            case NVS_TYPE_U64: { uint64_t v; if (nvs_get_u64(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%llu", (unsigned long long)v); have = true; } break; }
            case NVS_TYPE_I64: { int64_t v;  if (nvs_get_i64(h, info.key, &v) == ESP_OK) { snprintf(val, sizeof(val), "%lld", (long long)v); have = true; } break; }
            case NVS_TYPE_STR: {
                size_t n = 0;
                if (nvs_get_str(h, info.key, nullptr, &n) == ESP_OK && n <= sizeof(val))
                    have = nvs_get_str(h, info.key, val, &n) == ESP_OK;
                else if (n > sizeof(val)) { snprintf(val, sizeof(val), "<string, %u bytes>", (unsigned)n); have = true; }
                break;
            }
            case NVS_TYPE_BLOB: {
                size_t n = 0;
                nvs_get_blob(h, info.key, nullptr, &n);
                snprintf(val, sizeof(val), "<blob, %u bytes>", (unsigned)n);
                have = true;
                break;
            }
            default: break;
            }
            nvs_close(h);
        }
        j.key("val");
        if (have) j.str_z(val, sizeof(val));
        else j.raw("null");
        j.raw("}");
        err = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    j.raw("]}");
    return j.finish();
}

/* GET /api/flash/appdesc?label=X - human-readable firmware info for an app
   (factory / OTA) partition: project, version, build date/time, IDF version and
   the ELF SHA-256, parsed from the app descriptor the build embeds. Read-only.
   No label -> the running firmware. */
static esp_err_t h_flash_appdesc(httpd_req_t *req)
{
    note_client(req);
    char label[24] = "";
    query_str(req, "label", label, sizeof(label));
    if (!strcmp(label, FLASHMAP_BOOT)) {
        esp_bootloader_desc_t b;
        if (esp_ota_get_bootloader_description(nullptr, &b) != ESP_OK)
            return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"this bootloader carries no description\"}");
        Json j(req);
        j.raw("{\"ok\":true,\"boot\":true,");
        j.kv_strz("idf", b.idf_ver, sizeof(b.idf_ver)); j.raw(",");
        j.kv_strz("date", b.date_time, sizeof(b.date_time));
        j.fmt(",\"version\":%lu,\"secure_version\":%u}", (unsigned long)b.version, b.secure_version);
        return j.finish();
    }
    const esp_partition_t *p = label[0]
        ? esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label)
        : esp_ota_get_running_partition();
    if (!p || p->type != ESP_PARTITION_TYPE_APP)
        return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"not an app partition\"}");
    esp_app_desc_t d;
    if (esp_ota_get_partition_description(p, &d) != ESP_OK)
        return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"no firmware image here (empty slot)\"}");
    char sha[65];
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { sha[i * 2] = HEX[d.app_elf_sha256[i] >> 4]; sha[i * 2 + 1] = HEX[d.app_elf_sha256[i] & 0xf]; }
    sha[64] = 0;
    Json j(req);
    j.raw("{\"ok\":true,");
    j.kv_strz("project", d.project_name, sizeof(d.project_name)); j.raw(",");
    j.kv_strz("version", d.version, sizeof(d.version)); j.raw(",");
    j.kv_strz("idf", d.idf_ver, sizeof(d.idf_ver)); j.raw(",");
    j.kv_strz("date", d.date, sizeof(d.date)); j.raw(",");
    j.kv_strz("time", d.time, sizeof(d.time)); j.raw(",");
    j.key("sha256"); j.str(sha); j.raw(",");
    j.fmt("\"secure_version\":%lu,\"size\":%lu,\"running\":%s}",
          (unsigned long)d.secure_version, (unsigned long)p->size,
          p == esp_ota_get_running_partition() ? "true" : "false");
    return j.finish();
}

/* ---------------- unified feature control ---------------- */

static esp_err_t ctl_result(httpd_req_t *req, bool ok, const char *err)
{
    if (ok) return send_json(req, nullptr, "{\"ok\":true}");
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", err ? err : "could not start");
    return send_json(req, "409 Conflict", body);
}

/* Stops the server from outside its own task: httpd_stop() waits for the running
   handler, so calling it from one would deadlock. The delay lets the reply out. */
static void http_stop_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(500));
    web_server_stop();
    vTaskDelete(nullptr);
}

/* GET /api/ssh/help - the commands of the SSH console, from the console's own table */
static esp_err_t h_ssh_help(httpd_req_t *req)
{
    note_client(req);
    int n = 0;
    const cli_cmd_t *c = cli_commands(&n);
    Json j(req);
    j.raw("{\"commands\":[");
    for (int i = 0; i < n; i++) {
        j.raw(i ? ",{" : "{");
        j.kv_str("group", c[i].group); j.raw(",");
        j.kv_str("name", c[i].name); j.raw(",");
        j.kv_str("alias", c[i].alias ? c[i].alias : ""); j.raw(",");
        j.kv_str("args", c[i].args); j.raw(",");
        j.kv_str("desc", c[i].desc);
        j.raw("}");
    }
    j.raw("]}");
    return j.finish();
}

static bool parse_mac(const char *s, uint8_t out[6])
{
    int v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; i++) {
        if (v[i] < 0 || v[i] > 255) return false;
        out[i] = (uint8_t)v[i];
    }
    return true;
}

/* POST /api/ctl?f=<feature>&op=<start|stop|...>&...
   One place to start/stop every feature the dashboard exposes. Note: starting an
   attack/AP feature (rogue, repeater, beacon) changes the Wi-Fi mode and will drop
   the browser's own link - the UI warns before calling these. */
static esp_err_t h_ctl(httpd_req_t *req)
{
    note_client(req);
    char f[16] = "", op[16] = "";
    query_str(req, "f", f, sizeof(f));
    query_str(req, "op", op, sizeof(op));
    bool start = !strcmp(op, "start"), stop = !strcmp(op, "stop");

    if (!strcmp(f, "sniffer")) {
        if (start) return ctl_result(req, sniffer_start(SNIFF_MODE_LAN), "could not start (low internal RAM?)");
        if (stop) { sniffer_stop(); return ctl_result(req, true, nullptr); }
    } else if (!strcmp(f, "lan")) {
        if (start) return ctl_result(req, wifi_mgr_lan_scan_start(), "could not start discovery");
    } else if (!strcmp(f, "ports")) {
        if (stop) { portscan_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            uint32_t ips[LAN_MAX_HOSTS];
            int n = 0;
            char ipq[20] = "";
            if (query_str(req, "ip", ipq, sizeof(ipq)) && ipq[0]) {
                uint32_t a = inet_addr(ipq);
                if (a != INADDR_NONE) ips[n++] = a;
            } else {
                int nh = wifi_mgr_lan_hosts(W->hosts, LAN_MAX_HOSTS);
                for (int i = 0; i < nh && n < LAN_MAX_HOSTS; i++)
                    if (!W->hosts[i].is_self) ips[n++] = W->hosts[i].ip;
                if (n == 0) {
                    wifi_conn_info_t info;
                    if (wifi_mgr_conn_info(&info)) ips[n++] = info.ip.gw.addr;
                }
            }
            if (n == 0) return ctl_result(req, false, "no hosts - run LAN discovery first");
            ps_profile_t prof = (ps_profile_t)query_u32(req, "profile", PS_PROFILE_TOP);
            return ctl_result(req, portscan_start(ips, n, prof), "could not start");
        }
    } else if (!strcmp(f, "http")) {
        if (stop) {
            bool ok = xTaskCreate(http_stop_task, "httpstop", 3072, nullptr, 3, nullptr) == pdPASS;
            return ctl_result(req, ok, "not enough memory");
        }
    } else if (!strcmp(f, "ssh")) {
        if (start) return ctl_result(req, ssh_server_start(), "could not start");
        if (stop) { ssh_server_stop(); return ctl_result(req, true, nullptr); }
    } else if (!strcmp(f, "repeater")) {
        if (stop) { repeater_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char ssid[33] = "", pass[65] = "";
            query_str(req, "ssid", ssid, sizeof(ssid));
            query_str(req, "pass", pass, sizeof(pass));
            if (!ssid[0]) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"ssid required\"}");
            return ctl_result(req, repeater_start(ssid, pass[0] ? pass : nullptr), "could not start");
        }
    } else if (!strcmp(f, "beacon")) {
        if (stop) { wifi_attack_beacon_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char prefix[33] = "";
            query_str(req, "prefix", prefix, sizeof(prefix));
            int count = (int)query_u32(req, "count", 24);
            return ctl_result(req, wifi_attack_beacon_start(prefix[0] ? prefix : "FreeWiFi", count), "could not start");
        }
    } else if (!strcmp(f, "deauth")) {
        if (stop) { wifi_attack_deauth_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char bssid[20] = "";
            if (query_str(req, "bssid", bssid, sizeof(bssid)) && bssid[0]) {
                uint8_t b[6];
                if (!parse_mac(bssid, b)) return ctl_result(req, false, "bad bssid");
                return ctl_result(req, wifi_attack_deauth_start(b, (uint8_t)query_u32(req, "ch", 0), nullptr),
                                  "could not start");
            }
            /* no target given: flood every scanned AP */
            int na = wifi_mgr_get_aps(W->aps, WIFI_MAX_APS);
            if (na < 1) return ctl_result(req, false, "no APs - run a scan first");
            static wifi_deauth_target_t tg[WIFI_MAX_APS];
            int n = na > ATTACK_MAX_TARGETS ? ATTACK_MAX_TARGETS : na;
            for (int i = 0; i < n; i++) {
                memcpy(tg[i].bssid, W->aps[i].bssid, 6);
                tg[i].channel = W->aps[i].primary;
            }
            return ctl_result(req, wifi_attack_deauth_all_start(tg, n), "could not start");
        }
    } else if (!strcmp(f, "probe")) {
        if (stop) { wifi_attack_probe_stop(); return ctl_result(req, true, nullptr); }
        if (start) return ctl_result(req, wifi_attack_probe_start("WiFi", 0), "could not start");
    } else if (!strcmp(f, "karma")) {
        if (stop) { wifi_attack_karma_stop(); return ctl_result(req, true, nullptr); }
        if (start) return ctl_result(req, wifi_attack_karma_start(), "could not start");
    } else if (!strcmp(f, "pwn")) {
        if (stop) { wifi_pwn_stop(); return ctl_result(req, true, nullptr); }
        if (start) return ctl_result(req, wifi_pwn_start(), "could not start (radio busy?)");
    } else if (!strcmp(f, "handshake")) {
        if (stop) { wifi_hs_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char bssid[20] = "";
            uint8_t b[6];
            if (!query_str(req, "bssid", bssid, sizeof(bssid)) || !parse_mac(bssid, b))
                return ctl_result(req, false, "bssid required");
            int ch = (int)query_u32(req, "ch", 0);
            if (ch < 1 || ch > 14) return ctl_result(req, false, "ch 1..14 required");
            char ssid[33] = "";
            query_str(req, "ssid", ssid, sizeof(ssid));
            return ctl_result(req, wifi_hs_start(b, ssid, (uint8_t)ch, query_u32(req, "deauth", 0) != 0),
                              "could not start (radio busy?)");
        }
    } else if (!strcmp(f, "arp")) {
        if (stop) { wifi_arp_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char ipq[20] = "";
            if (!query_str(req, "ip", ipq, sizeof(ipq)) || !ipq[0]) return ctl_result(req, false, "ip required");
            uint32_t ip = inet_addr(ipq);
            if (ip == INADDR_NONE) return ctl_result(req, false, "bad ip");
            uint8_t mac[6] = {0};
            char macq[20] = "";
            if (query_str(req, "mac", macq, sizeof(macq)) && macq[0]) parse_mac(macq, mac);
            bool two = query_u32(req, "two", 1) != 0;
            return ctl_result(req, wifi_arp_start(ip, mac, two), "could not start (not connected / MAC unresolved?)");
        }
    } else if (!strcmp(f, "badble")) {
        if (stop) { bt_badble_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char name[32] = "";
            query_str(req, "name", name, sizeof(name));
            size_t clen = req->content_len; /* the DuckyScript arrives in the POST body */
            if (clen > 1023) return ctl_result(req, false, "payload too large (max 1 KB)");
            char *script = nullptr;
            if (clen > 0) {
                script = (char *)heap_caps_calloc(1, clen + 1, MALLOC_CAP_SPIRAM);
                if (!script) return ctl_result(req, false, "out of memory");
                size_t got = 0;
                while (got < clen) {
                    int r = httpd_req_recv(req, script + got, clen - got);
                    if (r <= 0) { free(script); return ctl_result(req, false, "body read failed"); }
                    got += r;
                }
            }
            bool ok = bt_badble_start(script ? script : "DELAY 400\nSTRING Hello from an ESP32-S3 BLE keyboard.\n",
                                      name[0] ? name : nullptr);
            free(script);
            return ctl_result(req, ok, "could not start (BLE busy?)");
        }
    } else if (!strcmp(f, "rogue")) {
        /* ?src=none|flash|sd [&dir=folder] chooses the captive-portal source and
           persists it; op=portal just saves the choice, start also applies it */
        char src[8] = "";
        if (query_str(req, "src", src, sizeof(src)) && src[0]) {
            char dir[64] = "portal";
            query_str(req, "dir", dir, sizeof(dir));
            while (dir[0] == '/') memmove(dir, dir + 1, strlen(dir)); /* folder, no leading / */
            if (!strcmp(src, "flash"))
                snprintf(g_settings.rogue_portal_dir, sizeof(g_settings.rogue_portal_dir), "%s/%s", FLASHFS_MOUNT, dir);
            else if (!strcmp(src, "sd"))
                snprintf(g_settings.rogue_portal_dir, sizeof(g_settings.rogue_portal_dir), "%s/%s", SDCARD_MOUNT, dir);
            else
                g_settings.rogue_portal_dir[0] = 0;
            app_settings_save();
        }
        if (!strcmp(op, "portal")) return ctl_result(req, true, nullptr);
        if (stop) { rogue_ap_stop(); return ctl_result(req, true, nullptr); }
        if (start) {
            char ssid[33] = "";
            query_str(req, "ssid", ssid, sizeof(ssid));
            return ctl_result(req, rogue_ap_start(ssid[0] ? ssid : "Free WiFi", g_settings.rogue_portal_dir),
                              "could not start");
        }
    } else if (!strcmp(f, "netid")) {
        if (!strcmp(op, "spoof")) return ctl_result(req, netid_randomize(), "failed");
        if (!strcmp(op, "restore")) return ctl_result(req, netid_restore(), "failed");
    } else if (!strcmp(f, "bt")) {
        char mode[12] = "";
        query_str(req, "mode", mode, sizeof(mode));
        if (start) {
            if (!strcmp(mode, "scan")) return ctl_result(req, bt_scan_start(), "could not start");
            if (!strcmp(mode, "periph")) return ctl_result(req, bt_peripheral_start(nullptr), "could not start");
            if (!strcmp(mode, "broadcast")) return ctl_result(req, bt_broadcast_start(), "could not start");
            if (!strcmp(mode, "spam")) return ctl_result(req, bt_spam_start((int)query_u32(req, "sub", BT_SPAM_ALL)), "could not start");
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"mode must be scan, periph, broadcast or spam\"}");
        }
        if (stop) {
            if (!strcmp(mode, "scan")) bt_scan_stop();
            else if (!strcmp(mode, "periph")) bt_peripheral_stop();
            else if (!strcmp(mode, "broadcast")) bt_broadcast_stop();
            else if (!strcmp(mode, "spam")) bt_spam_stop();
            else { bt_scan_stop(); bt_broadcast_stop(); bt_spam_stop(); }
            return ctl_result(req, true, nullptr);
        }
    } else if (!strcmp(f, "wifi")) {
        if (!strcmp(op, "connect")) {
            char ssid[33] = "", pass[65] = "";
            query_str(req, "ssid", ssid, sizeof(ssid));
            query_str(req, "pass", pass, sizeof(pass));
            if (!ssid[0]) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"ssid required\"}");
            wifi_mgr_connect(ssid, pass[0] ? pass : nullptr);
            return ctl_result(req, true, nullptr);
        }
        if (!strcmp(op, "disconnect")) { wifi_mgr_disconnect(); return ctl_result(req, true, nullptr); }
    }
    return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"unknown feature/op\"}");
}

/* ---------------- flight radar ---------------- */

static const char *loc_src_key(int src)
{
    switch (src) {
    case FL_LOC_WIFI: return "wifi";
    case FL_LOC_IP: return "ip";
    case FL_LOC_MANUAL: return "manual";
    default: return "none";
    }
}

/* Starts the radar worker on demand; answers 503 with "need" when memory is short. */
static bool flights_ensure(httpd_req_t *req)
{
    fl_start_t r = flights_start();
    if (r == FL_START_OK) return true;
    char body[200];
    if (r == FL_START_NO_INTERNAL)
        snprintf(body, sizeof(body), "{\"ok\":false,\"need\":\"internal\",\"error\":\"not enough internal RAM (%u KB free)\"}",
                 (unsigned)(resman_free_internal() / 1024));
    else if (r == FL_START_NO_PSRAM)
        snprintf(body, sizeof(body), "{\"ok\":false,\"need\":\"psram\",\"error\":\"not enough PSRAM (%u KB free, ~2 MB needed)\"}",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    else
        snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"could not start the radar task\"}");
    send_json(req, "503 Service Unavailable", body);
    return false;
}

/* GET /api/flights?r=<radius nm the browser view needs>&c=<lat,lon of its centre>
   Status, location and the aircraft list (nearest first) with the predicted
   closest approach. Polling this keeps the board querying adsb.lol. */
static esp_err_t h_flights(httpd_req_t *req)
{
    note_client(req);
    if (!flights_ensure(req)) return ESP_OK;
    char rq[8] = "", cq[32] = "";
    int r = query_str(req, "r", rq, sizeof(rq)) ? atoi(rq) : 0;
    double clat = NAN, clon = NAN;
    if (query_str(req, "c", cq, sizeof(cq))) {
        char *e1 = nullptr, *e2 = nullptr;
        double la = strtod(cq, &e1);
        if (e1 && (*e1 == ',' || *e1 == ' ')) {
            double lo = strtod(e1 + 1, &e2);
            if (e2 != e1 + 1 && fabs(la) <= 85 && fabs(lo) <= 180) {
                clat = la;
                clon = lo;
            }
        }
    }
    flights_web_touch(r, clat, clon);
    flights_persist();

    flights_status_t st;
    flights_status(&st);
    int64_t fetched = 0;
    int n = flights_get(W->flights, FL_MAX, &fetched);
    int64_t now = esp_timer_get_time();
    /* seconds since the data was received: the page dead-reckons from there */
    double since = fetched ? (now - fetched) / 1e6 : 0;

    Json j(req);
    j.fmt("{\"ok\":true,\"running\":%s,\"online\":%s,\"locating\":%s,\"fetching\":%s,",
          st.running ? "true" : "false", st.online ? "true" : "false", st.locating ? "true" : "false",
          st.fetching ? "true" : "false");
    if (st.have_loc) {
        j.fmt("\"loc\":{\"lat\":%.5f,\"lon\":%.5f,\"acc\":%.0f,\"src\":\"%s\",", st.lat, st.lon, st.acc_m,
              loc_src_key(st.src));
        j.kv_str("city", st.city);
        j.raw("},");
    } else {
        j.raw("\"loc\":null,");
    }
    /* (Json::fmt formats into 160 bytes: keep each call short) */
    j.fmt("\"count\":%d,\"total\":%d,\"radius\":%d,\"age\":%.1f,\"quota\":%d,\"reset\":%d,", st.count, st.total,
          st.radius_nm, st.updated_us ? (now - st.updated_us) / 1e6 : -1.0, st.quota_left, st.quota_reset_s);
    j.fmt("\"next\":%d,\"interval\":%d,\"style\":%d,\"key\":%s,\"bad\":%s,", st.next_fetch_s, st.interval_s,
          g_settings.fl_style, g_settings.fl_key[0] ? "true" : "false", st.msg_bad ? "true" : "false");
    j.kv_str("msg", st.msg);
    j.fmt(",\"units\":%d,\"zone\":%d,\"hide_gnd\":%s,\"alerts\":%s,", g_settings.fl_units, g_settings.fl_zone_km,
          g_settings.fl_hide_gnd ? "true" : "false", g_settings.fl_alerts ? "true" : "false");
    j.kv_str("watch", g_settings.fl_watch);
    j.raw(",\"favs\":[");
    for (int i = 0, k = 0; i < FL_FAV_MAX; i++) {
        const fl_fav_t &f = g_settings.fl_fav[i];
        if (!f.name[0]) continue;
        j.fmt("%s{\"i\":%d,\"lat\":%.5f,\"lon\":%.5f,", k++ ? "," : "", i, f.lat, f.lon);
        j.kv_str("n", f.name);
        j.raw("}");
    }
    j.raw("]");
    j.fmt(",\"since\":%.1f,\"ac\":[", since);
    for (int i = 0; i < n; i++) {
        const flight_t &f = W->flights[i];
        j.fmt("%s{\"hex\":\"%06lx\",", i ? "," : "", (unsigned long)f.icao);
        j.kv_str("fl", f.flight);
        j.raw(",");
        j.kv_str("r", f.reg);
        j.raw(",");
        j.kv_str("t", f.type);
        j.raw(",");
        j.kv_str("sq", f.squawk);
        j.raw(",");
        j.kv_str("al", fl_airline(f.flight));
        if (fl_watch_match(f, g_settings.fl_watch)) j.raw(",\"w\":true");
        if (f.trk_rate != 0) j.fmt(",\"tr\":%.2f", f.trk_rate);
        j.fmt(",\"cat\":\"%s\",\"lat\":%.5f,\"lon\":%.5f,", f.cat, f.lat, f.lon);
        if (f.alt_ft == FL_ALT_NONE) j.raw("\"alt\":null,");
        else j.fmt("\"alt\":%ld,", (long)f.alt_ft);
        j.fmt("\"gnd\":%s,\"gs\":%.0f,", f.ground ? "true" : "false", f.gs_kt);
        if (f.has_track) j.fmt("\"trk\":%.1f,", f.track);
        else j.raw("\"trk\":null,");
        j.fmt("\"vr\":%.0f,\"age\":%.1f,\"d\":%.2f,\"b\":%.0f,\"em\":%s,\"mlat\":%s,", f.vrate_fpm, f.age_s,
              f.dist_km, f.brg, f.emergency ? "true" : "false", f.mlat ? "true" : "false");
        if (f.cpa_s > 0) j.fmt("\"cpa\":{\"d\":%.2f,\"t\":%.0f,\"b\":%.0f}}", f.cpa_km, f.cpa_s, f.cpa_brg);
        else j.raw("\"cpa\":null}");
    }
    j.raw("]}");
    return j.finish();
}

/* POST /api/flights?op=locate | set&lat=&lon= | refresh | key&key= | interval&s= | style&s= |
   units&v=0|1|2 | zone&km= | gnd&on= | alerts&on= | watch&v= | fav_add&name=[&lat=&lon=] | fav_del&i= | fav_use&i= |
   sat&on= | starlink&on= | satalert&on= | satel&v= | satlead&v= | satids&v= */
static esp_err_t h_flights_op(httpd_req_t *req)
{
    note_client(req);
    char op[12] = "";
    query_str(req, "op", op, sizeof(op));
    if (!flights_ensure(req)) return ESP_OK;
    if (!strcmp(op, "locate")) {
        flights_locate();
    } else if (!strcmp(op, "refresh")) {
        flights_refresh_now();
    } else if (!strcmp(op, "set")) {
        char la[20] = "", lo[20] = "";
        query_str(req, "lat", la, sizeof(la));
        query_str(req, "lon", lo, sizeof(lo));
        char *e1 = nullptr, *e2 = nullptr;
        double lat = strtod(la, &e1), lon = strtod(lo, &e2);
        if (e1 == la || e2 == lo || fabs(lat) > 85 || fabs(lon) > 180)
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"lat/lon out of range\"}");
        flights_set_manual(lat, lon);
        flights_persist();
    } else if (!strcmp(op, "key")) {
        char k[sizeof(g_settings.fl_key)] = "";
        query_str(req, "key", k, sizeof(k));
        strlcpy(g_settings.fl_key, k, sizeof(g_settings.fl_key));
        app_settings_save();
        flights_refresh_now();
    } else if (!strcmp(op, "interval") || !strcmp(op, "style")) {
        char v[8] = "";
        query_str(req, "s", v, sizeof(v));
        int x = atoi(v);
        if (op[0] == 'i') {
            if (x < 5 || x > 255) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"5-255 s\"}");
            g_settings.fl_interval_s = (uint8_t)x;
        } else {
            if (x < 0 || x >= MAP_STYLE_COUNT) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"bad style\"}");
            g_settings.fl_style = (uint8_t)x;
        }
        app_settings_save();
    } else if (!strcmp(op, "units")) {
        char v[4] = "";
        query_str(req, "v", v, sizeof(v));
        int x = atoi(v);
        if (!v[0] || x < 0 || x > 2) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"units 0-2\"}");
        g_settings.fl_units = (uint8_t)x;
        app_settings_save();
    } else if (!strcmp(op, "zone")) {
        char v[8] = "";
        query_str(req, "km", v, sizeof(v));
        int x = atoi(v);
        if (x < 1 || x > 100) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"1-100 km\"}");
        g_settings.fl_zone_km = (uint8_t)x;
        app_settings_save();
    } else if (!strcmp(op, "gnd") || !strcmp(op, "alerts")) {
        char v[4] = "";
        query_str(req, "on", v, sizeof(v));
        bool on = v[0] == '1' || v[0] == 't';
        if (op[0] == 'g') g_settings.fl_hide_gnd = on;
        else g_settings.fl_alerts = on;
        app_settings_save();
    } else if (!strcmp(op, "watch")) {
        char v[sizeof(g_settings.fl_watch)] = "";
        query_str(req, "v", v, sizeof(v));
        strlcpy(g_settings.fl_watch, v, sizeof(g_settings.fl_watch));
        app_settings_save();
    } else if (!strcmp(op, "fav_add")) {
        char name[sizeof(g_settings.fl_fav[0].name)] = "", la[20] = "", lo[20] = "";
        query_str(req, "name", name, sizeof(name));
        flights_status_t st;
        flights_status(&st);
        double lat = st.have_loc ? st.lat : NAN, lon = st.have_loc ? st.lon : NAN;
        if (query_str(req, "lat", la, sizeof(la)) && query_str(req, "lon", lo, sizeof(lo))) {
            lat = atof(la);
            lon = atof(lo);
        }
        if (!name[0] || std::isnan(lat) || fabs(lat) > 85 || fabs(lon) > 180)
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"name and a location needed\"}");
        if (!fl_fav_add(name, lat, lon))
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"favourites are full (8) - delete one\"}");
    } else if (!strcmp(op, "fav_del") || !strcmp(op, "fav_use")) {
        char v[4] = "";
        query_str(req, "i", v, sizeof(v));
        int i = atoi(v);
        if (!v[0] || i < 0 || i >= FL_FAV_MAX || !g_settings.fl_fav[i].name[0])
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"no such favourite\"}");
        if (op[4] == 'd') {
            fl_fav_del(i);
        } else {
            flights_set_manual(g_settings.fl_fav[i].lat, g_settings.fl_fav[i].lon);
            flights_persist();
        }
    } else if (!strcmp(op, "sat") || !strcmp(op, "starlink") || !strcmp(op, "satalert")) {
        char v[4] = "";
        query_str(req, "on", v, sizeof(v));
        bool on = v[0] == '1' || v[0] == 't';
        if (!strcmp(op, "sat")) g_settings.sat_on = on;
        else if (op[1] == 't') g_settings.sat_starlink = on;
        else g_settings.sat_alerts = on;
        app_settings_save();
    } else if (!strcmp(op, "satel") || !strcmp(op, "satlead")) {
        char v[6] = "";
        query_str(req, "v", v, sizeof(v));
        int x = atoi(v);
        if (op[3] == 'e') {
            if (x < 0 || x > 90) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"0-90 deg\"}");
            g_settings.sat_min_el = (uint8_t)x;
        } else {
            if (x < 1 || x > 60) return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"1-60 min\"}");
            g_settings.sat_lead_min = (uint8_t)x;
        }
        app_settings_save();
    } else if (!strcmp(op, "satpick")) {
        char v[12] = "";
        query_str(req, "v", v, sizeof(v));
        g_settings.sat_pick = (uint32_t)strtoul(v, nullptr, 10) & ((1u << SAT_CATALOG_N) - 1);
        app_settings_save();
        sats_reload();
    } else if (!strcmp(op, "satids")) {
        char v[sizeof(g_settings.sat_ids)] = "";
        query_str(req, "v", v, sizeof(v));
        char clean[sizeof(g_settings.sat_ids)];
        size_t k = 0;
        for (const char *p = v; *p && k + 1 < sizeof(clean); p++)
            if ((*p >= '0' && *p <= '9') || (*p == ',' && k && clean[k - 1] != ',')) clean[k++] = *p;
        clean[k] = 0;
        strlcpy(g_settings.sat_ids, clean, sizeof(g_settings.sat_ids));
        app_settings_save();
        sats_reload();
    } else {
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"unknown op\"}");
    }
    return send_json(req, nullptr, "{\"ok\":true}");
}

/* GET /api/explain?t=<type>&cat=<A3>&reg=<OK-TVS>&sq=<7000> or ?sat=<norad>&sl=1:
   the built-in plain-language descriptions (acinfo.h) for the web "what is it?"
   window; the browser looks up adsbdb.com, Planespotters and Wikipedia itself. */
static esp_err_t h_explain(httpd_req_t *req)
{
    char t[8] = "", cat[4] = "", reg[16] = "", sq[8] = "";
    Json j(req);
    if (query_str(req, "sat", t, sizeof(t))) {
        uint32_t id = strtoul(t, nullptr, 10);
        const sat_info_t *si = satinfo_find(id, query_u32(req, "sl", 0) != 0);
        j.raw("{\"ok\":true,");
        j.kv_str("text", si ? si->text : satinfo_generic());
        j.raw(",");
        j.kv_str("wiki", si ? si->wiki : "");
        j.raw("}");
        return j.finish();
    }
    query_str(req, "t", t, sizeof(t));
    query_str(req, "cat", cat, sizeof(cat));
    query_str(req, "reg", reg, sizeof(reg));
    query_str(req, "sq", sq, sizeof(sq));
    const ac_type_t *ty = actype_find(t);
    int cls = ty ? ty->cls : (!strcmp(cat, "A7") ? (int)ACC_HELI : (int)ACC_UNKNOWN);
    j.raw("{\"ok\":true,");
    if (ty) {
        char wiki[64];
        actype_wiki_title(ty, wiki, sizeof(wiki));
        j.raw("\"type\":{");
        j.kv_str("code", ty->code);
        j.raw(",");
        j.kv_str("name", ty->name);
        j.raw(",");
        j.kv_str("fact", ty->fact ? ty->fact : "");
        j.raw(",");
        j.kv_str("wiki", wiki);
        j.raw("},");
    }
    j.kv_str("cls_name", actype_class_name(cls));
    j.raw(",");
    j.kv_str("cls_text", actype_class_text(cls));
    j.raw(",");
    j.kv_str("cat", ac_category_text(cat));
    j.raw(",");
    j.kv_str("country", ac_reg_country(reg));
    j.raw(",");
    j.kv_str("squawk", sq[0] ? ac_squawk_text(sq) : "");
    j.raw("}");
    return j.finish();
}

/* GET /api/sats: satellite positions (with their drift per second), ground
   tracks of the listed objects and the upcoming passes over your location. */
static esp_err_t h_sats(httpd_req_t *req)
{
    note_client(req);
    sats_status_t ss;
    sats_status(&ss);
    int64_t at = 0;
    int n = sats_positions(W->sats, SAT_MAX, &at);
    int nt = sats_tracks(W->sat_trk, SAT_TRACK_MAX, nullptr);
    int np = sats_passes(W->sat_pass, SAT_PASS_MAX);
    struct timeval tv;
    gettimeofday(&tv, nullptr);

    Json j(req);
    j.fmt("{\"ok\":true,\"units\":%d,\"on\":%s,\"starlink\":%s,\"alerts\":%s,\"min_el\":%d,\"lead\":%d,", g_settings.fl_units, g_settings.sat_on ? "true" : "false",
          g_settings.sat_starlink ? "true" : "false", g_settings.sat_alerts ? "true" : "false", g_settings.sat_min_el,
          g_settings.sat_lead_min);
    j.kv_str("ids", g_settings.sat_ids);
    j.fmt(",\"pick\":%lu,\"cat\":[", (unsigned long)g_settings.sat_pick);
    for (int i = 0; i < SAT_CATALOG_N; i++) {
        j.fmt("%s{\"id\":%lu,", i ? "," : "", (unsigned long)SAT_CATALOG[i].norad);
        j.kv_str("n", SAT_CATALOG[i].name);
        j.raw(",");
        j.kv_str("d", SAT_CATALOG[i].what);
        j.raw("}");
    }
    j.fmt("],\"time_ok\":%s,\"busy\":%s,\"bad\":%s,\"fetched\":%lld,\"computed\":%lld,", ss.time_ok ? "true" : "false",
          ss.downloading || ss.computing ? "true" : "false", ss.msg_bad ? "true" : "false", (long long)ss.fetched_unix,
          (long long)ss.passes_unix);
    j.kv_str("msg", ss.msg);
    j.fmt(",\"now\":%lld,\"at\":%lld,\"sats\":[", (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000, (long long)at);
    for (int i = 0; i < n; i++) {
        const sat_pos_t &p = W->sats[i];
        j.fmt("%s{\"id\":%lu,\"k\":%d,", i ? "," : "", (unsigned long)p.norad, p.kind);
        j.kv_str("n", p.name);
        j.raw(",");
        j.kv_str("l", p.launch);
        j.fmt(",\"lat\":%.4f,\"lon\":%.4f,\"alt\":%.0f,\"dlat\":%.5f,\"dlon\":%.5f,", p.lat, p.lon, p.alt_km, p.dlat, p.dlon);
        j.fmt("\"az\":%.1f,\"el\":%.1f,\"lit\":%s}", p.az, p.el, p.sunlit ? "true" : "false");
    }
    j.raw("],\"tracks\":[");
    for (int t = 0; t < nt; t++) {
        const sat_track_t &tr = W->sat_trk[t];
        j.fmt("%s{\"id\":%lu,\"t0\":%lld,\"dt\":%d,\"p\":[", t ? "," : "", (unsigned long)tr.norad, (long long)tr.t0,
              SAT_TRACK_STEP);
        for (int k = 0; k < tr.n; k++) j.fmt("%s[%.3f,%.3f]", k ? "," : "", tr.pt[k][0], tr.pt[k][1]);
        j.raw("]}");
    }
    j.raw("],\"passes\":[");
    for (int i = 0; i < np; i++) {
        const sat_pass_t &p = W->sat_pass[i];
        j.fmt("%s{\"id\":%lu,\"k\":%d,\"tr\":%d,", i ? "," : "", (unsigned long)p.norad, p.kind, p.train);
        j.kv_str("n", p.name);
        j.fmt(",\"aos\":%lld,\"tca\":%lld,\"los\":%lld,\"max\":%.1f,", (long long)p.aos, (long long)p.tca, (long long)p.los,
              p.max_el);
        j.fmt("\"az0\":%.0f,\"azm\":%.0f,\"az1\":%.0f,\"vis\":%s", p.az_aos, p.az_tca, p.az_los, p.visible ? "true" : "false");
        if (p.visible)
            j.fmt(",\"v0\":%lld,\"v1\":%lld,\"vmax\":%.1f,\"vaz0\":%.0f,\"vaz1\":%.0f", (long long)p.vis_start,
                  (long long)p.vis_end, p.vis_max_el, p.vis_az0, p.vis_az1);
        j.raw("}");
    }
    j.raw("]}");
    return j.finish();
}

/* ---------------- WireGuard VPN ---------------- */

static const char *jb(bool b) { return b ? "true" : "false"; }

static void j_ip(Json &j, const char *k, uint32_t ip)
{
    char s[16] = "";
    if (ip) wg_ip_str(ip, s, sizeof(s));
    j.kv_str(k, s);
}

/* GET /api/wg: state, clients and settings (the DuckDNS token and private keys stay on the board) */
static esp_err_t h_wg(httpd_req_t *req)
{
    note_client(req);
    wg_status_t st;
    wg_status(&st);
    wg_peer_info_t pi[WG_MAX_PEERS];
    int n = wg_peers(pi, WG_MAX_PEERS);
    wg_cfg_t *c = (wg_cfg_t *)heap_caps_malloc(sizeof(wg_cfg_t), MALLOC_CAP_SPIRAM);
    if (!c) return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
    wg_cfg_get(c);

    Json j(req);
    j.fmt("{\"ok\":true,\"running\":%s,\"up\":%s,\"stopping\":%s,\"mode\":%u,\"bad\":%s,", jb(st.running), jb(st.up),
          jb(st.stopping), st.mode, jb(st.msg_bad));
    j.kv_str("msg", st.msg);
    j.raw(",");
    j.kv_str("pub", st.pub);
    j.raw(",");
    j_ip(j, "tun", st.tun_ip);
    j.raw(",");
    j_ip(j, "lan_ip", st.lan_ip);
    j.raw(",");
    j_ip(j, "lan_net", st.lan_net);
    j.raw(",");
    j_ip(j, "public_ip", st.public_ip);
    j.raw(",");
    j_ip(j, "wan_ip", st.wan_ip);
    j.fmt(",\"lan_prefix\":%u,\"tun_prefix\":%u,\"upnp\":%u,\"cgnat\":%s,\"ddns\":%d,\"guess\":%s,", st.lan_prefix,
          st.tun_prefix, st.upnp, jb(st.cgnat), st.ddns, jb(st.endpoint_guess));
    j.kv_str("upnp_msg", st.upnp_msg);
    j.raw(",");
    j.kv_str("endpoint", st.endpoint);
    j.fmt(",\"cl_hs\":%s,\"peers_up\":%d,\"rx\":%llu,\"tx\":%llu,", jb(st.cl_handshake), st.peers_up,
          (unsigned long long)st.rx, (unsigned long long)st.tx);

    j.fmt("\"cfg\":{\"autostart\":%s,\"port\":%u,\"subnet\":\"%u.%u.%u\",\"upnp\":%s,\"lan\":%s,\"full\":%s,\"dns\":%u,",
          jb(c->autostart), c->port, c->subnet[0], c->subnet[1], c->subnet[2], jb(c->upnp), jb(c->lan_access),
          jb(c->full_tunnel), c->dns);
    j.kv_str("host", c->host);
    j.raw(",");
    j.kv_str("duck", c->duck_domain);
    j.fmt(",\"duck_token\":%s,\"cl_valid\":%s,\"cl_share\":%s", jb(c->duck_token[0]), jb(c->cl_valid), jb(c->cl_share_lan));
    if (c->cl_valid) {
        char pk[45];
        j.raw(",\"cl\":{");
        j.kv_str("endpoint", c->cl.endpoint);
        j.fmt(",\"port\":%u,\"prefix\":%u,\"keepalive\":%u,\"psk\":%s,", c->cl.port, c->cl.prefix, c->cl.keepalive,
              jb(c->cl.has_psk));
        j_ip(j, "addr", c->cl.addr);
        j.raw(",");
        j_ip(j, "dns", c->cl.dns);
        wg_b64_encode(c->cl.peer_pub, pk);
        j.raw(",");
        j.kv_str("peer", pk);
        j.raw(",\"routes\":[");
        for (int i = 0; i < c->cl.nroutes; i++) {
            char net[16];
            wg_ip_str(c->cl.net[i], net, sizeof(net));
            j.fmt("%s\"%s/%u\"", i ? "," : "", net, c->cl.pfx[i]);
        }
        j.fmt("],\"skipped\":%u}", c->cl.skipped);
    }
    free(c);
    j.raw("},\"peers\":[");
    for (int i = 0; i < n; i++) {
        const wg_peer_info_t &p = pi[i];
        j.fmt("%s{\"slot\":%d,\"en\":%s,\"priv\":%s,\"up\":%s,\"hs\":%ld,\"rx_ago\":%ld,\"rx\":%llu,\"tx\":%llu,\"ep_port\":%u,",
              i ? "," : "", p.slot, jb(p.enabled), jb(p.has_priv), jb(p.up), (long)p.handshake_ago_s, (long)p.rx_ago_s,
              (unsigned long long)p.rx, (unsigned long long)p.tx, p.ep_port);
        j.kv_str("name", p.name);
        j.raw(",");
        j_ip(j, "ip", p.ip);
        j.raw(",");
        j_ip(j, "ep", p.ep_ip);
        j.raw(",");
        j.kv_str("pub", p.pub);
        j.raw("}");
    }
    j.raw("]}");
    return j.finish();
}

static esp_err_t wg_fail(httpd_req_t *req, const char *err)
{
    char body[160];
    char e[100];
    size_t k = 0;
    for (const char *s = err; *s && k + 1 < sizeof(e); s++)
        if (*s != '"' && *s != '\\') e[k++] = *s;
    e[k] = 0;
    snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", e);
    return send_json(req, "400 Bad Request", body);
}

static bool q_on(httpd_req_t *req)
{
    char v[8] = "";
    query_str(req, "on", v, sizeof(v));
    return v[0] == '1' || !strcmp(v, "true");
}

static int q_int(httpd_req_t *req, const char *key, int def)
{
    char v[16] = "";
    if (!query_str(req, key, v, sizeof(v)) || !v[0]) return def;
    return atoi(v);
}

/* POST /api/wg?op=... (see README) */
static esp_err_t h_wg_op(httpd_req_t *req)
{
    note_client(req);
    char op[12] = "", err[96] = "";
    query_str(req, "op", op, sizeof(op));
    int i = q_int(req, "i", -1);
    if (!strcmp(op, "start")) {
        if (!wg_start(err, sizeof(err))) return wg_fail(req, err);
    } else if (!strcmp(op, "stop")) {
        wg_stop();
    } else if (!strcmp(op, "add")) {
        char name[24] = "";
        query_str(req, "name", name, sizeof(name));
        int slot = wg_peer_add(name, err, sizeof(err));
        if (slot < 0) return wg_fail(req, err);
        char body[48];
        snprintf(body, sizeof(body), "{\"ok\":true,\"slot\":%d}", slot);
        return send_json(req, nullptr, body);
    } else if (!strcmp(op, "del")) {
        if (!wg_peer_del(i)) return wg_fail(req, "no such client");
    } else if (!strcmp(op, "enable")) {
        if (!wg_peer_enable(i, q_on(req))) return wg_fail(req, "no such client");
    } else if (!strcmp(op, "rename")) {
        char name[24] = "";
        query_str(req, "name", name, sizeof(name));
        if (!name[0] || !wg_peer_rename(i, name)) return wg_fail(req, "bad name");
    } else if (!strcmp(op, "mode")) {
        if (!wg_set_mode(q_int(req, "v", -1))) return wg_fail(req, "bad mode");
    } else if (!strcmp(op, "autostart")) {
        wg_set_autostart(q_on(req));
    } else if (!strcmp(op, "port")) {
        if (!wg_set_port(q_int(req, "v", 0))) return wg_fail(req, "port 1-65535");
    } else if (!strcmp(op, "subnet")) {
        char v[16] = "";
        int a, b, c;
        query_str(req, "v", v, sizeof(v));
        if (sscanf(v, "%d.%d.%d", &a, &b, &c) != 3 || !wg_set_subnet(a, b, c))
            return wg_fail(req, "use a private range such as 10.6.0");
    } else if (!strcmp(op, "upnp")) {
        wg_set_upnp(q_on(req));
    } else if (!strcmp(op, "lan")) {
        wg_set_lan_access(q_on(req));
    } else if (!strcmp(op, "full")) {
        wg_set_full_tunnel(q_on(req));
    } else if (!strcmp(op, "dns")) {
        int v = q_int(req, "v", -1);
        if (v < 0 || v > WG_DNS_QUAD9) return wg_fail(req, "bad dns");
        wg_set_dns(v);
    } else if (!strcmp(op, "host")) {
        char v[64] = "";
        query_str(req, "v", v, sizeof(v));
        wg_set_host(v);
    } else if (!strcmp(op, "duck")) {
        char d[48] = "", t[48] = "";
        query_str(req, "d", d, sizeof(d));
        bool have_t = query_str(req, "t", t, sizeof(t)) && t[0];
        wg_set_duckdns(d, d[0] ? (have_t ? t : nullptr) : "");
    } else if (!strcmp(op, "regen")) {
        wg_regen_key();
    } else if (!strcmp(op, "clshare")) {
        wg_client_share_lan(q_on(req));
    } else if (!strcmp(op, "clforget")) {
        wg_stop();
        wg_client_forget();
    } else {
        return wg_fail(req, "unknown op");
    }
    return send_json(req, nullptr, "{\"ok\":true}");
}

/* GET /api/wg/conf?i=N            -> {"conf": "...", "qr": {"n": size, "rows": ["hex", ...]}}
   GET /api/wg/conf?i=N&dl=1       -> the .conf file itself */
static esp_err_t h_wg_conf(httpd_req_t *req)
{
    note_client(req);
    int slot = q_int(req, "i", -1);
    char *conf = (char *)heap_caps_malloc(1024, MALLOC_CAP_SPIRAM);
    if (!conf) return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
    if (!wg_peer_conf(slot, conf, 1024)) {
        free(conf);
        return send_json(req, "404 Not Found", "{\"ok\":false,\"error\":\"no config for this client\"}");
    }
    if (q_int(req, "dl", 0)) {
        wg_peer_info_t pi[WG_MAX_PEERS];
        int n = wg_peers(pi, WG_MAX_PEERS);
        char fn[40] = "wg-client";
        for (int k = 0; k < n; k++)
            if (pi[k].slot == slot) {
                size_t w = 0;
                for (const char *s = pi[k].name; *s && w + 1 < 16; s++)
                    fn[w++] = isalnum((unsigned char)*s) || *s == '-' || *s == '_' ? *s : '_';
                fn[w] = 0;
                if (!w) strcpy(fn, "wg-client");
            }
        /* WireGuard on Windows/macOS names the tunnel after the file: keep it short */
        char disp[80];
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s.conf\"", fn);
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        esp_err_t r = httpd_resp_send(req, conf, HTTPD_RESP_USE_STRLEN);
        free(conf);
        return r;
    }
    uint8_t *qr = (uint8_t *)heap_caps_malloc(qrcodegen_BUFFER_LEN_MAX, MALLOC_CAP_SPIRAM);
    int n = qr ? wg_qr(conf, qr) : 0;
    Json j(req);
    j.raw("{\"ok\":true,");
    j.kv_str("conf", conf);
    j.fmt(",\"qr\":{\"n\":%d,\"rows\":[", n);
    for (int y = 0; y < n; y++) {
        char row[40];
        int k = 0;
        for (int x = 0; x < n; x += 4) {
            int v = 0;
            for (int b = 0; b < 4; b++) v = v << 1 | (x + b < n && wg_qr_module(qr, x + b, y));
            row[k++] = "0123456789abcdef"[v];
        }
        row[k] = 0;
        j.fmt("%s\"%s\"", y ? "," : "", row);
    }
    j.raw("]}}");
    free(qr);
    free(conf);
    return j.finish();
}

/* POST /api/wg/import, body = a wg-quick config (client mode) */
static esp_err_t h_wg_import(httpd_req_t *req)
{
    note_client(req);
    if (req->content_len == 0 || req->content_len > 4096) return wg_fail(req, "send the config text (max 4 KB)");
    char *text = (char *)heap_caps_calloc(1, req->content_len + 1, MALLOC_CAP_SPIRAM);
    if (!text) return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"out of memory\"}");
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, text + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) {
            free(text);
            return ESP_FAIL;
        }
        got += r;
    }
    char err[96];
    bool ok = wg_client_import(text, err, sizeof(err));
    free(text);
    if (!ok) return wg_fail(req, err);
    return send_json(req, nullptr, "{\"ok\":true}");
}

/* ---------------- lifecycle ---------------- */

bool web_server_start(void)
{
    if (s_server) return true;
    if (!W) W = (scratch_t *)heap_caps_calloc_prefer(1, sizeof(scratch_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_DEFAULT);
    if (!W) return false;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_open_sockets = 7;      /* dashboard + the upload XHR + a couple of API polls in parallel */
    cfg.max_uri_handlers = 52;
    cfg.lru_purge_enable = true;
    cfg.core_id = 0;
    cfg.recv_wait_timeout = 30;    /* seconds: a slow Wi-Fi pause during a GB upload shouldn't abort it */
    cfg.send_wait_timeout = 30;
    /* keep the data socket so parallel dashboard polling doesn't evict
       an in-flight upload */
    cfg.keep_alive_enable = true;
    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        s_server = nullptr;
        return false;
    }
    const httpd_uri_t uris[] = {
        {"/", HTTP_GET, h_index, nullptr},
        {"/api/status", HTTP_GET, h_status, nullptr},
        {"/api/aps", HTTP_GET, h_aps, nullptr},
        {"/api/hosts", HTTP_GET, h_hosts, nullptr},
        {"/api/ports", HTTP_GET, h_ports, nullptr},
        {"/api/packets", HTTP_GET, h_packets, nullptr},
        {"/api/packet", HTTP_GET, h_packet, nullptr},
        {"/api/scan", HTTP_POST, h_scan, nullptr},
        {"/api/tasks", HTTP_GET, h_tasks, nullptr},
        {"/api/task", HTTP_POST, h_task_op, nullptr},
        {"/api/ping", HTTP_GET, h_ping, nullptr},
        {"/api/ping", HTTP_POST, h_ping_op, nullptr},
        {"/api/resman", HTTP_GET, h_resman, nullptr},
        {"/api/resman", HTTP_POST, h_resman, nullptr},
        {"/api/httpmsg", HTTP_GET, h_httpmsg, nullptr},
        {"/api/spectrum", HTTP_GET, h_spectrum, nullptr},
        {"/api/spectrum", HTTP_POST, h_spectrum_op, nullptr},
        {"/api/csi", HTTP_GET, h_csi, nullptr},
        {"/api/csi", HTTP_POST, h_csi_op, nullptr},
        {"/api/sd", HTTP_GET, h_sd_status, nullptr},
        {"/api/sd/list", HTTP_GET, h_sd_list, nullptr},
        {"/api/sd/download", HTTP_GET, h_sd_download, nullptr},
        {"/api/sd/upload", HTTP_POST, h_sd_upload, nullptr},
        {"/api/sd/cancel", HTTP_POST, h_sd_cancel, nullptr},
        {"/api/sd/op", HTTP_POST, h_sd_op, nullptr},
        {"/api/sd/pcap/op", HTTP_POST, h_pcap_op, nullptr},
        {"/api/flash/list", HTTP_GET, h_flash_list, nullptr},
        {"/api/flash/file", HTTP_GET, h_flash_file, nullptr},
        {"/api/flash/upload", HTTP_POST, h_flash_upload, nullptr},
        {"/api/flash/op", HTTP_POST, h_flash_op, nullptr},
        {"/api/flash/parts", HTTP_GET, h_flash_parts, nullptr},
        {"/api/flash/part/read", HTTP_GET, h_flash_part_read, nullptr},
        {"/api/flash/part/erase", HTTP_POST, h_flash_part_erase, nullptr},
        {"/api/flash/nvs", HTTP_GET, h_flash_nvs, nullptr},
        {"/api/flash/appdesc", HTTP_GET, h_flash_appdesc, nullptr},
        {"/api/ftp", HTTP_POST, h_ftp_op, nullptr},
        {"/api/ftp/log", HTTP_GET, h_ftp_log, nullptr},
        {"/api/ctl", HTTP_POST, h_ctl, nullptr},
        {"/api/ssh/help", HTTP_GET, h_ssh_help, nullptr},
        {"/api/flights", HTTP_GET, h_flights, nullptr},
        {"/api/flights", HTTP_POST, h_flights_op, nullptr},
        {"/api/sats", HTTP_GET, h_sats, nullptr},
        {"/api/explain", HTTP_GET, h_explain, nullptr},
        {"/api/wg", HTTP_GET, h_wg, nullptr},
        {"/api/wg", HTTP_POST, h_wg_op, nullptr},
        {"/api/wg/conf", HTTP_GET, h_wg_conf, nullptr},
        {"/api/wg/import", HTTP_POST, h_wg_import, nullptr},
    };
    for (const httpd_uri_t &u : uris) httpd_register_uri_handler(s_server, &u);
    ESP_LOGI(TAG, "dashboard listening on port %d", cfg.server_port);
    return true;
}

void web_server_stop(void)
{
    if (!s_server) return;
    httpd_stop(s_server);
    s_server = nullptr;
}

bool web_server_running(void)
{
    return s_server != nullptr;
}

uint32_t web_server_requests(void)
{
    return s_requests;
}

void web_server_last_client(char *buf, size_t len)
{
    strlcpy(buf, s_last_client, len);
}
