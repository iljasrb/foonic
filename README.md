# foonic

A [fooyin](https://github.com/fooyin/fooyin) plugin for browsing and streaming music from a
Subsonic-compatible server (Navidrome, Gonic, Airsonic, ...).

> As of December 2026, fooyin's creator has given [hints](https://github.com/fooyin/fooyin/issues/96#issuecomment-7600064688) on starting a native subsonic implementation. Until the release of official version with the feature, I'm going to keep maintaining the plugin. Currently the code of network streams in fooyin is not written to work with tracks, only radio streams, so plugin does a lot of heavy lifting and nasty tricks.

## Install

1. Download `fyplugin_foonic.so` from the
   [Releases](https://github.com/iljasrb/foonic/releases) page.
2. Install it with **Settings → Plugins → Install**, or copy it to fooyin's plugin directory:

   ```sh
   mkdir -p ~/.local/lib/fooyin/plugins
   cp fyplugin_foonic.so ~/.local/lib/fooyin/plugins/
   ```

3. Restart fooyin and open **View → Foonic Browser**.

Requires fooyin 0.14 or newer with a Qt 6.11+ runtime.

## Use

- Browse artists, albums, playlists and search results; double-click a song to play it.
- Use **View** in the browser to find discovery lists, sort options and search options. Right-click
  the column header to show or hide track details. Foonic remembers the column layout.
- Albums opened from search show every track and can highlight song matches beyond the first
  page of results. Dimmed tracks remain selectable.
- Drag tracks onto a fooyin playlist, or use the context menu to Play, Play Next, Add to Queue,
  Download to Library, star/unstar, or add to a server playlist.
- The **Foonic Browser** layout widget can be embedded under **Internet**.
- **Download to Library** saves the original file with tags and cover art under the configured
  library folder.

## Settings

Settings are under **Settings → Foonic**:

- **Connection**: server URL, username/password or API key, and SSL handling.
- **Browsing**: music folder and playback cover-art size (1024 px by default; select Original for the server's full image).
- **Stream format / max bitrate**: play the original file (default) or transcode.
- **Session cache**: disk space used for the current fooyin session. Each track's download is
  cached in one shared file, reused by priming and playback. The cache is deleted when fooyin
  exits.
- **Library folder**: destination for **Download to Library**.

## Notes

- The password or API key is stored in fooyin's settings file in plain text.
- New streams are saved in playlists as `foonic://` paths and resolve through the configured
  server. Older playlists may still contain authenticated stream and cover URLs.
- Debug logs: `QT_LOGGING_RULES="fy.subsonic.debug=true"`.

## Build

Requires fooyin development files and Qt 6:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Run the tests with:

```sh
cmake -S . -B build -DFOONIC_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```
