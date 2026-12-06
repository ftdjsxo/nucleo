idf_component_register(
    SRCS "main.c" "lcd.c" "gfx.c" "motion.c" "board.c" "ui.c" "font_sans.c" "app3d.c" "water.c" "piano.c" "photo.c" "autopilot.c" "vsync.c" "runloop.c" "pie.S" "audio.c" "storage.c" "media.c" "mp4.c" "music.c" "video.c" "gallery.c" "files.c" "net.c" "sync.c" "syncui.c" "spotify.c" "spotapp.c" "speaker.c" "lock.c"
         "${CMAKE_CURRENT_BINARY_DIR}/web_assets.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio esp_driver_ledc esp_driver_i2s esp_driver_sdmmc fatfs sdmmc vfs esp_driver_i2c esp_driver_tsens esp_adc esp_timer hal soc esp_hw_support
             esp_event esp_netif esp_wifi esp_eth esp_http_server nvs_flash esp_http_client esp-tls mbedtls json
)

# Webapp della sincronizzazione: ogni file di os/web compresso con gzip e messo in flash,
# con una tabella percorso -> dati (web_assets.c). I file nuovi si vedono alla build dopo.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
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
if(NUCLEO_DIRTY_LOG)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NUCLEO_DIRTY_LOG=1)
endif()
