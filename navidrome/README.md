# Navidrome Jukebox plugin voor Harmony-NG

Bedien de **jukebox van Navidrome** met je Harmony-remote: play, pauze, volgende/vorige,
shuffle, willekeurige nummers, favorieten, een playlist of een album. Het volume gaat naar een
**Yamaha MusicCast**-receiver (of naar de jukebox zelf als je geen Yamaha instelt). De plugin
heeft ook een **now-playing-pagina** met albumhoes, titel, voortgang, bedieningsknoppen en een
volumeschuif, die de Hub zelf serveert op `http://<hub-ip>:8790/`.

## Hoe het werkt (en wat niet kan)

- **Navidrome speelt zelf af** in jukebox-modus: via mpv op de audio-uitgang van de machine
  waarop Navidrome draait (bijv. een Pi of NAS die via optisch/USB/HDMI aan je Yamaha hangt).
  De plugin stuurt die jukebox aan via de Subsonic API. Een Subsonic-app op je telefoon
  (Substreamer, Symfonium, …) kan de plugin *niet* bedienen: de Subsonic API kent geen
  afstandsbediening van apps.
- **Albumhoes op het scherm van de remote kan (nog) niet.** De plugin-API van Harmony-NG is
  eenrichtingsverkeer (Hub → plugin) en de remote toont alleen commando's, geen status of
  afbeeldingen van een plugin (zie `docs/PLUGINS.md`; "state back" staat op de roadmap, 3.7 en
  4.10). Daarom serveert de plugin de now-playing-pagina: zet die op een telefoon of tablet
  naast de remote ("Zet op beginscherm" maakt er een app-achtige speler van).
- Op de remote zelf krijg je de commando's van het apparaat; de harde toetsen Play, Pause,
  Stop, Skip ⏭/⏮, Volume +/− en Mute werken direct als het apparaat in een activiteit zit (de
  namen komen overeen met wat de Hub voor die toetsen zoekt).

## Navidrome klaarzetten

In de configuratie van Navidrome (environment of `navidrome.toml`):

```
ND_JUKEBOX_ENABLED=true
# Alleen nodig als de gebruiker van de Hub geen admin is:
ND_JUKEBOX_ADMINONLY=false
# Optioneel: een andere audio-uitgang voor mpv, zie de Navidrome-docs (Jukebox.Devices)
```

Draait Navidrome in Docker, geef de container dan toegang tot de geluidskaart
(`devices: ["/dev/snd:/dev/snd"]`) en zorg dat `mpv` beschikbaar is (het officiële image heeft
het).

## Instellen in Harmony-NG

1. Installeer de plugin (zie "Bouwen" hieronder) via **Plugins & Marketplace → Upload Archive**.
2. **Device Studio → Add Device → Device Type: Navidrome Jukebox (Plugin)** en vul in:

| Veld | Betekenis |
|---|---|
| Navidrome URL | `http://192.168.1.10:4533`, ook met pad achter een reverse proxy (`https://muziek.thuis/navidrome`); een geplakte web-UI-link (`…/app/#/…`) mag ook |
| Username / Password | een Navidrome-gebruiker die de jukebox mag gebruiken. Het wachtwoord gaat nooit leesbaar over het netwerk: de plugin gebruikt token-auth (md5 van wachtwoord + salt) |
| Yamaha MusicCast IP | IP van de receiver voor het volume. Leeg: het volume van de jukebox zelf |
| Yamaha zone | `main` (of `zone2`, …) |
| Yamaha input on PowerOn | optioneel, bijv. `optical1`, `aux1`, `hdmi1`, `usb_dac` (MusicCast input-id) |
| Volume step | stappen per toetsdruk (Yamaha-stappen, of procent bij de jukebox) |
| Songs in PlayRandom | aantal willekeurige nummers voor PlayRandom en voor Play bij een lege wachtrij |
| Now-playing page port | `8790`; `0` zet de pagina uit |
| HTTPS: accept any certificate | uit (standaard): de sleutel van de server wordt bij de eerste verbinding vastgepind. Aan: geen pinning (handig als je certificaat met een nieuwe sleutel vernieuwt, bijv. Let's Encrypt) |

3. Druk één keer op een toets van het apparaat: de Hub stuurt de instellingen mee met elk
   commando, de plugin onthoudt ze daarna (ook na een herstart) en de pagina gaat aan.
4. Open `http://<hub-ip>:8790/` op je telefoon.

## Commando's

| Commando | Wat het doet |
|---|---|
| `Play` | verder spelen; bij een lege wachtrij: willekeurige nummers |
| `Pause`, `Stop` | pauzeren (Subsonic-jukebox "stop" houdt de positie vast) |
| `PlayPause` | wisselen |
| `SkipForward` / `SkipBackward` | volgende / vorige (na 3 s: terug naar begin van het nummer) |
| `Shuffle`, `ClearQueue` | wachtrij schudden / leegmaken |
| `PlayRandom`, `PlayFavorites` | willekeurige nummers / je sterren-nummers afspelen |
| `VolumeUp`, `VolumeDown`, `Mute` | Yamaha (of jukebox); ingedrukt houden herhaalt |
| `Volume` | absolute waarde 0-100 % (`range`), bijv. via MQTT of `/api/ir-send` |
| `PowerOn` | Yamaha aan (+ input) |
| `PowerOff` | jukebox pauzeren en Yamaha standby |

Eigen knoppen (keyCode in Device Studio):

- `PLUGIN:navidrome:playlist:Chill Mix` – een playlist op naam (of op id)
- `PLUGIN:navidrome:album:<album-id>` – een album (het id staat in de URL van het album in Navidrome)

## Bouwen

De Hub heeft een MIPS-binary nodig. GitHub Actions in deze repo bouwt die bij elke push
(`.github/workflows/build.yml`, met de toolchain en gedeelde code van
[harmony-ng-plugins](https://github.com/iranl/harmony-ng-plugins)), draait de test en zet
`navidrome-plugin.tar.gz` als artifact bij de run.

Een nieuwe versie uitbrengen: verhoog `version` in `manifest.json`, push naar `main`, en push
een tag `v<versie>` (bijv. `v0.1.1`). De workflow maakt dan een GitHub-release en werkt
`repository.json` bij. Voeg op de Hub onder **Plugins → Repositories** dit adres toe, dan
installeer en update je via de Marketplace:

```
https://raw.githubusercontent.com/poudenes/Navidrome-Harmony-NG-Plugin/main/repository.json
```

Lokaal testen op een Mac/Linux (zonder Hub), met BearSSL-bronnen en de plugins-repo:

```
cc -Wall -Werror -DYAMAHA_PORT=18082 -I<plugins>/common -I<bearssl>/inc \
   navidrome.c <bearssl>/libbearssl.a -o /tmp/navidrome
python3 test_fake_navidrome.py /tmp/navidrome /tmp/nd   # vanuit <plugins>/navidrome
```

Na een wijziging aan `web/index.html`: `python3 gen_page.py` (schrijft `navidrome_page.h`).

## Problemen

Het log staat op de Hub in `/tmp/plugins/navidrome.log`; fouten staan ook onderaan de
now-playing-pagina. Veelvoorkomend:

- *wrong username or password* – gebruikersnaam/wachtwoord.
- *the user may not use the jukebox* – maak de gebruiker admin of zet `ND_JUKEBOX_ADMINONLY=false`.
- *set ND_JUKEBOX_ENABLED=true* – de jukebox staat uit.
- *the device shows another key than the one pinned* – je HTTPS-certificaat heeft een nieuwe
  sleutel: zet "accept any certificate" aan, of verwijder
  `/data/harmony/plugin-data/navidrome/pin_*`.

De now-playing-pagina heeft geen wachtwoord: iedereen op je LAN kan er de muziek mee bedienen
(niet je Navidrome-account: het wachtwoord blijft op de Hub). Zet de poort op `0` als je dat
niet wilt.
