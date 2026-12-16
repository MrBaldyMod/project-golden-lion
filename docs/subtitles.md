# Subtitles for lines spoken in English

With Subtitles on, the game shows subtitles only for German speech (in English) and for a few announcements. Lines
spoken in English (the D-Day landing craft captain, squad mates, the medics) show nothing. The text for them is
on the disc, but only in Spanish and Italian.

## Where the text is

- Each voice sample in a level's sound banks (`DATA/<n>/<n_m>/*ScrBnk.abk`, `*Load*.abk`, `*VocBnk.abk`) has an EA
  `PT` header. Its user data item (tag `0x14`) holds chunks: `LSYN` (the speaker's face, size `0xC`), `SMUL` (on disk;
  `LUMS` as the game's dword compare reads it) and rarely `SUBT`/`LIPS`.
- `LUMS`: size `+4` (header included), count `+8` (5), optional `+0xC`, colour `+0x10` (index into the 4 colours at
  `0x147CF4`), string offsets `+0x14`, strings from `+0x28`. Languages: 0 English, 1 Spanish, 2 Italian, 3 French,
  4 German (empty on this disc).
- On this disc, 718 blocks in 80 banks. 305 have no English text (181 lines, 186 Spanish/Italian pairs), all of
  them lines spoken in English. Most are in `2_1` and `6_1` (D-Day is folder 6).

## How the game shows them

- The sample header is read by `0xC3840`, which queues every user data item on the parse record (`+0x34` data,
  `+0x44` size, `+0x17` count). `0xBEF70` hands them to the registered callbacks: type 2 for every sample at bank
  load (`0xBE628`), type 1 when a sample starts playing (`0xC45F8` in `0xC44E0`, from the bank sample player `0xBF0C0`).
- The game's callback `0x7FCB0` (`_userdata_client`) acts on type 1 only. For `LUMS` it takes the language
  `[0x2FA430 + 0x18EC]` (0) and stops when that string is empty, so lines spoken in English are dropped silently. An
  optional block also needs Subtitles on (`[0x2FA648] & 1`).
- `DisplaySubtitle` `0x852D0` (text, float seconds, colour) replaces any queued subtitle. It cuts the text into lines
  of about 25 characters (20 line nodes) and shows them 4 at a time. Each page gets an equal share of the seconds,
  which are at least 1.5 a line. The game always passes 5.0. `UpdateSubtitles` `0x85220` shows them from the
  gameplay frame.
- Sample length: the header items after the user data. Each is a tag byte, a length byte (`0xFF`: a big-endian
  dword follows), then a big-endian value; `0xFC` is padding, `0xFD`/`0xFE` have no length, `0xFF` ends it. Tag
  `0x84` is the rate (24000 when absent), `0x85` the length in samples.

## What we do

- `0x7FCB0` is overridden in `src/game/hooks.cpp`: the game's callback runs first, then `subtitles::Delivered`
  (`src/common/subtitles.cpp`). For a type 1 `LUMS` block whose slot for the game's language is empty, the key is
  FNV-1a over the Spanish string, a zero byte and the Italian string. With a line for that key in
  `resources\subtitles.toml` and Subtitles on in Options (whether or not the block is optional), it calls
  `DisplaySubtitle` with the sample's length and the block's colour.
- `resources\subtitles.toml` `[lines]`: key (8 hex digits) = text (UTF-8; shown in Latin-1, up to 480 characters).
  It's read once, at the first such line. The drafts were translated from the Italian and Spanish and are corrected
  by ear. Lines marked `check` are ones where the two translations disagree.
- Dev build log: `subtitles: <key> <seconds> s, shown / Subtitles off / not in the table: <Italian>`.

## Lines muted at a level's start

At the start of Rough Landing (`DATA/2/2_1`) the level script sends AEMS event 15 (through `0x29F47`) together with
the opening dialogue. "Let's go" comes first: a random line from a group, played for the soldier by the script's sound
call `0x21960` -> `0x80860` (event 7). Event 15 then starts "Get down! Get down!" from the `21Load` chatter banks,
which cuts into the intro. It plays with Subtitles off and at any frame rate, so it isn't caused by this feature.

Voice samples start on the sound library's own thread, from the AEMS module update (`0xBCED8` -> player component
`0xC1BA6` -> bank sample player `0xBF090` -> `0xC44E0`), not from the code that sent the event.

`0xBF090` (cdecl: bank handle, sample index, parameters) is overridden: during a level's start, a sample whose
subtitle key is in `kMutedAtStart` (subtitles.cpp) is refused with -8, as a missing bank is. The start runs from
the last step of a level's setup to 3 s after the level's first gameplay frame. That step is the fade colour call
`0xA9730` from `0xA90F5`, just before the level loop (`0xA9103`), recognised by its return address. Not the decal
manager's reset `0x44DB0`: it runs from `0x44B58`, at a level's end. The bank
and header lookups match `0xC3E70`/`0xC3E40`: banks at `[0x3F0160]`, 8 bytes each, count `[0x3EFF10]`, `+4`
nonzero while loading. Sample `i`'s header is at `bank + 0x14 + 4i + [bank + 0x14 + 4i]`; its items start at
header + 4. The list, all in 2_1's banks only: `ff9ad621` "Get down! Get down!" and the script's "Let's go"
group (`d7c710e4`, `36cd8079`, `38a71c0c`). Log: `subtitles: <key> not played at the level's start`.


## How they're drawn

`DisplaySubtitle`'s lines become popups of kind 1 in the popup handler `[0x17C298]` (`0x840C0` -> `0x83A80`: 5 kinds,
4 slots each, count `[0x147FA4]`, `0x4C` bytes a slot from handler `+0`; kind 1 at `+0x130`; slot `+2` x, `+4` y
(int16 pixels), `+0x12` the y it slides to, `+0x18` empty, `+0x19` the text). The draw `0x842F0` prints a subtitle at
(`+2`, `+4`) in font handler `+0x5F8`, from x 132 of 640, so lines are left aligned, and draws a dark band over the
whole width from y `[0x138168]` (322) to `[0x138164]` (448, the bottom) of the 448-line screen, times `[0x2FC0F8]`.
Nothing else reads those two constants.

The `0x842F0` override (`subtitles::PopupsDrawing`) measures each shown line with the font measure `0x9A820`, sets its
x to centre it on the screen, and writes the band's two constants to the lines' extent plus 6 pixels.


The movies (EA's MPEG-2 `.mpc`, `MPCh` container, `data\Movies\<name>.mpc` with a language suffix that's empty in
English: `intro`, `title`, `ealogo`, `brief<n>1`, `history<n>`, `making<n>`, `extras<n>`, `credits`, `demo`) have no
subtitle data. They play through the movie player `0xA7550` (thiscall on `0x156268`; path, flag), which returns when
the movie ends or is skipped.

`src/common/movie_subtitles.cpp`: the player's override in hooks.cpp passes the path (after skip_intros may have
renamed it to `none.mpc`), and the module reads `resources\subtitles\movies\<name>.srt` (SubRip, UTF-8, tags dropped)
each time a movie starts. The lines are drawn on ImGui's background list for the time since the player was called,
centred near the bottom of the 4:3 picture, wrapped to 86% of its width, white on a dark box. Log:
`movie subtitles: <name>, <n> lines from <file>` or `none`.

They're shown while both `subtitles` and `movie_subtitles` are on (PC Options > General > Subtitles, and Movie
subtitles indented under it, both default off). `subtitles` is the game's own Subtitles option (`[0x2FA648]` bit 0, shell
`+0x218`) kept in step with ours, so it also counts for the boot movies, before any save is loaded:

- Each present (`0xA9690` override) puts ours into the game's when they differ. That covers a loaded save (LoadGame
  reads the whole progress block over the shell, options included) and the shell's setup.
- The game's Subtitles screen sets the bit through the shell's message handler `0x50070` (message 65, the write at
  `0x50668`; message 60 reads it at `0x50637`), the only code that writes bit 0. The override compares the bit before
  and after, takes a change into ours and saves settings.toml (`pcmenu::SaveSoon`, written on the next frame).
