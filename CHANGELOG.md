# Changelog

## 2.0.0 — 2026-12-27

### Added
- **Independent native playback engine (zero libVLC dependency).** Replaced libVLC 3 and all VLC plugins with Konos's own C++17 engine built on FFmpeg 9, VA-API, PipeWire 1.6, `libass`, `libdvdnav`, `libbluray`, and `libcdio`.
- **Native PipeWire audio engine (`PipeWireOut` & `NativeAudioPlayer`).** Lock-free SPSC ring buffer, hardware-delay sample clock, click-free gain/pause ramps, stereo routing, ReplayGain, ICY metadata, and direct in-process PCM tap feeding the 60 FPS FFT visualizer with zero loopback latency.
- **Native VA-API video engine (`NativeVideoPlayer`).** Multi-threaded FFmpeg 9 demux/decode with VA-API GPU acceleration (`NV12`, 10-bit `P010`/`I0AL`, `I420`), automatic software fallback, on-demand `yadif` deinterlacing, live track switching, container chapters, HLS/DASH/RTSP/radio streaming, `v4l2`/`pulse` capture devices, and live zero-reencode MPEG-TS recording.
- **Native `libass` & bitmap subtitle compositing (`NativeSubtitleRenderer`).** Styled ASS/SSA rendering with embedded MKV/MP4 font attachments plus Blu-ray PGS and DVD VobSub bitmap overlays composited directly in OpenGL while keeping VA-API hardware decoding active.
- **Full native `libavfilter` audio DSP (`NativeAudioDsp`).** Live 10-band ISO EQ, dynamic range compressor, stereo widening, headphone binaural crossfeed (`bs2b`), room reverb spatializer, dynamic loudness normalization, and pitch-preserving playback speed without restarting playback.
- **Native optical disc engine (`NativeDiscPlayer`).** Audio CD playback via `libcdio_paranoia`, interactive DVD menus/highlights/titles/chapters via `libdvdnav`, and Blu-ray playback via `libbluray`.

### Removed
- Removed `libvlc`, `libvlccore`, `vlcvars`, and all VLC plugin dependencies from the codebase and build system.

## 1.0.1 — 2026-12-27

### Fixed
- **Album and queue auto-advance.** Preserved `Player::Ended` when libVLC emits a follow-up `MediaPlayerStopped` event during normal end-of-track teardown so the queue reliably advances to the next track.
- **Queue panel album art layout.** Initialized the Queue tab in List mode on construction so queued songs always render as compact square album-art rows instead of 16:9 video grid cards.
- **Smoother visualizer and vinyl animations.** Switched `VideoWidget` animations to vsync-paced `frameSwapped` updates with nanosecond monotonic frame deltas, pre-baked rounded album-cover corners to remove per-frame stencil clipping, and doubled PulseAudio monitor capture frequency (~86 Hz) for fluid spectrum motion.

## 0.8.2 (beta) — 2026-12-07

### Fixed
- **Playback stability and thread safety.** Fixed a video callback deadlock, upgraded the frame pool to 4 aligned slots with lock-free reads, fixed scrub preview buffer races and stale waveform jobs, hardened libVLC event teardown and media parser lifetime, and fixed ASS subtitle parsing, XSPF playlists, album pins, Chromecast discovery leaks, and MPRIS seek/duration updates.
- **Networking and self-update security.** Enforced HTTPS, trusted host allowlists, mandatory SHA-256 and size verification, and streaming download size caps across self-updates, OpenSubtitles, feeds, and artwork fetchers; moved Fanart.tv API keys out of query strings; wired the network proxy setting to `QNetworkProxy`.

### Changed
- **Performance, responsiveness and memory.** Cached preferences, shortcuts, theme accents, OpenGL uniforms/VBOs, vinyl artwork, slider waveforms, and durations; eliminated main-thread `stat()` and TagLib disk stalls; lazily constructed overlays and paused idle timers; bounded seek-preview and icon caches with LRU eviction and unified network access onto a shared manager.
- **Build, packaging and tests.** Enabled LTO, dead-code section stripping and binary hardening flags on release builds; improved CI caching and packaging scripts; expanded headless unit tests to 50 passing cases.

## 0.8.1 (beta) — 2026-11-28

### Fixed
- **The player's right panel fits a smaller window.** At 1250 pixels across, the
  Queue / Bookmarks / Chapters tabs were cut off at the window's edge: the panel
  was a fixed 392 wide and the window's layout simply overflowed it. Both panels
  now give way — down to 300 — before anything is pushed out, the window cannot
  be made narrower than its own layout needs, and under 370 pixels the tabs show
  their icons instead of three half-words.

## 0.8.0 (beta) — 2026-11-28

### Added
- **The window has names a screen reader can read.** Every icon-only button
  reports its tooltip — "Hide sidebar (Ctrl+B)", "Play", "Minimize" — and the
  rest of the window says what it is: the player, the library list, its search
  box, the seek and volume sliders, the playback bar, each Home card ("Under the
  Sign of the Black Mark, Bathory") and every panel, by its title. Before this
  the whole interface was anonymous to assistive technology.

### Fixed
- **The sidebar button in the title bar says whether the sidebar is open.** It
  was always drawn unlit, so beside the player it looked the same either way.
- **Home no longer calls itself an item count.** Its header read “35 items” for a
  page of rows; the count belongs to lists, and Home has none.
- **Closing a panel runs its own code again.** The editor, settings and subtitle
  panels each define what closing means (dropping in-flight downloads, handing
  focus back), but the name they used was `QWidget::close()`, which cannot be
  overridden — a call through a plain `QWidget *` skipped it. They now say
  `dismiss()`, so the compiler cannot quietly pick the base one.

### Changed
- **The app is the same; where its code lives is not.** The two files that had
  grown into everything — the library view at 3,590 lines and the main window at
  2,351 — are split by what they do: the delegate that paints every row, the
  menus, the window's own layout and actions. Nothing behaves differently; the
  next bug is just findable.
- **One of each thing that existed twice.** A single text collation (numbers sort
  as numbers, case ignored), a single logo widget, a single place that spells an
  album's key, and one overlay frame where Settings, Add Subtitles and every
  editor panel each had their own copy of the same forty lines.
- **Rules that can be tested without a window.** "Which suffixes are video",
  "what separates a URL from a path", "Music means Artists" and the sort order
  now live in units with no widgets, no libVLC and no file system, and the test
  suite covers them: 39 cases, up from 24.
- **CI compiles through ccache**, so a pipeline that touches a few files no
  longer rebuilds all of them twice.

## 0.7.14 (beta) — 2026-11-27

### Added
- **Favorites, on Home.** Right-click an album or a video and choose “Add to
  Favorites”; they appear in a Favorites row at the top of Home — album covers
  square, videos with their thumbnail — and a right-click on a card there takes
  one back off. Clicking an album opens it; clicking a video plays it.
- **The now-playing cover: links, and a record that spins.** While music plays,
  a vinyl record slides out from behind the sleeve and turns at 33⅓ rpm; it
  holds still while paused and slides back in when playback stops. The track
  title and the album name are links to the album's page, and the artist is a
  link to the artist's.
- **Recent and Home keep music and videos apart.** A “Music” title above the
  songs and a “Videos” title above the videos, always in that order whatever
  the sort, so a long recent list no longer runs the two together.
- **Right-click a song or a video for what you'd do with it.** A song offers
  Play song, Go to album, Go to artist and Play album; a video offers Play
  video, Go to series (its folder, or the series folder above a Season
  folder), Resume episode (when there is a position to resume) and Play from
  beginning.
- **Media keys and media widgets work.** Konos exports MPRIS
  (`org.mpris.MediaPlayer2.konos`), so the play/pause, next and previous keys,
  desktop media panels (Omarchy's included) and tools like `playerctl` see it
  and drive it: playback status, title, artist, album and artwork, position and
  seeking, volume, speed, repeat and shuffle, and opening a link. Until now the
  desktop sent play/pause to whichever other player was registered — Cider,
  Brave — and Konos was never in the list.
- **Tests, and a CI pipeline that runs them.** `tests/` covers version ordering
  (which decides whether an update is offered) and subtitle parsing (SRT,
  WebVTT and SSA/ASS). `.gitlab-ci.yml` builds the player twice — plain and
  `CONFIG+=omarchy` — and runs the tests on every merge request.
- **Build instructions for Debian and Ubuntu**, and a stated minimum of Qt 6.8.

### Changed
- **“Choose Artist Image…” moved into Edit.** On an artist's right-click menu it
  sat loose at the bottom while metadata and album art lived under Edit; the
  three are together now.
- **The artist/album toggle's album icon is a sleeve.** An album case with a
  note inside, rather than a record with one beside it, so it reads as the same
  family as the silhouette next to it.
- **Home in the sidebar takes you Home.** While music played, its sidebar item
  opened Home as a narrow list of folders; it now opens the Home screen with the
  player untouched, since that page already lays the same things out better.
- **Artist images or album covers is a picture, not a dropdown.** The Artists
  view's "Artist image" menu is now two icons in a pill — a silhouette for
  artist images, a record for album covers — with the one in use highlighted.
  It reads at a glance and takes a third of the room.
- **Music keeps its sidebar and its panel.** Playing a song no longer hands the
  whole window to the cover: the bar stays and the browse panel opens on Artists
  beside it — artists, albums, songs, genres and folders, one click away, with
  the music still playing and the panel remembering where you left it. There is
  no Home panel beside the player: Home opens the Home screen. Video is
  unchanged: it takes the window with the icon rail beside it.
- **Music means Artists.** The Music section's own page — a short list of the
  five views — is gone, since the views are in the sidebar: Music opens Artists,
  and the fold reads Artists, Albums, Songs, Genres, Folders.
- **The header fits the window.** Narrowing the window used to push the
  breadcrumb under the item count and the artist-image choice. Now those step
  aside first and long crumbs elide from the left ("Music › Artists ›
  ASIAN KUN…"), so the trail you are on stays readable at any width.
- **Music folds out in the sidebar.** Its item opens like a folder — the views
  appear indented under it, in the order above, with a tick on the view you're
  in, and the group folds away again when you click Music. No more near-empty
  page taking the whole window to offer five choices. The views come from one
  list (`LibraryView::musicMenuEntries`), so the bar can't drift from what the
  library offers.
- Version comparison and subtitle parsing now live in `src/versioncmp.*` and
  `src/subtitleparse.*`, so they can be tested without a window or libVLC.
- **The project moves to GitLab.** Source, releases, the pacman repository and
  the AppImage are at <https://gitlab.com/ArchDaemon87/konos>; the packages,
  the AppImage and `version.json` are published with GitLab Pages at
  <https://ArchDaemon87.gitlab.io/konos>.
- **The update check reads `version.json`** from the download server instead of
  the GitHub releases API, and verifies the AppImage against the size and
  SHA-256 in that file.

### Fixed
- **Building against Qt 6.8** (Debian 13, Ubuntu 25.04): `QImage::flipped()` is
  Qt 6.9 and newer, so flipping a snapshot falls back to `mirrored()` on older
  Qt. The AppImage and Flatpak builds were not affected.

## 0.7.13 (beta) — 2026-11-27

### Added
- **Flatpak: Konos on any distribution that has Flatpak.** The build in
  `packaging/flatpak` uses `org.kde.Platform` 6.10 and bundles libVLC 3 and
  ffmpeg inside the sandbox, so playback, subtitles, thumbnails and DVDs work
  without codecs from outside; discs and capture devices reach the hardware the
  same way VLC's own Flatpak does. The build sets the window's app id to the
  Flatpak id, so the icon, the desktop entry and the taskbar agree. Settings,
  the library and thumbnails live under
  `~/.var/app/io.github.ArchDaemon87.Konos`. It isn't on Flathub yet.

### Changed
- **The Arch package is a split package**: one source tarball, two packages —
  `konos`, and `konos-omarchy` with the Omarchy desktop theme built in (the two
  conflict and provide each other, so pacman swaps one for the other).
  `packaging/release.sh` builds and publishes both.
- **One repository, and Konos knows what's in it.** Source, the pacman packages,
  the repository database and the AppImage are all in `ArchDaemon87/konos`,
  so a release's assets serve the [konos] pacman repository as well as the
  AppImage download. With a release repository to read again, the daily update
  check is back: Settings → General → Updates offers **Check Now**, the player
  shows a notice when a newer release is out, the AppImage updates itself with
  **Update Now**, and About links to the releases page.

## 0.7.12 (beta) — 2026-11-15

### Added
- **More places to find artist pictures and album covers.** Choose Artist
  Image now also searches TheAudioDB, and Download Album Art also searches
  Deezer, iTunes and TheAudioDB, alongside MusicBrainz and the Cover Art
  Archive. A dropdown next to the search box picks "All sources" or just
  one (it remembers the choice), and every result says where it came from.
- **Fanart.tv and Discogs**, for those with a free key of their own.
  Settings → Library → Artwork sources has a switch for each (off until you
  turn it on), a field for the key or token, and a Get a Key… button that
  opens the page where you sign in and make one.
- **Use a picture from a link.** Both pickers have a field to paste a link
  to any picture on the web.

### Changed
- **Automatic artist pictures look further.** When Deezer has no artist
  with exactly that name, Konos tries TheAudioDB, then Fanart.tv and
  Discogs if they're on. If a source can't be reached, the artist is tried
  again next time instead of being written off for a month.

## 0.7.11 (beta) — 2026-11-08

### Changed
- **Copy-protected Blu-rays get a clear explanation** instead of VLC's
  "unable to open the MRL" error. Konos looks for the disc's AACS or BD+
  folders and says that it can't play the disc for a legal reason, not a
  technical one: getting past the copy protection isn't allowed in many
  countries, so Konos (like VLC) doesn't include a way to. Blu-rays without
  copy protection play as before.

## 0.7.10 (beta) — 2026-11-08

### Changed
- Theme and accent colour are set in Settings → Interface only (they were
  also in General, which now starts with Language).

## 0.7.9 (beta) — 2026-11-08

### Changed
- **Reopen the last queue at launch** (Settings → General, and now also
  Playback → Queue): on, Konos opens with your queue and the song you were
  on, paused where you stopped and ready to play; off (the default), it
  opens fresh every time.

### Fixed
- A song reopened paused showed 0:00 until played, and closing Konos again
  before pressing Play forgot where it had been. It now shows, and keeps,
  the spot it will carry on from.

## 0.7.8 (beta) — 2026-11-08

### Changed
- **A new icon**: a play button inside a K-shaped ring, in blue and violet.
  It's the app icon in the launcher, taskbar and window (the Arch package
  installs it at every size from 16 to 512 pixels), and the AppImage's. In
  the app, the title bar, the empty player, About and the welcome screen
  show the mark in its own colours.

## 0.7.7 (beta) — 2026-11-08

### Fixed
- **Typing in Edit Metadata's song list.** The box for a number, title or
  artist showed as an empty bar; it now shows what you type. A cell still
  being typed in when you click Save is saved too.
- **Group by Album Artist** no longer lists "feat." artists on their own.
  A song with no album artist tag counts under the album artist its album's
  other songs have, else the album's main artist (featured artists aside),
  so "Tech N9ne feat. Krizz Kaliko" on K.O.D. is under Tech N9ne. A
  compilation, with no main artist, keeps each song's own artist.

### Changed
- Edit Metadata fills in that album artist, so saving writes it into the
  files and other players group them the same way.

## 0.7.6 (beta) — 2026-11-08

### Added
- **Edit for artists.** Right-click an artist → Edit → Edit Metadata or
  Download Album Art, for their songs on an album (with several albums,
  pick one, or edit them all).
- **Edit several at once.** Select several artists or albums, right-click →
  Edit. Editing songs from several albums together changes only the album
  fields you fill in: the ones the songs differ on show "Several — kept as
  they are" and stay as each song has them. (Filling in from MusicBrainz and
  moving files about stay one album at a time.)

## 0.7.5 (beta) — 2026-11-08

### Added
- **Edit Metadata: put files in the right places.** Drag a song's row onto
  another to move its file there; the numbers, titles and artists stay put,
  so files whose tags got mixed up can be lined up with the right titles
  before saving. **Order Files by Name** does it in one click for files
  named 01, 02, … The File column is wider.

### Fixed
- Edit Metadata saves each place's tags to the file now in it (it used to
  go by the files' original order).

## 0.7.4 (beta) — 2026-11-08

### Added
- **An album's songs open under it.** Clicking an album in the album grid
  lists its songs below that row (name, artist, play and shuffle; number,
  title and length of each song; the year). Click a song to add it to the
  queue; right-click it (or ⋯) to Play Now or Play After. Click the album
  again, ✕ or Esc to close it.
- **Right-click an album → Edit**: **Edit Metadata…** (the MusicBrainz
  editor, which can now embed the release's cover too) and **Download Album
  Art…**, which finds covers through MusicBrainz and the Cover Art Archive,
  or takes a picture file, and embeds it in the songs (optionally also as
  cover.jpg). Both say that they write into the files, replacing what's
  there for good, and ask before they do. The new cover shows at once.

### Fixed
- MusicBrainz searches try again when MusicBrainz says it's busy.

## 0.7.3 (beta) — 2026-11-08

### Changed
- **The play queue is laid out for music.** When music is playing, the queue
  shows Recently Played, Now Playing and Playing Next, with each song's
  cover, title, and artist and album underneath. Playing Next shows where
  you are ("7 of 9") and, when the rest comes from one album, which one.
  Click Recently Played to fold it away. With shuffle on, the sections are
  "Earlier in the Queue" and "Also in the Queue", since shuffle picks at
  random. Sorting the queue goes back to a plain list. Video queues look as
  before.
- **Music is never "Watched".** Songs no longer show Watched or a percentage
  in lists, the Progress column, tiles, their info or a folder's info, and
  the right-click menu has no "Mark as watched" for them. Where a song was
  left off is still remembered.

## 0.7.2 (beta) — 2026-11-08

### Fixed
- **AppImage: Stream → Chromecast works.** The AppImage left out the
  Chromecast plugins and the one that finds Chromecasts on the network; only
  the Arch package had them.
- **AppImage: the audio visualizer works.** Its plugins were left out too.
- **The playback bar fits narrow windows.** When the items chosen in
  Customize Player don't fit, the least important ones are hidden (names,
  thumbnail and dividers first; Play always stays) so the seek bar keeps
  room.
- Messages say "1 item" / "2 items" rather than "item(s)".

### Changed
- Playback positions of files that were deleted are forgotten (a file on a
  drive that isn't plugged in keeps its position).
- Reading songs' tags and files' lengths shares one background engine
  instead of two.
- Tidier code: shared dialog parts, test-only commands in their own file, no
  compiler warnings.

## 0.7.1 (beta) — 2026-11-08

Fixes and speed-ups from an audit of the code.

### Fixed
- **Saved data can't be lost to an interrupted save.** The library (playlists,
  pins, playback positions, podcasts, saved streams), show presets, bookmarks,
  downloaded subtitles, album covers and caches are written to a temporary
  file that replaces the old one only when it's complete. Before, a crash, a
  full disk or a power cut mid-save could leave the file cut short, and Konos
  would then start empty and save over it. A file that still can't be read is
  now kept as `<name>.broken-<date>`, and Konos says so when it starts.
- **Feeds that failed to load stayed on "Loading…" for good.** A channel
  list, podcast or radio list that couldn't be reached now shows why, and is
  tried again next time.
- **The AppImage's Update Now checks the download** before installing it: its
  size and SHA-256 must match what GitHub lists for the release, and it must
  be a program. A damaged download is refused and the installed Konos is left
  as it was.

### Changed
- **Less work while something plays.** Playback positions are saved only when
  they've moved (not every 5 seconds while paused), and Home rebuilds only
  when a video joins or leaves Continue Watching.
- **Smoother scrolling in big libraries.** Covers and thumbnails are read and
  decoded in the background instead of while the list is drawn, and each is
  scaled once to the size it's shown.
- **Memory stays bounded.** Thumbnails are kept up to 96 MB and radio and
  podcast artwork up to 48 MB, rather than without limit. Feeds over 24 MB and
  artwork over 8 MB aren't downloaded ("This link is too big to be a channel
  list or feed").

## 0.7.0 (beta) — 2026-11-07

Group E, the last group of changes from the redesign video: customizing
(18:24–19:52).

### Added
- **Customize Player** (18:56): main menu → Customize Player shows every item
  the playback bar can have, in a box. Drag them into the bar (left or right
  of the seek bar), along it to re-order them, and back into the box (or
  right-click) to take them off. Besides the usual buttons there are Stop,
  Playback Speed, Forward / Backward 10s and 15s, Repeat, Shuffle, Record,
  Snapshot, Picture in Picture, Fullscreen, Aspect Ratio, Go Home, Replay,
  Chapters, Bookmark, Bookmarks, Playlists, Properties, Favorite (pins what's
  playing to the sidebar), Settings and Quit, the file, folder and artist
  names, a thumbnail, spacers and dividers. Reset to Default puts it back.
- **Profiles** (19:24): main menu → Profile (Movies, Shows, Music, Work, or
  New Profile…). Each profile keeps its own settings, effects, keys, playback
  bar and theme; switching saves the one in use and loads the other. Library
  folders, the window, sign-ins and update checks are shared. A new profile
  starts as a copy of the settings in use.
- **Welcome** (19:44): the first time Konos opens, three steps: a media folder
  to start with, the theme and accent colour (the app behind changes as you
  pick), and the basic keyboard shortcuts. Skip leaves everything as it is.
  It doesn't appear for anyone updating.
- **Plugins** (18:24): main menu → Plugins & Extensions → Plugins (and
  Settings → Extensions → Show All Plugins) lists every VLC plugin with its
  capability and score, searchable and filtered by capability. Read-only:
  libVLC can't install VLC add-ons, skins or Lua extensions.

## 0.6.0 (beta) — 2026-11-07

Group D of the changes from the redesign video: menus and dialogs
(12:56–13:04, 15:56–17:32).

**OmaVideo is now Konos** (Konos Media Player), after the Greek word for
cone: it plays music as much as video. The package, app, settings folder and
GitHub repositories have the new name; your settings and library carry over
on first launch.

### Added
- **The main menu from the video** (12:56): the title bar's menu now lists
  Open File, Open Multiple Files, Open Directory, Open Disc, Open Network
  Stream, Open Capture Device, Open Location from Clipboard, Open Recent,
  Save Playlist to File, Convert / Save, Stream, Keyboard Shortcuts, Plugins
  & Extensions, Settings and About, with the video's keys. Right-clicking the
  video still gives the playback menu.
- **Open Capture Device**: a camera (with sound from any input), the screen
  (X11 sessions only: VLC 3 can't capture a Wayland screen), or a sound input.
- **Open Location from Clipboard**: copied files play at once; copied
  addresses open in the network stream dialog to check first.
- **Save Playlist to File**: the queue as `.m3u8` or `.xspf`.
- **Convert / Save**: re-encode files to H.264 or H.265 MP4, Theora OGG, MP3,
  FLAC, Ogg Vorbis or WAV, optionally scaled down; several files in a row,
  with progress. The originals stay as they are.
- **Stream**: send what's playing (or a file) over HTTP to other devices on
  the network (re-encoded so anything can play it, or as it is), or cast it
  to a Chromecast.
- **Keyboard Shortcuts** (15:56): every shortcut in one searchable dialog,
  each with a main and a second key that can be changed; a key taken from one
  action is removed from the other. Settings → Controls lists the current keys.
- **About Konos**: version, credits, licences.
- **Advanced Options on every settings page** (16:16, 18:48):
  - Interface: mini player and queue beside the library.
  - Privacy: radio and podcast directories on or off.
  - Controls: what double-clicking the video does; sideways scrolling.
  - Playback: go back a few seconds when resuming; skip remembering
    positions in short items.
  - Video: drop late frames.
  - Audio: keep the pitch at other speeds, ReplayGain, audio system.
  - Subtitles: text encoding for old files; extra subtitle folders.
  - Library: show hidden files.
  - Network: HTTP proxy; reconnect dropped streams.
  - Performance: decoding threads; faster, rougher decoding.
  - Recording: snapshot size and names.
  - Extensions: VLC's plugin folder.

### Changed
- **Subtitle file matching in words** (17:28): "Load subtitle files
  automatically" is now Off / Any title / Contains title / Title with extra
  characters / Exact title match, with an example of each. "Off" carries over
  from the old switch.
- Keyboard shortcuts in the redesign's places: Ctrl+F opens a directory,
  Ctrl+C a capture device, Ctrl+V the clipboard, Ctrl+Y saves the playlist,
  Ctrl+R converts, Ctrl+S streams, Shift+F1 is About.

## 0.5.0 (beta) — 2026-11-07

Group C of the changes from the redesign video: the library (10:27–13:44).

### Added
- **Sorting like the video** (10:42): Videos and other lists sort by
  Unwatched First, Watched First, Newest First, Oldest First, Title A–Z or
  Z–A (also Largest and Longest First). Every list remembers its order
  between runs.
- **Details view** (10:27): the view button now goes grid → list → details.
  Details shows columns (length, size, modified, progress; for music artist,
  album, year and length), and clicking a column title sorts by it.
- **More in the ⋯ menu** (10:48): Add Files (copied into the open folder, or
  added to the open playlist), Add Folder, **Edit Subtitle Tracks** and **Edit
  Audio Tracks** for a show's folder, **Resync** and **Info**. The track
  editors set the folder's own default track and attach a subtitle or audio
  file to each episode; **Find Automatically** matches files by episode
  number (S01E05, 1x05…) in the folder and the folders inside it, so a
  `Subs/` folder just works.
- **Info** on files and folders (right-click → Info…): size, length,
  progress, tags, attached files; for folders, what's inside and how much is
  watched.
- **Mini player** (11:45): browsing the library while something plays shows
  the video itself (or the cover) in a corner card. Click it to go back;
  drag it to another corner; ✕ hides it until the next item. The **queue**
  button now opens the queue beside the library instead of leaving it.
- **New Playlist dialog** (13:19): a name and its files, dragged in from the
  library or the file manager, or picked with Add Files / Add Folder.
- **Sidebar pins** (13:35): right-click a folder, playlist, album, artist,
  file, channel list or podcast → Pin to Sidebar; pins show under the
  sections (and as icons in the player's rail). Right-click a pin to unpin
  or move it.
- **Network** (12:24, 13:04): **Open Network Stream** takes several addresses
  at once and can save them as a playlist. A link to an M3U channel list
  opens its channels (next/previous zaps through them); a podcast feed opens
  its episodes. **Radio** lists popular internet radio stations from the
  radio-browser.info community directory, with search; **Podcasts** searches
  podcasts by name, lists your subscriptions and their episodes (which
  resume where you left off).
- **Update check**: once a day (Settings → General → Updates, on by default)
  Konos asks GitHub for the latest release and shows a notice when a newer one
  is out; **Check Now** checks straight away. The AppImage updates itself
  (**Update Now**); the Arch package updates with `pacman -Syu`.
- **MIT licence.**

### Changed
- **Packaging**: the Omarchy build is now an Arch package
  (`packaging/arch/PKGBUILD`) published as a pacman repository on the public
  releases repo, so `pacman -Syu` keeps Konos up to date. Other Linux
  distributions get the AppImage (`packaging/build-appimage.sh`), attached
  to the same releases. `packaging/release.sh` builds and publishes both. A
  macOS `.dmg` and a Windows installer are planned.

## 0.4.0 (beta) — 2026-11-03

Group B of the changes from the redesign video: subtitles, audio and video
settings while watching (6:54–9:11).

### Added
- **Subtitle timeline** (6:54): a strip above the controls showing when each
  subtitle line appears around the current moment, over the sound's waveform.
  Drag it sideways to move the subtitles earlier or later; scroll to zoom;
  Reset clears the delay. Works for subtitle files (.srt, .vtt, .ass/.ssa)
  and, with ffmpeg installed, text tracks inside the video. Turn it on in
  Settings → Playback → Show, or in the Subtitles menu.
- **Subtitle appearance** (7:24–7:40): text size as **Relative** (VLC's named
  sizes) or **Exact** pixels; outline thickness; background opacity;
  position (raise the subtitles from the bottom, applies live); and **Use the
  Subtitles' Own Styling** — off, styled .ass tracks (anime) are swapped for
  a plain copy that takes your look instead.
- **Show presets** (7:40–7:55): save the subtitle look and timing, the default
  tracks and the audio delay under a name ("Save as New Preset…" in the
  Subtitles or Audio menu). The preset is linked to the show's folder and
  comes back for every episode in it (or in folders below it); other folders
  get your normal settings back.
- **Default tracks** (7:55–8:41): Subtitles → Defaults → *Turn On
  Automatically* and Audio → Defaults → *Pick Automatically*: a language,
  the Nth track, or None, picked for every episode. Saved in presets too.
- **Equalizer preset curves** (8:41): each preset in the list shows its curve.
- **Video transforms** (8:56): rotate (0/90/180/270°), flip horizontally or
  vertically, zoom (125–300%), done while drawing so they apply instantly.
  **Stream Resolution** picks the quality of online streams. **HDR to SDR**
  fixes HDR videos that look washed out and grey.
- **Show options** (9:11), in Settings → Playback: Subtitle Timeline,
  **Waveform on Seek Bar** for videos (music always had it), **Metadata** — a
  card with the title and picture/sound details (size, codecs, frame rate,
  language, file size) — and **Audio Visualizer** for music (Spectrum,
  Oscilloscope, Spectrometer, VU Meter, Goom) in place of the cover.
- **Play and ⋯ buttons on album tiles**: hovering an album, artist, genre or
  playlist tile in the grid shows a play button (bottom left), which adds it to
  the end of the queue and starts playing it, and a ⋯ button (bottom right)
  with Add to Playlist, Play, Shuffle, Play Next, Play Later, Edit Album Info,
  Go to Artist (from Albums) and Show in Folder. Clicking the cover itself
  still opens the album's tracks without playing. The right-click menu has the
  same items; Play Next is also on playlists.

### Changed
- Settings → Subtitles: "Text background" became "Use the subtitles' own
  styling"; the background is now an opacity in the Subtitles menu.
- Dropdown lists can show wider pictures (the equalizer curves).
- The volume slider is a rounded wedge with a dark outline, filled green →
  orange → red as it gets louder (red is the boost past 100 %); grey when
  muted.

### Fixed
- The title and artist under album art (and other text drawn on the video
  area) came out scrambled after a video had played: the video upload left
  an OpenGL setting changed that Qt's text drawing relies on.

### Not done
- Reverse playback (9:11): libVLC 3 can't play backwards.

## 0.3.0 (beta) — 2026-11-03

Group A of the changes from the redesign video ("I Redesigned VLC After 25
Years"): the player itself.

### Added
- **Fullscreen bars on hover** (video 3:36–4:00): in fullscreen the title bar
  (title, picture in picture, exit fullscreen, close) and the controls only
  appear when the pointer comes near the top or bottom edge, and go again soon
  after it moves away. Both show for a moment when fullscreen starts.
- **Picture in picture** (3:51): a new title bar button turns the window into
  a small 480-pixel-wide video with no other UI. On Hyprland it's also
  floated, pinned to every workspace and placed in the bottom-right corner
  (both the new Lua dispatchers and the classic ones are supported). The
  title shows on hover; double-click, Esc or the button go back.
- **"Pressed …" in on-screen messages** (15:16–15:24): messages triggered by a
  keyboard shortcut name the key underneath (e.g. "Aspect ratio: 4:3 /
  Pressed A"). Settings → Subtitles → On-Screen Messages turns it off.
  New shortcut messages: seeking (Forward 10 s / Back 1 min), mute, and VLC's
  **A** (cycle aspect ratio), **V** (cycle subtitles) and **B** (cycle audio
  track) keys, which are new.
- **Queue header** (2:48–2:52, 20:20): "3 items · 1h 12m" with the total
  length, plus repeat (off → all → one), shuffle, remove selected and add
  files buttons. Lengths come from the music index, playback history, or a
  quick background read of the file (cached).
- **Drag and drop into the queue** (2:50, 11:36–11:52): drag files from the
  library or a file manager onto the queue to add them where they're dropped;
  drag queue items to reorder them. The current item keeps playing.
- **Track and device lists** (4:32–4:40): the Audio menu starts with its
  tracks and an **Output Device** list (with refresh) to switch between
  speakers, headphones and so on; the choice is remembered. The Subtitles menu
  lists **Embedded Tracks** and **External Tracks** (subtitle files, found
  next to the video or added with +) separately.

### Changed
- Clicking a file in the library now selects it instead of playing it;
  double-click or Enter plays it. A double-clicked video plays on its own
  (music tracks still queue the rest of their album). Folders, albums and
  playlists still open with one click.
- Several files can be selected at once (Ctrl-click, Shift-click, Ctrl+A).
  Right-click the selection for **Replace Queue**, **Add to Queue** and
  **Add to playlist**, or drag it onto the queue. In grid view, selected
  tiles get a check mark.
- Adding to an empty queue starts playing and switches to the player, as
  Replace Queue does. Adding while something plays still just adds.
- In the queue, the same selection removes several items at once (− button
  or right-click) and drags them to a new spot together.
- The resume prompt ("Resumed at 12:34 · Start over", "Continue from…?") sits
  just above the playback controls instead of at the top (13:56–14:04).

### Fixed
- Playing a video with a subtitle file next to it could freeze the app when
  it switched to software decoding (needed to draw subtitles): libVLC's video
  setup asked for the current track while playback was being restarted.

## 0.2.0 (beta) — 2026-10-30

First beta, and the first release as **OmaVideo** (previously "VLC Redesign").

### Renamed
- The app is now **OmaVideo**: binaries `omavideo` / `omavideo-omarchy`,
  AppImages `OmaVideo-…` / `OmaVideo-Omarchy-…`, window titles, About and the
  user agent. Settings, library and history from VLC Redesign are copied over
  on first launch (the old ones are left in place).
- New icon and in-app mark: the Omarchy "O" built as a traffic cone, drawn in
  the accent colour inside the app.
- Default snapshot and recording folders are now "OmaVideo Snapshots" and
  "OmaVideo Recordings" (folders you picked yourself are kept).

### Added
- **Black borders in fullscreen**: the bars around the picture are pure black
  in fullscreen, whatever the theme (Omarchy themes used their own dark grey).
- **Audio and Subtitles menus of their own**: the control bar's audio and
  subtitle buttons open a menu with just those settings and a title (sized to
  fit, with "Open Audio/Subtitle Settings" at the bottom). The settings button's
  panel now has only the Playback and Video tabs, plus the effects presets.
- **Player panel on the right** with three tabs: **Queue**, **Bookmarks** and
  **Chapters**. The queue button in the control bar opens it on the Queue tab
  (again closes it); it no longer takes over the left side panel. The open tab
  is remembered.
- **Bookmarks**: + marks the current moment ("Title 1", "Title 2", …, shown as
  00:00:42:023), − removes the selected one; click one to jump there,
  right-click or F2 to rename, Delete to remove. Also Playback → Add Bookmark
  (Ctrl+Shift+B). Kept per file in `bookmarks.json`.
- **Chapters** tab: the media's chapters with their start times, the current
  one in the accent colour; click to jump.
- **Play Disc** (Open Media menu, library "+" menu, Ctrl+D): DVDs with working
  menus (arrow keys/Enter or mouse), Blu-rays, audio CDs (one queue entry per
  track) and video CDs. With several drives it becomes a submenu.
- Playback menu: **Disc Menu**, **Title** and **Chapter** submenus (chapters also
  work for chaptered files such as MKV). Next/Previous step through chapters on
  discs.
- Errors that VLC modules report as dialogs (for example a Blu-ray needing AACS
  keys) now show in the app.
- Settings → Extensions shows the app version.

- **Music menu**: Music now opens on Add, Songs, Albums, Artists, Genres and
  Folders. Songs are listed as "title - artist" with their covers; albums,
  artists and genres open to their tracks (albums in track order). Tags and
  embedded covers are read in the background with libVLC and kept in
  `music.json`, so only new or changed files are read again. Recent, the play
  queue and playlists show songs the same way.
- **Artists → albums → songs**: opening an artist shows their albums; opening
  an album shows its songs. The Sort menu on Artists has two parts: **Group
  by** Artist or Album Artist (folds "feat." credits and compilations into the
  album artist), and **Album Year** Ascending or Descending for the albums on
  each artist's page.
- **Artist pictures**: a dropdown on Artists switches between **Album cover**
  (default) and **Artist image**. Artist images come from an `artist.jpg`
  (or .png/.webp) in the artist's folder, otherwise from Deezer's public
  catalogue, cached on disk. Only artist names are sent, and only after you
  choose "Artist image"; artists without a picture keep their album cover.
- **Choose Artist Image…** (right-click an artist while showing artist
  images): pick the right picture from Deezer's matches for the name (or a
  different spelling), or use a file. Your choice wins over artist.jpg and the
  automatic one; **Automatic** in the same window undoes it.
- **Edit Album Info…** (right-click an album): edit album, album artist,
  year, genre and each song's number, title and artist. **Fill in from
  MusicBrainz** searches releases (year, country, format, track count); picking
  one fills everything in, using the original release year, and can save its
  front cover as cover.jpg. **Save to Files** writes the tags with TagLib
  (MP3, FLAC, Ogg, Opus, M4A, …) and the library re-reads them.
- Dropdown lists no longer cut off their items (e.g. "Album cover").
- Music views use **square tiles**, so album art and artist pictures keep
  their shape, with the year and song count under each album.
- **Music sorting**: each Music view has its own sort options, remembered
  between runs. Albums sort by name, album artist or year (oldest or newest
  first); Songs by title, artist, album, year or date. The index now stores
  years, so existing music is read once more after updating.
- **Waveform seek bar** for music: while a song plays, the seek bar shows its
  waveform, with the played part in the accent colour. It takes a fraction of
  a second per song and is cached, so each file is decoded once.
- **New Home page**: **Continue Watching** (unfinished videos with progress
  bars), **Listen Again** (recent tracks with cover art, title and artist,
  played as a list) and **Frequently Visited Folders** (ranked by how often you
  play from or open them, topped up with your library folders). Each row shows
  as many cards as fit; its "›" header opens the full section, the search box
  filters the cards, and right-click has the usual actions. Titles, artists and
  covers are remembered as tracks play; clearing history clears them too.
- **Add Subtitles** (subtitle panel → Find Online…, or right-click → Subtitles →
  Download Subtitles…), after the redesign's mockups: pair every video in
  **this file / its folder / the play queue** with a subtitle **from the
  computer, OpenSubtitles or a link**, shown as video ‑ ‑ ‑ subtitle rows.
  - OpenSubtitles searches by file hash plus a title, season and episode taken
    from the file name; the best match is pre-picked (click a row for other
    releases). Subtitles are saved next to the video as
    `<video>.<lang>.srt`, so they load automatically next time, and the one
    for the playing video is added at once.
  - Uses the OpenSubtitles.com REST API (opensubtitles.org's own API is closed
    to third-party apps; the subtitles are the same). Needs a free API key in
    Settings → Subtitles, or one built in with `OPENSUBTITLES_API_KEY`.
    Signing in is optional and only the session token is stored.
- **Seek previews**: hovering or dragging on the seek bar shows a thumbnail of
  that moment above the bar, with the time. Frames come from a hidden,
  paused libVLC player that seeks exactly (about 70 ms per frame at 1080p,
  300 ms at 4K; requests made meanwhile collapse into the latest one) and
  closes 15 s after the pointer leaves. Local video files only; audio, discs
  and streams show just the time.
- File pickers (Open File, Open Folder, subtitles, library folders, settings
  paths) match the app's theme, including Omarchy themes: app icons, Home /
  Videos / Music / Downloads / Computer places, accent Open button, readable
  columns. The whole app also gets a matching palette, so nothing falls back
  to Qt's light defaults.
- **Omarchy edition** (`build-appimage.sh --omarchy`): a separate AppImage that
  takes its colours and accent from the current Omarchy theme and updates live
  when the theme changes. Light themes such as Catppuccin Latte work too.

### Performance
- Hardware decoding now actually works (VA-API). libVLC 3's automatic choice
  refused it with memory output, so all video was decoded in software.
- Frames are passed as planar YUV and converted/scaled on the GPU instead of
  being converted to RGB and scaled on the CPU. Textures are only uploaded when
  a new picture arrives.
- Playback CPU (Ryzen 9 5900X, RX 6700 XT, H.264): 1080p 18% → 6%,
  4K 50% → 15%. Memory: 342 → 238 MB (1080p), 636 → 328 MB (4K).
- Icons are rendered once per colour/size instead of on every repaint.
- Album art is downscaled while decoding instead of after.
- AppImage: 109 → 98 MB and 408 → 315 bundled libraries, by leaving out VLC
  plugins the app can't use (and what they drag in, such as GTK 3 and SDL 3).

### Known limitations
- Media with a subtitle track showing, with video effects on, and discs decode
  in software (VLC 3 can't draw overlays or run filters on GPU frames when the
  app renders the video itself).
- Commercial Blu-rays need `libaacs` and a key database on the host.
- Audio CD and Blu-ray playback haven't been tested on real discs yet.
- English only. Thumbnails need `ffmpegthumbnailer` or `ffmpeg` on the host.

## Initial build — 2026-10-20

The redesign on libVLC 3 (labelled 1.0.0 in the binary; not a release).
