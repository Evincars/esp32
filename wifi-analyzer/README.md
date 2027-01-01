# WiFi Toolkit for LilyGO T-HMI

Touch-driven Wi-Fi and network analyzer for the LilyGO T-HMI (ESP32-S3, 2.8" ST7789 320x240, XPT2046 resistive touch).
Built with ESP-IDF 6.1 and LVGL 9.2.

## Features

- **Scanner** - nearby access points with SSID, BSSID (MAC), channel, bandwidth, RSSI and security.
  Sort by signal/channel/name. Tap a network for full details (cipher, PHY modes, WPS, country, BSS color) and to connect.
- **Channel graph** - every AP drawn as a curve over channels 1-13, so overlapping networks are easy to spot.
  Tap a curve to highlight it. The strip underneath shows per-channel load and the least busy of channels 1/6/11.
- **Network** - IPv4/netmask/gateway/DNS, IPv6 link-local, MAC, hostname, live RSSI chart, and LAN host
  discovery (ARP sweep of the local /24) with MAC vendor names. Tap a host to port-scan it.
- **Port scan** - nmap-style TCP connect scan of one host, a custom IP or every discovered host. Profiles: ~75
  well-known service ports or 1-1024. Open ports are probed for a banner (SSH/FTP/SMTP greeting, HTTP `Server`
  header, RTSP, MySQL version).
- **Sniffer** - packet capture with a capture filter (ARP, ICMP, TCP, UDP, DNS, DHCP, HTTP/TLS, 802.11 mgmt, EAPOL).
  - *LAN* mode: every frame this board sends or receives plus the network's broadcast/multicast traffic
    (ARP, DHCP, mDNS, SSDP, NetBIOS...), decoded up to the application layer.
  - *802.11* mode: monitor mode on one channel (beacons, probes, deauth, data, WPA handshakes). Other stations'
    data is encrypted on WPA networks, so it decodes up to the 802.11 header.
  - Tap a frame for a Wireshark-style breakdown by OSI layer (L1 radio/link, L2 Ethernet/802.11/LLC, L3 IPv4/IPv6/ARP/ICMP,
    L4 TCP/UDP, L6 TLS with SNI/ALPN, L7 DNS/mDNS/NBNS/LLMNR/DHCP/HTTP/SSDP/NTP/MQTT/QUIC/SSH). On the web each decoded
    layer card folds in a plain-language "what is L3?" note next to its real values, and the hex dump has a column
    header, colours bytes by layer, cross-highlights the hex and text sides as you hover, and decodes the IPv4
    addresses live. The web Capture table also takes field filters (`proto:` `src:` `dst:` `ip:` `port:` `dir:` `len>…`).
    For cleartext HTTP it also shows a browser-devtools-style view: the start line, the request or response
    headers as key/value rows, and the body with JSON pretty-printed (XML/text shown as-is). TLS is only
    labelled when a real TLS record is present, not merely because the port is 443. Up to 1 KB per frame is
    captured, so most headers and small bodies fit (a request and its response are separate frames).
  - Only the most recent frames are kept in a PSRAM ring, so an older one can scroll out. Tap **Save** (or tap a
    frame that has already gone) to record **every** frame to a Wireshark **.pcap** file on internal flash or the
    SD card; download it over FTP (or the web **Files** tab) and open it on a computer. The web Capture view shows
    the same offer when a frame or reassembled HTTP message has left RAM.
- **Repeater** - range extender: stays joined to the home Wi-Fi as a station and opens its own SoftAP,
  forwarding client traffic through a custom NAT (lwIP NAPT) so Wi-Fi reaches the next room. Editable SSID
  (default `repeater-esp32-s3`) and password (default `hesloheslo`, blank = open), per-side throughput counters
  (bytes to the home router vs. through the repeater), SoftAP gateway IP and a live list of connected clients
  (IP, MAC, vendor, RSSI). Client traffic is NAT'd onto the station's single IP (custom lwIP NAPT); the radio's
  power save is disabled while repeating so forwarded packets aren't delayed.
- **MAC identity** - randomizes all three radio MACs (Wi-Fi station, Wi-Fi SoftAP, Bluetooth/BLE) to a fresh
  HP-OUI identity so the board presents as an HP device, or restores the factory MACs. The choice is stored and
  re-applied at every boot. (Applying a new identity briefly drops and reconnects the station link, so it is
  blocked while the Repeater or Rogue AP is running.)
- **Bluetooth LE** - BLE (NimBLE) alongside Wi-Fi, in three tabs:
  - *Scan* - nearby advertisers with name, MAC (+ public/random, flagged when the address is randomized/private),
    RSSI, connectability, parsed vendor/company, appearance and 16-bit services, with a device-class guess
    (Phone, Watch, Headphones, Beacon...). Tap a device for the full parse and raw advertising bytes.
  - *Device* - advertises the board with a **Nordic UART Service** so a phone (e.g. nRF Connect, or any BLE UART
    app) can connect and exchange text both ways; shows a console of what the phone sends and a Send button.
  - *Broadcast* - a non-connectable advertising airtime/RF test (confirm-gated, benign payload, rotating random
    addresses). Deliberately **not** crafted to trigger pairing/notification pop-ups on other devices.
- **SSH server** - log in over SSH (wolfSSH) and drive the toolkit from a terminal: `ssh root@<board-ip>`.
  The console is the board's own (not a Linux shell): files on both drives (`ls`, `cd`, `cat`, `cp`, `mv`, `rm -r`,
  `mkdir`, `df`...), `service` (start/stop HTTP, FTP, sniffer, PCAP recording, VPN), `ps`/`kill`, `scan`, `hosts`,
  `ports <ip>`, `ping`, `tv` - see `help`, or **? Commands** on the dashboard's SSH tile. Files are transferred by
  running one command: `ssh root@<ip> "get /flash/a.pcap" > a.pcap` and `ssh root@<ip> "put /sdcard/b.txt" < b.txt`
  (no scp/sftp). Editable user/password/port, an auto-generated ECC host key (stored in
  NVS), and an on-device enable toggle. Crypto is software-only (the wolfSSL ESP32 hardware-crypto port predates
  ESP-IDF 6.1), so the first key exchange takes a few seconds. Set up on the **SSH** tile.
- **TV cast** - finds DIAL devices on the LAN over SSDP (a Samsung TV exposes DIAL on port 8008) and launches apps
  on them: open **YouTube** (optionally playing a video by id), launch **Netflix**, or stop an app. Free-text
  search is not part of the DIAL protocol, so videos are started by id. On the **TV cast** tile.
- **SD card** - microSD in the board's slot (SDMMC 1-bit: CLK 12, CMD 11, D0 13). Shows card vendor/model, capacity,
  bus speed, filesystem and free space, and mounts FAT cards at `/sdcard`. **Format FAT32** (confirm-gated) writes a
  fresh MBR with one 4 MiB-aligned FAT32 partition (2 FATs, Windows-style cluster size, 32 KB above 32 GB) - large
  SDXC cards ship as exFAT, which ESP-IDF's FatFs can't mount. Quick format with a progress bar; under a minute for 256 GB.
- **FTP server** - serves `/sdcard` over FTP on port 21 (configurable) so a laptop can drop/pick files with
  FileZilla, Windows Explorer or `curl`. PASV mode, one client at a time, standard commands (LIST, RETR, STOR,
  APPE, MKD, RMD, DELE, RNFR/RNTO, SIZE, MDTM, REST). Credentials and port are editable on the **Web server**
  tile and on the dashboard's **SD card files** card; the same username/password unlock the browser file
  manager.
- **Flight radar** - live aircraft around you from [adsb.lol](https://adsb.lol) (community ADS-B/MLAT feed,
  ODbL) on a slippy map. The position comes from the connected Wi-Fi: the BSSIDs and signal levels of nearby
  access points (never SSIDs; hidden and `_nomap` networks are skipped) go to [beaconDB](https://beacondb.net),
  with IP geolocation (ipwho.is) as a fallback, or set it by hand. It is re-done automatically when you join a
  different network. The display shows OpenStreetMap tiles (Dark / Light are colour filters over the same tiles,
  so each tile is downloaded once), decoded with LVGL's lodepng and cached in PSRAM and under `/sdcard/tiles/`,
  plus range rings, aircraft arrows coloured by altitude, 60 s vectors, a list sheet and an **overflight
  prediction** (closest point of approach of each straight-line track: when, how close, which direction, how high
  to look). The web dashboard's **Flights** tab draws the same map on a `<canvas>` with pan/zoom, trails, aircraft
  details, the prediction table and the aircraft list. Both share a **watch zone** (amber ring, 20 km by default;
  the overflight list uses it), **alerts** for emergency squawks, aircraft from a **watch list** (callsign /
  registration prefixes or hex addresses) coming into range and aircraft entering the zone, a hide-on-ground
  filter and airline names from the callsign. Between queries the aircraft move on along their tracks (bending
  with a reported turn rate) and slide to each new report instead of jumping. Press and drag pans the map on the
  display too (the home button brings it back); a new query is made only when the view leaves the area the last one
  covered. Locations can be kept as **favourites** (shared by the display and the web page; "Set by hand" takes a
  name after the numbers). adsb.lol is asked only while the radar screen or the
  Flights tab is open; anonymous use is limited to 500 requests a day per IP, so the board slows itself down when
  the quota gets low, and an optional API key can be set. The position sent to adsb.lol is rounded to ~1 km.
  Needs about 2 MB of free PSRAM and a few KB of internal RAM; if either is short, the screen and the web tab say
  so and offer to stop the features that are using it. Map tile, TLS, watch list and alert ideas from
  [OWLOS-FLIGHT-RADAR](https://github.com/KirinDenis/OWLOS-FLIGHT-RADAR) (MIT).
- **Satellites on the radar map** - pick from a built-in list (ISS, Tiangong, Hubble, BlueWalker 3 and Envisat on by
  default; Terra, Aqua, Landsat 9, Meteor-M2 3 and NOAA 20 one tap away; any other NORAD numbers can be added) plus
  the Starlink "trains" launched in the last 30 days, drawn on the same map in real time with the ground tracks of
  the listed objects and edge arrows for those above your horizon but off the map. Mean elements come from
  [CelesTrak](https://celestrak.org) (no key) twice a day and are cached under `/sdcard/sats/`; positions and passes
  are computed on the board with SGP4 (`main/sgp4.*`, checked against python-sgp4 and Skyfield). The overflight
  sheet / web table lists the passes of the next 30 h and marks the **visible** ones (satellite in sunlight, your
  sky dark, above 10°); an alert pops up on any screen and in the browser a few minutes before a visible pass
  higher than the threshold you set (the radar task is started once for that when the board is online). Tap a
  satellite on the display for its card (height, speed, sunlit, next pass); in the browser hovering an aircraft or a
  satellite shows a tooltip. The Flight radar tile on the dashboard has a stop button while the radar task runs.
  Units (radar settings on the display or the Flights tab, shared by both): **metric** (m, km/h, m/s, km; the
  default), **aviation** (ft / flight levels, kt, fpm, NM) or **imperial** (ft, mph, ft/min, mi) - used for
  altitudes, speeds, climb rates, distances, range rings, the watch zone, alerts and satellites.
  **"What is it?"** for non-aviation people: the **i** on the selected aircraft's card (display) or the *What is
  it?* button / a click on a satellite (browser) opens a plain-language explanation - what the type code means
  (about 230 ICAO designators built in, e.g. A21N = Airbus A321neo, a narrow-body airliner), the size class,
  registration country, squawk meaning, a glossary of the radar's words - plus, looked up on demand, the exact
  model, owner, airline and route (from / to airport) from [adsbdb.com](https://www.adsbdb.com), a photo of that
  very aircraft (airport-data.com, on the web also Planespotters) and the Wikipedia introduction and picture of
  the type or the satellite. Pictures are decoded on the board (JPEG with the ROM TJpgDec, PNG with lodepng).
- **WireGuard VPN** - get into your home LAN from anywhere with the official WireGuard apps. Two modes:
  - **Server** (default): the board listens on UDP 51820 and lets up to 8 clients (phone, laptop) into the LAN
    through NAT (they appear as the board). "+ Add client" makes a key pair and a pre-shared key on the board and
    shows the config as a **QR code** on the display or in the browser (scan it in the WireGuard app), or as a
    `.conf` download. Clients can be disabled, renamed and removed; their state, last handshake, source address and
    traffic are shown live. The board asks the router to forward the port by **UPnP** (renewed every 20 min, removed
    on stop), looks up its **public IP**, keeps a **DuckDNS** name up to date and detects **CGNAT** (router WAN
    address private / 100.64/10 / different from the public IP) — then nothing can connect in and the screen says so.
    Options: tunnel subnet (default 10.6.0.0/24), LAN access on/off, "send all traffic" (full tunnel, 0.0.0.0/0),
    DNS for the clients (router, none, 1.1.1.1, 9.9.9.9), your own public name, new server key, start on boot.
  - **Client**: the board dials out to a WireGuard server you run (a VPS, your router) with a wg-quick config
    (pasted/uploaded on the web page or imported from `*.conf` on the SD card; without a `PrivateKey` the board makes
    one and shows its public key). Up to 4 IPv4 AllowedIPs are routed through the tunnel; with **Share this LAN** the
    other side can reach this network through the board. This is the way in from behind CGNAT. It waits for SNTP
    time first (WireGuard handshakes carry a timestamp that must grow across reboots).

  The protocol core is [wireguard-lwip](https://github.com/smartalock/wireguard-lwip) as packaged by
  [esp_wireguard](https://github.com/trombik/esp_wireguard) (BSD-3, `components/wireguard/LICENSE`), with
  fixes: inbound packets are checked against the peer's AllowedIPs by their **source** address (upstream checked
  the destination, which dropped all traffic to the LAN), the first packet of a new session can no longer be
  replayed, the handshake rate limit was inverted, plus per-peer counters and dynamic routes. lwIP has no routing
  table, so `wg_lwip_hook.h` takes over `LWIP_HOOK_IP4_ROUTE_SRC` to send the client-mode AllowedIPs into the
  tunnel. Tested on the host against an independent Noise_IKpsk2 implementation (handshake, data both ways,
  replay, spoofed source, rate limit, bad MAC). The lwIP task stack is 5120 B (`sdkconfig.defaults`) for the
  handshake's crypto. **Security:** the web dashboard has no password, so anyone on your LAN can download client
  configs; keep the web server off when you don't need it.
- **Browser file manager** - the HTTP dashboard's **Files & SD** tab shows a usage bar for each drive (**Internal
  flash**, **SD card**); clicking one opens it. Both use the same file view: breadcrumb, filter, sorting,
  create-folder, view, download, delete (folders with their content) and drag-and-drop upload. Uploads go through a
  queue with a panel at the bottom right (progress, speed, errors, cancel, retry) that stays while you switch tabs.
  They use a plain HTTP `POST` body - the FTP server is not involved - so very large files (gigabytes on a 256 GB
  card) stream through without ever living in RAM.
  The on-device **Files** screen shows the same two drives, and at the internal-flash root the partition table with
  a flash map; tap a partition for a plain-language explanation (what NVS, phy_init, factory, storage... are for)
  plus a read-only hex peek at its first bytes. The web draws the whole chip like a partition manager, including
  the **bootloader** at 0x0000, the partition table and unallocated space, with the used part of each region. It
  reads any region as a paged hex dump, decodes the partition table, and can **format** a data partition (`storage`
  is reformatted, others are erased; bootloader, partition table, firmware and the live `nvs` settings store are
  protected). `storage` is an **8 MB LittleFS** partition (`partitions.csv`) with real folders, leaving the 6 MB
  `factory` app slot untouched. *Upgrading from a SPIFFS build:* the first boot reformats `storage`, so download
  its files first, and flash with a full `idf.py flash` (the partition table changes).
- **Web server** - HTTP dashboard on port 80 (QR code on the device) for any phone/PC on the same network: system
  metrics with a history chart, Wi-Fi details, AP table, LAN hosts, port scan results and a live packet list with
  per-layer detail. Read-only, plus a "Rescan" button. Optionally started at boot; can be stopped from its own tile.
- **System monitor** - CPU load per core, die temperature (with min/max), battery voltage, internal RAM, PSRAM,
  app flash usage, 60 s history chart, chip and firmware details.
- **Clock** - NTP time with a 60-tick seconds ring; time zone in Settings.
- **Settings** - color palette (Graphite, Midnight, Ember, Nord, Dracula, Ocean, Forest, Synthwave, Terminal,
  Rose, Daylight, a neon **Cyberpunk** and **Taiga Light / Dark**), a **dashboard wallpaper** (None / Code / Matrix /
  Hex dump / Circuit - drawn procedurally, so no image assets - plus any **PNG** you drop in `/sdcard/wallpapers`
  or `/flash/wallpapers`, decoded once and cached; the tiles turn slightly translucent over it),
  brightness, auto-connect, scan interval, time zone, web dashboard at
  boot, RST shortcuts, touch calibration, forget saved networks, sleep now. The dashboard's category headers
  are collapsible (they highlight when pressed) and the collapse state is remembered across reboots. Long-running
  services (Flight radar, Web, FTP, SSH, WireGuard) show a small stop button on their tile while they run, so you
  can kill them straight from the dashboard.
- **About** - author and website with a QR code.

The display UI follows [Taiga UI](https://taiga-ui.dev)'s component style in every palette: 8 px rounded
controls, filled primary and soft tinted secondary buttons (about 24 px tall with 12 px text), pill toggles with a
white knob, quiet outlined fields and compact dialogs (slim title, small buttons on the right). Scrollable info
popups keep a close **X** in the title bar, so you never have to scroll to the bottom to dismiss a long one. The
on-screen keyboard opens as a layer over the current page, so Back / Cancel return to exactly where you were (e.g.
the radar settings sheet), not out of it.

### RF lab / offensive tools

> ⚠️ **Legal & ethical warning.** The tools below transmit raw 802.11 frames, impersonate networks and
> intercept traffic. Only use them on radios, networks and devices **you own or are explicitly authorised to
> test**. Jamming, deauthenticating or phishing third parties is illegal in most jurisdictions. Each tool is
> gated behind an on-device confirmation dialog. You are responsible for how you use this firmware.

- **Deauth** - sends 802.11 deauthentication frames to a chosen AP (broadcast or a selected BSSID) to test how
  resilient nearby clients are to disconnection. Pick a scanned AP, confirm, start/stop; shows frames sent and pps.
  A **Flood all nearby APs** switch hops the channels and deauths every scanned network at once.
- **Beacon spam** - broadcasts hundreds of fake access-point beacons (configurable count) so the area fills with
  bogus SSIDs. Confirm-gated; shows the beacon rate.
- **Handshake** - captures WPA 4-way handshakes and PMKIDs for offline analysis. It locks the sniffer to the target
  AP's channel, turns on the EAPOL filter and records every frame to a `.pcap` on your capture drive; an optional
  **auto-deauth** briefly kicks clients so they re-handshake. Shows EAPOL count, deauth bursts and the growing file
  size. Convert with `hcxpcapngtool` and attack offline with hashcat (nothing is cracked on the device); WPA3 /
  802.11w resist it.
- **Probe / Karma** - two lures in one screen. *Karma* listens for clients' directed probe requests and instantly
  answers each with a matching beacon + probe response, so a device hunting for a remembered open network sees "its"
  network here. *Probe flood* sprays probe requests for a long list of common SSIDs from ever-changing MACs, filling
  nearby trackers with phantom clients. Both hop 1/6/11 and drop your own Wi-Fi link.
- **BLE spam** - rapidly forges Apple proximity-pairing (iOS), Microsoft Swift Pair (Windows) and Google Fast Pair
  (Android) advertisements, each from a fresh random address, so nearby phones/PCs flash pairing prompts. Uses BLE
  only (not Wi-Fi); coverage depends on the target's OS version, as recent builds ignore much of it.
- **Bad BLE** - turns the board into a Bluetooth Low Energy HID keyboard. Once a host pairs (Just Works, no PIN) and
  subscribes, it plays back a **DuckyScript** payload - the same keystroke-injection language as a USB Rubber Ducky -
  over the air. Supports `REM`, `STRING`, `DELAY`, `DEFAULTDELAY`, Enter/Tab/Esc/arrows/F-keys and `GUI`/`CTRL`/`ALT`/
  `SHIFT` combos (US layout). Pick a built-in payload on the device, or POST a custom script from the web Tools tab.
- **Pwnagotchi-style harvest** - passively roams the 2.4 GHz channels and records every WPA handshake / PMKID nearby
  clients emit to a `.pcap` (Files tab to download), with a little mood face. Never transmits, but monitor mode drops
  your own Wi-Fi link.
- **ARP spoof / MITM** - poisons a LAN host's ARP cache (and, two-way, the gateway's) so the victim's gateway traffic
  is redirected to the board - the classic man-in-the-middle position. With no IP forwarding set up the victim's
  internet is cut while it runs (a foothold / disruption); pair it with the Sniffer to observe. On Stop it re-advertises
  the true MAC/IP bindings so the LAN recovers. Pick a victim from the LAN host list. Your own network only.
- **Rogue AP** - opens an open "free Wi-Fi" access point with a captive portal. A built-in DNS redirector points
  every lookup at the board, and a spoofed login page captures the credentials visitors type (social-engineering
  simulation). Editable SSID, live client/DNS/HTTP counters and a captured-credentials list. Starting it stops the
  web dashboard (both want port 80).
- **CSI motion** - uses Wi-Fi Channel State Information to sense motion/presence in the room without a camera. The
  per-subcarrier amplitude is diffed frame-to-frame on the ESP32-S3 vector/SIMD unit (esp-dsp `dsps_sub_f32` /
  `dsps_dotprod_f32`) to compute a motion-energy percentage, a presence flag and a live waveform. Adjustable
  sensitivity. Needs an associated AP so CSI frames keep arriving.
- **Locator (FTM)** - measures the distance to an FTM/RTT-capable router with the 802.11mc Fine Timing
  Measurement standard and plots it on a radar with a direction vector. Distance is centimetre-class; the bearing
  is an RSSI-trend estimate (there is no compass/antenna array), so treat the arrow as a warmer/colder hint.

## Buttons

| Button | Action |
| --- | --- |
| **PWR / USER** (GPIO21) | hibernate: turns the display and backlight off while the firmware keeps running in the background (Wi-Fi, web server and any running tool stay up). Press again to wake. |
| **BOOT** (GPIO0), short press | on the top-level views, cycles menu -> clock -> system monitor; on any other screen, goes back. Also wakes the board from hibernate/sleep. |
| **BOOT** (GPIO0), hold ~1.5 s | deep sleep (power off). RST only resets the chip and cannot be long-press-detected in firmware, so holding BOOT is the "power off" gesture. |
| **RST**, once | reboot into the next view: menu -> system monitor -> clock -> menu |
| **RST**, twice within ~2 s | deep sleep (display and touch powered off); BOOT or RST wakes it |

RST resets the chip, so the firmware only sees a fresh boot. The ESP32-S3 reports an RST press and a real
power-on the same way, so turning the board on also advances the view. The view that is on screen is
remembered, so if you are on the menu the next RST always shows the system monitor. The shortcuts can be turned
off in **Settings -> RST shortcuts**. Resets from flashing over USB always start at the menu.

## Build & flash

```sh
idf.py set-target esp32s3   # once
idf.py build flash monitor
```

LVGL, esp-dsp and wolfSSL/wolfSSH are fetched automatically by the component manager
(`main/idf_component.yml`). The registry wolfSSL predates ESP-IDF 6.1, so the top-level
`CMakeLists.txt` forces those two components to C17 and all-software crypto - see the
comment there if you change the dependency versions.

mbedTLS allocates in PSRAM (`CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC` in `sdkconfig.defaults`): one HTTPS session
needs 30-40 KB, far more than the internal RAM left at idle. An existing `sdkconfig` keeps its old value, so
run `idf.py menuconfig` (Component config -> mbedTLS -> Memory allocation strategy -> External SPIRAM) or delete
`sdkconfig` to pick the defaults up.

## First boot

The touch panel has to be calibrated once: tap the five targets (four corners and the centre), then the green one
to verify. The fit is least squares, so the edges, where resistive panels are least linear, come out accurate too.
The calibration is stored in NVS. To redo it, use **Settings -> Calibrate**, or hold the **BOOT** button
while the splash screen is shown.

## Tweaks

If the picture is mirrored or the colors look inverted, change `LCD_MIRROR_X`, `LCD_MIRROR_Y` or
`LCD_INVERT_COLOR` in `main/board.h`.

## Layout

| Path | What |
| --- | --- |
| `main/board.*` | pins, ST7789 over i80, backlight PWM, battery ADC, deep sleep |
| `main/touch.*` | XPT2046 driver, 5-point least-squares affine calibration |
| `main/lvgl_port.*` | LVGL display/input glue and render task |
| `main/wifi_mgr.*` | scanning, connecting, saved networks, LAN discovery |
| `main/boot_mode.*` | RST shortcuts (boot view, double press to sleep) |
| `main/sysmon.*` | 1 Hz sampling of CPU load, temperature, memory, battery |
| `main/time_sync.*` | SNTP and time zones |
| `main/portscan.*` | TCP connect scanner and banner grabbing |
| `main/sniffer.*` | LAN (lwIP netif hook) and 802.11 (monitor mode) capture into a PSRAM ring |
| `main/wifi_attack.*` | raw-frame deauth (single + flood-all), beacon/probe spam and karma engine |
| `main/wifi_hs.*` | WPA handshake / PMKID capture: sniffer (Air + EAPOL + pcap) + co-op deauth |
| `main/wifi_pwn.*` | Pwnagotchi-style passive handshake harvest: channel-roaming sniffer + mood |
| `main/wifi_arp.*` | ARP cache poisoning / MITM over the associated link (forged ARP replies, heals on stop) |
| `main/rogue_ap.*` | open softAP, captive DNS redirector and credential-capturing portal |
| `main/repeater.*` | APSTA range extender: NAPT router (armed once the SoftAP is up), per-side byte counters, client list |
| `main/netid.*` | MAC identity: randomize STA/AP/BT MACs to an HP OUI, persisted and re-applied at boot |
| `main/bt_mgr.*` | BLE (NimBLE): observer scan, Nordic-UART peripheral, broadcast RF test, advert spam, Bad BLE HID keyboard (DuckyScript); coexists with Wi-Fi |
| `main/ui/ui_bluetooth.cpp` | Bluetooth screen (Scan / Device / Broadcast tabs) |
| `main/cli.*` | transport-agnostic command console (files, services, scan/hosts/ports/tv/sys...) used by SSH |
| `main/flashfs.*`, `main/flashmap.*`, `main/fsops.*` | LittleFS on the internal flash; list of flash regions with used bytes; recursive delete |
| `main/ssh_server.*` | wolfSSH server: ECC host key, password auth, shell and exec channels into the CLI |
| `main/tvcast.*` | DIAL control: SSDP discovery and app launch/stop (YouTube, Netflix) |
| `main/ui/ui_ssh.cpp` | SSH setup page (enable, user/password/port, host key) |
| `main/ui/ui_tvcast.cpp` | TV cast page (discover devices, launch apps) |
| `main/ui/ui_identity.cpp` | MAC identity page (randomize / factory) |
| `main/wifi_csi.*` | CSI capture + esp-dsp SIMD motion/presence detection |
| `main/wifi_ftm.*` | 802.11mc Fine Timing Measurement distance sessions |
| `main/pkt_decode.*` | protocol dissectors: summary line and per-OSI-layer fields |
| `main/oui.*` | small MAC vendor table |
| `main/flights.*` | flight radar worker: geolocation, adsb.lol queries, closest-approach prediction, map frames |
| `main/fl_extra.cpp` | flight radar helpers: airline names, watch list match, drawn (turning) position, favourites |
| `main/sats.*`, `main/sgp4.*` | satellites: CelesTrak elements, SGP4 propagation, ground tracks, visible-pass prediction |
| `main/maptiles.*` | OSM tile download, PSRAM/SD cache, PNG decode, style filters, Web Mercator helpers |
| `main/net_https.*` | small keep-alive HTTPS client (certificate bundle, body into PSRAM, rate-limit headers) |
| `main/ui/ui_flights.cpp` | Flight radar screen (map, list, overflights, settings) |
| `components/wireguard/` | WireGuard protocol (wireguard-lwip, modified), key generation, route hook (`wg_extra.c`, `wg_lwip_hook.h`) |
| `main/wg_vpn.*` | VPN worker: netif/peers, NAT, UPnP, public IP, DuckDNS, settings in NVS, QR codes |
| `main/wg_conf.*` | wg-quick config parser/writer, base64 keys, IP helpers (host-testable) |
| `main/ui/ui_wg.cpp` | WireGuard screen (status, clients with QR codes, settings, SD import) |
| `main/web_server.*`, `main/web/index.html` | HTTP dashboard and JSON API |
| `main/ui/` | one file per screen, shared widgets and the palettes in `ui_common.cpp` |

## JSON API

All `GET`, served by the dashboard: `/api/status`, `/api/aps`, `/api/hosts`, `/api/ports`,
`/api/packets?since=<seq>`, `/api/packet?seq=<seq>`. `POST /api/scan` starts a Wi-Fi scan.
`GET /api/flights?r=<nm>&c=<lat,lon>` returns the radar status, location, favourites (`favs`) and aircraft
(nearest first, with the predicted closest approach, airline `al`, watch-list hit `w`, turn rate `tr`); `r`/`c` are
the radius and centre the browser view needs. `POST /api/flights?op=locate|refresh|set&lat=&lon=|key&key=|
interval&s=|style&s=|units&v=0|1|2|zone&km=|gnd&on=|alerts&on=|watch&v=|fav_add&name=[&lat=&lon=]|fav_del&i=|fav_use&i=|
sat&on=|starlink&on=|satalert&on=|satel&v=|satlead&v=|satpick&v=<bitmask>|satids&v=` controls it. `GET /api/sats` returns satellite
positions (with their drift per second), ground tracks, the upcoming passes (Unix times) and the built-in list
(`cat`, with the ticked ones in the `pick` bitmask). Both answer `503` with `"need":"internal"` or `"need":"psram"` when memory is short.
`GET /api/explain?t=<type>&cat=&reg=&sq=` (or `?sat=<norad>&sl=0|1`) returns the built-in plain-language
descriptions behind the "What is it?" windows.
`GET /api/wg` returns the VPN state, settings (`cfg`, without the DuckDNS token) and clients. `POST /api/wg?op=start|stop|
add&name=|del&i=|enable&i=&on=|rename&i=&name=|mode&v=0|1|autostart&on=|port&v=|subnet&v=a.b.c|upnp&on=|lan&on=|full&on=|
dns&v=0-3|host&v=|duck&d=[&t=]|regen|clshare&on=|clforget` changes it. `GET /api/wg/conf?i=<slot>` returns a client's config
and its QR code (`qr.rows`, hex, MSB = leftmost module); add `&dl=1` for the `.conf` file. `POST /api/wg/import` takes a
wg-quick config as the request body (client mode).
