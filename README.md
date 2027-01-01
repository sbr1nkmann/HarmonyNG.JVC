# JVC D-ILA Projector für Harmony-NG

Steuert einen JVC-Beamer über das Netzwerk direkt vom Harmony Hub, ohne Infrarot und ohne Zusatzserver.
Geschrieben für den **DLA-X7900**. Das JVC-Handbuch beschreibt dasselbe Protokoll für X5900 und X9900.

> **Stand:** Version 1.0.0 läuft an einem X7900. Maskierung und Objektivspeicher (neu in 1.1.0)
> sowie die Statusmeldung (neu in 1.2.0) sind bisher nur gegen einen simulierten Beamer getestet.

## Beamer vorbereiten

1. Beamer per LAN-Kabel anschließen und ihm im Router eine feste IP-Adresse geben.
2. Im Beamermenü unter **Function** den **ECO Mode auf Off** stellen. Sonst ist er im Standby nicht
   per LAN erreichbar und lässt sich nicht einschalten.

## Installieren

Benötigt Harmony-NG 4.0.1 oder neuer und eine Anmeldung als Admin.

- **Archiv:** `jvc-projector-plugin-v4-time64.tar.gz` vom
  [neuesten Release](https://github.com/sbr1nkmann/HarmonyNG.JVC/releases/latest) laden und unter
  **Settings → Plugins → Install another way → Upload an archive** hochladen.
- **Repository:** unter **Settings → Plugins → Repositories** diese Adresse eintragen und das Plugin im
  **Marketplace** installieren (das GitHub-Repo muss dafür öffentlich sein):
  `https://github.com/sbr1nkmann/HarmonyNG.JVC/releases/latest/download/repository.json`

Danach ein Gerät vom Typ **JVC D-ILA Projector** anlegen und die IP-Adresse eintragen. Der Port ist 20554.

## Befehle

| Gruppe | Befehle |
|---|---|
| Strom | `PowerOn` `PowerOff` `PowerToggle` |
| Eingang | `HDMI1` `HDMI2` |
| Navigation | `Menu` `Up` `Down` `Left` `Right` `OK` `Back` `Info` `Hide` `AdvancedMenu` |
| Bild | `PictureMode` `Cinema` `Natural` `ColorProfile` `ColorTemp` `Gamma` `GammaSettings` `MPC` `CMD` `PicAdj` |
| Objektiv, 3D | `Mode1` `Mode2` `Mode3` `LensControl` `LensAperture` `Anamorphic` `ThreeDFormat` |
| Maskierung | `MaskOff` `MaskCustom1` `MaskCustom2` `MaskCustom3` |
| Objektivspeicher | `LensMemory1` bis `LensMemory10` |

- Der Beamer nimmt etwa 60 s nach dem Einschalten kein Ausschalten an und während des Abkühlens
  (etwa 100 s) kein Einschalten. Das Plugin wiederholt den letzten Power-Befehl bis zu 2 Minuten lang.
- `HDMI1` und `HDMI2` werden nach einem `PowerOn` wiederholt, bis der Beamer bereit ist.
- Eine gehaltene Taste zählt als ein Druck.
- Die Balkenbreiten von Custom 1 bis 3 stellst du im Beamermenü unter **Mask** ein, das Plugin schaltet nur um.
- `LensMemory` ruft gespeicherten Zoom, Fokus und Shift ab. Die Maske gehört nicht dazu und wird extra geschaltet.

## Status im Hub

Stelle beim Gerät **Where its state comes from** auf **Its plugin reports it**. Der Hub zeigt dann, ob der
Beamer an ist, auch wenn er mit der JVC-Fernbedienung geschaltet wurde.

- Das Plugin fragt den Beamer alle 10 s, nach einem Power-Befehl 20 s lang alle 2 s.
- Aufwärmen zählt als an, Abkühlen als aus. Bei einem Gerätefehler oder nach drei Abfragen ohne Antwort ist
  der Status unbekannt.
- Eine geänderte Einstellung wirkt nach höchstens einer Minute. Es werden bis zu 4 Beamer gemeldet.

## Entwickeln

```bash
python3 test/test_jvc_projector.py
```

GitHub Actions baut das Plugin für den Hub und prüft es gegen die Plugin-Regeln von Harmony-NG. Für ein
Release `version` in `manifest.json` erhöhen und den Tag `v<version>` pushen.

Protokoll: [JVC-Handbuch, External Control](https://manual3.jvckenwood.com/projector/mobile/dla/b5a-2360-05en/BONDSYvxqkwmjo.php).
Lizenz: MIT. `common/plugin.h` und `common/hub_devices.h` stammen aus
[harmony-ng-plugins](https://github.com/Harmony-NG/harmony-ng-plugins).
