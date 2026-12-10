# Sorgenti per scheda:
# - ESP32-S3 (Waveshare 1.47"): driver bare-metal del JD9853 e kernel vettoriali PIE.
# - ESP32 (WROOM-32) + ILI9341: driver SPI di ESP-IDF, codice scalare, versione leggera (niente
#   PSRAM: niente Video, Photos, Spotify, Sync). -D NUCLEO_LITE=1 da' la versione leggera anche
#   sull'S3, per provarla nell'emulatore (con -D NUCLEO_GLASS_240=1 -D NUCLEO_NO_PIE=1).
set(srcs "main.c" "gfx.c" "motion.c" "board.c" "ui.c" "font_sans.c" "app3d.c" "water.c" "piano.c" "photo.c" "photo_240.c"
         "autopilot.c" "vsync.c" "runloop.c" "kernel.c" "audio.c" "storage.c" "media.c" "music.c" "files.c" "lock.c"
         "clock.c" "picker.c" "dtpage.c" "swap.c" "nf.c" "nui.c" "par.c" "kbd.c")
if(IDF_TARGET STREQUAL "esp32")
    list(APPEND srcs "lcd_ili9341.c" "wifiui.c")
    if(NUCLEO_NET)
        # profilo Rete (kernel.h): Wi-Fi e telecomando Spotify, con la sua pagina di login
        list(APPEND srcs "wifi.c" "sjson.c" "spotify_lite.c" "spotapp.c" "ssh.c" "term.c" "termapp.c" "font_mono.c")
        set(embed "../web-lite/spotify.html")
    endif()
    set(nucleo_lite TRUE)
else()
    list(APPEND srcs "lcd.c" "pie.S")
    set(nucleo_lite FALSE)
    if(NUCLEO_LITE)
        set(nucleo_lite TRUE)
    endif()
endif()
if(nucleo_lite)
    list(APPEND srcs "lite.c")
else()
    list(APPEND srcs "mp4.c" "video.c" "gallery.c" "net.c" "sync.c" "syncui.c" "spotify.c" "spotapp.c" "speaker.c"
                     "${CMAKE_CURRENT_BINARY_DIR}/web_assets.c")
endif()

idf_component_register(
    SRCS ${srcs}
    EMBED_FILES ${embed}
    INCLUDE_DIRS "." "../sdk/include"
    REQUIRES esp_driver_gpio esp_driver_gptimer esp_driver_ledc esp_driver_i2s esp_driver_sdmmc esp_driver_sdspi esp_driver_spi fatfs sdmmc vfs
             esp_driver_i2c esp_driver_tsens esp_adc esp_timer hal soc esp_hw_support esp_rom heap
             esp_event esp_netif esp_wifi esp_eth esp_http_server nvs_flash esp_http_client esp-tls mbedtls json app_update
)

# Webapp della sincronizzazione: ogni file di os/web compresso con gzip e messo in flash,
# con una tabella percorso -> dati (web_assets.c). I file nuovi si vedono alla build dopo.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND NOT nucleo_lite)
idf_build_get_property(python PYTHON)
set(WEB_DIR "${CMAKE_CURRENT_LIST_DIR}/../web")
file(GLOB_RECURSE WEB_FILES CONFIGURE_DEPENDS RELATIVE "${WEB_DIR}" "${WEB_DIR}/*")
list(FILTER WEB_FILES EXCLUDE REGEX "(^|/)\\.|README|\\.md$")
set(WEB_C "#include \"web_assets.h\"\n")
set(WEB_TABLE "")
set(WEB_N 0)
foreach(rel ${WEB_FILES})
    string(MAKE_C_IDENTIFIER "web_${rel}.gz" sym)
    set(gz "${CMAKE_CURRENT_BINARY_DIR}/webgz/${sym}")
    add_custom_command(OUTPUT "${gz}"
        COMMAND ${python} -c "import gzip,sys; d=open(sys.argv[1],'rb').read(); open(sys.argv[2],'wb').write(gzip.compress(d,9,mtime=0))" "${WEB_DIR}/${rel}" "${gz}"
        DEPENDS "${WEB_DIR}/${rel}"
        VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${gz}" BINARY)
    string(APPEND WEB_C "extern const uint8_t _binary_${sym}_start[] asm(\"_binary_${sym}_start\");\n")
    string(APPEND WEB_C "extern const uint8_t _binary_${sym}_end[] asm(\"_binary_${sym}_end\");\n")
    string(APPEND WEB_TABLE "    { \"/${rel}\", _binary_${sym}_start, _binary_${sym}_end },\n")
    math(EXPR WEB_N "${WEB_N} + 1")
endforeach()
if(WEB_N EQUAL 0)
    string(APPEND WEB_TABLE "    { \"\", 0, 0 },\n")
endif()
string(APPEND WEB_C "const web_asset_t web_assets[] = {\n${WEB_TABLE}};\nconst int web_assets_n = ${WEB_N};\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/web_assets.c.new" "${WEB_C}")
file(COPY_FILE "${CMAKE_CURRENT_BINARY_DIR}/web_assets.c.new" "${CMAKE_CURRENT_BINARY_DIR}/web_assets.c" ONLY_IF_DIFFERENT)
endif()
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -ffast-math -Wno-unused-function)
# Build di prova con i gesti dal copione: idf.py -B build-bench -D NUCLEO_AUTOPILOT=1 build
if(NUCLEO_AUTOPILOT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_AUTOPILOT=1)
endif()
# Giro dimostrativo per il video del prodotto (con NUCLEO_AUTOPILOT): tools/demo-video.sh
if(NUCLEO_DEMO)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_DEMO=1)
endif()
# Confronto: ritmo dal timer, senza sincronizzazione con la scansione
if(NUCLEO_NO_VSYNC)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_NO_VSYNC=1)
endif()
# Spotify contro tools/spotsim.py invece dei server veri: -D NUCLEO_SPOTIFY_MOCK=http://10.0.2.2:8099
if(NUCLEO_SPOTIFY_MOCK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SPOTIFY_MOCK="${NUCLEO_SPOTIFY_MOCK}")
endif()
# Profilo Rete (kernel.h): lo stesso Nucleo con la radio, nella seconda partizione
if(NUCLEO_NET)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_NET=1)
endif()
# Prova del riavvio caldo: Nucleo si riavvia una volta da solo, senza toccare il pannello
if(NUCLEO_WARM_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_WARM_TEST=1)
endif()
# Misura della RAM che chiede il Wi-Fi sulla versione leggera (prova, non per l'uso)
# Prova del Terminale nell'emulatore: un server gia' in elenco, -D NUCLEO_SSH_TEST=10.0.2.2:2222:utente
if(NUCLEO_SSH_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SSH_TEST="${NUCLEO_SSH_TEST}")
endif()
# Build di servizio: rete Wi-Fi da un file fuori dal repository (due righe: nome, password)
if(NUCLEO_WIFI_SET_FILE)
    target_add_binary_data(${COMPONENT_LIB} "${NUCLEO_WIFI_SET_FILE}" TEXT RENAME_TO wifi_set_txt)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_WIFI_SET=1)
endif()
if(NUCLEO_SWAP_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SWAP_TEST=1)
endif()
if(NUCLEO_LEAK_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_LEAK_TEST=1)
endif()
if(NUCLEO_SD_BENCH)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SD_BENCH=1)
endif()
if(NUCLEO_SD_PROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SD_PROBE=1)
endif()
if(NUCLEO_WIFI_CYCLE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_WIFI_CYCLE=1)
endif()
if(NUCLEO_SPOT_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_SPOT_TEST=1)
endif()
if(NUCLEO_STANDBY_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_STANDBY_TEST=1)
endif()
if(NUCLEO_STRIP32)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_STRIP32=1)
endif()
if(NUCLEO_BENCH_NOWIFI)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_BENCH_NOWIFI=1)
endif()
if(NUCLEO_BL_TEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_BL_TEST=1)
endif()
if(NUCLEO_WIFI_PROBE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_WIFI_PROBE=1)
endif()
if(NUCLEO_LITE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_LITE=1)
endif()
if(NUCLEO_GLASS_240)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_GLASS_240=1)
endif()
if(NUCLEO_NO_PIE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_NO_PIE=1)
endif()
if(NUCLEO_DIRTY_LOG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_DIRTY_LOG=1)
endif()
