idf_component_register(
    SRCS
        "event_bus.c"
        "config_svc.c"
        "display_svc.c"
        "network_svc.c"
        "ota_svc.c"
        "notify_svc.c"
        "push_svc.c"
        "live_progress.c"
        "boot_notice.c"
        "crash_rec.c"
        "log_svc.c"
        "energy_month.c"
        "trace_svc.c"
        "mqtt_svc.c"
        "scheduler_svc.c"
        "hwtest_svc.c"
        "factory_svc.c"
        "auto_volt.c"
        "restart_svc.c"
        "wifi_list.c"
        "wifi_plan.c"
        "vehicle_ext.c"
        "battery_log.c"
        "pause_log.c"
        "fault_code.c"
        "esphome_api.c"
        "esphome_svc.c"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        "."
    REQUIRES
        tes_protocol
        tes_sm
        platform
        charger_hal
        drivers
        nvs_flash
        esp_wifi
        esp_http_server
        esp_https_ota
        app_update
        esp_http_client
        mbedtls
        json
        espressif__mdns
        mqtt
        esp_netif
        freertos
        esp_timer
        esp_driver_tsens
        esp_partition
        bootloader_support
        esp_rom
)

# crash_rec.c：panic 處理前先記下呼叫位置
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")

# 網頁：建置時壓縮成 C 陣列（web/pack.py）
set(web_dir ${COMPONENT_DIR}/web)
set(web_c ${CMAKE_CURRENT_BINARY_DIR}/web_assets.c)
idf_build_get_property(python PYTHON)
add_custom_command(
    OUTPUT ${web_c}
    COMMAND ${python} ${web_dir}/pack.py ${web_dir} ${web_c}
    DEPENDS ${web_dir}/pack.py ${web_dir}/index.html ${web_dir}/devices.html ${web_dir}/hw.html
            ${web_dir}/i18n.js ${web_dir}/sw.js ${web_dir}/manifest.json ${web_dir}/icon.svg
            ${web_dir}/hw_board_base.svg
    VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE ${web_c})
