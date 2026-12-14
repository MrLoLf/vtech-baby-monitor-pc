# TODO

Offene Punkte (Stand 2026-12-14). Kern-Features (Stream, Talk-Plumbing,
Nachtlicht RGB, Lullaby, Parity-Settings) sind fertig; die neuen Write-
Kommandos und der Talk-Uplink warten auf einen Live-Test mit dem Nutzer.

## 1. Live-Test der Parity-Write-Kommandos

Round-Trip pro Kommando: Ist-Wert lesen (`get ...`), testweise schreiben,
Original zurückstellen. Betrifft die Kamera direkt → Nutzer muss anwesend
sein (Lautsprecher/LED/Alarm).

- [ ] `vol <0-5>` — Ist=3 (aus `get params`, 0x734) → testen → zurück auf 3
- [ ] `lulltimer <min>` — Ist=30 (1800 s) → testen → zurück auf 30
- [ ] `led <0|1>` — Ist via `get led` (0x710, int@4=1) → umschalten → zurück
- [ ] `motion <sens> <rec>` — Ist=75 → 50 → zurück auf 75
- [ ] `sound <0|1>` — Ist via `get sound` (0x7b1) → umschalten → zurück
- [ ] `tempdet <en> <maxC10> <minC10>` — Ist via `get temp` (0x74c) → testen → zurück
- [ ] `dst <0|1>` — Ist via `get dst` (0x730) → umschalten → zurück
- [ ] `quality <1|2>` — Ist via `get quality` (0x323); Achtung: Stream
  bricht kurz weg, danach Consumer neu starten

## 2. Talk-Uplink End-to-End live testen

Falls die Kamera kein Mikrofon-Audio hört:

- [ ] Uplink-Bytes dumpen: A-law payload auf Nicht-Stille prüfen
- [ ] Pacing prüfen: 20 ms / 160 B pro Frame
- [ ] SFrameInfo-Flags gegen kasoo `talkback()` vergleichen (flags=0x02)
- [ ] `rc=-20006` Treatment: `serv_reset(idx, 1, 30)` einhängen
- [ ] Codec-Rate prüfen: Kamera sagt 0x32b codec=138, Bridge sendet 141

## 3. Zeitzone-SET + Uhrzeit-Sync (0x3a0)

Bisher nur `get tz` (0x3a0, 268 B Zeros). Fehlt:

- [ ] SET-Shape aus App-Smali rekonstruieren (0x3a0/0x3a1)
- [ ] ctrl-Kommando `tz <posix-string>` oder `tz <offset>` + `time sync`
- [ ] UI-Feld im Settings-Panel

## 4. Nachtlicht: Regenbogen-Modus + `nltimer` (0x7cc) verifizieren

- [ ] 0x7cc-Timer-Shape live verifizieren (`nltimer <0|1> <mins>` ist
  geraten; docs/protocol.md als unverifiziert markiert)
- [ ] Rainbow-Mode: App-Verhalten aus Smali ableiten (Farbsequenz
  presumably camera-seitig oder als Sequenz von 0x7d4-Werten) und als
  UI-Swatch "Regenbogen" ergänzen

## Optional danach

- [ ] GitHub Release v1.0 taggen
- [ ] Lullaby-UI-State an Timer-Ablauf koppeln (0x734 polling via `get params`)