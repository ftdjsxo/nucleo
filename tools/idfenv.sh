# Attiva ESP-IDF v5.5 (da usare dalla radice del repository: . tools/idfenv.sh).
# ESP-IDF in $IDF_PATH, altrimenti in ~/esp/esp-idf; gli strumenti isolati in tools/env, se ci sono.
[ -d "$PWD/tools/env/bin" ] && export PATH="$PWD/tools/env/bin:$PATH"
. "${IDF_PATH:-$HOME/esp/esp-idf}/export.sh" >/dev/null 2>&1
