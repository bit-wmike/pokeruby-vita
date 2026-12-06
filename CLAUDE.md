# CLAUDE.md – Hinweise für Claude Code (pokeruby-vita)

Mike testet auf PS Vita Slim (HENkaku); Sprache Deutsch, kurz und ehrlich.

## Log-Regel (gilt für alle Vita-Spiele und -Ports, von Mike festgelegt am 06.12.2026)
- Immer ein **ausführliches Log** im Vita-Datenordner des Spiels: beim Start Version, Datum/Uhrzeit,
  Taktfrequenzen, Akku (%, Spannung, Temperatur), Speicher; Einstellungen; regelmäßige Statuszeilen
  (Spielfortschritt bzw. Szene/Ort); Meilensteine und Szenenwechsel mit Zeit; Leistung alle ~30 s (FPS,
  CPU-Zeit pro Bild, Speicher, Akku); Ruckler (> 100 ms); Fehler, Watchdog/Absturz-Hinweise.
  Häufige Ereignisse drosseln (Zähler statt Log-Flut), jede Zeile sofort flushen.
- Dateiname **nie nur `log.txt`**, sondern immer `<spielname>-log.txt`, voriger Lauf `<spielname>-log_prev.txt`
  (vor dem Umbenennen das alte `_prev` löschen – die Vita überschreibt beim rename nicht).
- Außerdem gewünscht: optionaler **30/60-FPS-Schalter** im Menü und eine kleine, unaufdringliche
  **Eckanzeige FPS/CPU/Akku** (ca. 13 px, halbtransparent, abschaltbar; kleiner als in Desert Vacuum).
