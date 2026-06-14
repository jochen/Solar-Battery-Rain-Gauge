#!/usr/bin/env bash
# ota_deploy.sh - Firmware bauen, per HTTP servieren und drahtloses OTA ausloesen.
#
# Verwendung:
#   ./ota_deploy.sh            baut aktuelle VERSION, serviert, pusht retained config, wartet auf Geraet
#   ./ota_deploy.sh --bump     erhoeht vorher die letzte Versionsnummer in src/main.cpp (0.2 -> 0.3)
#   ./ota_deploy.sh --no-build nur servieren + config (firmware.bin muss schon existieren)
#
# Hinweis: OTA loest nur aus, wenn fw_version != der laufenden Version ist.
#          Nach Code-Aenderung also VERSION hochsetzen oder --bump nutzen.
#
# Konfig per Env:
#   MQTT_HOST (Default 192.168.7.76)   PORT (8000)
#   PREFIX    (ohm/garten/regenmesser) TIMEOUT (Wartesekunden, 300)

set -euo pipefail
cd "$(dirname "$0")"

PIO="${PIO:-$HOME/.platformio/penv/bin/pio}"
MQTT_HOST="${MQTT_HOST:-192.168.7.76}"
PORT="${PORT:-8000}"
PREFIX="${PREFIX:-ohm/garten/regenmesser}"
TIMEOUT="${TIMEOUT:-300}"

BUILD=1; BUMP=0
for a in "$@"; do
  case "$a" in
    --bump)     BUMP=1 ;;
    --no-build) BUILD=0 ;;
    -h|--help)  grep '^#' "$0" | sed 's/^# \?//'; exit 0 ;;
    *) echo "Unbekannte Option: $a (--help)"; exit 1 ;;
  esac
done

MAIN=src/main.cpp
BIN=.pio/build/esp32dev/firmware.bin

# --- optional Version bumpen (letzte dotted-Zahl +1) ---
if [ "$BUMP" = 1 ]; then
  cur=$(grep -oP 'VERSION = "\K[^"]+' "$MAIN")
  new=$(echo "$cur" | awk -F. 'BEGIN{OFS="."} {$NF=$NF+1; print}')
  sed -i "s/VERSION = \"$cur\"/VERSION = \"$new\"/" "$MAIN"
  echo ">> VERSION $cur -> $new"
fi

VERSION=$(grep -oP 'VERSION = "\K[^"]+' "$MAIN")
echo ">> Ziel-Version: $VERSION"

# --- bauen ---
if [ "$BUILD" = 1 ]; then
  echo ">> Build ..."
  "$PIO" run
fi
[ -f "$BIN" ] || { echo "FEHLER: $BIN fehlt (erst bauen)"; exit 1; }

# --- eigene LAN-IP (Quell-IP Richtung Broker) ---
HOST_IP=$(ip route get "$MQTT_HOST" | grep -oP 'src \K\S+' | head -1)
URL="http://$HOST_IP:$PORT/firmware.bin"

# --- HTTP-Server starten, beim Beenden aufraeumen ---
( cd "$(dirname "$BIN")" && exec python3 -m http.server "$PORT" --bind 0.0.0.0 ) >/tmp/ota_http.log 2>&1 &
SRV=$!
trap 'kill "$SRV" 2>/dev/null || true' EXIT
sleep 1
echo ">> Serviere $(du -h "$BIN" | cut -f1) als $URL  (Log: /tmp/ota_http.log)"

# --- retained config publizieren ---
MSG="{\"fw_version\":\"$VERSION\",\"fw_url\":\"$URL\"}"
mosquitto_pub -h "$MQTT_HOST" -r -t "$PREFIX/config" -m "$MSG"
echo ">> retained config gepusht: $MSG"
echo ">> Tipp: ESP jetzt resetten fuer sofortiges Update (sonst beim naechsten Wake)."

# --- auf Bestaetigung warten (state mit neuer version) ---
echo ">> Warte bis ${TIMEOUT}s auf state mit version=$VERSION ..."
found=0
while IFS= read -r line; do
  echo "   $line"
  case "$line" in
    *"\"version\":\"$VERSION\""*) found=1; break ;;
  esac
done < <(timeout "$TIMEOUT" mosquitto_sub -h "$MQTT_HOST" -t "$PREFIX/state" -v || true)

if [ "$found" = 1 ]; then
  echo ">> OK: Geraet laeuft jetzt $VERSION - OTA erfolgreich."
else
  echo ">> Timeout: noch keine Bestaetigung. config bleibt retained -> Update kommt beim naechsten Wake."
fi
