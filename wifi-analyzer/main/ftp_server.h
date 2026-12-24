#pragma once

#include <cstdint>

/* Minimal FTP server rooted at the SD-card mount (/sdcard). Supports the
   commands FileZilla and the Windows / GNOME file managers use: USER, PASS,
   SYST, FEAT, PWD, CWD, CDUP, TYPE, PASV, LIST, NLST, RETR, STOR, APPE, DELE,
   MKD, RMD, RNFR, RNTO, SIZE, MDTM, NOOP, QUIT. PASV only (no PORT), one
   client at a time - plenty for Filezilla/drag-and-drop over Wi-Fi.
   Credentials and port come from g_settings (ftp_user / ftp_pass / ftp_port). */

bool ftp_server_start(void);
void ftp_server_stop(void);
bool ftp_server_running(void);

/* Stats for the dashboard: number of accepted control connections, current
   number of active connections, total bytes transferred up/down, IPv4 of the
   last client (or empty string). */
typedef struct {
    bool running;
    uint16_t port;
    uint32_t sessions;      /* accepted total */
    uint8_t active;         /* currently connected */
    uint64_t bytes_up;      /* uploaded to the card */
    uint64_t bytes_down;    /* downloaded from the card */
    char last_client[16];   /* "a.b.c.d" of the most recent control-conn peer */
} ftp_stats_t;

void ftp_server_stats(ftp_stats_t *out);

/* Shared server event log. Both the FTP server and the HTTP dashboard's SD
   file operations (upload / download / delete / pcap / errors) write here, so
   the one log on the Web screen and in the browser shows everything that
   touched the card or the servers - not only FTP. */
#define FTP_LOG_MAX 48
#define FTP_LOG_LINE 96
/* Append one pre-formatted line (truncated to FTP_LOG_LINE). Safe from any task. */
void ftp_server_log_add(const char *msg);

/* Ring buffer reader. `since` is the lowest event id to copy; returns the
   number copied and sets `*next` to the id just past the newest. `out` must
   have room for `max_lines * FTP_LOG_LINE` bytes. */
int ftp_server_logs(uint32_t since, char *out, int max_lines, uint32_t *next);
