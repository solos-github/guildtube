# GuildTube

**GuildTube** ist ein Plugin für **GWToolbox++**, mit dem YouTube-Videos direkt innerhalb von **Guild Wars 1** abgespielt werden können.

GuildTube verwendet einen separaten Player-Prozess auf Basis von **libmpv**, **yt-dlp** und **Deno**. Dadurch werden die Multimedia-Komponenten nicht direkt in `Gw.exe` geladen.

Guildtools läuft unter Linux und Windows

Link zu youtube:

https://www.youtube.com/watch?v=tY76DjZAVMU

## Features

<img width="800" height="600" alt="image" src="https://github.com/user-attachments/assets/02396ce0-ad57-4b82-9729-6ee51b081b73" />


- YouTube-Videos direkt innerhalb von Guild Wars abspielen
- Wiedergabe durch Eingabe einer URL und `Enter`
- YouTube-Suche: Suchbegriff statt URL eingeben, Trefferliste mit Thumbnail, Titel, Kanal und Dauer; Klick startet das Video
- YouTube-Playlist-Unterstützung
- Vorheriges / nächstes Video
- Play / Pause / Stop
- Vertikale Lautstärkeregelung
- Vollbildmodus innerhalb des Guild-Wars-Fensters
- Wiederherstellung der vorherigen Fensterposition und -größe
- Fill/Crop-Modus
- Minimalistisches Player-Overlay
- Steuerung erscheint beim Hover über dem Video
- Skalierende Bedienelemente
- Wiedergabe kann in den Hintergrund gelegt werden
- Separater GuildTube-Player-Prozess

## Architektur

```text
Guild Wars / GWToolbox++
        │
        │ GuildTube.dll (x86)
        │
        │ Shared Memory + Events
        ▼
GuildTubePlayer.exe (x64)
        │
        ├── libmpv-2.dll
        ├── yt-dlp.exe
        └── deno.exe
```

`GuildTube.dll` übernimmt die Integration in Guild Wars:

- ImGui UI
- D3D9 video texture
- Window / fullscreen handling
- Player controls
- IPC

`GuildTubePlayer.exe` übernimmt:

- YouTube stream resolution
- mpv playback
- Playlist handling
- Audio playback
- Software video rendering
- Shared-memory frame transfer

Dadurch wird `libmpv` nicht direkt in den Guild-Wars-Prozess geladen.

## Runtime Components

GuildTube verwendet folgende externe Komponenten:

| Komponente | Aufgabe | Lizenz |
|---|---|---|
| `GuildTubePlayer.exe` | GuildTube Player Helper | GuildTube project license |
| `libmpv-2.dll` | Video- und Audio-Wiedergabe | GPL-2.0-or-later by default / LGPL-2.1-or-later only for builds compiled with `-Dgpl=false` |
| `yt-dlp.exe` | Auflösung von YouTube-Medienstreams | GPL-3.0-or-later for the bundled Windows executable |
| `deno.exe` | JavaScript Runtime für yt-dlp | MIT |

## Important Licensing Note

GuildTube itself does **not** claim ownership of these third-party components.

Each bundled component remains subject to its own copyright and license terms.

### mpv / libmpv

mpv is licensed under **GPL-2.0-or-later by default**.

mpv can alternatively be built under **LGPL-2.1-or-later** when compiled with GPL components disabled using:

```text
-Dgpl=false
```

The license applicable to a distributed `libmpv-2.dll` therefore depends on the specific build being distributed.

Before publishing a GuildTube release, the exact license of the bundled `libmpv-2.dll` should be verified.

### yt-dlp

The yt-dlp source project itself is released under the **Unlicense**.

However, the official bundled Windows executables created using PyInstaller include additional GPL-licensed components. The resulting Windows executable is therefore distributed under **GPL-3.0-or-later**.

Additional licenses for bundled components are documented upstream in:

```text
THIRD_PARTY_LICENSES.txt
```

### Deno

Deno is distributed under the **MIT License**.

The corresponding copyright notice and MIT license text must be preserved when redistributing `deno.exe`.

## Redistribution

GuildTube releases that redistribute third-party binaries must preserve the applicable copyright notices and comply with the redistribution conditions of those projects.

This applies in particular when GuildTube includes:

```text
GuildTubePlayer.exe
libmpv-2.dll
yt-dlp.exe
deno.exe
```

These files may be embedded as binary resources inside `GuildTube.dll` and extracted automatically into:

```text
GWToolboxpp\plugins\GuildTubeRuntime\
```

Embedding third-party binaries inside `GuildTube.dll` does **not** remove or replace their original license obligations.

Users and redistributors should consult the respective upstream projects for the complete and authoritative license terms.

## Recommended License Files

For public releases, it is recommended to ship a `licenses` directory alongside GuildTube:

```text
GuildTube/
├── GuildTube.dll
└── licenses/
    ├── GuildTube-LICENSE.txt
    ├── mpv-GPL-2.0.txt
    ├── mpv-Copyright.txt
    ├── yt-dlp-GPL-3.0.txt
    ├── yt-dlp-THIRD_PARTY_LICENSES.txt
    └── deno-MIT.txt
```

If the exact `libmpv-2.dll` build is verified to be an LGPL build, the mpv license files should be adjusted accordingly.

Do **not** label a bundled `libmpv-2.dll` as LGPL unless the specific build has actually been compiled with GPL components disabled.

## Third-Party Projects

GuildTube uses or interoperates with the following projects:

- **GWToolbox++** — `gwdevhub/GWToolboxpp`
- **mpv / libmpv** — `mpv-player/mpv`
- **yt-dlp** — `yt-dlp/yt-dlp`
- **Deno** — `denoland/deno`

GuildTube is not affiliated with or endorsed by these projects.

## Disclaimer

GuildTube is an independent community project and is not affiliated with or endorsed by:

- ArenaNet
- NCSoft
- Google
- YouTube
- mpv
- yt-dlp
- Deno
- GWToolbox++

Guild Wars is a trademark of ArenaNet / NCSoft.

YouTube is a trademark of Google LLC.

## Development Status

GuildTube is currently under active development.

Current stable development base:

```text
v0.9.8.6
```

Internal architecture and features may change before the first stable release.

## License Compliance Before Release

Before publishing a public GuildTube release that bundles third-party executables, verify:

1. The exact license of the bundled `libmpv-2.dll`
2. That all required license texts and copyright notices are included
3. That yt-dlp third-party licenses are included where required
4. That Deno's MIT license notice is preserved
5. That any applicable source-code or corresponding-source obligations for GPL components are fulfilled

This section is informational only and is not legal advice.
