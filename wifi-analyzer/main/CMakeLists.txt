idf_component_register(
    SRCS
        "main.cpp"
        "app_settings.cpp"
        "board.cpp"
        "bt_mgr.cpp"
        "boot_mode.cpp"
        "lvgl_port.cpp"
        "netid.cpp"
        "netping.cpp"
        "oui.cpp"
        "pkt_decode.cpp"
        "portscan.cpp"
        "procs.cpp"
        "repeater.cpp"
        "sdcard.cpp"
        "sniffer.cpp"
        "spectrum.cpp"
        "sysmon.cpp"
        "time_sync.cpp"
        "touch.cpp"
        "web_server.cpp"
        "cli.cpp"
        "tvcast.cpp"
        "ssh_server.cpp"
        "wifi_mgr.cpp"
        "wifi_attack.cpp"
        "ftp_server.cpp"
        "rogue_ap.cpp"
        "wifi_csi.cpp"
        "wifi_ftm.cpp"
        "ui/ui_about.cpp"
        "ui/ui_calibrate.cpp"
        "ui/ui_channels.cpp"
        "ui/ui_clock.cpp"
        "ui/ui_common.cpp"
        "ui/ui_keyboard.cpp"
        "ui/ui_menu.cpp"
        "ui/ui_network.cpp"
        "ui/ui_ports.cpp"
        "ui/ui_scanner.cpp"
        "ui/ui_settings.cpp"
        "ui/ui_sniffer.cpp"
        "ui/ui_splash.cpp"
        "ui/ui_system.cpp"
        "ui/ui_web.cpp"
        "ui/ui_deauth.cpp"
        "ui/ui_beacon.cpp"
        "ui/ui_rogue.cpp"
        "ui/ui_csi.cpp"
        "ui/ui_locate.cpp"
        "ui/ui_repeater.cpp"
        "ui/ui_identity.cpp"
        "ui/ui_bluetooth.cpp"
        "ui/ui_tvcast.cpp"
        "ui/ui_ssh.cpp"
        "ui/ui_tasks.cpp"
        "ui/ui_spectrum.cpp"
        "ui/ui_sdcard.cpp"
        "ui/ui_ftp.cpp"
        "ui/ui_files.cpp"
        "ui/ui_ping.cpp"
        "flashfs.cpp"
        "resman.cpp"
    INCLUDE_DIRS "." "ui"
    EMBED_TXTFILES "web/index.html"
    PRIV_REQUIRES
        app_update
        bootloader_support
        bt
        esp_adc
        esp_app_format
        esp_driver_gpio
        esp_driver_ledc
        esp_driver_sdmmc
        esp_driver_spi
        esp_driver_tsens
        esp_event
        esp_http_server
        esp_hw_support
        esp_lcd
        esp_netif
        esp_partition
        esp_pm
        esp_ringbuf
        esp_rom
        esp_timer
        esp_wifi
        espressif__esp-dsp
        fatfs
        wolfssl__wolfssl
        wolfssl__wolfssh
        lwip
        nvs_flash
        sdmmc
        spi_flash
        spiffs
)

# LVGL style selectors OR different enums together (LV_PART_* | LV_STATE_*), which C++20 flags.
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-deprecated-enum-enum-conversion)

# wifi_attack.cpp overrides the Wi-Fi driver's raw-frame sanity hook so deauth frames
# can be transmitted; the symbol also exists (non-weak) in the closed-source Wi-Fi blob,
# so let the linker keep our definition instead of erroring on the duplicate.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--allow-multiple-definition")
