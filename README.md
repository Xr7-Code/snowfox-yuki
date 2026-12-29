# snowfox-yuki

Offline-KI-Begleiter für SnowFoxOS (Debian 12, X11, i3), geschrieben in C
(Xlib, Cairo, Pango, libcurl, cJSON). `yuki` (雪) ist japanisch für Schnee.

## Installation
    sudo snowfox stash install https://github.com/Xr7-Code/snowfox-yuki
    snowfox yuki
Ohne stash: `./install.sh` (fragt per sudo nach dem Passwort).

Beim ersten Start lädt Yuki nach Klick auf **Weiter** llama.cpp (b12939) und das
Modell nach `~/.local/share/snowfox-yuki` (mit SHA-256-Prüfung, fortsetzbar).

## Bedienung
| Eingabe | Wirkung |
|---|---|
| `einstellungen` / F2 | Modus, Modell, API, Key, Wetter-Ort |
| `wie ist das wetter`, `wetter in Köln morgen` | Open-Meteo, ohne Key |
| `spiel <Titel>`, `pause`, `weiter`, `stopp`, `lauter`, `leiser` | über `snowfox stream -a` |
| `lade <URL>` (`lade video <URL>`), `fetch <URL>` | über `snowfox download` / `fetch` |
| `timer 10 minuten` | nur solange Yuki läuft |
| `merk dir …`, `meine notizen` | lokale Notizen |
| `wie spät ist es`, `akku`, `öffne browser/terminal/downloads` | |
| `vergiss alles`, `hilfe`, `beenden` | |

F11 Vollbild · Antworten bleiben stehen, bis du weitertippst (↑↓/Mausrad blättert) · Esc abbrechen · Strg+V einfügen · Strg+Q beenden.
Nach 3 Minuten Ruhe schläft Yuki ein.

## Daten
- Einstellungen inkl. API-Key: `~/.config/snowfox/yuki.conf` (Rechte 600, Klartext)
- Offline bleibt das Gespräch auf dem Rechner. Wetter, Musik und Downloads brauchen Internet.
- Im API-Modus geht der Gesprächsverlauf an den gewählten Anbieter.
  Modellnamen der Anbieter ändern sich; bei Fehlern in den Einstellungen anpassen.
