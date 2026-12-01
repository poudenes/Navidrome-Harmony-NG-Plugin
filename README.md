# Navidrome Jukebox – Harmony-NG plugin

A [Harmony-NG](https://github.com/iranl/harmony-ng) plugin that controls Navidrome's jukebox
from a Harmony remote (play, pause, next and previous, random, favourites, playlists). The volume
goes to a Yamaha MusicCast receiver. A now-playing page on the Hub shows the album art.

The documentation is in Dutch: [navidrome/README.md](navidrome/README.md).

## Installing from the Marketplace

On the Hub, open **Plugins & Marketplace → Repositories** and add:

```
https://raw.githubusercontent.com/poudenes/Navidrome-Harmony-NG-Plugin/main/repository.json
```

Then go to **Marketplace → Navidrome Jukebox → Install**. Authentication must be on.

## Building

GitHub Actions ([.github/workflows/build.yml](.github/workflows/build.yml)) builds the plugin
on every push, using the toolchain of
[harmony-ng-plugins](https://github.com/iranl/harmony-ng-plugins). Each run uploads
`navidrome-plugin.tar.gz` as an artifact.

To release a version:

1. Raise `version` in `navidrome/manifest.json` and push it to `main`.
2. Push a matching tag `v<version>`.

The workflow then publishes a release with the archive and updates `repository.json`.
