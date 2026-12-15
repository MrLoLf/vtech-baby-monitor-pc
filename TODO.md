# TODO

Offene Punkte (Stand 2026-12-14). Kern-Features (Stream, Talk-Plumbing,
Nachtlicht RGB, Lullaby, Parity-Settings) sind fertig; die neuen Write-
Kommandos und der Talk-Uplink warten auf einen Live-Test mit dem Nutzer.
Zusätzlich fertig implementiert (noch ohne Live-Test): Recording/Snapshot
über RTSP-Export, Telemetry-Kollektor + Chart + MQTT, Automations-Engine,
eigene Lullabies, PWA, Multi-Person-Sleep-Analyse, HA-Integration (Doku),
Bridge-Event-Pump (motion/sound/temp-Pushes) + Firefox-Benachrichtigungen.

## 0. Read-only-Probe-Ergebnisse (2026-12-14)

- RM2751-Firmware antwortet auf **keine** LAN-IOCtrl-GETs (getestet:
  `0x7ba`, `0x75a`, `0x733`, `0x709`, `0x729` — alles stumm, Video läuft
  normal, Pushes kommen). GET-Replies aus dem kasoo-Kit gelten nur für
  dessen Firmware.
- State ist stattdessen verfügbar über:
  - **Connect-Sync-Burst**: Die Kamera sendet bei jeder Bridge-Verbindung
    7 Statusmeldungen (`0x32b`, `0x74c`, `0x7a5`, `0x7b1`, `0x734`, `0x7d7`,
    `0x736`) — `get params` direkt nach Connect loggt die aktuellen Werte.
  - **Push-Events**: `0x738` (Temp), `0x1fff` (motion/sound), `0x785`
    (day/night), `0x7ac` (state).
- Folge: Alle "Ist via `get ...`"-Schritte unten entfallen; Ist-Werte nur
  aus dem Connect-Sync-Burst (Bridge-Log beim Start) oder App ablesen.
- Behoben: `ioctlq_pop`-Timeout lieferte nie zurück (Deadline wurde pro
  Iteration neu berechnet → `cond_timedwait` lief ewig). Jetzt feste
  Deadline. `raw`-Kommando dumped Antworten jetzt bis 3 s (nützlich für
  SET-Probes mit ACK).
- Nicht probebar per LAN GET → für Feature-Parity entfallen: Luftfeuchte
  (`0x7ba`), Parent-Unit-Status (`0x75a`), Event-Historie (`0x788/0x789`),
  Sound-Sensitivität schreiben (0x731 RMW ignoriert sie).

## 1. Live-Test der Parity-Write-Kommandos

Round-Trip pro Kommando: Ist-Wert (Connect-Sync-Burst im Bridge-Log bzw.
App), testweise schreiben, Original zurückstellen. Betrifft die Kamera
direkt → Nutzer muss anwesend sein (Lautsprecher/LED/Alarm).

- [ ] `vol <0-5>` — Ist=3 (Connect-Sync 0x734) → testen → zurück auf 3
- [ ] `lulltimer <min>` — Ist=30 (1800 s) → testen → zurück auf 30
- [ ] `led <0|1>` — Ist via Connect-Sync / App → umschalten → zurück
- [ ] `motion <sens> <rec>` — Ist=75 → 50 → zurück auf 75
- [ ] `sound <0|1>` — Ist via Connect-Sync / App → umschalten → zurück
- [ ] `tempdet <en> <maxC10> <minC10>` — Ist via Connect-Sync / App → testen → zurück
- [ ] `dst <0|1>` — Ist via App → umschalten → zurück
- [ ] `quality <1|2>` — Ist via App; Achtung: Stream
  bricht kurz weg, danach Consumer neu starten

## 2. Talk-Uplink End-to-End live testen

Falls die Kamera kein Mikrofon-Audio hört:

- [ ] Uplink-Bytes dumpen: A-law payload auf Nicht-Stille prüfen
- [ ] Pacing prüfen: 20 ms / 160 B pro Frame
- [ ] SFrameInfo-Flags gegen kasoo `talkback()` vergleichen (flags=0x02)
- [ ] `rc=-20006` Treatment: `serv_reset(idx, 1, 30)` einhängen
- [ ] Codec-Rate prüfen: Kamera sagt 0x32b codec=138, Bridge sendet 141

## 3. Zeitzone-SET + Uhrzeit-Sync (0x3a0)

Bisher nur `get tz` (0x3a0, 268 B Zeros). Die App selbst SETzt die
Zeitzone nie (dex-Analyse: nur 0x3a0-GETs, kein SET-Timeopcode).
Status:

- [x] SET-Shape rekonstruiert? — nein, statisch nicht rekonstruierbar;
  `tz <offset_min>` sendet jetzt 0x3a2 mit gespiegelter 0x3a1-Reply-Shape
  `{16, 1, offset_min, 0}` und loggt die ACK (0x3a3) — **experimentell**
- [x] ctrl-Kommando `tz <offset>` (Relay-Whitelist -840..840);
  `time sync` entfällt — kein bekannter Opcode, kein App-Äquivalent
- [x] UI-Feld im Settings-Panel (Minuten-Eingabe + „Setzen")
- [ ] Live-Verifizierung mit Kamera: ACK-Shape prüfen, `get tz` danach
  gegenlesen

## 4. Nachtlicht: Regenbogen-Modus + `nltimer` (0x7cc) verifizieren

- [ ] 0x7cc-Timer-Shape live verifizieren (`nltimer <0|1> <mins>` ist
  geraten; docs/protocol.md als unverifiziert markiert)
- [x] Rainbow-Mode als UI-Swatch „Regenbogen": App-Payload-Bytes sind
  durch Control-Flow-Flattening statisch nicht recoverable → Umsetzung
  als RGB-Zyklus (8 Farben, 900 ms) über den live-verifizierten
  `nightrgb`-Pfad; jeder andere Nachtlicht-Regler stoppt den Zyklus
- [x] `nlpattern <byte>` (0x7d4 `{byte,0,0,0,0,0,0,0}`) als
  Live-Probe für kamera-seitige Pattern-Bytes ergänzt (experimentell)
- [ ] Live-Verifizierung: 0x7cc-Timer + `nlpattern`-Bytes durchprobieren

## 5. Bridge EVENT-Pump + Browser-Benachrichtigungen

Fertig implementiert (C-Änderung, gebaut; Relay-`/events`-Endpoint;
Webview-Polling):

- [x] Event-Pump-Thread als exklusiver `avRecvIOCtrl`-Owner: loggt
  `0x1fff` (motion/sound/temp_high/temp_low), `0x7ac` (state), `0x738`
  (temp), `0x785` (daynight) als `[bridge] EVENT …`; alle anderen Pushes
  landen in einer FIFO, die `wait_ioctl` + Talk-Drains abholen
- [x] Relay `GET /events?limit=N` mit absoluten Line-Indizes (`i`)
- [x] Webview: Glocken-Button (Opt-in + `Notification.requestPermission()`),
  Poll alle 5 s, notify nur bei neuen motion/sound/temp_high/temp_low
- [ ] Live-Test: vor der Kamera winken / klatschen → EVENT-Zeile in
  `docker logs vtech-bridge`, Eintrag in `data/events.jsonl`,
  Firefox-Notification (Nutzer muss anwesend sein)
- [ ] Danach `data/events.jsonl`-Trigger in `automations/rules.json` testen

## 6. Live-Tests der neuen Daemons (mit Nutzer anwesend)

- [ ] Telemetry-Daemon End-to-End: `get params`-Polling → Chart + JSONL
- [ ] `record.sh` / `snapshot.sh` gegen den echten RTSP-Export
- [ ] Eigene Lullaby-Datei via `scripts/lullaby-file.py` (Lautsprecher!)
- [ ] Automations-Zeitregel (z. B. Nachtlicht an/aus zu Stunde)
- [ ] Musik-Panel live: lokale Datei → Kamera-Lautsprecher (Webview oder
  `/music/start`), danach YouTube-URL via yt-dlp (ToS-Grenze, Nutzer
  entscheidet)

## Optional danach

- [ ] GitHub Release v1.0 taggen
- [ ] Lullaby-UI-State an Timer-Ablauf koppeln (0x734 polling via `get params`)